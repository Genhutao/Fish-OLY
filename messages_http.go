package main

import (
	"net/http"
	"slices"
	"strconv"
	"strings"
)

type messageInput struct {
	Message string `json:"message"`
	Kind    string `json:"kind,omitempty"`
	Meta    string `json:"meta,omitempty"`
}
type readInput struct {
	Seq int64 `json:"seq"`
}

func (p messageInput) valid() bool {
	if !hasText(p.Message, 4000) || !fits(p.Meta, 64) {
		return false
	}
	return p.Kind == "" || p.Kind == "text" || (p.Kind == "sticker" && fits(p.Message, 32))
}

type liveInput struct {
	Live bool `json:"live"`
}
type favoriteInput struct {
	Emoji string `json:"emoji"`
}
type newStory struct {
	Title       string   `json:"title"`
	Description string   `json:"description"`
	PersonaIDs  []string `json:"personaIds"`
	UserRole    string   `json:"userRole"`
}
type storyLine struct {
	PersonaID string `json:"personaId"`
	Message   string `json:"message"`
}

func (s *server) messageRoutes(m *http.ServeMux) {
	get := func(path string, fn worldFunc) { m.HandleFunc("GET /v1/"+path, s.worldHandler("", "", fn)) }
	write := func(pattern, scope, kind string, fn worldFunc) {
		m.HandleFunc(pattern, s.worldHandler(scope, kind, fn))
	}
	route(m, "GET /v1/conversations", func(w http.ResponseWriter, r *http.Request) (any, error) {
		return s.conversations(r.Context(), actor(r).ID)
	})
	route(m, "POST /v1/conversations/{id}/search", s.searchMessages)
	route(m, "PUT /v1/conversations/{id}/read", func(w http.ResponseWriter, r *http.Request) (any, error) {
		u := actor(r)
		input, err := read[readInput](r)
		if err != nil || input.Seq < 1 {
			return nil, invalid
		}
		// Validate membership and advance in one statement. An older device can
		// never move a newer read position backwards.
		result, err := s.db.ExecContext(r.Context(), `INSERT INTO read_markers(user_id,conversation_id,seq)
		SELECT user_id,conversation_id,seq FROM messages WHERE user_id=? AND conversation_id=? AND seq=?
		ON CONFLICT(user_id,conversation_id) DO UPDATE SET seq=MAX(seq,excluded.seq)`, u.ID, r.PathValue("id"), input.Seq)
		if err != nil {
			return nil, err
		}
		if count, _ := result.RowsAffected(); count == 0 {
			return nil, missing
		}
		s.events.notify(u.ID, "read", 0)
		return true, nil
	})
	route(m, "GET /v1/conversations/{id}/messages", func(w http.ResponseWriter, r *http.Request) (any, error) {
		id := r.PathValue("id")
		uid := actor(r).ID
		var seq int64
		if err := s.db.QueryRowContext(r.Context(), "SELECT w.seq FROM worlds w JOIN conversation_index c ON c.user_id=w.user_id WHERE w.user_id=? AND c.conversation_id=?", uid, id).Scan(&seq); err != nil {
			return nil, err
		}
		w.Header().Set("X-Seq", strconv.FormatInt(seq, 10))
		var q messageQuery
		var err error
		if q.Limit, err = intParam(r, "limit", 100, 1, 200); err != nil {
			return nil, err
		}
		for name, ptr := range map[string]*int64{"after_seq": &q.After, "before_seq": &q.Before} {
			if v := r.URL.Query().Get(name); v != "" {
				*ptr, err = strconv.ParseInt(v, 10, 64)
				if err != nil || *ptr < 0 {
					return nil, invalid
				}
			}
		}
		if q.After != 0 && q.Before != 0 {
			return nil, invalid
		}
		return s.history(r.Context(), uid, id, q)
	})
	write("DELETE /v1/conversations/{id}/messages", "chat", "", func(o *operation) (any, error) {
		if o.personas[o.id()] == nil {
			return nil, missing
		}
		o.clearID = o.id()
		return true, nil
	})
	write("POST /v1/personas/{id}/chat", "chat", "chat", input(func(o *operation, p messageInput) (any, error) {
		if !p.valid() {
			return nil, invalid
		}
		if o.personas[o.id()] == nil {
			return nil, missing
		}
		history, err := s.history(o.Context(), o.uid, o.id(), messageQuery{Limit: 12})
		if err != nil {
			return nil, err
		}
		o.personaChats[o.id()] = history
		return worldResult(o.Chat(ChatRequest{PersonaID: o.id(), Message: p.Message, Kind: p.Kind, Meta: p.Meta}))
	}))
	get("rooms", func(o *operation) (any, error) { return o.ListGroups(), nil })
	write("POST /v1/rooms", "rooms", "", input(saveRoom))
	write("PUT /v1/rooms/{id}", "rooms", "", input(saveRoom))
	write("DELETE /v1/rooms/{id}", "rooms", "", func(o *operation) (any, error) {
		if o.groups[o.id()] == nil {
			return nil, missing
		}
		delete(o.groups, o.id())
		o.clearID = o.id()
		return true, nil
	})
	get("rooms/{id}", func(o *operation) (any, error) { return worldResult(o.GetGroup(o.id())) })
	get("rooms/live", func(o *operation) (any, error) { return o.groupsLive, nil })
	write("PUT /v1/rooms/live", "rooms", "", input(func(o *operation, p liveInput) (any, error) {
		return true, o.SetGroupsLive(p.Live)
	}))
	write("POST /v1/rooms/{id}/say", "rooms", "room", input(func(o *operation, p messageInput) (any, error) {
		if !p.valid() {
			return nil, invalid
		}
		return worldResult(o.SendGroupMessage(o.id(), p.Message, p.Kind, p.Meta))
	}))
	get("favorites", func(o *operation) (any, error) { return o.favorites, nil })
	write("POST /v1/favorites/toggle", "favorites", "", input(func(o *operation, p favoriteInput) (any, error) {
		if !hasText(p.Emoji, 32) {
			return nil, invalid
		}
		if i := slices.Index(o.favorites, p.Emoji); i >= 0 {
			o.favorites = slices.Delete(o.favorites, i, i+1)
		} else {
			if len(o.favorites) >= 100 {
				return nil, fail(409, "limit", "最多收藏 100 个表情")
			}
			o.favorites = append([]string{p.Emoji}, o.favorites...)
		}
		return o.favorites, nil
	}))
	get("stories", func(o *operation) (any, error) { return o.ListStories(), nil })
	get("stories/{id}", func(o *operation) (any, error) { return worldResult(o.GetStory(o.id())) })
	write("DELETE /v1/stories/{id}", "stories", "", func(o *operation) (any, error) {
		if o.stories[o.id()] == nil {
			return nil, missing
		}
		delete(o.stories, o.id())
		o.clearID = o.id()
		return true, nil
	})
	write("POST /v1/stories", "stories", "", input(func(o *operation, p newStory) (any, error) {
		if !hasText(p.Title, 100) || !fits(p.Description, 6000) || len(p.PersonaIDs) < 1 || len(p.PersonaIDs) > 6 {
			return nil, invalid
		}
		if p.UserRole != "" && (!slices.Contains(p.PersonaIDs, p.UserRole) || len(p.PersonaIDs) < 2) {
			return nil, invalid
		}
		for i, id := range p.PersonaIDs {
			if o.personas[id] == nil || slices.Contains(p.PersonaIDs[:i], id) {
				return nil, invalid
			}
		}
		return worldResult(o.CreateStory(strings.TrimSpace(p.Title), p.Description, p.PersonaIDs, p.UserRole))
	}))
	write("POST /v1/stories/{id}/say", "stories", "story", input(func(o *operation, p storyLine) (any, error) {
		story := o.stories[o.id()]
		if story == nil {
			return nil, missing
		}
		if story.UserRole != p.PersonaID || !hasText(p.Message, 4000) {
			return nil, invalid
		}
		return worldResult(o.SendStoryMessage(o.id(), p.PersonaID, p.Message))
	}))
}
