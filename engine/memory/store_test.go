package memory

import "testing"

// 撤回一条成员之后，槽向量必须等于「剩下的成员重算一遍」。
// 这是整个成员级设计的核心断言：向量是纯函数，不是写入历史的残留。
func TestSlotVectorIsPureFunction(t *testing.T) {
	st := NewStore()
	st.Write("F", "我妈最近住院了，是高血压", 1, 3.5, nil)
	st.Write("F", "我妈最近住院了，是高血压，住了三天", 1, 3.5, nil)

	if n := len(st.Slots()); n != 1 {
		t.Fatalf("两条近重复应该并进同一个槽，实际 %d 个槽", n)
	}
	v := st.Slots()[0]
	if len(v.Members) != 2 {
		t.Fatalf("期望 2 条成员，实际 %d", len(v.Members))
	}

	slot := st.slots[v.ID]
	before := slot.Vec()

	// 撤掉第一条。
	if err := st.Forget(v.Members[0].ID); err != nil {
		t.Fatalf("forget: %v", err)
	}
	after := slot.Vec()

	// 手算：只剩第二条成员，权重 0.25（append）或 1（merge），单成员时都是它本身。
	want := Encode(v.Members[1].Text)
	if after != want {
		t.Fatalf("撤回后向量不等于剩余成员的重算结果")
	}
	if after == before {
		t.Fatalf("撤回没有改变向量，说明还在做累积写入")
	}

	// 恢复，向量必须回到原值——可逆。
	if err := st.Revive(v.Members[0].ID); err != nil {
		t.Fatalf("revive: %v", err)
	}
	if slot.Vec() != before {
		t.Fatalf("恢复后向量没有回到原值")
	}
}

// 墓碑必须下沉到成员：撤一条，槽里别的成员还得在。
func TestForgetKeepsSiblings(t *testing.T) {
	st := NewStore()
	st.Write("E", "昨天在旧书店避雨，翻到一本绝版诗集", 1, 3, nil)
	st.Write("E", "昨天在旧书店避雨，翻到一本绝版诗集，店主养的猫也很好看", 1, 3, nil)

	v := st.Slots()[0]
	if len(v.Members) != 2 {
		t.Fatalf("期望同槽 2 条，实际 %d", len(v.Members))
	}
	if err := st.Forget(v.Members[0].ID); err != nil {
		t.Fatalf("forget: %v", err)
	}
	s := st.Stats()
	if s.Active != 1 || s.Forgotten != 1 {
		t.Fatalf("期望 1 活跃 1 撤回，实际 %+v", s)
	}
	// 槽还在，检索仍然能命中剩下的那条。
	hits := st.Search("旧书店 猫", Scope{}, 3, 1)
	if len(hits) == 0 {
		t.Fatal("撤掉一条成员后，槽不应该整个消失")
	}
}

func TestDuplicateIsNotWrittenTwice(t *testing.T) {
	st := NewStore()
	st.Write("F", "用户对花生过敏", 1, 4, nil)
	_, action := st.Write("F", "用户对花生过敏", 1, 4, nil)
	if action != "dup" {
		t.Fatalf("完全相同的记忆应该判 dup，实际 %s", action)
	}
	if s := st.Stats(); s.Members != 1 {
		t.Fatalf("期望只有 1 条成员，实际 %d", s.Members)
	}
}

func TestLayerIsolation(t *testing.T) {
	st := NewStore()
	st.Write("F", "用户养了一只叫团子的猫", 1, 3, nil)
	st.Write("E", "用户在雨里捡到一只猫", 1, 3, nil)
	if s := st.Stats(); s.Slots != 2 {
		t.Fatalf("不同层不该互相并槽，实际 %d 个槽", s.Slots)
	}
}

