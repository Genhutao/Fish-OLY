package main

import (
	"slices"
	"strings"
	"time"

	"github.com/google/uuid"
)

type roomInput struct {
	Name      string   `json:"name"`
	Icon      string   `json:"icon"`
	Kind      string   `json:"kind"`
	SceneID   string   `json:"sceneId"`
	Topic     string   `json:"topic"`
	MemberIDs []string `json:"memberIds"`
}

func saveRoom(o *operation, p roomInput) (any, error) {
	p.Name = strings.TrimSpace(p.Name)
	p.Topic = strings.TrimSpace(p.Topic)
	if !hasText(p.Name, 60) || !hasText(p.Icon, 16) || !fits(p.Topic, 1000) || (p.Kind != "group" && p.Kind != "script") || o.sceneByIDLocked(p.SceneID) == nil {
		return nil, invalid
	}
	if len(p.MemberIDs) < 1 || len(p.MemberIDs) > 6 {
		return nil, fail(422, "member_count", "每个房间需要 1 到 6 位角色")
	}
	for i, id := range p.MemberIDs {
		if o.personas[id] == nil || slices.Contains(p.MemberIDs[:i], id) {
			return nil, fail(422, "bad_members", "请选择有效且不重复的角色")
		}
	}
	g := o.groups[o.id()]
	if o.id() != "" && g == nil {
		return nil, missing
	}
	if g == nil {
		if len(o.groups) >= 30 {
			return nil, fail(409, "room_limit", "最多创建 30 个房间")
		}
		g = &Group{ID: "group-" + uuid.NewString(), CreatedAt: time.Now(), Live: o.groupsLive, Messages: []ChatMessage{}}
		o.groups[g.ID] = g
	}
	g.Name, g.Icon, g.Kind, g.SceneID, g.Topic = p.Name, p.Icon, p.Kind, p.SceneID, p.Topic
	g.MemberIDs = slices.Clone(p.MemberIDs)
	return g, nil
}
