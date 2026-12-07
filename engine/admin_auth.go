package main

// 管理面账号体系：
//   - 默认管理员 admin / admin（首次启动自动创建，首次登录必须改密）
//   - 管理员就是普通用户 + 管理权限（账号挂在 data/accounts.json，用户世界照旧）
//   - root 可以分配「可管理区域」（overview/users/personas/memory/...）
//   - 会话用 HttpOnly Cookie，24 小时有效；接口也接受 X-Admin-Session 头

import (
	"context"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

const (
	adminRoleRoot  = "root"
	adminRoleAdmin = "admin"
	scopeAdmins    = "admins" // root 专属，不分配给普通管理员

	adminSessionCookie = "oly_admin_session"
	adminSessionTTL    = 24 * time.Hour
	passwordIterations = 100000
)

// adminScopeDef 是「可管理区域」的中文名（管理台勾选用）。
type adminScopeDef struct {
	ID    string `json:"id"`
	Label string `json:"label"`
}

var adminScopeDefs = []adminScopeDef{
	{"overview", "总览"},
	{"users", "用户管理"},
	{"personas", "角色管理"},
	{"memory", "记忆管理"},
	{"stats", "数据统计"},
	{"system", "系统状态"},
	{"backups", "备份"},
	{"plugins", "插件"},
	{"settings", "设置"},
	{"visits", "访客"},
}

func scopeExists(id string) bool {
	if id == scopeAdmins {
		return false
	}
	for _, s := range adminScopeDefs {
		if s.ID == id {
			return true
		}
	}
	return false
}

// adminAccount 是一条管理员账号记录（普通用户没有这条记录）。
type adminAccount struct {
	PasswordHash       string   `json:"passwordHash"`
	Role               string   `json:"role"` // root | admin
	Scopes             []string `json:"scopes,omitempty"`
	MustChangePassword bool     `json:"mustChangePassword,omitempty"`
	CreatedAt          string   `json:"createdAt,omitempty"`
	UpdatedAt          string   `json:"updatedAt,omitempty"`
}

type adminDB struct {
	Version  int                      `json:"version"`
	Accounts map[string]*adminAccount `json:"accounts"`
}

// adminView 是给前端的安全视图（不含密码哈希）。
type adminView struct {
	UID                string   `json:"uid"`
	Role               string   `json:"role"`
	Scopes             []string `json:"scopes"`
	MustChangePassword bool     `json:"mustChangePassword"`
}

type adminSession struct {
	UID     string
	Expires time.Time
}

// adminStore 管账号、密码和会话。所有变更落 data/accounts.json（0600，原子写）。
type adminStore struct {
	dataDir string

	mu       sync.Mutex
	db       adminDB
	sessions map[string]adminSession
}

// newAdminStore 加载账号库；没有任何 root 时创建默认 admin/admin 并强制改密。
func newAdminStore(dataDir string) (*adminStore, bool, error) {
	st := &adminStore{
		dataDir:  dataDir,
		db:       adminDB{Version: 1, Accounts: map[string]*adminAccount{}},
		sessions: map[string]adminSession{},
	}
	if err := st.load(); err != nil {
		return nil, false, err
	}
	if st.hasRootLocked() {
		return st, false, nil
	}
	hash, err := hashPassword("admin")
	if err != nil {
		return nil, false, err
	}
	now := time.Now().Format(time.RFC3339)
	st.db.Accounts["admin"] = &adminAccount{
		PasswordHash: hash, Role: adminRoleRoot, MustChangePassword: true,
		CreatedAt: now, UpdatedAt: now,
	}
	if err := st.saveLocked(); err != nil {
		return nil, false, err
	}
	return st, true, nil
}

func (st *adminStore) load() error {
	raw, err := os.ReadFile(filepath.Join(st.dataDir, "accounts.json"))
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return err
	}
	var db adminDB
	if err := json.Unmarshal(raw, &db); err != nil {
		return fmt.Errorf("accounts.json 损坏: %w", err)
	}
	if db.Accounts == nil {
		db.Accounts = map[string]*adminAccount{}
	}
	if db.Version == 0 {
		db.Version = 1
	}
	st.db = db
	_ = os.Chmod(filepath.Join(st.dataDir, "accounts.json"), 0o600)
	return nil
}

