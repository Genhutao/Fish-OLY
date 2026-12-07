package main

// server 设置与备份端点的走查：设置校验/落盘/生效，备份 = 提交暂存 + 快照，
// 恢复 = 已提交记忆回滚（重放等价）且未提交暂存保留，keep 清理旧轮。

import (
	"encoding/json"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"testing"

	"oly/engine/memory"
)

func TestAdminSettingsEndpoints(t *testing.T) {
	s, mux := newAdminTestServer(t)

	// 默认值
	d := doJSON(t, mux, "GET", "/api/admin/settings", "", http.StatusOK)
	if d["dailyEventCap"].(float64) != 40 {
		t.Fatalf("默认每日事件上限不是 40: %v", d["dailyEventCap"])
	}
	ar := d["autoRefresh"].(map[string]any)
	if ar["enabled"] != true || ar["intervalSec"].(float64) != 10 {
		t.Fatalf("自动刷新默认值不对: %v", ar)
	}
	if _, err := os.Stat(filepath.Join(s.data, "server.json")); err != nil {
		t.Fatal("server.json 没落盘")
	}

	// 合法修改：生效 + 落盘
	doJSON(t, mux, "PUT", "/api/admin/settings",
		`{"autoRefresh":{"enabled":false,"intervalSec":30,"maxTicks":5},"backup":{"enabled":false,"hours":12,"keep":3},"dailyEventCap":80}`,
		http.StatusOK)
	if got := s.sc.DailyCap(); got != 80 {
		t.Fatalf("每日上限没有应用到调度器: %d", got)
	}
	raw, _ := os.ReadFile(filepath.Join(s.data, "server.json"))
	var saved ServerSettings
	if json.Unmarshal(raw, &saved) != nil || saved.DailyEventCap != 80 || saved.AutoRefresh.IntervalSec != 30 {
		t.Fatalf("server.json 内容不对: %s", raw)
	}

	// 非法修改：400 且不生效
	doJSON(t, mux, "PUT", "/api/admin/settings",
		`{"autoRefresh":{"enabled":true,"intervalSec":0,"maxTicks":0},"backup":{"enabled":true,"hours":6,"keep":7},"dailyEventCap":40}`,
		http.StatusBadRequest)
	if got := s.sc.DailyCap(); got != 80 {
		t.Fatalf("非法请求不该改设置: %d", got)
	}
}

func TestBackupRestoreRollback(t *testing.T) {
	s, mux := newAdminTestServer(t)

	// 聊一句，记忆进暂存（还没提交）
	doJSON(t, mux, "POST", "/api/v1/users/default/chat",
		`{"personaId":"p-chizuru","text":"我妈明天要做手术，我心里发慌"}`, http.StatusOK)

	// 检索：暂存条目合并进结果（Pending=true），召回不因暂存滞后
	hits := doJSON(t, mux, "GET", "/api/v1/users/default/memory/search?q="+url.QueryEscape("我妈手术")+"&k=6", "", http.StatusOK)
	pendingHit := false
	for _, h := range hits["hits"].([]any) {
		if h.(map[string]any)["pending"] == true {
			pendingHit = true
		}
	}
	if !pendingHit {
		t.Fatal("未提交的暂存记忆没有被召回合并")
	}

	// 备份 1：提交暂存 + 快照
	b1 := doJSON(t, mux, "POST", "/api/admin/backups", `{}`, http.StatusOK)["id"].(string)

	// 推进一步 + 再聊一句（留在暂存，属于备份点之后的变动，不进备份 1）
	doJSON(t, mux, "POST", "/api/v1/users/default/tick", `{}`, http.StatusOK)
	doJSON(t, mux, "POST", "/api/v1/users/default/chat",
		`{"personaId":"p-chizuru","text":"用户约定周六一起去旧书店看绝版画集"}`, http.StatusOK)

	before := doJSON(t, mux, "GET", "/api/v1/users/default/state", "", http.StatusOK)
	beforeTick := int(before["tick"].(float64))

	// 恢复到备份 1：世界回滚，备份点之后的记忆从已提交层消失
	doJSON(t, mux, "POST", "/api/admin/backups/"+b1+"/restore", `{"uid":"default"}`, http.StatusOK)

	u, _ := s.sc.World("default") // 恢复后重放，拿新世界
	v := u.View()
	if v.Tick >= beforeTick {
		t.Fatalf("恢复后世界时间没有回滚: tick=%d (恢复前 %d)", v.Tick, beforeTick)
	}
	committed := u.MemOf("p-chizuru").Search("绝版画集", memory.Scope{}, 6, v.Day+1)
	if len(committed) != 0 {
		t.Fatalf("备份点之后的记忆不该在已提交层: %v", committed)
	}
	// 备份点内的记忆还在（第一条聊天在备份 1 前已提交）
	if len(u.MemOf("p-chizuru").Search("我妈手术", memory.Scope{}, 6, v.Day+1)) == 0 {
		t.Fatal("备份点内的记忆丢了")
	}
	// 未提交的暂存保留：第二条还能从暂存合并召回
	found := false
	for _, h := range u.SearchMemory("p-chizuru", "绝版画集", 6) {
		if h.Pending && h.Text == "用户约定周六一起去旧书店看绝版画集" {
			found = true
		}
	}
	if !found {
		t.Fatal("恢复后未提交的暂存记忆丢了")
	}
	if _, err := os.Stat(filepath.Join(s.data, "default", "memory-pending.jsonl")); err != nil {
		t.Fatal("暂存文件没有保留")
	}
	// 原目录进了 .trash
	if ents, _ := os.ReadDir(filepath.Join(s.data, ".trash")); len(ents) == 0 {
		t.Fatal("恢复前数据没有挪进 .trash")
	}
}

