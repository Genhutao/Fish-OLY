package main

// ── 备份：记忆提交点 + 世界快照 ────────────────────────────────────────────
//
// 每次备份 = 先把所有用户的暂存记忆 flush 进 VSA（提交），再快照数据目录。
// 所以每个备份点都是一次「已提交记忆」的回滚点：恢复备份即把该用户的 VSA
// 拨回那个时点；未提交的暂存不在快照里，恢复后原样保留在当前暂存中。
//
// 布局：data/.backups/<时间戳id>/<uid>/events.jsonl + memory-*.json + meta.json。
// 点前缀目录不会进用户列表（registry 只收 [a-zA-Z0-9_-] 目录）。
// meta.json 最后写，是「备份完整」的标记：拷贝中断的残目录没有它，列表跳过、
// 清理时删掉。

import (
	"encoding/json"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"time"

	"oly/engine/world"
)

const backupsDir = ".backups"

// id / uid 是从 URL 拼进文件路径的，死守格式防目录穿越。
// id 带毫秒：同一秒内连做两轮备份也不会撞名，且字典序 = 时间序。
var backupIDRe = regexp.MustCompile(`^[0-9]{8}-[0-9]{6}\.[0-9]{3}$`)

type backupUser struct {
	UID   string `json:"uid"`
	Bytes int64  `json:"bytes"`
}

type backupMeta struct {
	ID    string       `json:"id"`
	At    string       `json:"at"` // RFC3339
	Users []backupUser `json:"users"`
}

// doBackup 做一轮备份（先提交暂存再快照），并按 keep 清理旧轮。调用方串行化。
func doBackup(dataDir string, sc *world.Scheduler, reg *userRegistry, keep int) (id string, err error) {
	id = time.Now().Format("20060102-150405.000")
	root := filepath.Join(dataDir, backupsDir, id)
	for { // 同一毫秒撞名：等下一个毫秒重取（测试里背靠背备份会踩到）
		if _, e := os.Stat(root); e != nil {
			break
		}
		time.Sleep(500 * time.Microsecond)
		id = time.Now().Format("20060102-150405.000")
		root = filepath.Join(dataDir, backupsDir, id)
	}
	defer func() {
		if err != nil {
			os.RemoveAll(root) // 半截快照不算备份，直接清掉
		}
	}()
	users := []backupUser{}
	for _, uid := range reg.List() {
		n, e := sc.SnapshotUser(uid, filepath.Join(root, uid))
		if e != nil {
			return id, fmt.Errorf("快照 %s 失败: %w", uid, e)
		}
		users = append(users, backupUser{UID: uid, Bytes: n})
	}
	raw, err := json.MarshalIndent(backupMeta{ID: id, At: time.Now().Format(time.RFC3339), Users: users}, "", "  ")
	if err != nil {
		return id, err
	}
	if err := os.WriteFile(filepath.Join(root, "meta.json"), raw, 0o644); err != nil {
		return id, err
	}
	pruneBackups(dataDir, keep)
	return id, nil
}

// listBackupIDs 按 id 倒序（时间戳天然有序）返回完整备份的 id。
func listBackupIDs(dataDir string) []string {
	entries, err := os.ReadDir(filepath.Join(dataDir, backupsDir))
	if err != nil {
		return nil
	}
	ids := []string{}
	for _, en := range entries {
		if !en.IsDir() || !backupIDRe.MatchString(en.Name()) {
			continue
		}
		if _, err := os.Stat(filepath.Join(dataDir, backupsDir, en.Name(), "meta.json")); err != nil {
			continue // 残目录（拷贝中断）
		}
		ids = append(ids, en.Name())
	}
	sort.Sort(sort.Reverse(sort.StringSlice(ids)))
	return ids
}

func listBackups(dataDir string) []backupMeta {
	out := []backupMeta{}
	for _, id := range listBackupIDs(dataDir) {
		raw, err := os.ReadFile(filepath.Join(dataDir, backupsDir, id, "meta.json"))
		if err != nil {
			continue
		}
		var m backupMeta
		if json.Unmarshal(raw, &m) == nil {
			out = append(out, m)
		}
	}
	return out
}

