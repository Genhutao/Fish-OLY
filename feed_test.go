package main

import (
	"fmt"
	"strings"
	"testing"
)

func TestPrivateAndPublicScopes(t *testing.T) {
	h := setup(t, "", config{})
	alice, a := h.register(t, "alice")
	bob, b := h.register(t, "bob")
	admin, op := h.register(t, "admin")
	if _, err := h.db.Exec("UPDATE users SET admin=1 WHERE id=?", op.ID); err != nil {
		t.Fatal(err)
	}
	expect(t, h.call(alice, "POST", "/v1/posts", `{"content":"private note"}`, ""), 200)
	expect(t, h.call(bob, "GET", "/v1/admin/reports", "", ""), 403)
	feed := as[feedPage](t, h.call(bob, "GET", "/v1/feed", "", ""))
	if len(feed.Items) != 0 {
		t.Fatal("private post on public feed")
	}
	post := as[publicPost](t, h.call(alice, "POST", "/v1/feed", `{"content":"公开动态","tags":["月"]}`, ""))
	if !post.Mine || post.Author != a.Name || post.ID == "" {
		t.Fatalf("%+v", post)
	}
	base := "/v1/feed/" + post.ID
	data := expect(t, h.call(bob, "GET", "/v1/feed?tag=月", "", ""), 200)
	if strings.Contains(data, "private") || strings.Contains(data, a.ID) || strings.Contains(data, a.Email) || !strings.Contains(data, "公开动态") {
		t.Fatalf("wrong public fields %s", data)
	}
	if empty := as[feedPage](t, h.call(bob, "GET", "/v1/feed?tag=风", "", "")); len(empty.Items) != 0 {
		t.Fatal("bad tag filter")
	}
	expect(t, h.call(bob, "DELETE", base, "", ""), 403)
	expect(t, h.call(alice, "POST", base+"/report", `{"reason":"举报本人"}`, ""), 400)
	for range 2 {
		liked := as[publicPost](t, h.call(bob, "PUT", base+"/like", `{"liked":true}`, ""))
		if liked.Likes != 1 || !liked.Liked || liked.Mine {
			t.Fatalf("duplicate like: %+v", liked)
		}
	}
	reply := as[publicPost](t, h.call(bob, "POST", base+"/comments", `{"content":"你好"}`, ""))
	bobData := expect(t, h.call(bob, "GET", "/v1/auth/export", "", ""), 200)
	if !strings.Contains(bobData, `"likedPostIds":["`+post.ID+`"`) || !strings.Contains(bobData, `"content":"你好"`) || strings.Contains(bobData, `"content":"公开动态"`) {
		t.Fatal("public export should contain own interactions only")
	}
	if len(reply.Comments) != 1 || reply.Comments[0].Author != b.Name || !reply.Comments[0].Mine {
		t.Fatal("wrong comment identity")
	}
	expect(t, h.call(admin, "DELETE", base+"/comments/"+reply.Comments[0].ID, "", ""), 404)
	expect(t, h.call(bob, "POST", base+"/report", `{"reason":"广告"}`, ""), 200)
	reports := as[[]report](t, h.call(admin, "GET", "/v1/admin/reports", "", ""))
	if len(reports) != 1 || reports[0].Reason != "广告" {
		t.Fatal("no report")
	}
	path := "/v1/admin/reports/" + reports[0].ID + "/resolve"
	expect(t, h.call(bob, "POST", path, `{"action":"remove"}`, ""), 403)
	expect(t, h.call(admin, "POST", path, `{"action":"remove"}`, ""), 200)
	expect(t, h.call(admin, "POST", path, `{"action":"remove"}`, ""), 404)
	for _, table := range []string{"feed_posts", "feed_reports", "feed_comments", "feed_likes"} {
		var n int
		if err := h.db.QueryRow("SELECT count(*) FROM " + table).Scan(&n); err != nil || n != 0 {
			t.Errorf("failed to clean %s, n=%d err=%v", table, n, err)
		}
	}
	if data := expect(t, h.call(alice, "GET", "/v1/posts", "", ""), 200); !strings.Contains(data, "private note") {
		t.Fatal("private data removed by moderator action")
	}
}
func TestDeleteAccountRemovesContent(t *testing.T) {
	h := setup(t, "", config{})
	c, u := h.register(t, "writer")
	expect(t, h.call(c, "POST", "/v1/feed", `{"content":"公开动态"}`, ""), 200)
	expect(t, h.call(c, "POST", "/v1/personas/seed-1/chat", `{"message":"test private"}`, "fec08136-3cd5-4dc9-8d90-50b1d9359a0f"), 200)
	expect(t, h.call(c, "DELETE", "/v1/auth/me", `{"password":"no"}`, ""), 403)
	expect(t, h.call(c, "DELETE", "/v1/auth/me", fmt.Sprintf(`{"password":"%s"}`, testPass), ""), 200)
	expect(t, h.call(c, "GET", "/v1/auth/me", "", ""), 401)
	for _, table := range []string{"sessions", "worlds", "messages", "receipts", "feed_posts"} {
		var n int
		if err := h.db.QueryRow("SELECT count(*) FROM " + table).Scan(&n); err != nil || n != 0 {
			t.Fatalf("content remained in %s", table)
		}
	}
	var name, email, status string
	if err := h.db.QueryRow("SELECT name,email,status FROM users WHERE id=?", u.ID).Scan(&name, &email, &status); err != nil || name != "" || email != u.ID || status != "deleted" {
		t.Fatal("account identity not removed")
	}
	_, replacement := h.register(t, "writer")
	if replacement.ID == u.ID {
		t.Fatal("new registration inherited deleted id")
	}
}

func TestFeedDisabled(t *testing.T) {
	h := setup(t, "", config{DisableFeed: true})
	c, _ := h.register(t, "author")
	expect(t, h.call(c, "GET", "/v1/feed", "", ""), 403)
	expect(t, h.call(c, "POST", "/v1/feed", `{"content":"公开动态"}`, ""), 403)
	expect(t, h.call(c, "POST", "/v1/posts", `{"content":"自己的动态"}`, ""), 200)
}