func TestBackupKeepPrune(t *testing.T) {
	s, mux := newAdminTestServer(t)
	next := defaultServerSettings(true)
	next.Backup.Hours, next.Backup.Keep = 6, 1 // keep=1：只留最新一轮
	if _, err := s.settings.Update(next); err != nil {
		t.Fatal(err)
	}

	doJSON(t, mux, "POST", "/api/admin/backups", `{}`, http.StatusOK)
	first := listBackupIDs(s.data)
	if len(first) != 1 {
		t.Fatalf("第一轮备份应该存在: %v", first)
	}
	doJSON(t, mux, "POST", "/api/admin/backups", `{}`, http.StatusOK)
	ids := listBackupIDs(s.data)
	if len(ids) != 1 || ids[0] == first[0] {
		t.Fatalf("keep=1 应该只剩最新一轮: %v (旧 %v)", ids, first)
	}

	// 删除接口：删掉唯一一轮后列表为空
	doJSON(t, mux, "POST", "/api/admin/backups", `{}`, http.StatusOK)
	del := listBackupIDs(s.data)[0]
	doJSON(t, mux, "DELETE", "/api/admin/backups/"+del, "", http.StatusOK)
	if got := listBackupIDs(s.data); len(got) != 0 {
		t.Fatalf("删除后应该没有备份了: %v", got)
	}
	// 目录穿越被拒（守卫在函数里，直接调）
	if err := deleteBackup(s.data, "../evil"); err == nil {
		t.Fatal("非法备份 id 没被拒绝")
	}
	if err := restoreUser(s.data, s.sc, first[0], "../evil"); err == nil {
		t.Fatal("非法用户 id 没被拒绝")
	}
	if err := restoreUser(s.data, s.sc, "no-such-backup", "default"); err == nil {
		t.Fatal("不存在的备份没被拒绝")
	}
}

// mustSettings 组装一份合法设置（hours/keep 可调），其余取默认。
func mustSettings(hours, keep int) ServerSettings {
	st := defaultServerSettings(true)
	st.Backup.Hours = hours
	st.Backup.Keep = keep
	return st
}

// Unicode uid 必须能走完整备份/恢复链路（uidPattern 与 restoreUser 保持一致）。
func TestBackupRestoreUnicodeUser(t *testing.T) {
	s, mux := newAdminTestServer(t)
	doJSON(t, mux, "POST", "/api/v1/users", `{"name":"张三"}`, http.StatusOK)
	doJSON(t, mux, "POST", "/api/v1/users/"+url.PathEscape("张三")+"/tick", `{}`, http.StatusOK)

	id := doJSON(t, mux, "POST", "/api/admin/backups", `{}`, http.StatusOK)["id"].(string)
	// 恢复前再推进一步，恢复后应回到备份点。
	doJSON(t, mux, "POST", "/api/v1/users/"+url.PathEscape("张三")+"/tick", `{}`, http.StatusOK)
	before := doJSON(t, mux, "GET", "/api/v1/users/"+url.PathEscape("张三")+"/state", "", http.StatusOK)

	doJSON(t, mux, "POST", "/api/admin/backups/"+id+"/restore",
		`{"uid":"张三"}`, http.StatusOK)

	rec := serve(t, mux, "GET", "/api/v1/users/"+url.PathEscape("张三")+"/state", "")
	if rec.Code != http.StatusOK {
		t.Fatalf("恢复后中文用户不可访问: %d %s", rec.Code, rec.Body.String())
	}
	after := doJSON(t, mux, "GET", "/api/v1/users/"+url.PathEscape("张三")+"/state", "", http.StatusOK)
	if int(after["tick"].(float64)) >= int(before["tick"].(float64)) {
		t.Fatalf("中文用户恢复后时间没回滚: %v → %v", before["tick"], after["tick"])
	}
	if _, err := os.Stat(filepath.Join(s.data, "张三", "events.jsonl")); err != nil {
		t.Fatalf("恢复后中文用户数据目录不对: %v", err)
	}
}