// pruneBackups 保留最近 keep 个完整备份，其余（含无 meta 的残目录）删掉。
func pruneBackups(dataDir string, keep int) {
	if keep <= 0 {
		keep = 1
	}
	entries, err := os.ReadDir(filepath.Join(dataDir, backupsDir))
	if err != nil {
		return
	}
	ids := listBackupIDs(dataDir)
	valid := map[string]bool{}
	for _, id := range ids {
		valid[id] = true
	}
	for i, id := range ids {
		if i >= keep {
			_ = os.RemoveAll(filepath.Join(dataDir, backupsDir, id))
		}
	}
	for _, en := range entries {
		if en.IsDir() && backupIDRe.MatchString(en.Name()) && !valid[en.Name()] {
			_ = os.RemoveAll(filepath.Join(dataDir, backupsDir, en.Name()))
		}
	}
}

// restoreUser 把某用户回滚到某个备份点：停世界 → 现目录挪 .trash → 拷回备份。
// 暂存文件不属于快照；恢复前把它抄出来、恢复后放回——未提交的变动不丢。
// 下次访问该用户时按恢复后的 events.jsonl 重放，记忆即回到备份点。
func restoreUser(dataDir string, sc *world.Scheduler, id, uid string) error {
	if !backupIDRe.MatchString(id) {
		return fmt.Errorf("备份 id 不合法")
	}
	if !uidPattern.MatchString(uid) {
		return fmt.Errorf("用户 id 不合法")
	}
	// 备份目录里必须存在完全同名的用户目录（防止大小写/Unicode 别名串目录）。
	entries, err := os.ReadDir(filepath.Join(dataDir, backupsDir, id))
	if err != nil {
		return fmt.Errorf("备份 %s 不存在", id)
	}
	found := false
	for _, en := range entries {
		if en.IsDir() && en.Name() == uid {
			found = true
			break
		}
	}
	if !found {
		return fmt.Errorf("备份 %s 里没有用户 %s", id, uid)
	}
	src := filepath.Join(dataDir, backupsDir, id, uid)
	if _, err := os.Stat(filepath.Join(src, "events.jsonl")); err != nil {
		return fmt.Errorf("备份 %s 里没有用户 %s 的事件", id, uid)
	}
	dst := filepath.Join(dataDir, uid)
	sc.StopWorld(uid)          // 在跑就摘下来并等它收尾；没在跑也无害
	defer sc.UnblockWorld(uid) // 恢复完成后允许下次访问重放新目录

	pendPath := filepath.Join(dst, world.PendingFileName)
	var keepPending []byte
	if raw, err := os.ReadFile(pendPath); err == nil {
		keepPending = raw
	}
	trash := filepath.Join(dataDir, ".trash", "pre-restore-"+uid+"-"+time.Now().Format("20060102-150405"))
	if err := os.MkdirAll(filepath.Dir(trash), 0o755); err != nil {
		return err
	}
	if err := os.Rename(dst, trash); err != nil {
		return err
	}
	if _, err := world.CopyDir(src, dst, nil); err != nil {
		return err
	}
	if len(keepPending) > 0 {
		_ = os.WriteFile(pendPath, keepPending, 0o644)
	}
	log.Printf("用户 %s 已回滚到备份 %s（原目录: %s）", uid, id, trash)
	return nil
}

func deleteBackup(dataDir, id string) error {
	if !backupIDRe.MatchString(id) {
		return fmt.Errorf("备份 id 不合法")
	}
	return os.RemoveAll(filepath.Join(dataDir, backupsDir, id))
}

// backupLoop 每 30 秒看一眼设置：到间隔就做一轮备份（顺带提交暂存记忆）。
// 重启不重复备份：以最新一轮备份的时间为基准。
func (s *server) backupLoop() {
	if s.backupDone != nil {
		defer close(s.backupDone)
	}
	var last time.Time
	if ids := listBackupIDs(s.data); len(ids) > 0 {
		if t, err := time.Parse("20060102-150405.000", ids[0]); err == nil {
			last = t
		}
	}
	t := time.NewTicker(30 * time.Second)
	defer t.Stop()
	for {
		select {
		case <-s.stopBackup:
			return
		case <-t.C:
		}
		st := s.settings.Get()
		if !st.Backup.Enabled {
			continue
		}
		if !last.IsZero() && time.Since(last) < time.Duration(st.Backup.Hours)*time.Hour {
			continue
		}
		s.backupMu.Lock()
		id, err := doBackup(s.data, s.sc, s.reg, st.Backup.Keep)
		s.backupMu.Unlock()
		if err != nil {
			log.Printf("自动备份失败: %v", err)
			continue
		}
		last = time.Now()
		log.Printf("自动备份完成: %s", id)
	}
}