// 巩固合并后，实时路径与重放路径必须产出完全相同的槽（含 tags 与 user/role 归属）。
// tags 参与检索打分，两边不一致会让重启后的分数漂移。
func TestConsolidateReplayConsistency(t *testing.T) {
	seed := func(st *Store) *Store {
		// 用事件重放路径造两个同文本的槽（重放不做相似度归并），
		// 巩固时它们的向量相同，必然触发合并。
		sc := Scope{User: "u1", Role: "p1"}
		st.ApplyWrite(sc, "slot-a", "mem-a1", "F", "我妈住院了，是高血压", 1, 3.5, 1, []string{"f1"})
		st.ApplyWrite(sc, "slot-b", "mem-b1", "F", "我妈住院了，是高血压", 1, 3.5, 1, []string{"f2"})
		st.ApplyWrite(sc, "slot-c", "mem-c1", "E", "昨天在旧书店避雨", 1, 3, 1, nil)
		return st
	}
	live := seed(NewStore())
	rep := live.Consolidate(30)
	if rep.Merged == 0 {
		t.Fatalf("两个同向量槽应当被巩固合并，实际报告 %+v", rep)
	}

	// 重放：同样的槽 + 同一份报告。
	replay := seed(NewStore())
	replay.ApplyConsolidate(rep)

	if live.Stats().Slots != replay.Stats().Slots {
		t.Fatalf("重放槽数不一致: live=%d replay=%d", live.Stats().Slots, replay.Stats().Slots)
	}
	for i, lv := range live.Slots() {
		rv := replay.Slots()[i]
		if lv.ID != rv.ID || lv.Vec != rv.Vec {
			t.Fatalf("槽 %d 不一致:\n live  = %+v\n replay= %+v", i, lv, rv)
		}
		// 关键断言：tags 与实时路径一致
		if len(lv.Tags) != len(rv.Tags) {
			t.Fatalf("tags 数量不一致: live=%v replay=%v", lv.Tags, rv.Tags)
		}
		for j := range lv.Tags {
			if lv.Tags[j] != rv.Tags[j] {
				t.Fatalf("tags 内容不一致: live=%v replay=%v", lv.Tags, rv.Tags)
			}
		}
		// 归属标签也要与实时路径一致
		if lv.User != rv.User || lv.Role != rv.Role {
			t.Fatalf("user/role 不一致: live=(%s,%s) replay=(%s,%s)", lv.User, lv.Role, rv.User, rv.Role)
		}
		if lv.User != "u1" || lv.Role != "p1" {
			t.Fatalf("巩固合并不该丢归属标签，实际 (%s,%s)", lv.User, lv.Role)
		}
	}
}

// ── 归属标签：user 硬门槛 + role 二级过滤 ─────────────────────────────────

// user 标签是召回的硬门槛：同库里别的用户写的记忆，user 不匹配就一律不可召回。
func TestUserGateBlocksCrossUserRecall(t *testing.T) {
	st := NewStore()
	a := Scope{User: "alice", Role: "p-a"}
	b := Scope{User: "bob", Role: "p-b"}
	st.WriteDetailed(a, "F", "我喜欢在深夜写代码，越晚越清醒", 1, 4, nil)
	st.WriteDetailed(b, "F", "我养了一只叫团子的橘猫", 1, 4, nil)

	// 各自能召回自己的记忆，且 Hit 自带归属。
	hitsA := st.Search("深夜写代码", a, 5, 1)
	if len(hitsA) == 0 || hitsA[0].User != "alice" {
		t.Fatalf("alice 应召回自己的记忆并带 user 标签，实际 %+v", hitsA)
	}
	hitsB := st.Search("团子的橘猫", b, 5, 1)
	if len(hitsB) == 0 || hitsB[0].User != "bob" {
		t.Fatalf("bob 应召回自己的记忆并带 user 标签，实际 %+v", hitsB)
	}

	// 硬门槛：user 不匹配时，对方的内容即使精确命中也一律不出现。
	for _, h := range st.Search("深夜写代码", b, 5, 1) {
		if h.User != "bob" {
			t.Fatalf("bob 不应召回别人的记忆，实际 %+v", h)
		}
	}
	for _, h := range st.Search("团子的橘猫", a, 5, 1) {
		if h.User != "alice" {
			t.Fatalf("alice 不应召回别人的记忆，实际 %+v", h)
		}
	}
}

