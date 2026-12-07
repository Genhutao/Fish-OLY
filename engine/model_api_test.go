package main

// 每用户模型配置 API：默认继承全局、字段部分更新、Key 脱敏、删除回退、world 视图跟随。

import (
	"encoding/json"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestUserModelAPI(t *testing.T) {
	s, mux := newAdminTestServer(t)

	// 默认：没有用户配置，customized=false。
	d := doJSON(t, mux, "GET", "/api/v1/users/default/model", "", http.StatusOK)
	m := d["model"].(map[string]any)
	if m["customized"] != false || m["hasKey"] != false || m["model"] != "deepseek-chat" {
		t.Fatalf("默认模型视图不对: %v", m)
	}

	// 部分更新：只给 model，endpoint/key 继承全局。
	doJSON(t, mux, "PUT", "/api/v1/users/default/model", `{"model":"custom-model"}`, http.StatusOK)
	d = doJSON(t, mux, "GET", "/api/v1/users/default/model", "", http.StatusOK)
	m = d["model"].(map[string]any)
	if m["model"] != "custom-model" || m["customized"] != true || m["hasKey"] != false {
		t.Fatalf("只覆盖 model 的结果不对: %v", m)
	}

	// 完整配置：Key 只回掩码，不泄露本体。
	doJSON(t, mux, "PUT", "/api/v1/users/default/model",
		`{"apiEndpoint":"http://127.0.0.1:9999/v1","apiKey":"sk-test-abcd","model":"local"}`, http.StatusOK)
	d = doJSON(t, mux, "GET", "/api/v1/users/default/model", "", http.StatusOK)
	m = d["model"].(map[string]any)
	if m["apiEndpoint"] != "http://127.0.0.1:9999/v1" || m["model"] != "local" || m["keyHint"] != "****abcd" {
		t.Fatalf("完整配置结果不对: %v", m)
	}
	raw, _ := json.Marshal(d)
	if strings.Contains(string(raw), "sk-test-abcd") {
		t.Fatalf("API 泄露了 Key: %s", raw)
	}
	st, err := os.Stat(filepath.Join(s.data, "default", "model.json"))
	if err != nil || st.Mode().Perm() != 0o600 {
		t.Fatalf("model.json 权限不对: %v %v", err, st)
	}

	// 世界视图里的 model 跟随用户配置。
	state := doJSON(t, mux, "GET", "/api/v1/users/default/state", "", http.StatusOK)
	if state["model"] != "local" {
		t.Fatalf("UserView.Model 没跟随每用户配置: %v", state["model"])
	}

	// 管理面别名同样可用。
	ad := doJSON(t, mux, "GET", "/api/admin/users/default/model", "", http.StatusOK)
	if ad["model"].(map[string]any)["model"] != "local" {
		t.Fatal("管理面模型接口没复用同一份配置")
	}

	// 删除后回退全局。
	doJSON(t, mux, "DELETE", "/api/v1/users/default/model", "", http.StatusOK)
	d = doJSON(t, mux, "GET", "/api/v1/users/default/model", "", http.StatusOK)
	m = d["model"].(map[string]any)
	if m["customized"] != false || m["model"] != "deepseek-chat" || m["hasKey"] != false {
		t.Fatalf("删除后没有回退全局: %v", m)
	}
	if _, err := os.Stat(filepath.Join(s.data, "default", "model.json")); !os.IsNotExist(err) {
		t.Fatal("删除后 model.json 还在")
	}
	// 清空所有字段等价于删除。
	doJSON(t, mux, "PUT", "/api/v1/users/default/model", `{"model":"x"}`, http.StatusOK)
	doJSON(t, mux, "PUT", "/api/v1/users/default/model", `{"model":""}`, http.StatusOK)
	if _, err := os.Stat(filepath.Join(s.data, "default", "model.json")); !os.IsNotExist(err) {
		t.Fatal("清空字段后 model.json 没删除")
	}
}

func TestUserModelAPIValidation(t *testing.T) {
	_, mux := newAdminTestServer(t)

	for _, body := range []string{
		`{"apiEndpoint":"ftp://x"}`,
		`{"apiEndpoint":"not a url"}`,
		`{"model":"bad\nmodel"}`,
	} {
		rec := serve(t, mux, "PUT", "/api/v1/users/default/model", body)
		if rec.Code != http.StatusBadRequest {
			t.Fatalf("%s → %d，期望 400", body, rec.Code)
		}
		errorOf(t, rec)
	}
	rec := serve(t, mux, "GET", "/api/v1/users/ghost/model", "")
	if rec.Code != http.StatusNotFound {
		t.Fatalf("未知用户 → %d，期望 404", rec.Code)
	}
}
