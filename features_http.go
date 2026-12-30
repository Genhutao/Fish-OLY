package main

import (
	"net/http"
	"slices"
	"strings"
	"time"
)

type createPost struct {
	PersonaID string   `json:"personaId"`
	Content   string   `json:"content"`
	Tags      []string `json:"tags"`
}
type comment struct {
	PersonaID string `json:"personaId"`
	Content   string `json:"content"`
}
type githubRepo struct {
	Repo string `json:"repo"`
}
type autoRoam struct {
	Running bool `json:"running"`
}
type roamTiming struct {
	Seconds int `json:"seconds"`
}

func (s *server) worldRoutes(m *http.ServeMux) {
	s.personaRoutes(m)
	s.messageRoutes(m)
	get := func(path string, fn worldFunc) { m.HandleFunc("GET /v1/"+path, s.worldHandler("", "", fn)) }
	write := func(pattern, scope string, fn worldFunc) { m.HandleFunc(pattern, s.worldHandler(scope, "", fn)) }
	get("posts", func(o *operation) (any, error) { return o.GetPosts(o.URL.Query().Get("tag")), nil })
	write("POST /v1/posts", "community", input(func(o *operation, p createPost) (any, error) {
		if !hasText(p.Content, 4000) || !tagsOK(p.Tags) {
			return nil, invalid
		}
		if p.PersonaID != "" && o.personas[p.PersonaID] == nil {
			return nil, missing
		}
		post, err := o.CreatePost(p.PersonaID, p.Content, p.Tags)
		if err == nil && p.PersonaID == "" {
			post.Author = actor(o.Request).Name
			o.posts[0].Author = post.Author
		}
		return worldResult(post, err)
	}))
	write("DELETE /v1/posts/{id}", "community", func(o *operation) (any, error) {
		for i, p := range o.posts {
			if p.ID == o.id() {
				o.posts = slices.Delete(o.posts, i, i+1)
				return true, nil
			}
		}
		return nil, missing
	})
	write("POST /v1/posts/{id}/like", "community", func(o *operation) (any, error) {
		if err := o.LikePost(o.id()); err != nil {
			return nil, missing
		}
		for _, p := range o.posts {
			if p.ID == o.id() {
				return p, nil
			}
		}
		return nil, missing
	})
	write("POST /v1/posts/{id}/comments", "community", input(func(o *operation, p comment) (any, error) {
		if !hasText(p.Content, 1000) {
			return nil, invalid
		}
		if p.PersonaID != "" && o.personas[p.PersonaID] == nil {
			return nil, missing
		}
		if err := o.CommentPost(o.id(), p.PersonaID, p.Content); err != nil {
			return nil, missing
		}
		for _, post := range o.posts {
			if post.ID == o.id() {
				if p.PersonaID == "" {
					post.Comments[len(post.Comments)-1].Author = actor(o.Request).Name
				}
				return post, nil
			}
		}
		return nil, missing
	}))
	get("roam", func(o *operation) (any, error) { return o.GetRoamState(), nil })
	write("PUT /v1/roam/running", "roam", input(func(o *operation, p autoRoam) (any, error) {
		return o.SetRoamRunning(p.Running)
	}))
	write("PUT /v1/roam/interval", "roam", input(func(o *operation, p roamTiming) (any, error) {
		if p.Seconds < 3 || p.Seconds > 120 {
			return nil, invalid
		}
		o.nextRoam = 0
		return o.SetRoamInterval(p.Seconds)
	}))
	write("POST /v1/roam/step", "roam", func(o *operation) (any, error) { return o.RoamStep() })
	get("skills", func(o *operation) (any, error) { return o.ListSkills(), nil })
	get("presets", func(o *operation) (any, error) { return o.ListPresets(), nil })
	write("POST /v1/skills", "library", input(func(o *operation, p Skill) (any, error) {
		if !hasText(p.Name, 60) || !fits(p.Icon, 16) || !fits(p.Category, 60) || !fits(p.Description, 6000) || !hasText(p.Prompt, 6000) {
			return nil, invalid
		}
		p.Source = ""
		return worldResult(o.CreateSkill(p))
	}))
	write("DELETE /v1/skills/{id}", "all", func(o *operation) (any, error) {
		return worldResult(true, o.DeleteSkill(o.id()))
	})
	validPreset := func(p Preset) bool {
		return hasText(p.Name, 60) && fits(p.Icon, 16) && tagsOK(p.Tags) && fits(p.Description, 6000) && fits(p.Scenario, 6000) && fits(p.SystemSnippet, 6000) && fits(p.Style, 6000) && (hasText(p.Style, 6000) || hasText(p.SystemSnippet, 6000))
	}
	write("POST /v1/presets", "library", input(func(o *operation, p Preset) (any, error) {
		if !validPreset(p) {
			return nil, invalid
		}
		return worldResult(o.CreatePreset(p))
	}))
	write("PUT /v1/presets/{id}", "library", input(func(o *operation, p Preset) (any, error) {
		if !validPreset(p) || p.ID != o.id() {
			return nil, invalid
		}
		return worldResult(o.UpdatePreset(p))
	}))
	write("DELETE /v1/presets/{id}", "all", func(o *operation) (any, error) {
		return worldResult(true, o.DeletePreset(o.id()))
	})
	get("github/skills", func(o *operation) (any, error) {
		if !s.rates.allow("github/"+o.uid, 12, time.Minute) {
			return nil, tooFast
		}
		q := o.URL.Query().Get("q")
		if !fits(q, 160) {
			return nil, invalid
		}
		return worldResult(o.SearchGitHubSkills(q))
	})
	write("POST /v1/github/import", "library", input(func(o *operation, p githubRepo) (any, error) {
		if !s.rates.allow("github/"+o.uid, 12, time.Minute) {
			return nil, tooFast
		}
		return worldResult(o.ImportGitHubSkill(p.Repo))
	}))
	get("settings", func(o *operation) (any, error) { return o.GetSettings(), nil })
	write("PUT /v1/settings", "settings", input(func(o *operation, p AppSettings) (any, error) {
		if p.Revision != o.settings.Revision {
			return nil, fail(409, "stale_settings", "其他设备已修改设置，请刷新后再试")
		}
		p.Revision++
		if !validSettings(p) {
			return nil, invalid
		}
		if err := o.SaveSettings(p); err != nil {
			return nil, err
		}
		s.configure(o.App)
		return o.GetSettings(), nil
	}))
	get("stats", func(o *operation) (any, error) { return o.GetStats(), nil })
	get("defaults", func(o *operation) (any, error) {
		revision := o.settings.Revision
		o.settings = defaultSettings()
		o.settings.Revision = revision
		s.configure(o.App)
		return o.GetSettings(), nil
	})
}

func validSettings(p AppSettings) bool {
	const sep = "|"
	one := func(v string, allowed string) bool {
		return v != "" && !strings.Contains(v, sep) && strings.Contains(sep+allowed+sep, sep+v+sep)
	}
	return one(p.Theme, "light|dark|system") && one(p.UiDensity, "compact|comfortable") && one(p.ReplyLength, "short|normal|long") &&
		p.Temperature >= 0 && p.Temperature <= 2 && p.TopP > 0 && p.TopP <= 1 && p.MaxTokens >= 64 && p.MaxTokens <= 4096 &&
		p.MemoryTopK >= 1 && p.MemoryTopK <= 20 && p.MemoryWeightSim >= 0 && p.MemoryWeightSim <= 1 &&
		p.MemoryWeightImp >= 0 && p.MemoryWeightImp <= 1 && p.MemoryWeightRec >= 0 && p.MemoryWeightRec <= 1 &&
		p.PresencePenalty >= -2 && p.PresencePenalty <= 2 && p.FrequencyPenalty >= -2 && p.FrequencyPenalty <= 2
}
