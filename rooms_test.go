package main

import (
	"encoding/json"
	"testing"

	"github.com/google/uuid"
)

func TestCustomRoomMembershipAndLifecycle(t *testing.T) {
	h := setup(t, "", config{})
	c, _ := h.register(t, "player")
	other, _ := h.register(t, "another")
	mine := as[Persona](t, h.call(c, "POST", "/v1/personas", `{"name":"松风"}`, ""))
	p := roomInput{Name: "林间茶话", Kind: "group", Icon: "🍵", SceneID: "moon-court", Topic: "今晚的茶", MemberIDs: []string{"seed-1", mine.ID}}
	data, _ := json.Marshal(p)
	expect(t, h.call(other, "POST", "/v1/rooms", string(data), ""), 422)
	room := as[Group](t, h.call(c, "POST", "/v1/rooms", string(data), ""))
	if room.ID == "" || len(room.MemberIDs) != 2 {
		t.Fatal("invalid room")
	}
	route := "/v1/rooms/" + room.ID
	expect(t, h.call(other, "GET", route, "", ""), 404)
	p.Name = "静夜"
	p.MemberIDs = []string{mine.ID}
	data, _ = json.Marshal(p)
	room = as[Group](t, h.call(c, "PUT", route, string(data), ""))
	if room.Name != p.Name || len(room.MemberIDs) != 1 {
		t.Fatal("membership not updated")
	}
	g := as[Group](t, h.call(c, "POST", route+"/say", `{"message":"喝茶吗"}`, uuid.NewString()))
	if len(g.Messages) != 2 || g.Messages[1].PersonaID != mine.ID {
		t.Fatal("wrong speaker")
	}
	expect(t, h.call(other, "DELETE", route, "", ""), 404)
	expect(t, h.call(c, "DELETE", route, "", ""), 200)
	expect(t, h.call(c, "GET", "/v1/conversations/"+room.ID+"/messages", "", ""), 404)
}
