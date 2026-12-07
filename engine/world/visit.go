package world

// C2 跨用户异步访客协议。
//
// 硬约束：实时会话的参与者必须属于同一个 user；跨用户只能异步拜访。
// 流程：访客申请 → 主人在收件箱接受/拒绝 → 接受时只读主人「公开场景」快照，
// 生成摘要，双方各写自己的记忆（C7：不复制对方私有记忆），不建立实时会话。
//
// 事件：visit.requested / visit.completed / visit.rejected，两端各落一份，
// 重放后收件箱与申请记录都能恢复。

import (
	"fmt"
	"sort"
	"strings"
)

const (
	VisitPending   = "pending"
	VisitCompleted = "completed"
	VisitRejected  = "rejected"
	VisitExpired   = "expired"

	visitLifetimeTicks = TicksPerDay // 申请一天内有效
	visitDailyLimit    = 3           // 同一访客角色每天最多申请 3 次
)

// Visit 是一次跨用户拜访（异步、限时、只读公开场景）。
type Visit struct {
	ID               string `json:"id"`
	GuestUID         string `json:"guestUid"`
	HostUID          string `json:"hostUid"`
	GuestPersonaID   string `json:"guestPersonaId"`
	GuestPersonaName string `json:"guestPersonaName"`
	HostPersonaID    string `json:"hostPersonaId"`
	HostPersonaName  string `json:"hostPersonaName"`
	SceneID          string `json:"sceneId"`
	SceneName        string `json:"sceneName"`
	Message          string `json:"message,omitempty"`
	Status           string `json:"status"`
	CreatedTick      int    `json:"createdTick"`
	ExpiresTick      int    `json:"expiresTick"`
	DurationMins     int    `json:"durationMins"`
	Summary          string `json:"summary,omitempty"`
	CompletedTick    int    `json:"completedTick,omitempty"`
}

// CrossVisitRequest 是访客发起申请的入参。
type CrossVisitRequest struct {
	GuestUID       string
	HostUID        string
	GuestPersonaID string
	HostPersonaID  string
	SceneID        string
	Message        string
	DurationMins   int
}

func visitData(v Visit) map[string]any {
	return map[string]any{
		"id": v.ID, "guestUid": v.GuestUID, "hostUid": v.HostUID,
		"guestPersonaId": v.GuestPersonaID, "guestPersonaName": v.GuestPersonaName,
		"hostPersonaId": v.HostPersonaID, "hostPersonaName": v.HostPersonaName,
		"sceneId": v.SceneID, "sceneName": v.SceneName,
		"message": v.Message, "status": v.Status,
		"createdTick": float64(v.CreatedTick), "expiresTick": float64(v.ExpiresTick),
		"durationMins": float64(v.DurationMins), "summary": v.Summary,
		"completedTick": float64(v.CompletedTick),
	}
}

func decodeVisit(data map[string]any) Visit {
	return Visit{
		ID:       strOf(Event{Data: data}, "id"),
		GuestUID: strOf(Event{Data: data}, "guestUid"), HostUID: strOf(Event{Data: data}, "hostUid"),
		GuestPersonaID: strOf(Event{Data: data}, "guestPersonaId"), GuestPersonaName: strOf(Event{Data: data}, "guestPersonaName"),
		HostPersonaID: strOf(Event{Data: data}, "hostPersonaId"), HostPersonaName: strOf(Event{Data: data}, "hostPersonaName"),
		SceneID: strOf(Event{Data: data}, "sceneId"), SceneName: strOf(Event{Data: data}, "sceneName"),
		Message: strOf(Event{Data: data}, "message"), Status: strOf(Event{Data: data}, "status"),
		CreatedTick: int(numOf(Event{Data: data}, "createdTick", 0)), ExpiresTick: int(numOf(Event{Data: data}, "expiresTick", 0)),
		DurationMins: int(numOf(Event{Data: data}, "durationMins", 0)), Summary: strOf(Event{Data: data}, "summary"),
		CompletedTick: int(numOf(Event{Data: data}, "completedTick", 0)),
	}
}

func isTerminalVisit(status string) bool {
	return status == VisitCompleted || status == VisitRejected || status == VisitExpired
}

