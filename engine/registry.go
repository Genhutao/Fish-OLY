package main

import (
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"sync"
	"unicode"
)

// userRegistry 管用户名单：users/ 目录下每个子目录就是一个用户世界。
// 默认用户固定叫 default，旧客户端别名都落在它上面。
type userRegistry struct {
	mu      sync.Mutex
	dataDir string
	def     string
}

// uid 只允许字母 / 数字 / - / _（含中文等 Unicode 字母），1-32 个字符。
// 路径分隔符、点、空白一律拒绝，杜绝目录穿越。
var uidPattern = regexp.MustCompile(`^[\p{L}\p{N}\p{M}_-]{1,32}$`)

func newUserRegistry(dataDir string) *userRegistry {
	return &userRegistry{dataDir: dataDir, def: "default"}
}

// List 返回所有用户 id（字母序）。
func (r *userRegistry) List() []string {
	r.mu.Lock()
	defer r.mu.Unlock()
	entries, err := os.ReadDir(r.dataDir)
	if err != nil {
		return nil
	}
	out := []string{}
	for _, e := range entries {
		if e.IsDir() && uidPattern.MatchString(e.Name()) && !strings.HasPrefix(e.Name(), ".") {
			out = append(out, e.Name())
		}
	}
	sort.Strings(out)
	return out
}

// Default 返回默认用户 id（永远存在）。
func (r *userRegistry) Default() string { return r.def }

// lookupExact 在目录里找名字逐字节相等的用户目录。
// 不能只用 os.Stat：macOS/Windows 大小写不敏感，Unix 上 NFC/NFD 也可能不同，
// 别名 uid 会拿到同一个目录却开两个世界、追加同一个 events.jsonl。
func (r *userRegistry) lookupExact(uid string) bool {
	if !uidPattern.MatchString(uid) {
		return false
	}
	entries, err := os.ReadDir(r.dataDir)
	if err != nil {
		return false
	}
	for _, e := range entries {
		if e.IsDir() && e.Name() == uid {
			return true
		}
	}
	return false
}

// Has 判断用户是否真实存在（合法 uid 且有目录名完全一致的子目录）。
// World 是懒建的，普通读接口不能对任意 uid 调 World，否则会凭空播种一个世界。
func (r *userRegistry) Has(uid string) bool {
	return r.lookupExact(uid)
}

// Create 新建一个用户世界目录，返回它的 id。
func (r *userRegistry) Create(name string) (string, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	uid := slugify(name)
	if uid == "" {
		return "", fmt.Errorf("用户名只能用字母、数字、-、_")
	}
	if r.lookupExact(uid) {
		return uid, nil // 已存在就直接复用
	}
	dir := filepath.Join(r.dataDir, uid)
	// 目录存在但没有完全同名项：大小写/Unicode 归一化别名（macOS/Windows）。
	// 再建会写入同一个目录，宁可拒绝也不让两个 uid 指向同一个世界。
	if _, err := os.Stat(dir); err == nil {
		return "", fmt.Errorf("用户名与现有用户仅大小写/编码不同: %s", uid)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return "", err
	}
	return uid, nil
}

// EnsureDefault 保证默认用户存在。
func (r *userRegistry) EnsureDefault() {
	r.mu.Lock()
	defer r.mu.Unlock()
	_ = os.MkdirAll(filepath.Join(r.dataDir, r.def), 0o755)
}

// slugify 把任意名字压成合法目录名。保留 Unicode 字母/数字（中文不会被吞掉），
// 空白、标点、路径分隔符直接丢弃，空了就拒绝；最多 32 个字符。
func slugify(name string) string {
	name = strings.ToLower(strings.TrimSpace(name))
	var b strings.Builder
	n := 0
	for _, r := range name {
		if unicode.IsLetter(r) || unicode.IsDigit(r) || unicode.IsMark(r) || r == '-' || r == '_' {
			if n == 32 {
				break
			}
			b.WriteRune(r)
			n++
		}
	}
	return b.String()
}