func (st *adminStore) saveLocked() error {
	raw, err := json.MarshalIndent(st.db, "", "  ")
	if err != nil {
		return err
	}
	tmp, err := os.CreateTemp(st.dataDir, ".accounts-*.tmp")
	if err != nil {
		return err
	}
	name := tmp.Name()
	defer os.Remove(name)
	if err := tmp.Chmod(0o600); err != nil {
		tmp.Close()
		return err
	}
	if _, err := tmp.Write(raw); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(name, filepath.Join(st.dataDir, "accounts.json"))
}

func (st *adminStore) hasRootLocked() bool {
	for _, a := range st.db.Accounts {
		if a.Role == adminRoleRoot {
			return true
		}
	}
	return false
}

func (st *adminStore) rootCountLocked() int {
	n := 0
	for _, a := range st.db.Accounts {
		if a.Role == adminRoleRoot {
			n++
		}
	}
	return n
}

func (st *adminStore) viewLocked(uid string, a *adminAccount) adminView {
	scopes := append([]string(nil), a.Scopes...)
	return adminView{UID: uid, Role: a.Role, Scopes: scopes, MustChangePassword: a.MustChangePassword}
}

// Login 校验账号密码并生成 24 小时会话。
func (st *adminStore) Login(uid, password string) (string, adminView, error) {
	if len(uid) > 64 || len(password) > 128 {
		return "", adminView{}, fmt.Errorf("用户名或密码错误")
	}
	st.mu.Lock()
	a := st.db.Accounts[uid]
	ok := a != nil && verifyPassword(a.PasswordHash, password)
	st.mu.Unlock()
	if !ok {
		time.Sleep(200 * time.Millisecond) // 简单拖慢暴力尝试
		return "", adminView{}, fmt.Errorf("用户名或密码错误")
	}
	st.mu.Lock()
	defer st.mu.Unlock()
	buf := make([]byte, 32)
	if _, err := rand.Read(buf); err != nil {
		return "", adminView{}, err
	}
	token := hex.EncodeToString(buf)
	now := time.Now()
	for t, sess := range st.sessions { // 顺手清过期会话
		if now.After(sess.Expires) {
			delete(st.sessions, t)
		}
	}
	st.sessions[token] = adminSession{UID: uid, Expires: now.Add(adminSessionTTL)}
	return token, st.viewLocked(uid, a), nil
}

// Session 按会话 token 取当前账号（角色/区域变更即时生效）。
func (st *adminStore) Session(token string) (adminView, bool) {
	if token == "" {
		return adminView{}, false
	}
	st.mu.Lock()
	defer st.mu.Unlock()
	sess, ok := st.sessions[token]
	if !ok {
		return adminView{}, false
	}
	if time.Now().After(sess.Expires) {
		delete(st.sessions, token)
		return adminView{}, false
	}
	a := st.db.Accounts[sess.UID]
	if a == nil {
		delete(st.sessions, token)
		return adminView{}, false
	}
	return st.viewLocked(sess.UID, a), true
}

func (st *adminStore) Logout(token string) {
	if token == "" {
		return
	}
	st.mu.Lock()
	delete(st.sessions, token)
	st.mu.Unlock()
}

// ChangePassword 修改自己的密码；默认管理员首次登录也必须走这里。
func (st *adminStore) ChangePassword(uid, oldPassword, newPassword string) (adminView, error) {
	if err := validatePassword(newPassword); err != nil {
		return adminView{}, err
	}
	if oldPassword == newPassword {
		return adminView{}, fmt.Errorf("新密码不能和旧密码相同")
	}
	st.mu.Lock()
	defer st.mu.Unlock()
	a := st.db.Accounts[uid]
	if a == nil {
		return adminView{}, fmt.Errorf("账号不存在")
	}
	if !verifyPassword(a.PasswordHash, oldPassword) {
		return adminView{}, fmt.Errorf("旧密码不对")
	}
	hash, err := hashPassword(newPassword)
	if err != nil {
		return adminView{}, err
	}
	a.PasswordHash = hash
	a.MustChangePassword = false
	a.UpdatedAt = time.Now().Format(time.RFC3339)
	if err := st.saveLocked(); err != nil {
		return adminView{}, err
	}
	return st.viewLocked(uid, a), nil
}

