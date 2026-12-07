package world

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"

	"oly/engine/memory"
)

// newTestWorld 建一个临时用户世界（tick 关闭，手动推进）。
func newTestWorld(t *testing.T) *UserWorld {
	t.Helper()
	dir, err := os.MkdirTemp("", "oly-world-*")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })
	log, err := OpenLog(dir + "/events.jsonl")
	if err != nil {
		t.Fatal(err)
	}
	u := &UserWorld{
		ID: "u-test", Log: log, St: NewUserState("u-test"), dir: dir,
		Mem: map[string]*memory.Store{}, Gen: nil,
	}
	u.seed()
	return u
}

func TestPlanDeterministic(t *testing.T) {
	u := newTestWorld(t)
	sceneIDs := u.St.SceneIDs()
	pids := u.St.OrderPersonaIDs()

	seed := hashSeed(u.ID, pids[0], "1")
	a := genPlan(u.ID, pids[0], 1, seed, sceneIDs, pids[1:])
	b := genPlan(u.ID, pids[0], 1, seed, sceneIDs, pids[1:])
	if len(a.Intents) != len(b.Intents) {
		t.Fatalf("同种子计划段数不同: %d vs %d", len(a.Intents), len(b.Intents))
	}
	for i := range a.Intents {
		if a.Intents[i] != b.Intents[i] {
			t.Fatalf("intent %d 不同: %+v vs %+v", i, a.Intents[i], b.Intents[i])
		}
	}
	// 常规 intent 覆盖全天且不重叠（visit 允许覆盖 solo，解析时切走）
	cur := 0
	for _, it := range a.Intents {
		if it.Kind == "visit" {
			continue
		}
		if it.Start < cur {
			t.Fatalf("intent 重叠: %d < %d", it.Start, cur)
		}
		cur = it.End
	}
	if cur != TicksPerDay {
		t.Fatalf("计划没覆盖全天: %d", cur)
	}
}

func TestSessionsNoLeaseOverlap(t *testing.T) {
	u := newTestWorld(t)
	u.ensurePlans(1) // 内部已 resolveDay

	type span struct {
		pid   string
		start int
		end   int
		id    string
	}
	spans := []span{}
	for _, sess := range u.St.Sessions {
		for _, p := range sess.Parts {
			spans = append(spans, span{p.PersonaID, sess.Start, sess.End, sess.ID})
		}
	}
	for i := 0; i < len(spans); i++ {
		for j := i + 1; j < len(spans); j++ {
			a, b := spans[i], spans[j]
			if a.pid != b.pid {
				continue
			}
			if a.start < b.end && b.start < a.end {
				t.Fatalf("C1 违反：角色 %s 在两个会话重叠 (%s %d-%d vs %s %d-%d)",
					a.pid, a.id, a.start, a.end, b.id, b.start, b.end)
			}
		}
	}
	// 每个角色必须有 solo 或 pair 会话盖住大部分时间
	for _, pid := range u.St.OrderPersonaIDs() {
		covered := 0
		for _, s := range spans {
			if s.pid == pid {
				covered += s.end - s.start
			}
		}
		if covered < TicksPerDay-240 {
			t.Fatalf("角色 %s 会话覆盖不足: %d/%d", pid, covered, TicksPerDay)
		}
	}
}

func TestVisitPairOrNotMet(t *testing.T) {
	u := newTestWorld(t)
	u.ensurePlans(1)
	// 找 visit intent
	visits := 0
	met := 0
	for _, pid := range u.St.OrderPersonaIDs() {
		pl := u.St.PlanOf(pid, 1)
		if pl == nil {
			continue
		}
		for _, it := range pl.Intents {
			if it.Kind != "visit" {
				continue
			}
			visits++
			if it.Status == "met" {
				met++
				// 必须有对应的 pair 会话
				found := false
				for _, sess := range u.St.Sessions {
					if sess.Kind == "pair" && sess.Has(pid) && sess.Has(it.Target) &&
						sess.Start == it.Start && sess.End == it.End {
						found = true
					}
				}
				if !found {
					t.Fatalf("visit met 但没有 pair 会话: %+v", it)
				}
			} else if it.Status == "notmet" {
				// 留信事件应该在日志里
				ok := false
				for _, ev := range u.Log.Events(0) {
					if ev.Type == "message.created" && ev.Actor == "system" &&
						len(ev.Text) > 0 && ev.Room != "" {
						ok = true
					}
				}
				if !ok {
					t.Fatalf("visit notmet 但没有留信事件")
				}
			}
		}
	}
	t.Logf("visits=%d met=%d sessions=%d", visits, met, len(u.St.Sessions))
}

