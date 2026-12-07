package world

// C2 跨用户异步访客：申请 → 收件箱 → 接受/拒绝 → 公开场景快照 → 双端摘要与记忆。
// 全程不建立跨用户实时会话；记忆只写各自 persona 的库。

import (
	"strings"
	"testing"
	"time"
)

func newVisitWorlds(t *testing.T) (*Scheduler, *UserWorld, *UserWorld) {
	t.Helper()
	sc := NewScheduler(t.TempDir(), time.Hour)
	t.Cleanup(sc.Shutdown)
	gw, err := sc.World("guest")
	if err != nil {
		t.Fatal(err)
	}
	hw, err := sc.World("host")
	if err != nil {
		t.Fatal(err)
	}
	return sc, gw, hw
}

func TestCrossVisitAcceptAndReplay(t *testing.T) {
	sc, gw, hw := newVisitWorlds(t)

	v, err := sc.RequestVisit(CrossVisitRequest{
		GuestUID: "guest", HostUID: "host",
		GuestPersonaID: "p-chizuru", HostPersonaID: "p-el",
		SceneID: "scene-academy", Message: "想来看看浮空灯", DurationMins: 40,
	})
	if err != nil {
		t.Fatal(err)
	}
	if v.Status != VisitPending || v.GuestPersonaName == "" || v.HostPersonaName == "" || v.SceneName == "" {
		t.Fatalf("申请快照字段不全: %+v", v)
	}
	if len(hw.VisitList()) != 1 || len(gw.VisitList()) != 1 {
		t.Fatal("申请没有同时进入双方记录")
	}

	done, err := sc.RespondVisit("host", v.ID, true, "")
	if err != nil {
		t.Fatal(err)
	}
	if done.Status != VisitCompleted || !strings.Contains(done.Summary, "白昼·艾尔") || !strings.Contains(done.Summary, "苍月千鹤") {
		t.Fatalf("接受后的摘要不对: %+v", done)
	}
	if done.DurationMins != 40 {
		t.Fatalf("时长没保留: %d", done.DurationMins)
	}

	// 双端记录状态同步，记忆各写各的（C7）。
	hostVisits, guestVisits := hw.VisitList(), gw.VisitList()
	if hostVisits[0].Status != VisitCompleted || guestVisits[0].Status != VisitCompleted {
		t.Fatal("双端状态没有同步为 completed")
	}
	if hits := hw.SearchMemory("p-el", "拜访", 5); len(hits) == 0 {
		t.Fatal("主人侧没有写入拜访记忆")
	}
	guestHits := gw.SearchMemory("p-chizuru", "拜访", 5)
	foundPending := false
	for _, h := range guestHits {
		if h.Pending && strings.Contains(h.Text, "拜访") {
			foundPending = true
		}
	}
	if !foundPending {
		t.Fatal("访客侧没有写入暂存记忆")
	}
	// 主人场景里有「远方来客」系统消息。
	foundSystem := false
	for _, m := range hw.St.Messages {
		if m.Actor == "system" && strings.Contains(m.Text, "远方来客") {
			foundSystem = true
		}
	}
	if !foundSystem {
		t.Fatal("主人场景没有访客系统消息")
	}

	// 重放：新调度器读同一目录，双方拜访记录必须回来。
	sc.Shutdown()
	sc2 := NewScheduler(hw.sc.DataDir, time.Hour)
	defer sc2.Shutdown()
	hw2, err := sc2.World("host")
	if err != nil {
		t.Fatal(err)
	}
	gw2, err := sc2.World("guest")
	if err != nil {
		t.Fatal(err)
	}
	for _, w := range []*UserWorld{hw2, gw2} {
		vs := w.VisitList()
		if len(vs) != 1 || vs[0].Status != VisitCompleted || vs[0].Summary != done.Summary {
			t.Fatalf("重放后拜访记录不一致: %+v", vs)
		}
	}
}

func TestCrossVisitNotMetAndReject(t *testing.T) {
	sc, _, hw := newVisitWorlds(t)

	// 主人此刻在学院，约在庭院 → 接受后应写「没遇到」+ 留言。
	v, err := sc.RequestVisit(CrossVisitRequest{
		GuestUID: "guest", HostUID: "host",
		GuestPersonaID: "p-chizuru", HostPersonaID: "p-el",
		SceneID: "scene-court", Message: "带了茶叶",
	})
	if err != nil {
		t.Fatal(err)
	}
	done, err := sc.RespondVisit("host", v.ID, true, "")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(done.Summary, "没遇到") || !strings.Contains(done.Summary, "带了茶叶") {
		t.Fatalf("未遇摘要不对: %s", done.Summary)
	}

	// 拒绝：理由写进摘要，状态同步。
	v2, err := sc.RequestVisit(CrossVisitRequest{
		GuestUID: "guest", HostUID: "host",
		GuestPersonaID: "p-chizuru", HostPersonaID: "p-el",
		SceneID: "scene-academy", Message: "second",
	})
	if err != nil {
		t.Fatal(err)
	}
	rej, err := sc.RespondVisit("host", v2.ID, false, "今天不方便")
	if err != nil {
		t.Fatal(err)
	}
	if rej.Status != VisitRejected || rej.Summary != "今天不方便" {
		t.Fatalf("拒绝结果不对: %+v", rej)
	}
	if _, err := sc.RespondVisit("host", v2.ID, true, ""); err == nil {
		t.Fatal("已处理的拜访还能重复处理")
	}
	_ = hw
}

func TestCrossVisitRules(t *testing.T) {
	sc, _, hw := newVisitWorlds(t)

	if _, err := sc.RequestVisit(CrossVisitRequest{
		GuestUID: "guest", HostUID: "guest", GuestPersonaID: "p-chizuru",
		HostPersonaID: "p-el", SceneID: "scene-court",
	}); err == nil {
		t.Fatal("同用户串门应被拒绝（C2）")
	}

	// 私有场景不可拜访。
	hw.mu.Lock()
	hw.append(Event{Type: "scene.created", Room: "scene-secret", Data: map[string]any{
		"name": "密室", "topic": "不公开", "capacity": float64(2), "visibility": "private",
	}})
	hw.mu.Unlock()
	if _, err := sc.RequestVisit(CrossVisitRequest{
		GuestUID: "guest", HostUID: "host", GuestPersonaID: "p-chizuru",
		HostPersonaID: "p-el", SceneID: "scene-secret",
	}); err == nil {
		t.Fatal("私有场景应拒绝拜访")
	}

	// 每天最多 3 次（含已完成）。
	for i := 0; i < 3; i++ {
		v, err := sc.RequestVisit(CrossVisitRequest{
			GuestUID: "guest", HostUID: "host", GuestPersonaID: "p-chizuru",
			HostPersonaID: "p-el", SceneID: "scene-academy", Message: string(rune('a' + i)),
		})
		if err != nil {
			t.Fatalf("第 %d 次申请失败: %v", i+1, err)
		}
		if _, err := sc.RespondVisit("host", v.ID, false, ""); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := sc.RequestVisit(CrossVisitRequest{
		GuestUID: "guest", HostUID: "host", GuestPersonaID: "p-chizuru",
		HostPersonaID: "p-el", SceneID: "scene-academy", Message: "第四次",
	}); err == nil {
		t.Fatal("超过每日 3 次限制仍能申请")
	}
}