// RequestVisit 由访客发起申请：写访客自己的 outbox + 主人世界的 inbox。
// 两边事件用同一个 id，重放后各自都能看到。
func (sc *Scheduler) RequestVisit(req CrossVisitRequest) (*Visit, error) {
	if strings.TrimSpace(req.GuestPersonaID) == "" || strings.TrimSpace(req.HostPersonaID) == "" {
		return nil, fmt.Errorf("访客角色与主人角色都不能为空")
	}
	if req.GuestUID == req.HostUID {
		return nil, fmt.Errorf("同用户的串门走实时日程，不走异步访客协议")
	}
	if strings.TrimSpace(req.SceneID) == "" {
		return nil, fmt.Errorf("缺少目标场景")
	}

	gw, err := sc.World(req.GuestUID)
	if err != nil {
		return nil, err
	}
	hw, err := sc.World(req.HostUID)
	if err != nil {
		return nil, err
	}

	gw.mu.Lock()
	gp := gw.St.Persona(req.GuestPersonaID)
	if gp == nil {
		gw.mu.Unlock()
		return nil, fmt.Errorf("访客角色不存在")
	}
	day := gw.Day()
	count := 0
	for _, old := range gw.St.Visits {
		if old.GuestUID == req.GuestUID && old.GuestPersonaID == req.GuestPersonaID &&
			old.CreatedTick/TicksPerDay == day {
			count++
		}
	}
	if count >= visitDailyLimit {
		gw.mu.Unlock()
		return nil, fmt.Errorf("这个角色今天已经申请过 %d 次拜访了", visitDailyLimit)
	}
	guestTick, guestName := gw.St.Tick, gp.Name
	gw.mu.Unlock()

	hw.mu.Lock()
	hp := hw.St.Persona(req.HostPersonaID)
	if hp == nil {
		hw.mu.Unlock()
		return nil, fmt.Errorf("主人角色不存在")
	}
	scene := hw.St.Scene(req.SceneID)
	if scene == nil {
		hw.mu.Unlock()
		return nil, fmt.Errorf("目标场景不存在")
	}
	if scene.Visibility != "public" {
		hw.mu.Unlock()
		return nil, fmt.Errorf("只能拜访公开场景")
	}
	hostTick, hostName, sceneName := hw.St.Tick, hp.Name, scene.Name
	hw.mu.Unlock()

	dur := req.DurationMins
	if dur <= 0 {
		dur = 30
	}
	if dur < 5 {
		dur = 5
	}
	if dur > 180 {
		dur = 180
	}
	msg := truncateRunes(strings.TrimSpace(req.Message), 500)
	id := fmt.Sprintf("v-%016x", hashSeed(req.GuestUID, req.HostUID,
		req.GuestPersonaID, req.HostPersonaID, req.SceneID, fmt.Sprint(guestTick), msg))

	v := Visit{
		ID: id, GuestUID: req.GuestUID, HostUID: req.HostUID,
		GuestPersonaID: req.GuestPersonaID, GuestPersonaName: guestName,
		HostPersonaID: req.HostPersonaID, HostPersonaName: hostName,
		SceneID: req.SceneID, SceneName: sceneName, Message: msg,
		Status: VisitPending, CreatedTick: guestTick, ExpiresTick: hostTick + visitLifetimeTicks,
		DurationMins: dur,
	}

	gw.mu.Lock()
	if old := gw.St.Visits[id]; old != nil {
		copy := *old
		gw.mu.Unlock()
		return &copy, nil // 同一请求重试：幂等返回
	}
	gw.append(Event{Type: "visit.requested", Room: v.SceneID, Actor: v.GuestPersonaID, Data: visitData(v)})
	gw.mu.Unlock()

	hw.mu.Lock()
	hw.append(Event{Type: "visit.requested", Room: v.SceneID, Actor: v.GuestPersonaID, Data: visitData(v)})
	hw.mu.Unlock()

	return &v, nil
}

