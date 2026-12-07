package world

// 摘要 / 事实抽取层（六层记忆里的 E/F 补给）。
//
// 目标不是「把用户原话塞进记忆」，而是抽成可检索的短事实：
//   用户喜欢 X / 用户讨厌 X / 用户的名字是 X / 用户答应 X / 用户住在 X …
// 规则完全确定性（同文本 → 同结果），不调模型、不进事件流、不破坏重放；
// 后续入的是暂存库，备份时再提交进 VSA。会话收尾额外写一条带对话摘要的 E 记忆。

import (
	"fmt"
	"regexp"
	"strings"
)

// MemoryCandidate 是一条抽取出的事实候选。
type MemoryCandidate struct {
	Layer string
	Text  string
	Imp   float64
}

type extractRule struct {
	re     *regexp.Regexp
	layer  string
	imp    float64
	format string // %s = 捕获片段
}

// 主语允许省略（中文常见「我叫李雷，最喜欢…」），所以用 (?:^|我) 起头。
var extractRules = []extractRule{
	// 偏好 / 习惯（R）
	{regexp.MustCompile(`(?:^|我)(?:最|很|特别|超级|有点)?喜欢([^。！？!?，,；;]{1,40})`), "R", 3.5, "用户喜欢%s。"},
	{regexp.MustCompile(`(?:^|我)不太喜欢([^。！？!?，,；;]{1,40})`), "R", 3.2, "用户不太喜欢%s。"},
	{regexp.MustCompile(`(?:^|我)不喜欢([^。！？!?，,；;]{1,40})`), "R", 3.6, "用户不喜欢%s。"},
	{regexp.MustCompile(`(?:^|我)讨厌([^。！？!?，,；;]{1,40})`), "R", 3.8, "用户讨厌%s。"},
	{regexp.MustCompile(`(?:^|我)(?:害怕|怕)([^。！？!?，,；;]{1,40})`), "R", 3.4, "用户害怕%s。"},
	{regexp.MustCompile(`(?:^|我)习惯([^。！？!?，,；;]{1,40})`), "R", 3.2, "用户习惯%s。"},

	// 身份 / 生活事实（F）
	{regexp.MustCompile(`(?:^|我)(?:叫|的名字是)([^。！？!?，,；;]{1,30})`), "F", 4.2, "用户的名字是%s。"},
	{regexp.MustCompile(`(?:^|我)住在([^。！？!?，,；;]{1,40})`), "F", 3.8, "用户住在%s。"},
	{regexp.MustCompile(`(?:^|我)在([^。！？!?，,；;]{1,30})工作`), "F", 3.8, "用户在%s工作。"},
	{regexp.MustCompile(`(?:^|我)养了([^。！？!?，,；;]{1,30})`), "F", 3.6, "用户养了%s。"},
	{regexp.MustCompile(`(?:^|我)最近在学([^。！？!?，,；;]{1,30})`), "F", 3.4, "用户最近在学%s。"},

	// 约定 / 计划（K）
	{regexp.MustCompile(`(?:^|我)答应(?:过)?([^。！？!?，,；;]{1,50})`), "K", 4.2, "用户答应%s。"},
	{regexp.MustCompile(`(?:^|我)说好([^。！？!?，,；;]{1,50})`), "K", 4.0, "用户说好%s。"},
	{regexp.MustCompile(`(?:^|我)(明天|后天|周末|周六|周日|下周一|下周三|下个月)([^。！？!?，,；;]{1,40})`), "K", 4.0, "用户%s%s。"},
}

// extractMemoryCandidates 从一句用户发言里抽事实。按分句跑规则，最多 5 条，
// 同文本去重；一条都抽不到时返回 nil（调用方回退到旧的整句记忆）。
func extractMemoryCandidates(text string) []MemoryCandidate {
	clauses := splitClauses(text)
	out := []MemoryCandidate{}
	seen := map[string]bool{}
	for _, clause := range clauses {
		for _, rule := range extractRules {
			for _, m := range rule.re.FindAllStringSubmatch(clause, -1) {
				if len(m) < 2 {
					continue
				}
				args := make([]any, 0, len(m)-1)
				for _, part := range m[1:] {
					args = append(args, cleanFactFragment(part))
				}
				fact := cleanFactText(fmt.Sprintf(rule.format, args...))
				if fact == "" || seen[fact] {
					continue
				}
				seen[fact] = true
				out = append(out, MemoryCandidate{Layer: rule.layer, Text: fact, Imp: rule.imp})
				if len(out) >= 5 {
					return out
				}
			}
		}
	}
	if len(out) == 0 {
		return nil
	}
	return out
}