// Can 判断账号是否有某个管理区域权限；root 拥有全部。
func (st *adminStore) Can(uid, scope string) bool {
	st.mu.Lock()
	defer st.mu.Unlock()
	a := st.db.Accounts[uid]
	if a == nil {
		return false
	}
	if a.Role == adminRoleRoot {
		return true
	}
	if scope == scopeAdmins {
		return false
	}
	for _, s := range a.Scopes {
		if s == scope {
			return true
		}
	}
	return false
}

func (st *adminStore) IsRoot(uid string) bool {
	st.mu.Lock()
	defer st.mu.Unlock()
	a := st.db.Accounts[uid]
	return a != nil && a.Role == adminRoleRoot
}

// Info 返回某用户的管理员信息；不是管理员返回 nil。
func (st *adminStore) Info(uid string) *adminView {
	st.mu.Lock()
	defer st.mu.Unlock()
	a := st.db.Accounts[uid]
	if a == nil {
		return nil
	}
	v := st.viewLocked(uid, a)
	return &v
}

func (st *adminStore) Accounts() []adminView {
	st.mu.Lock()
	defer st.mu.Unlock()
	out := make([]adminView, 0, len(st.db.Accounts))
	for uid, a := range st.db.Accounts {
		out = append(out, st.viewLocked(uid, a))
	}
	sort.Slice(out, func(i, j int) bool { return out[i].UID < out[j].UID })
	return out
}

// SetAdmin 由 root 调用：授予/修改/撤销管理员。
// role = none 表示撤销；新建必须有初始密码；密码非空表示重置并强制下次改密。
func (st *adminStore) SetAdmin(uid, role string, scopes []string, password string) (adminView, error) {
	if role != adminRoleRoot && role != adminRoleAdmin && role != "none" {
		return adminView{}, fmt.Errorf("role 只能是 root / admin / none")
	}
	clean := []string{}
	for _, s := range scopes {
		if !scopeExists(s) {
			return adminView{}, fmt.Errorf("未知管理区域: %s", s)
		}
		clean = append(clean, s)
	}
	st.mu.Lock()
	defer st.mu.Unlock()
	a := st.db.Accounts[uid]
	if role == "none" {
		if a == nil {
			return adminView{}, nil
		}
		if a.Role == adminRoleRoot && st.rootCountLocked() <= 1 {
			return adminView{}, fmt.Errorf("不能撤销最后一个 root 管理员")
		}
		delete(st.db.Accounts, uid)
		st.revokeUserLocked(uid)
		if err := st.saveLocked(); err != nil {
			return adminView{}, err
		}
		return adminView{UID: uid, Role: "none"}, nil
	}
	if a != nil && a.Role == adminRoleRoot && role != adminRoleRoot && st.rootCountLocked() <= 1 {
		return adminView{}, fmt.Errorf("不能降级最后一个 root 管理员")
	}
	now := time.Now().Format(time.RFC3339)
	if a == nil {
		if password == "" {
			return adminView{}, fmt.Errorf("新建管理员必须设置初始密码")
		}
		if err := validatePassword(password); err != nil {
			return adminView{}, err
		}
		hash, err := hashPassword(password)
		if err != nil {
			return adminView{}, err
		}
		a = &adminAccount{
			PasswordHash: hash, Role: role, Scopes: clean,
			MustChangePassword: true, CreatedAt: now, UpdatedAt: now,
		}
		st.db.Accounts[uid] = a
	} else {
		a.Role = role
		a.Scopes = clean
		a.UpdatedAt = now
		if password != "" {
			if err := validatePassword(password); err != nil {
				return adminView{}, err
			}
			hash, err := hashPassword(password)
			if err != nil {
				return adminView{}, err
			}
			a.PasswordHash = hash
			a.MustChangePassword = true
			st.revokeUserLocked(uid) // 重置密码后旧会话失效
		}
	}
	if a.Role == adminRoleRoot {
		a.Scopes = nil // root 不需要区域清单
	}
	if err := st.saveLocked(); err != nil {
		return adminView{}, err
	}
	return st.viewLocked(uid, a), nil
}

