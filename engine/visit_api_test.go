package main

// 跨用户访客 API：申请 → 收件箱 → 接受 → 发件箱摘要；C2 规则在 HTTP 层也守住。

import (
	"net/http"
	"net/url"
	"testing"
)

func TestCrossVisitAPI(t *testing.T) {
	_, mux := newAdminTestServer(t)
	doJSON(t, mux, "POST", "/api/v1/users", `{"name":"alice"}`, http.StatusOK)
	doJSON(t, mux, "POST", "/api/v1/users", `{"name":"bob"}`, http.StatusOK)

	// alice 的千鹤去 bob 的学院找艾尔。
	d := doJSON(t, mux, "POST", "/api/v1/users/alice/visits",
		`{"hostUid":"bob","guestPersonaId":"p-chizuru","hostPersonaId":"p-el","sceneId":"scene-academy","message":"想来看看","durationMins":25}`,
		http.StatusOK)
	v := d["visit"].(map[string]any)
	id := v["id"].(string)
	if v["status"] != "pending" || v["guestPersonaName"] != "苍月千鹤" || v["hostPersonaName"] != "白昼·艾尔" {
		t.Fatalf("申请结果不对: %v", v)
	}

	// bob 收件箱能看到；alice 发件箱也能看到同一条。
	inbox := doJSON(t, mux, "GET", "/api/admin/users/bob/visits?box=inbox", "", http.StatusOK)
	if len(inbox["visits"].([]any)) != 1 {
		t.Fatalf("bob 收件箱不对: %v", inbox)
	}
	sent := doJSON(t, mux, "GET", "/api/v1/users/alice/visits?box=sent", "", http.StatusOK)
	if len(sent["visits"].([]any)) != 1 {
		t.Fatalf("alice 发件箱不对: %v", sent)
	}

	// bob 接受 → 双端 completed，摘要包含双方名字。
	d = doJSON(t, mux, "POST", "/api/v1/users/bob/visits/"+url.PathEscape(id)+"/accept", `{}`, http.StatusOK)
	done := d["visit"].(map[string]any)
	if done["status"] != "completed" || done["summary"] == "" {
		t.Fatalf("接受结果不对: %v", done)
	}
	sent = doJSON(t, mux, "GET", "/api/v1/users/alice/visits?box=sent", "", http.StatusOK)
	got := sent["visits"].([]any)[0].(map[string]any)
	if got["status"] != "completed" || got["summary"] != done["summary"] {
		t.Fatalf("访客侧没有同步摘要: %v", got)
	}
}

func TestCrossVisitAPIValidation(t *testing.T) {
	_, mux := newAdminTestServer(t)
	doJSON(t, mux, "POST", "/api/v1/users", `{"name":"alice"}`, http.StatusOK)

	cases := []struct {
		path string
		body string
		want int
	}{
		// 未知主人
		{"/api/v1/users/alice/visits", `{"hostUid":"ghost","guestPersonaId":"p-chizuru","hostPersonaId":"p-el","sceneId":"scene-court"}`, http.StatusNotFound},
		// 同用户
		{"/api/v1/users/alice/visits", `{"hostUid":"alice","guestPersonaId":"p-chizuru","hostPersonaId":"p-el","sceneId":"scene-court"}`, http.StatusBadRequest},
		// 缺场景
		{"/api/v1/users/alice/visits", `{"hostUid":"alice","guestPersonaId":"p-chizuru","hostPersonaId":"p-el"}`, http.StatusBadRequest},
	}
	for _, c := range cases {
		rec := serve(t, mux, "POST", c.path, c.body)
		if rec.Code != c.want {
			t.Fatalf("%s → %d，期望 %d: %s", c.body, rec.Code, c.want, rec.Body.String())
		}
	}
}
