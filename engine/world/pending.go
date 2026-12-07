package world

import (
	"encoding/json"
	"log"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"oly/engine/memory"
)

// ── 记忆暂存库（write-behind 缓存）────────────────────────────────────────
//
// 情景/对话类记忆不直接写进 VSA 槽表，而是先进暂存库：内存队列 + 磁盘
// memory-pending.jsonl（独立文件库，一行一条，O_APPEND）。每次备份先把暂存
// 逐条提交进 VSA 并落 memory.remember 事件，再快照数据目录——于是每个备份点
// 都是一次记忆提交，恢复备份即把 VSA 拨回该时点（可回滚）。
//
// 暂存条目不进备份快照：恢复后，未提交的变动仍留在当前暂存里，不丢。
// 召回不受暂存影响：检索 = 已提交 VSA + 暂存条目按同一编码器打分合并。
// 种子记忆与卡库世界书是「既定事实」，走 rememberForNow 直写，不进暂存。

// PendingFileName 暂存库文件名（备份快照会跳过它）。
const PendingFileName = "memory-pending.jsonl"

// PendingEntry 是一条还没提交进 VSA 的记忆。
type PendingEntry struct {
	ID        string     `json:"id"`
	PersonaID string     `json:"personaId"`
	Layer     string     `json:"layer"`
	Text      string     `json:"text"`
	Day       int        `json:"day"` // 发生日，提交时原样带上
	Imp       float64    `json:"imp"`
	Refs      []string   `json:"refs,omitempty"`
	At        string     `json:"at"` // 写入时刻 RFC3339
	vec       memory.Vec // 只在内存：从 Text 确定性重编码，不落盘
}

func (u *UserWorld) pendingPath() string {
	return filepath.Join(u.dir, PendingFileName)
}

// addPending 写入一条暂存记忆并立刻追加进暂存文件（调用方持 u.mu）。
// 文件写失败只记日志：内存队列仍是事实源，备份时会照常提交。
func (u *UserWorld) addPending(pid, layer, text string, day int, imp float64, refs []string) {
	e := PendingEntry{
		ID: "pend-" + randHex(6), PersonaID: pid, Layer: layer, Text: text,
		Day: day, Imp: imp, Refs: refs, At: time.Now().Format(time.RFC3339),
	}
	e.vec = memory.Encode(text)
	u.pending = append(u.pending, e)
	f, err := os.OpenFile(u.pendingPath(), os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		log.Printf("暂存库打开失败: %v", err)
		return
	}
	defer f.Close()
	raw, err := json.Marshal(e)
	if err != nil {
		return
	}
	_, _ = f.Write(append(raw, '\n'))
}

// loadPending 启动时从暂存文件恢复队列（坏行跳过，与 events.jsonl 同策略）。
func (u *UserWorld) loadPending() {
	raw, err := os.ReadFile(u.pendingPath())
	if err != nil {
		return
	}
	for _, line := range strings.Split(string(raw), "\n") {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		var e PendingEntry
		if json.Unmarshal([]byte(line), &e) != nil || e.Text == "" || e.PersonaID == "" {
			continue
		}
		e.vec = memory.Encode(e.Text)
		u.pending = append(u.pending, e)
	}
}

// rewritePending 把当前队列整体重写回文件（tmp+rename 原子替换，调用方持 u.mu）。
func (u *UserWorld) rewritePending() {
	var sb []byte
	for _, e := range u.pending {
		raw, err := json.Marshal(e)
		if err != nil {
			continue
		}
		sb = append(sb, raw...)
		sb = append(sb, '\n')
	}
	tmp := u.pendingPath() + ".tmp"
	if os.WriteFile(tmp, sb, 0o644) != nil {
		return
	}
	_ = os.Rename(tmp, u.pendingPath())
}

// PendingCountOf 某角色未提交的暂存条数（调用方持 u.mu，View 组装用）。
func (u *UserWorld) PendingCountOf(pid string) int {
	n := 0
	for _, e := range u.pending {
		if e.PersonaID == pid {
			n++
		}
	}
	return n
}

