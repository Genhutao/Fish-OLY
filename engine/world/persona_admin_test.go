package world

import (
	"encoding/json"
	"testing"
)

// TestPersonaAdminEventReplay：直建 + 直改角色都走事件，重启重放要逐位回来，
// 且 persona.updated 只动设定层、运行态（心情/精力/好感/位置）保持不动。
func TestPersonaAdminEventReplay(t *testing.T) {
	u := newTestWorld(t)

	p, err := u.CreatePersona("测试角色", "🐍", "锚点A", "性格A", "")
	if err != nil {
		t.Fatal(err)
	}
	if p.ID == "" || p.Name != "测试角色" {
		t.Fatalf("建角失败: %+v", p)
	}
	if p.Scene != u.St.SceneIDs()[0] {
		t.Fatalf("缺省场景应落第一个场景，got %s", p.Scene)
	}
	if _, err := u.CreatePersona("", "", "", "", ""); err == nil {
		t.Fatal("空名字应被拒绝")
	}
	if _, err := u.CreatePersona("x", "", "", "", "scene-不存在"); err == nil {
		t.Fatal("不存在的场景应被拒绝")
	}

	// 推一拍让运行态变化，再改设定，验证运行态不被覆盖。
	u.TickOnce()
	before := u.St.Persona(p.ID)

	up, err := u.UpdatePersona(p.ID, PersonaUpdate{Name: "改名", Avatar: "🦎"})
	if err != nil {
		t.Fatal(err)
	}
	if up.Name != "改名" || up.Avatar != "🦎" {
		t.Fatalf("设定没改上: %+v", up)
	}
	after := u.St.Persona(p.ID)
	if after.Mood != before.Mood || after.Energy != before.Energy ||
		after.Affection != before.Affection || after.Scene != before.Scene {
		t.Fatalf("运行态被改动了: before %+v after %+v", before, after)
	}
	if after.Personality != "性格A" || after.Anchor != "锚点A" {
		t.Fatalf("没给的设定字段应保持原值: %+v", after)
	}

	if _, err := u.UpdatePersona("p-不存在", PersonaUpdate{Name: "x"}); err == nil {
		t.Fatal("改不存在的角色应报错")
	}

	// 重放等价。
	log2, err := OpenLog(u.dir + "/events.jsonl")
	if err != nil {
		t.Fatal(err)
	}
	defer log2.Close()
	st2 := NewUserState(u.ID)
	for _, ev := range log2.Events(0) {
		st2.Apply(ev)
	}
	a, b := u.St.Persona(p.ID), st2.Persona(p.ID)
	if a == nil || b == nil {
		t.Fatal("重放后角色丢了")
	}
	ra, rb, _ := marshalPersona(t, a), marshalPersona(t, b), 0
	if ra != rb {
		t.Fatalf("重放不等价:\n live: %s\n replay: %s", ra, rb)
	}
}

func marshalPersona(t *testing.T, p *Persona) string {
	t.Helper()
	raw, err := json.Marshal(p)
	if err != nil {
		t.Fatal(err)
	}
	return string(raw)
}