func (st *adminStore) IsAdmin(uid string) bool {
	st.mu.Lock()
	defer st.mu.Unlock()
	return st.db.Accounts[uid] != nil
}

// CanRemoveAccount 在删用户前预检：不许删最后一个 root。
func (st *adminStore) CanRemoveAccount(uid string) error {
	st.mu.Lock()
	defer st.mu.Unlock()
	a := st.db.Accounts[uid]
	if a != nil && a.Role == adminRoleRoot && st.rootCountLocked() <= 1 {
		return fmt.Errorf("不能删除最后一个 root 管理员")
	}
	return nil
}

func (st *adminStore) RemoveAccount(uid string) error {
	return st.removeAccount(uid)
}

func (st *adminStore) removeAccount(uid string) error {
	st.mu.Lock()
	defer st.mu.Unlock()
	a := st.db.Accounts[uid]
	if a == nil {
		return nil
	}
	if a.Role == adminRoleRoot && st.rootCountLocked() <= 1 {
		return fmt.Errorf("不能删除最后一个 root 管理员")
	}
	delete(st.db.Accounts, uid)
	st.revokeUserLocked(uid)
	return st.saveLocked()
}

func (st *adminStore) revokeUserLocked(uid string) {
	for t, sess := range st.sessions {
		if sess.UID == uid {
			delete(st.sessions, t)
		}
	}
}

// ── 密码哈希（PBKDF2-HMAC-SHA256，标准库实现，无外部依赖）──────────────────

func validatePassword(pw string) error {
	n := len([]rune(pw))
	if n < 6 {
		return fmt.Errorf("密码至少 6 个字符")
	}
	if n > 128 {
		return fmt.Errorf("密码最长 128 个字符")
	}
	for _, r := range pw {
		if r < 0x20 || r == 0x7f {
			return fmt.Errorf("密码不能包含控制字符")
		}
	}
	return nil
}

func hashPassword(pw string) (string, error) {
	salt := make([]byte, 16)
	if _, err := rand.Read(salt); err != nil {
		return "", err
	}
	dk := pbkdf2SHA256([]byte(pw), salt, passwordIterations, 32)
	return fmt.Sprintf("pbkdf2-sha256$%d$%s$%s", passwordIterations,
		base64.RawStdEncoding.EncodeToString(salt),
		base64.RawStdEncoding.EncodeToString(dk)), nil
}

func verifyPassword(encoded, pw string) bool {
	parts := strings.Split(encoded, "$")
	if len(parts) != 4 || parts[0] != "pbkdf2-sha256" {
		return false
	}
	iter := 0
	if _, err := fmt.Sscanf(parts[1], "%d", &iter); err != nil || iter <= 0 || iter > 2000000 {
		return false
	}
	salt, err := base64.RawStdEncoding.DecodeString(parts[2])
	if err != nil {
		return false
	}
	want, err := base64.RawStdEncoding.DecodeString(parts[3])
	if err != nil || len(want) == 0 {
		return false
	}
	got := pbkdf2SHA256([]byte(pw), salt, iter, len(want))
	return subtle.ConstantTimeCompare(got, want) == 1
}

func pbkdf2SHA256(password, salt []byte, iter, keyLen int) []byte {
	const hLen = sha256.Size
	blocks := (keyLen + hLen - 1) / hLen
	out := make([]byte, 0, blocks*hLen)
	buf := make([]byte, 4)
	for block := 1; block <= blocks; block++ {
		mac := hmac.New(sha256.New, password)
		mac.Write(salt)
		binary.BigEndian.PutUint32(buf, uint32(block))
		mac.Write(buf)
		u := mac.Sum(nil)
		t := make([]byte, hLen)
		copy(t, u)
		for i := 1; i < iter; i++ {
			mac.Reset()
			mac.Write(u)
			u = mac.Sum(u[:0])
			for j := 0; j < hLen; j++ {
				t[j] ^= u[j]
			}
		}
		out = append(out, t...)
	}
	return out[:keyLen]
}

// ── 会话中间件 ───────────────────────────────────────────────────────────

type adminCtxKey struct{}