// pendingHits 给暂存条目打分。与 store.Search 同款公式（query 编码 × 相似度 ×
// 时间衰减 × 层权重），tag 保底略去——暂存条目少，不值得。
func (u *UserWorld) pendingHits(pid, query string, k, nowDay int) []memory.Hit {
	qv := memory.EncodeQuery(query)
	out := []memory.Hit{}
	for _, e := range u.pending {
		if e.PersonaID != pid {
			continue
		}
		sim := memory.Sim(qv, e.vec)
		age := float64(nowDay - e.Day)
		if age < 0 {
			age = 0
		}
		strength := 30 * clampf(e.Imp, 0.8, 4)
		decay := math.Pow(0.5, age/strength)
		lw := memory.LayerWeight[e.Layer]
		if lw == 0 {
			lw = 1
		}
		score := sim * decay * (0.6 + 0.1*e.Imp) * lw
		if score <= 0 {
			continue
		}
		out = append(out, memory.Hit{
			SlotID: e.ID, Layer: e.Layer, Text: e.Text, Score: score,
			Refs: e.Refs, User: u.ID, Role: e.PersonaID, Pending: true,
		})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Score > out[j].Score })
	if len(out) > k {
		out = out[:k]
	}
	return out
}

// searchMemoryFor 两级过滤召回（user→role）合并版：已提交 VSA + 暂存条目，
// 按分数取 top-k。调用方持 u.mu（chat / 调度路径都已在锁内）。
func (u *UserWorld) searchMemoryFor(pid, q string, k int) []memory.Hit {
	day := u.Day() + 1
	hits := u.MemOf(pid).Search(q, memory.Scope{User: u.ID, Role: pid}, k, day)
	hits = append(hits, u.pendingHits(pid, q, k, day)...)
	sort.Slice(hits, func(i, j int) bool { return hits[i].Score > hits[j].Score })
	if len(hits) > k {
		hits = hits[:k]
	}
	return hits
}

// flushPendingLocked 把暂存逐条提交进 VSA：WriteDetailed → 非 dup 落
// memory.remember 事件 → 重写暂存文件确认。调用方持 u.mu。
// 逐条确认保证崩溃安全：重复 flush 靠 WriteDetailed 的 dup 兜底，不重落事件。
// 返回涉及到的角色 id（调用方负责 SaveMemory）。
func (u *UserWorld) flushPendingLocked() []string {
	touched := map[string]bool{}
	for len(u.pending) > 0 {
		e := u.pending[0]
		u.pending = u.pending[1:]
		touched[e.PersonaID] = true
		u.commitPending(e)
		u.rewritePending()
	}
	out := make([]string, 0, len(touched))
	for pid := range touched {
		out = append(out, pid)
	}
	sort.Strings(out)
	return out
}

// commitPending 把一条暂存提交进 VSA 槽表并落事件（与直写路径同形，重放等价）。
func (u *UserWorld) commitPending(e PendingEntry) {
	r := u.MemOf(e.PersonaID).WriteDetailed(memory.Scope{User: u.ID, Role: e.PersonaID},
		e.Layer, e.Text, e.Day, e.Imp, e.Refs)
	if r.Action == "dup" {
		return
	}
	u.append(Event{Type: "memory.remember", Data: map[string]any{
		"personaId": e.PersonaID, "slotId": r.SlotID, "memberId": r.MemberID,
		"layer": e.Layer, "text": e.Text, "day": e.Day, "imp": e.Imp,
		"w": r.W, "refs": e.Refs, "action": r.Action,
		"user": u.ID, "role": e.PersonaID,
	}})
}

// FlushPending 提交全部暂存记忆并保存涉及角色的记忆缓存（备份与手动触发用）。
func (u *UserWorld) FlushPending() []string {
	u.mu.Lock()
	defer u.mu.Unlock()
	pids := u.flushPendingLocked()
	for _, pid := range pids {
		u.SaveMemory(pid)
	}
	return pids
}