func TestPairSessionMemoryTwoSides(t *testing.T) {
	u := newTestWorld(t)
	u.ensurePlans(1)
	// 手动造一个 pair 会话并收尾
	g, h := u.St.OrderPersonaIDs()[0], u.St.OrderPersonaIDs()[1]
	sess := &Session{
		ID: "sess-test", Day: 1, SceneID: "scene-court", Kind: "pair",
		Start: 600, End: 660,
		Parts:  []Participant{{PersonaID: g, Role: "host"}, {PersonaID: h, Role: "guest"}},
		Status: "active", NextTick: 600,
	}
	u.St.Sessions[sess.ID] = sess
	u.closeSession(sess, false)
	u.FlushPending() // 收尾记忆先进暂存，提交后才进槽表

	gm := u.MemOf(g).Stats()
	hm := u.MemOf(h).Stats()
	// 每端各写 K+E 两条（加上 seed 的 2 条）
	if hm.Members < 4 || gm.Members < 4 {
		t.Fatalf("pair 收尾记忆不足: host=%d guest=%d", hm.Members, gm.Members)
	}
	// C7：两边文本必须不同（措辞按视角）
	ht, gt := "", ""
	for _, sv := range u.MemOf(h).Slots() {
		ht += sv.Text
	}
	for _, sv := range u.MemOf(g).Slots() {
		gt += sv.Text
	}
	if ht == gt {
		t.Fatalf("两端记忆文本相同，没有按视角写")
	}
	// 归属标签：写入就带 user/role，各角色落各自的标签
	for _, sv := range u.MemOf(h).Slots() {
		if sv.User != u.ID || sv.Role != h {
			t.Fatalf("host 槽归属标签错: (%s,%s) 期望 (%s,%s)", sv.User, sv.Role, u.ID, h)
		}
	}
	for _, sv := range u.MemOf(g).Slots() {
		if sv.User != u.ID || sv.Role != g {
			t.Fatalf("guest 槽归属标签错: (%s,%s) 期望 (%s,%s)", sv.User, sv.Role, u.ID, g)
		}
	}
}

func TestReplayEquivalence(t *testing.T) {
	u := newTestWorld(t)
	u.ensurePlans(1)
	// 推进 100 tick
	for i := 0; i < 100; i++ {
		u.TickOnce()
	}
	// 快照 1：会话集合 + 记忆指纹
	sig1 := worldSig(u)

	// 重放：新 store + 新 state，按同一份日志
	log2, err := OpenLog(u.dir + "/events.jsonl")
	if err != nil {
		t.Fatal(err)
	}
	st2 := NewUserState(u.ID)
	u2 := &UserWorld{ID: u.ID, Log: log2, St: st2, dir: u.dir,
		Mem: map[string]*memory.Store{}}
	evs := log2.Events(0)
	for _, ev := range evs {
		st2.Apply(ev)
	}
	for _, ev := range evs {
		u2.applyMemoryEvent(ev)
	}
	u2.ensurePlans(u2.Day())
	sig2 := worldSig(u2)

	if sig1 != sig2 {
		t.Fatalf("重放不一致:\n sig1=%s\n sig2=%s", sig1, sig2)
	}
}

func worldSig(u *UserWorld) string {
	day := u.Day()
	s := fmt.Sprintf("tick=%d sess=%d", u.St.Tick, len(u.St.Sessions))
	for _, pid := range u.St.OrderPersonaIDs() {
		st := u.MemOf(pid).Stats()
		s += fmt.Sprintf(" %s:members=%d,active=%d", pid, st.Members, st.Active)
		for _, sv := range u.MemOf(pid).Slots() {
			// 归属标签也进指纹：重放补标不一致会在这里炸出来。
			s += "|" + sv.ID + ":" + sv.Vec + ":" + sv.User + ":" + sv.Role
		}
		// 计划 intents 状态
		if pl := u.St.PlanOf(pid, day); pl != nil {
			for _, it := range pl.Intents {
				s += fmt.Sprintf("/%s:%s", it.ID, it.Status)
			}
		}
	}
	return s
}

func TestDormantAfterGap(t *testing.T) {
	u := newTestWorld(t)
	u.ensurePlans(1)
	before := u.St.Tick
	// 跳 5 天 → dormant
	u.AdvanceTo(before+5*TicksPerDay, false)
	if !u.St.Dormant {
		t.Fatalf("超过 3 天断层没有标记 dormant")
	}
	found := false
	for _, ev := range u.Log.Events(0) {
		if ev.Type == "world.dormant" {
			found = true
		}
	}
	if !found {
		t.Fatalf("没有 world.dormant 事件")
	}
}

