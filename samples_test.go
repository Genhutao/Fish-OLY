package main

import (
	"strings"
	"testing"
)

func TestSeededWorldAndSampleDialogue(t *testing.T) {
	a := NewApp()
	for _, p := range a.ListPersonas() {
		for _, m := range a.GetMemories(p.ID) {
			if strings.Contains(m.Content, "用户") {
				t.Fatal("new account incorrectly attributed a conversation")
			}
		}
	}
	for _, post := range a.GetPosts("") {
		if post.Likes != 0 || post.AuthorID == "" {
			t.Fatal("invented engagement in a new account")
		}
	}
	send := func(id string) *ChatMessage {
		t.Helper()
		line, err := a.Chat(ChatRequest{PersonaID: id, Message: "一起去看下雪的庭院吗？"})
		if err != nil || !line.Mock {
			t.Fatalf("not marked as an example: %+v %v", line, err)
		}
		return line
	}
	first := send("seed-1")
	if !strings.Contains(first.Content, "披风") || send("seed-1").Content == first.Content || send("seed-2").Content == first.Content {
		t.Fatal("sample dialogue did not distinguish personas or avoid repetition")
	}
}
