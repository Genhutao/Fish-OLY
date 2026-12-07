package main

// api_model.go — 每用户模型配置（data/<uid>/model.json）。
//
//   GET    /api/v1/users/{uid}/model   当前实际生效配置（Key 只回尾部掩码）
//   PUT    /api/v1/users/{uid}/model   新增/修改；字段省略 = 保持原值，空串 = 清空该字段
//   DELETE /api/v1/users/{uid}/model   删除用户配置，回退全局默认
//
// 全局默认仍来自环境变量 + data/settings.json（runtime.NewClient）。

import (
	"fmt"
	"net/http"
	"net/url"
	"strings"

	"oly/engine/runtime"
)

func (s *server) registerModelRoutes(mux *http.ServeMux) {
	for _, prefix := range []string{"/api/v1", "/api/admin"} {
		mux.HandleFunc("GET "+prefix+"/users/{uid}/model", s.userModelGet)
		mux.HandleFunc("PUT "+prefix+"/users/{uid}/model", s.userModelPut)
		mux.HandleFunc("DELETE "+prefix+"/users/{uid}/model", s.userModelDelete)
	}
}

func (s *server) userModelGet(w http.ResponseWriter, r *http.Request) {
	uid := r.PathValue("uid")
	if !s.reg.Has(uid) {
		writeError(w, http.StatusNotFound, errUserNotFound.Error())
		return
	}
	writeJSON(w, map[string]any{
		"ok":     true,
		"model":  s.gen.c.EffectiveFor(uid),
		"global": s.gen.c.EffectiveFor(""),
	})
}

// userModelPut 支持部分更新：只改给出的字段，省略的保持原值。
func (s *server) userModelPut(w http.ResponseWriter, r *http.Request) {
	uid := r.PathValue("uid")
	if !s.reg.Has(uid) {
		writeError(w, http.StatusNotFound, errUserNotFound.Error())
		return
	}
	if !s.canManageAccount(r, uid) {
		writeErrorCode(w, http.StatusForbidden, "root_only", "只有 root 能修改管理员账户的模型配置")
		return
	}
	var req struct {
		APIEndpoint *string `json:"apiEndpoint"`
		APIKey      *string `json:"apiKey"`
		Model       *string `json:"model"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}

	cfg, _, err := runtime.LoadUserModel(s.data, uid)
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	if req.APIEndpoint != nil {
		cfg.APIEndpoint, err = cleanModelString(*req.APIEndpoint, 500)
		if err != nil {
			writeError(w, http.StatusBadRequest, "apiEndpoint: "+err.Error())
			return
		}
		if cfg.APIEndpoint != "" {
			u, perr := url.Parse(cfg.APIEndpoint)
			if perr != nil || (u.Scheme != "http" && u.Scheme != "https") || u.Host == "" {
				writeError(w, http.StatusBadRequest, "apiEndpoint 必须是 http(s) 地址")
				return
			}
		}
	}
	if req.APIKey != nil {
		cfg.APIKey, err = cleanModelString(*req.APIKey, 500)
		if err != nil {
			writeError(w, http.StatusBadRequest, "apiKey: "+err.Error())
			return
		}
	}
	if req.Model != nil {
		cfg.Model, err = cleanModelString(*req.Model, 100)
		if err != nil {
			writeError(w, http.StatusBadRequest, "model: "+err.Error())
			return
		}
	}

	if cfg.APIEndpoint == "" && cfg.APIKey == "" && cfg.Model == "" {
		if err := runtime.DeleteUserModel(s.data, uid); err != nil {
			writeError(w, http.StatusInternalServerError, err.Error())
			return
		}
	} else if err := runtime.SaveUserModel(s.data, uid, cfg); err != nil {
		writeError(w, http.StatusInternalServerError, "保存模型配置失败: "+err.Error())
		return
	}
	s.gen.c.InvalidateUser(uid)

	writeJSON(w, map[string]any{
		"ok":     true,
		"model":  s.gen.c.EffectiveFor(uid),
		"global": s.gen.c.EffectiveFor(""),
	})
}

func (s *server) userModelDelete(w http.ResponseWriter, r *http.Request) {
	uid := r.PathValue("uid")
	if !s.reg.Has(uid) {
		writeError(w, http.StatusNotFound, errUserNotFound.Error())
		return
	}
	if !s.canManageAccount(r, uid) {
		writeErrorCode(w, http.StatusForbidden, "root_only", "只有 root 能修改管理员账户的模型配置")
		return
	}
	if err := runtime.DeleteUserModel(s.data, uid); err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	s.gen.c.InvalidateUser(uid)
	writeJSON(w, map[string]any{
		"ok":     true,
		"model":  s.gen.c.EffectiveFor(uid),
		"global": s.gen.c.EffectiveFor(""),
	})
}

func cleanModelString(v string, max int) (string, error) {
	v = strings.TrimSpace(v)
	if len(v) > max {
		return "", fmt.Errorf("长度不能超过 %d", max)
	}
	for _, r := range v {
		if r < 0x20 || r == 0x7f {
			return "", fmt.Errorf("不能包含控制字符")
		}
	}
	return v, nil
}