func splitClauses(text string) []string {
	out := []string{}
	for _, sentence := range strings.FieldsFunc(text, func(r rune) bool {
		switch r {
		case '。', '！', '？', '!', '?', '；', ';', '\n':
			return true
		}
		return false
	}) {
		// 句首默认主语是「我」；出现第三人称后，后面的省略主语就不再算到用户头上。
		firstPerson := true
		for _, clause := range strings.FieldsFunc(sentence, func(r rune) bool { return r == '，' || r == ',' }) {
			clause = strings.TrimSpace(clause)
			if clause == "" {
				continue
			}
			if strings.Contains(clause, "我") {
				out = append(out, clause)
			} else if firstPerson && startsFirstPerson(clause) {
				out = append(out, "我"+clause) // 「我叫李雷，喜欢听雨」：补全省略的主语
			} else {
				firstPerson = false
				continue
			}
			if strings.ContainsAny(clause, "他她它") {
				firstPerson = false
			}
		}
	}
	return out
}

// startsFirstPerson 判断省略主语的谓语是否在说「我」。
func startsFirstPerson(clause string) bool {
	prefixes := []string{"喜欢", "最", "很", "特别", "超级", "有点", "不太", "不", "讨厌",
		"害怕", "怕", "习惯", "叫", "的名字", "住在", "在", "养了", "最近",
		"答应", "说好", "明天", "后天", "周末", "周六", "周日", "下周一", "下周三", "下个月"}
	for _, p := range prefixes {
		if strings.HasPrefix(clause, p) {
			return true
		}
	}
	return false
}

func cleanFactFragment(s string) string {
	return strings.TrimSpace(strings.Trim(s, " \t\r\n，,。！？!?；;"))
}

func cleanFactText(s string) string {
	s = strings.Join(strings.Fields(s), " ")
	r := []rune(s)
	if len(r) > 80 {
		s = string(r[:80]) + "…"
	}
	// 「用户喜欢。」这种空捕获没有意义。
	bad := []string{"用户喜欢。", "用户讨厌。", "用户害怕。", "用户习惯。", "用户的名字是。", "用户住在。", "用户答应。", "用户说好。"}
	for _, b := range bad {
		if s == b {
			return ""
		}
	}
	return s
}

// addExtracted 暂存一条抽取事实；已存在（暂存或已提交）的同文事实不重复写。
func (u *UserWorld) addExtracted(pid string, c MemoryCandidate, refs []string) bool {
	if strings.TrimSpace(c.Text) == "" {
		return false
	}
	want := normalizeMemoryText(c.Text)
	for _, p := range u.pending {
		if p.PersonaID == pid && normalizeMemoryText(p.Text) == want {
			return false
		}
	}
	for _, h := range u.searchMemoryFor(pid, c.Text, 3) {
		if normalizeMemoryText(h.Text) == want {
			return false
		}
	}
	u.addPending(pid, c.Layer, c.Text, u.Day()+1, c.Imp, refs)
	return true
}

func normalizeMemoryText(s string) string {
	s = strings.ToLower(strings.TrimSpace(s))
	var b strings.Builder
	for _, r := range s {
		switch r {
		case ' ', '\t', '\n', '\r', '，', ',', '。', '！', '？', '!', '?', '；', ';', '：', ':':
			continue
		}
		b.WriteRune(r)
	}
	return b.String()
}

// sessionMessages 返回某个会话内的最后 n 条消息（摘要层用）。
func sessionMessages(st *UserState, sessID string, n int) []Message {
	out := make([]Message, 0, n)
	for i := len(st.Messages) - 1; i >= 0 && len(out) < n; i-- {
		if st.Messages[i].Session == sessID && st.Messages[i].Actor != "system" {
			out = append(out, st.Messages[i])
		}
	}
	for i, j := 0, len(out)-1; i < j; i, j = i+1, j-1 {
		out[i], out[j] = out[j], out[i]
	}
	return out
}

// summarizeDialogue 把最后几条消息压成「名字：内容；…」的短摘要。
func summarizeDialogue(msgs []Message, maxRunes int) string {
	parts := []string{}
	for _, m := range msgs {
		line := truncateRunes(strings.TrimSpace(m.Text), 40)
		if line == "" {
			continue
		}
		name := strings.TrimSpace(m.Name)
		if name == "" {
			name = "某人"
		}
		parts = append(parts, name+"："+line)
	}
	return truncateRunes(strings.Join(parts, "；"), maxRunes)
}
