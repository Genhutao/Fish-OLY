package main

import (
	"fmt"
	"strings"
)

// ─── Settings: defaults, persistence, connection test, stats ─────────────────

func defaultSettings() AppSettings {
	return AppSettings{
		APIEndpoint: "https://api.openai.com/v1",
		Model:       "gpt-4o-mini",
		MaxTokens:   2048,
		Temperature: 0.85,

		TopP:             1,
		PresencePenalty:  0.1,
		FrequencyPenalty: 0,
		ReplyLength:      "normal",

		MemoryTopK:      3,
		MemoryWeightSim: 0.5,
		MemoryWeightImp: 0.3,
		MemoryWeightRec: 0.2,

		RoamAutoPost:      0.14,
		RoamRestThreshold: 20,
		RoamEnergyDecay:   1,

		UiDensity:       "comfortable",
		ReduceMotion:    false,
		Typewriter:      true,
		EnterToSend:     true,
		ShowTimestamps:  true,
		SceneBackground: true,
		Theme:           "dark",
		GitHubToken:     "",
	}
}

// replyLimit maps the reply-length branch to a prompt constraint.
func (s AppSettings) replyLimit() int {
	switch s.ReplyLength {
	case "short":
		return 80
	case "long":
		return 320
	default:
		return 150
	}
}

// recallScore normalizes the three memory weights so they always sum to 1.
func (s AppSettings) recallScore(sim, imp, rec float64) float64 {
	ws, wi, wr := s.MemoryWeightSim, s.MemoryWeightImp, s.MemoryWeightRec
	sum := ws + wi + wr
	if sum <= 0 {
		return 0.5*sim + 0.3*imp + 0.2*rec
	}
	return (ws*sim + wi*imp + wr*rec) / sum
}

func truncate(s string, n int) string {
	r := []rune(strings.TrimSpace(s))
	if len(r) <= n {
		return string(r)
	}
	return string(r[:n]) + "…"
}

// ─── Stats (hero strip / demo footer) ────────────────────────────────────────

type AppStats struct {
	Personas     int     `json:"personas"`
	Memories     int     `json:"memories"`
	Posts        int     `json:"posts"`
	Stories      int     `json:"stories"`
	Skills       int     `json:"skills"`
	Presets      int     `json:"presets"`
	Roaming      int     `json:"roaming"`
	AvgAffection float64 `json:"avgAffection"`
	Ticks        int     `json:"ticks"`
}

func (a *App) GetStats() AppStats {
	a.mu.Lock()
	defer a.mu.Unlock()
	st := AppStats{
		Personas: len(a.personas),
		Posts:    len(a.posts),
		Stories:  len(a.stories),
		Skills:   len(a.skills),
		Presets:  len(a.presets),
		Ticks:    a.roamTicks,
	}
	total := 0.0
	for id, p := range a.personas {
		st.Memories += len(a.memories[id])
		total += p.Affection
		if rs, ok := a.roamStates[id]; ok && rs.Status == "roaming" {
			st.Roaming++
		}
	}
	if len(a.personas) > 0 {
		st.AvgAffection = total / float64(len(a.personas))
	}
	return st
}

// PreviewPersonaPrompt returns the exact system prompt a persona would send
// right now, so the library UI can show the composed effect of preset × skills.
func (a *App) PreviewPersonaPrompt(personaID string) (string, error) {
	a.mu.Lock()
	defer a.mu.Unlock()
	p, ok := a.personas[personaID]
	if !ok {
		return "", fmt.Errorf("persona not found")
	}
	return a.buildSystemPromptLocked(clonePersona(p), "（这里会插入按相似度检索到的记忆片段）", a.settings.replyLimit(), ""), nil
}