func TestVisitNotMetWritesNote(t *testing.T) {
	u := newTestWorld(t)
	// 造一个必然失败的 visit：target 的计划不存在（用不存在的 pid）
	u.noteNotMet("p-chizuru", "p-el", 1)
	u.FlushPending() // 访客记忆先进暂存，提交后才进槽表
	found := false
	for _, ev := range u.Log.Events(0) {
		if ev.Type == "message.created" && ev.Actor == "system" {
			found = true
		}
	}
	if !found {
		t.Fatal("notmet 没有写留信事件")
	}
	// 访客要有记忆
	if u.MemOf("p-chizuru").Stats().Members < 3 {
		t.Fatal("访客没写「没见到」记忆")
	}
}

// 旧格式的 memory.remember 事件（没有 user/role 字段）重放后必须补上归属标签：
// user 回退到世界主人 uid，role 回退到事件解析出的角色——老用户重启不失忆。
func TestOldMemoryEventsGetOwnerTags(t *testing.T) {
	u := newTestWorld(t)
	pids := u.St.OrderPersonaIDs()
	if len(pids) < 2 {
		t.Fatal("测试世界应有两个角色")
	}

	// ① 带 personaId 但没有 user/role：user 回退 uid，role 回退 pid。
	u.applyMemoryEvent(Event{Type: "memory.remember", Data: map[string]any{
		"personaId": pids[0], "slotId": "slot-old-1", "memberId": "mem-old-1", "layer": "F",
		"text": "用户喜欢在清晨喝手冲咖啡", "day": 1, "imp": 3, "w": 1,
		"refs": []string{"chat"}, "action": "new",
	}})

	// ② 旧单世界版连 personaId 都没有：广播给所有角色继承，各自落各自的 role 标签。
	u.applyMemoryEvent(Event{Type: "memory.remember", Data: map[string]any{
		"slotId": "slot-old-2", "memberId": "mem-old-2", "layer": "F",
		"text": "用户的老猫叫团子", "day": 1, "imp": 3, "w": 1, "action": "new",
	}})

	findSlot := func(pid, slotID string) *memory.SlotView {
		for i := range u.MemOf(pid).Slots() {
			if sv := u.MemOf(pid).Slots()[i]; sv.ID == slotID {
				return &sv
			}
		}
		return nil
	}

	sv := findSlot(pids[0], "slot-old-1")
	if sv == nil {
		t.Fatal("旧事件没有重放进对应角色的库")
	}
	if sv.User != u.ID || sv.Role != pids[0] {
		t.Fatalf("旧事件补标错误: (%s,%s) 期望 (%s,%s)", sv.User, sv.Role, u.ID, pids[0])
	}
	for _, pid := range pids {
		sv2 := findSlot(pid, "slot-old-2")
		if sv2 == nil {
			t.Fatalf("广播事件没有继承到角色 %s", pid)
		}
		if sv2.User != u.ID || sv2.Role != pid {
			t.Fatalf("广播事件补标错误: 角色 %s 得到 (%s,%s)", pid, sv2.User, sv2.Role)
		}
	}

	// 补标之后必须可召回：两级过滤（user → role）不能挡住自己的旧记忆。
	hits := u.MemOf(pids[0]).Search("清晨手冲咖啡", memory.Scope{User: u.ID, Role: pids[0]}, 5, u.Day()+1)
	if len(hits) == 0 {
		t.Fatal("补标后的旧记忆在两级过滤下不可召回")
	}
	for _, h := range hits {
		if h.User != u.ID || h.Role != pids[0] {
			t.Fatalf("Hit 归属标签错误: (%s,%s)", h.User, h.Role)
		}
	}
}

// 旧事件里的 message.created 可能没有 id（历史种子消息）。投影必须给稳定兜底 id，
// 否则前端拿空串当列表 key 会撞 key（Android 端实际踩过）。
func TestLegacyMessagesWithoutIDGetStableFallback(t *testing.T) {
	path := filepath.Join(t.TempDir(), "events.jsonl")
	log, err := OpenLog(path)
	if err != nil {
		t.Fatal(err)
	}
	ev, err := log.Append(Event{Type: "message.created", Room: "dm:p", Actor: "p",
		Text: "没有 id 的旧消息", Data: map[string]any{"name": "旧角色"}})
	if err != nil {
		t.Fatal(err)
	}
	log.Close()

	apply := func() *UserState {
		l, err := OpenLog(path)
		if err != nil {
			t.Fatal(err)
		}
		defer l.Close()
		st := NewUserState("u")
		for _, e := range l.Events(0) {
			st.Apply(e)
		}
		return st
	}
	want := fmt.Sprintf("ev-%d-1", ev.Seq)
	for i := 0; i < 2; i++ { // 两次重放必须逐位一致
		st := apply()
		if len(st.Messages) != 1 {
			t.Fatalf("重放后消息数 %d，期望 1", len(st.Messages))
		}
		if got := st.Messages[0].ID; got != want {
			t.Fatalf("第 %d 次重放 id=%q，期望 %q", i+1, got, want)
		}
	}
}
