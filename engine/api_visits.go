package main

// api_visits.go — C2 跨用户异步访客协议。
//
//   GET  /api/v1/users/{uid}/visits               收件箱 + 发件箱（?box=inbox|sent&status=）
//   POST /api/v1/users/{uid}/visits               以 uid 的世界发起拜访
//   POST /api/v1/users/{uid}/visits/{id}/accept   主人接受（只读公开场景，生成摘要）
//   POST /api/v1/users/{uid}/visits/{id}/reject   主人拒绝
//
// 管理面 /api/admin/... 复用同一套处理器。跨用户不建立实时会话（C2）。

import (
	"net/http"
	"strings"

	"oly/engine/world"
)

func (s *server) registerVisitRoutes(mux *http.ServeMux) {
	for _, prefix := range []string{"/api/v1", "/api/admin"} {
		mux.HandleFunc("GET "+prefix+"/users/{uid}/visits", s.visitList)
		mux.HandleFunc("POST "+prefix+"/users/{uid}/visits", s.visitRequest)
		mux.HandleFunc("POST "+prefix+"/users/{uid}/visits/{id}/accept", s.visitAccept)
		mux.HandleFunc("POST "+prefix+"/users/{uid}/visits/{id}/reject", s.visitReject)
	}
}

func (s *server) visitList(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	uid := r.PathValue("uid")
	box := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("box")))
	status := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("status")))
	out := []world.Visit{}
	for _, v := range u.VisitList() {
		switch box {
		case "inbox":
			if v.HostUID != uid {
				continue
			}
		case "sent":
			if v.GuestUID != uid {
				continue
			}
		}
		if status != "" && v.Status != status {
			continue
		}
		out = append(out, v)
	}
	writeJSON(w, map[string]any{"visits": out})
}

func (s *server) visitRequest(w http.ResponseWriter, r *http.Request) {
	var req struct {
		HostUID        string `json:"hostUid"`
		GuestPersonaID string `json:"guestPersonaId"`
		HostPersonaID  string `json:"hostPersonaId"`
		SceneID        string `json:"sceneId"`
		Message        string `json:"message"`
		DurationMins   int    `json:"durationMins"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	uid := r.PathValue("uid")
	if _, err := s.world(r); err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	if !s.reg.Has(req.HostUID) {
		writeError(w, http.StatusNotFound, "目标用户不存在")
		return
	}
	v, err := s.sc.RequestVisit(world.CrossVisitRequest{
		GuestUID: uid, HostUID: req.HostUID,
		GuestPersonaID: req.GuestPersonaID, HostPersonaID: req.HostPersonaID,
		SceneID: req.SceneID, Message: req.Message, DurationMins: req.DurationMins,
	})
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "visit": v})
}

func (s *server) visitAccept(w http.ResponseWriter, r *http.Request) {
	s.visitRespond(w, r, true)
}

func (s *server) visitReject(w http.ResponseWriter, r *http.Request) {
	s.visitRespond(w, r, false)
}

func (s *server) visitRespond(w http.ResponseWriter, r *http.Request, accept bool) {
	uid := r.PathValue("uid")
	if _, err := s.world(r); err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	var req struct {
		Reason string `json:"reason"`
	}
	if r.Body != nil {
		_ = jsonDecode(r, &req) // 空 body 允许（接受不需要理由）
	}
	v, err := s.sc.RespondVisit(uid, r.PathValue("id"), accept, req.Reason)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "visit": v})
}