func adminFrom(r *http.Request) (adminView, bool) {
	v, ok := r.Context().Value(adminCtxKey{}).(adminView)
	return v, ok
}

func sessionToken(r *http.Request) string {
	if c, err := r.Cookie(adminSessionCookie); err == nil && c.Value != "" {
		return c.Value
	}
	return r.Header.Get("X-Admin-Session")
}

func setAdminCookie(w http.ResponseWriter, token string) {
	http.SetCookie(w, &http.Cookie{
		Name: adminSessionCookie, Value: token, Path: "/",
		HttpOnly: true, SameSite: http.SameSiteStrictMode, MaxAge: int(adminSessionTTL.Seconds()),
	})
}

func clearAdminCookie(w http.ResponseWriter) {
	http.SetCookie(w, &http.Cookie{
		Name: adminSessionCookie, Value: "", Path: "/", HttpOnly: true, MaxAge: -1,
		SameSite: http.SameSiteStrictMode,
	})
}

func (s *server) withAdminAuth(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if s.auth == nil || !isProtectedAdminPath(r.URL.Path) {
			next.ServeHTTP(w, r)
			return
		}
		if r.URL.Path == "/api/admin/login" {
			next.ServeHTTP(w, r)
			return
		}
		token := sessionToken(r)
		view, ok := s.auth.Session(token)
		if !ok {
			writeErrorCode(w, http.StatusUnauthorized, "login_required", "请先登录管理台")
			return
		}
		if view.MustChangePassword && !isPasswordChangePath(r.URL.Path) {
			writeErrorCode(w, http.StatusForbidden, "password_change_required", "首次登录必须修改密码")
			return
		}
		if scope := requiredAdminScope(r.URL.Path); scope != "" && !s.auth.Can(view.UID, scope) {
			writeErrorCode(w, http.StatusForbidden, "forbidden_scope", "没有该区域的管理权限")
			return
		}
		ctx := context.WithValue(r.Context(), adminCtxKey{}, view)
		next.ServeHTTP(w, r.WithContext(ctx))
	})
}

func isProtectedAdminPath(p string) bool {
	if strings.HasPrefix(p, "/api/admin/") {
		return true
	}
	// 每用户模型配置含 Key 管理，挂在用户管理区域下。
	return strings.HasPrefix(p, "/api/v1/users/") && strings.HasSuffix(p, "/model")
}

func isPasswordChangePath(p string) bool {
	switch p {
	case "/api/admin/password", "/api/admin/session", "/api/admin/logout":
		return true
	}
	return false
}

// requiredAdminScope 把管理面路径映射到「可管理区域」。
func requiredAdminScope(p string) string {
	path := strings.TrimPrefix(p, "/api/")
	switch {
	case path == "admin/overview":
		return "overview"
	case strings.HasPrefix(path, "admin/users/") && strings.HasSuffix(path, "/visits"):
		return "visits"
	case strings.HasPrefix(path, "admin/users/") && strings.HasSuffix(path, "/personas"):
		return "personas"
	case strings.HasPrefix(path, "admin/users/") && strings.HasSuffix(path, "/model"):
		return "users"
	case path == "admin/users":
		return "users"
	case strings.HasPrefix(path, "admin/users/"):
		// 注意 /users/admin 是查看默认管理员这个「用户」，不是授权接口；
		// 只有 /users/{uid}/admin（uid 后面还有一段）才是 root 专属。
		rest := strings.TrimPrefix(path, "admin/users/")
		if strings.HasSuffix(rest, "/admin") && strings.Contains(rest, "/") {
			return scopeAdmins
		}
		return "users"
	case path == "admin/admins":
		return scopeAdmins
	case path == "admin/personas":
		return "personas"
	case strings.HasPrefix(path, "admin/memory/"):
		return "memory"
	case path == "admin/stats":
		return "stats"
	case path == "admin/system":
		return "system"
	case strings.HasPrefix(path, "admin/backups"):
		return "backups"
	case strings.HasPrefix(path, "admin/plugins"):
		return "plugins"
	case strings.HasPrefix(path, "admin/settings"):
		return "settings"
	case strings.HasSuffix(path, "/model") && strings.HasPrefix(path, "v1/users/"):
		return "users"
	}
	return ""
}
