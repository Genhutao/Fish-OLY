package main

import (
	"net/http"
	"slices"
	"strconv"
	"strings"
	"unicode/utf8"
)

func fits(s string, n int) bool    { return utf8.RuneCountInString(s) <= n && !strings.ContainsRune(s, 0) }
func hasText(s string, n int) bool { return strings.TrimSpace(s) != "" && fits(s, n) }
func tagsOK(tags []string) bool {
	if len(tags) > 12 {
		return false
	}
	for _, tag := range tags {
		if !hasText(tag, 24) {
			return false
		}
	}
	return true
}
func intParam(r *http.Request, key string, def, minV, maxV int) (int, error) {
	v := r.URL.Query().Get(key)
	if v == "" {
		return def, nil
	}
	n, err := strconv.Atoi(v)
	if err != nil || n < minV || n > maxV {
		return 0, invalid
	}
	return n, nil
}
func validPersona(p Persona, a *App) bool {
	if !hasText(p.Name, 60) || !fits(p.Avatar, 16) || !fits(p.Mood, 30) || !tagsOK(p.Tags) || len(p.SkillIDs) > 12 || !fits(p.Description, 6000) || !fits(p.Personality, 6000) || !fits(p.CoreAnchor, 6000) {
		return false
	}
	if p.PresetID != "" && a.presetByIDLocked(p.PresetID) == nil {
		return false
	}
	for i, id := range p.SkillIDs {
		if a.skillByIDLocked(id) == nil || slices.Contains(p.SkillIDs[:i], id) {
			return false
		}
	}
	return true
}

type rawPersona struct {
	RawText string `json:"rawText"`
}
type rollbackInput struct {
	SnapshotID string `json:"snapshotId"`
}
type newMemory struct {
	Content   string   `json:"content"`
	Important float64  `json:"important"`
	Tags      []string `json:"tags"`
}
type equipPreset struct {
	PresetID string `json:"presetId"`
}
type equipSkill struct {
	SkillID string `json:"skillId"`
}

func (s *server) personaRoutes(m *http.ServeMux) {
	get := func(path string, fn worldFunc) { m.HandleFunc("GET /v1/personas"+path, s.worldHandler("", "", fn)) }
	write := func(pattern, scope string, fn worldFunc) { m.HandleFunc(pattern, s.worldHandler(scope, "", fn)) }
	get("", func(o *operation) (any, error) { return o.ListPersonas(), nil })
	get("/{id}", func(o *operation) (any, error) { return worldResult(o.GetPersona(o.id())) })
	write("POST /v1/personas", "personas", input(func(o *operation, p Persona) (any, error) {
		p.Name = strings.TrimSpace(p.Name)
		if !validPersona(p, o.App) {
			return nil, invalid
		}
		if len(o.personas) >= 100 {
			return nil, fail(409, "limit", "最多创建 100 位角色")
		}
		p.Affection = 0
		return worldResult(o.CreatePersona(p))
	}))
	m.HandleFunc("POST /v1/personas/extract", s.worldHandler("personas", "extract", input(func(o *operation, p rawPersona) (any, error) {
		if !hasText(p.RawText, 24000) {
			return nil, invalid
		}
		return worldResult(o.AIExtractPersona(p.RawText))
	})))
	write("PUT /v1/personas/{id}", "personas", input(func(o *operation, p Persona) (any, error) {
		p.Name = strings.TrimSpace(p.Name)
		if o.id() != p.ID || !validPersona(p, o.App) {
			return nil, invalid
		}
		return worldResult(o.UpdatePersona(p))
	}))
	write("DELETE /v1/personas/{id}", "all", func(o *operation) (any, error) {
		o.clearID = o.id()
		for id, room := range o.groups {
			if len(room.MemberIDs) == 1 && room.MemberIDs[0] == o.id() {
				o.removedRooms = append(o.removedRooms, id)
			}
		}
		return worldResult(true, o.DeletePersona(o.id()))
	})
	get("/{id}/prompt", func(o *operation) (any, error) { return worldResult(o.PreviewPersonaPrompt(o.id())) })
	get("/{id}/snapshots", func(o *operation) (any, error) {
		if o.personas[o.id()] == nil {
			return nil, missing
		}
		return o.GetSnapshots(o.id()), nil
	})
	write("POST /v1/personas/{id}/rollback", "personas", input(func(o *operation, p rollbackInput) (any, error) {
		return worldResult(o.RollbackToSnapshot(o.id(), p.SnapshotID))
	}))
	get("/{id}/memories", func(o *operation) (any, error) {
		if o.personas[o.id()] == nil {
			return nil, missing
		}
		if q := o.URL.Query().Get("q"); q != "" {
			k, err := intParam(o.Request, "topk", 3, 1, 50)
			if err != nil || !hasText(q, 1000) {
				return nil, invalid
			}
			return o.RecallMemories(o.id(), q, k), nil
		}
		return o.GetMemories(o.id()), nil
	})
	write("POST /v1/personas/{id}/memories", "memory", input(func(o *operation, p newMemory) (any, error) {
		if o.personas[o.id()] == nil {
			return nil, missing
		}
		if !hasText(p.Content, 4000) || !tagsOK(p.Tags) || p.Important < 0 || p.Important > 1 {
			return nil, invalid
		}
		return worldResult(o.AddMemory(o.id(), p.Content, p.Important, p.Tags))
	}))
	write("DELETE /v1/personas/{id}/memories/{entry}", "memory", func(o *operation) (any, error) {
		list := o.memories[o.id()]
		for i, entry := range list {
			if entry.ID == o.PathValue("entry") {
				o.memories[o.id()] = slices.Delete(list, i, i+1)
				return true, nil
			}
		}
		return nil, missing
	})
	write("PUT /v1/personas/{id}/preset", "personas", input(func(o *operation, p equipPreset) (any, error) {
		return worldResult(o.ApplyPreset(o.id(), p.PresetID))
	}))
	write("POST /v1/personas/{id}/skills", "personas", input(func(o *operation, p equipSkill) (any, error) {
		person := o.personas[o.id()]
		if person == nil {
			return nil, missing
		}
		if len(person.SkillIDs) >= 12 && !slices.Contains(person.SkillIDs, p.SkillID) {
			return nil, fail(409, "limit", "每位角色最多装配 12 项技能")
		}
		return worldResult(o.ToggleSkill(o.id(), p.SkillID))
	}))
}