// RespondVisit 由主人接受或拒绝一次拜访。接受时只读主人公开场景的最近消息，
// 生成摘要写回两端（不建立实时会话，不复制对方记忆）。
func (sc *Scheduler) RespondVisit(hostUID, id string, accept bool, reason string) (*Visit, error) {
	hw, err := sc.World(hostUID)
	if err != nil {
		return nil, err
	}

	hw.mu.Lock()
	v := hw.St.Visits[id]
	if v == nil {
		hw.mu.Unlock()
		return nil, fmt.Errorf("拜访申请不存在")
	}
	if v.HostUID != hostUID {
		hw.mu.Unlock()
		return nil, fmt.Errorf("只有主人能处理这次拜访")
	}
	if v.Status != VisitPending {
		hw.mu.Unlock()
		return nil, fmt.Errorf("拜访已经处理过了（%s）", v.Status)
	}
	out := *v
	if accept && hw.St.Tick > v.ExpiresTick {
		accept = false
		reason = "拜访申请已过期"
	}
	if accept {
		met := false
		if hp := hw.St.Persona(v.HostPersonaID); hp != nil && hp.Scene == v.SceneID {
			met = true
		}
		if met {
			out.Summary = fmt.Sprintf("%s 来%s拜访%s，待了约 %d 分钟。",
				v.GuestPersonaName, v.SceneName, v.HostPersonaName, v.DurationMins)
			if snap := visitSceneSnippet(hw.St, v.SceneID); snap != "" {
				out.Summary += "当时：" + snap
			}
		} else {
			note := v.Message
			if note == "" {
				note = "（没有留言）"
			}
			out.Summary = fmt.Sprintf("%s 来%s找%s，没遇到；留话：%s",
				v.GuestPersonaName, v.SceneName, v.HostPersonaName, note)
		}
		out.Status = VisitCompleted
		out.CompletedTick = hw.St.Tick
		hw.append(Event{Type: "visit.completed", Room: v.SceneID, Actor: v.HostPersonaID, Data: visitData(out)})
		hw.rememberFor(v.HostPersonaID, "E", out.Summary, hw.Day()+1, 2.8, []string{out.ID})
		hw.append(Event{Type: "message.created", Room: v.SceneID, Actor: "system",
			Text: "【远方来客】" + out.Summary,
			Data: map[string]any{"id": "visit-" + out.ID, "name": "系统"}})
	} else {
		if strings.TrimSpace(reason) == "" {
			reason = "主人婉拒了这次拜访"
		}
		out.Status = VisitRejected
		out.Summary = truncateRunes(strings.TrimSpace(reason), 300)
		out.CompletedTick = hw.St.Tick
		hw.append(Event{Type: "visit.rejected", Room: v.SceneID, Actor: v.HostPersonaID, Data: visitData(out)})
	}
	hw.mu.Unlock()

	gw, gerr := sc.World(out.GuestUID)
	if gerr == nil {
		gw.mu.Lock()
		evType := "visit.rejected"
		if out.Status == VisitCompleted {
			evType = "visit.completed"
		}
		gw.append(Event{Type: evType, Room: out.SceneID, Actor: out.GuestPersonaID, Data: visitData(out)})
		if out.Status == VisitCompleted {
			gw.rememberFor(out.GuestPersonaID, "E", out.Summary, gw.Day()+1, 2.8, []string{out.ID})
		}
		gw.mu.Unlock()
	}
	return &out, nil
}

// VisitList 返回当前世界的拜访记录（收件箱 + 发件箱），按发起时间倒序。
func (u *UserWorld) VisitList() []Visit {
	u.mu.Lock()
	defer u.mu.Unlock()
	out := make([]Visit, 0, len(u.St.Visits))
	for _, v := range u.St.Visits {
		out = append(out, *v)
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].CreatedTick == out[j].CreatedTick {
			return out[i].ID > out[j].ID
		}
		return out[i].CreatedTick > out[j].CreatedTick
	})
	return out
}

// visitSceneSnippet 只读公开场景最近 3 条非系统发言，拼一句摘要。
func visitSceneSnippet(st *UserState, sceneID string) string {
	msgs := st.RoomMessages(sceneID, 8)
	parts := []string{}
	for i := len(msgs) - 1; i >= 0 && len(parts) < 3; i-- {
		if msgs[i].Actor == "system" {
			continue
		}
		parts = append(parts, truncateRunes(strings.TrimSpace(msgs[i].Text), 40))
	}
	for i, j := 0, len(parts)-1; i < j; i, j = i+1, j-1 {
		parts[i], parts[j] = parts[j], parts[i]
	}
	return strings.Join(parts, "；")
}

func truncateRunes(s string, n int) string {
	r := []rune(s)
	if len(r) <= n {
		return s
	}
	return string(r[:n]) + "…"
}
