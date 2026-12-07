package world

// 暂存库与模拟参数：写入/持久化/重载、flush 提交幂等、召回合并、
// 每日种子预算、限幅推进（dormant 不受限幅拦）。

import (
	"os"
	"path/filepath"
	"testing"
	"time"

	"oly/engine/memory"
)

func readFile(t *testing.T, path string) string {
	t.Helper()
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return string(raw)
}

func TestPendingWriteFlushIdempotent(t *testing.T) {
	u := newTestWorld(t)
	pid := u.St.OrderPersonaIDs()[0]
	text := "用户喜欢在清晨喝手冲咖啡"

	// 写暂存：不进 VSA 槽表，落了文件，能被合并召回
	u.rememberFor(pid, "F", text, 1, 3, []string{"chat"})
	if got := u.PendingCountOf(pid); got != 1 {
		t.Fatalf("暂存计数 = %d, want 1", got)
	}
	if len(u.MemOf(pid).Slots()) != 2 { // 只有 seed 的两条
		t.Fatalf("暂存不该直接进槽表: slots=%d", len(u.MemOf(pid).Slots()))
	}
	if _, err := os.Stat(filepath.Join(u.dir, PendingFileName)); err != nil {
		t.Fatal("暂存文件没落盘")
	}
	found := false
	for _, h := range u.searchMemoryFor(pid, "清晨手冲咖啡", 5) {
		if h.Pending && h.Text == text {
			found = true
		}
	}
	if !found {
		t.Fatal("暂存记忆没有被召回合并")
	}

	// flush：进槽表 + 落事件；重复 flush 幂等（dup 不重落）
	n := u.Log.Count()
	if pids := u.FlushPending(); len(pids) != 1 || pids[0] != pid {
		t.Fatalf("flush 返回角色不对: %v", pids)
	}
	if got := u.PendingCountOf(pid); got != 0 {
		t.Fatalf("flush 后暂存没清空: %d", got)
	}
	if len(u.MemOf(pid).Search("清晨手冲咖啡", memory.Scope{}, 5, 2)) == 0 {
		t.Fatal("提交后 VSA 召回不到")
	}
	events := u.Log.Count()
	if events <= n {
		t.Fatal("flush 没落 memory.remember 事件")
	}
	if pids := u.FlushPending(); len(pids) != 0 {
		t.Fatalf("重复 flush 应该无事可做: %v", pids)
	}
	if u.Log.Count() != events {
		t.Fatal("重复 flush 落了新事件（不幂等）")
	}
	if readFile(t, filepath.Join(u.dir, PendingFileName)) != "" {
		t.Fatal("flush 后暂存文件没清空")
	}
}

func TestPendingReload(t *testing.T) {
	u := newTestWorld(t)
	pid := u.St.OrderPersonaIDs()[0]
	u.rememberFor(pid, "E", "用户喜欢在清晨喝手冲咖啡", 1, 3, []string{"chat"})

	// 模拟重启：新世界对象从暂存文件恢复队列
	u2 := &UserWorld{ID: u.ID, St: NewUserState(u.ID), dir: u.dir, Mem: map[string]*memory.Store{}}
	u2.loadPending()
	if u2.PendingCountOf(pid) != 1 {
		t.Fatalf("重载后暂存计数 = %d, want 1", u2.PendingCountOf(pid))
	}
	if len(u2.searchMemoryFor(pid, "清晨手冲咖啡", 5)) == 0 {
		t.Fatal("重载后的暂存记忆召不回")
	}
}

func TestDayBudgetSeeded(t *testing.T) {
	u := newTestWorld(t)
	if b := u.dayBudget(1); b != u.dayBudget(1) {
		t.Fatal("同一天两次计算结果不同（种子不稳定）")
	}
	if b := u.dayBudget(1); b < 10 || b > 40 {
		t.Fatalf("预算越界: %d (默认上限 40 → [10,40])", b)
	}
	distinct := map[int]bool{}
	for d := 1; d <= 30; d++ {
		distinct[u.dayBudget(d)] = true
	}
	if len(distinct) < 2 {
		t.Fatal("30 天预算全相同，种子没起作用")
	}
	// 上限可由 server 设置改：cap=80 → [20,80]
	sc := NewScheduler(u.dir, time.Hour)
	defer sc.Shutdown()
	sc.SetDailyEventCap(80)
	u.sc = sc
	if b := u.dayBudget(1); b < 20 || b > 80 {
		t.Fatalf("cap=80 预算越界: %d", b)
	}
}

func TestAdvanceToCapped(t *testing.T) {
	u := newTestWorld(t)
	start := u.St.Tick

	u.AdvanceToCapped(start+100, 5, false)
	if u.St.Tick != start+5 {
		t.Fatalf("限幅推进失败: tick=%d, want %d", u.St.Tick, start+5)
	}
	u.AdvanceToCapped(start+100, 0, false)
	if u.St.Tick != start+100 {
		t.Fatalf("不限幅推进失败: tick=%d", u.St.Tick)
	}

	// 落后超过 3 天：dormant 快进，限幅不拦（target 原样到达）
	u.AdvanceToCapped(u.St.Tick+4*TicksPerDay, 5, false)
	if u.St.Tick != start+100+4*TicksPerDay {
		t.Fatalf("dormant 快进被限幅拦住: tick=%d", u.St.Tick)
	}
	dormant := false
	for _, ev := range u.Log.Events(0) {
		if ev.Type == "world.dormant" {
			dormant = true
		}
	}
	if !dormant {
		t.Fatal("没落 world.dormant 事件")
	}
}

// 删除/恢复用户期间必须禁止同名世界被重新播种；恢复完成后显式解禁。
// Shutdown 之后也不允许再建世界（否则 WaitGroup 与已关闭日志都会出问题）。
func TestStopWorldBlocksReentryUntilUnblock(t *testing.T) {
	sc := NewScheduler(t.TempDir(), time.Minute)
	defer sc.Shutdown()

	u, err := sc.World("tester")
	if err != nil {
		t.Fatal(err)
	}
	tick := u.St.Tick
	if !sc.StopWorld("tester") {
		t.Fatal("StopWorld 应返回 true")
	}
	if _, err := sc.World("tester"); err == nil {
		t.Fatal("StopWorld 之后同名世界被重新播种了")
	}
	sc.UnblockWorld("tester")
	u2, err := sc.World("tester")
	if err != nil {
		t.Fatalf("解禁后无法重新打开世界: %v", err)
	}
	if u2.St.Tick != tick {
		t.Fatalf("重新打开后世界没有按事件重放: tick=%d 期望 %d", u2.St.Tick, tick)
	}

	sc.Shutdown()
	if _, err := sc.World("another"); err == nil {
		t.Fatal("Shutdown 之后不应再建世界")
	}
}