// role 过滤在 user 命中后进行：只召回对应角色的记忆，不回退到同用户其他角色。
func TestRoleGateAfterUserMatch(t *testing.T) {
	st := NewStore()
	u := "alice"
	st.WriteDetailed(Scope{User: u, Role: "p-chizuru"}, "F", "我最喜欢雨夜屋檐下的滴水声", 1, 4, nil)
	st.WriteDetailed(Scope{User: u, Role: "p-el"}, "F", "我最讨厌别人乱动我的工具箱", 1, 4, nil)

	// user + role 都匹配：只出对应角色。
	hits := st.Search("雨夜屋檐下的滴水声", Scope{User: u, Role: "p-chizuru"}, 5, 1)
	if len(hits) == 0 || hits[0].Role != "p-chizuru" {
		t.Fatalf("应召回 p-chizuru 的记忆，实际 %+v", hits)
	}
	for _, h := range st.Search("乱动我的工具箱", Scope{User: u, Role: "p-chizuru"}, 5, 1) {
		if h.Role != "p-chizuru" {
			t.Fatalf("role 不匹配时不应回退到其他角色的记忆，实际 %+v", h)
		}
	}

	// 只给 user 不给 role：该用户所有角色的记忆都可见。
	roles := map[string]bool{}
	for _, q := range []string{"雨夜屋檐下的滴水声", "乱动我的工具箱"} {
		for _, h := range st.Search(q, Scope{User: u}, 5, 1) {
			roles[h.Role] = true
		}
	}
	if !roles["p-chizuru"] || !roles["p-el"] {
		t.Fatalf("user 匹配、role 不设限时应可见所有角色，实际 %v", roles)
	}
}

// 标签要贯通写入的各条路径（new/merge/dup），且跨 user 的相近文本永不并槽。
func TestScopePropagatesToSlotsAndHits(t *testing.T) {
	st := NewStore()
	sc := Scope{User: "alice", Role: "p-a"}
	r1 := st.WriteDetailed(sc, "F", "我对花生过敏，吃了会起疹子", 1, 4, nil)
	if r1.Action != "new" {
		t.Fatalf("首条应为 new，实际 %s", r1.Action)
	}

	// 近重复文本：merge 或 append，都必须留在同归属的槽里、带上标签。
	r2 := st.WriteDetailed(sc, "F", "我对花生过敏，吃了会起疹子，很痒", 1, 4, nil)
	if r2.SlotID != r1.SlotID || (r2.Action != "merge" && r2.Action != "append") {
		t.Fatalf("近重复应并入同槽，实际 %+v", r2)
	}

	// 完全相同：dup 不加成员，槽标签不变。
	r3 := st.WriteDetailed(sc, "F", "我对花生过敏，吃了会起疹子", 1, 4, nil)
	if r3.Action != "dup" {
		t.Fatalf("重复文本应为 dup，实际 %s", r3.Action)
	}

	for _, sv := range st.Slots() {
		if sv.User != "alice" || sv.Role != "p-a" {
			t.Fatalf("槽归属标签丢了，实际 (%s,%s)", sv.User, sv.Role)
		}
		for _, m := range sv.Members {
			if m.User != "alice" || m.Role != "p-a" {
				t.Fatalf("成员归属标签丢了，实际 (%s,%s)", m.User, m.Role)
			}
		}
	}

	// 跨 user 的相近（甚至相同）文本：不得并入 alice 的槽。
	rb := st.WriteDetailed(Scope{User: "bob", Role: "p-b"}, "F", "我对花生过敏，吃了会起疹子", 1, 4, nil)
	if rb.Action != "new" || rb.SlotID == r1.SlotID {
		t.Fatalf("跨 user 的相近文本不该并入别人的槽，实际 %+v", rb)
	}
}
