package main

// 人设卡管理 API：卡库 CRUD、酒馆/OLY 文件导入导出、收养与同步。
//
//   GET    /api/v1/users/{uid}/cards                       卡列表
//   POST   /api/v1/users/{uid}/cards                       新建/更新（JSON = 卡字段；id 空 = 新建）
//   GET    /api/v1/users/{uid}/cards/{cid}                 单张卡
//   DELETE /api/v1/users/{uid}/cards/{cid}                 删卡（已收养角色不受影响）
//   POST   /api/v1/users/{uid}/cards/import                导入 PNG/JSON（?dry=1 只解析不落库）
//   GET    /api/v1/users/{uid}/cards/{cid}/export?fmt=     导出 oly|st|png
//   POST   /api/v1/users/{uid}/cards/{cid}/adopt           收养成角色 {sceneId?, greetingIndex?}
//   POST   /api/v1/users/{uid}/cards/{cid}/sync            把卡的新设定同步给已收养角色

import (
	"encoding/json"
	"io"
	"net/http"
	"strings"

	"oly/engine/world"
)

func (s *server) registerCardRoutes(mux *http.ServeMux) {
	mux.HandleFunc("GET /api/v1/users/{uid}/cards", s.cardList)
	mux.HandleFunc("POST /api/v1/users/{uid}/cards", s.cardSave)
	mux.HandleFunc("POST /api/v1/users/{uid}/cards/import", s.cardImport)
	mux.HandleFunc("GET /api/v1/users/{uid}/cards/{cid}", s.cardGet)
	mux.HandleFunc("DELETE /api/v1/users/{uid}/cards/{cid}", s.cardDelete)
	mux.HandleFunc("GET /api/v1/users/{uid}/cards/{cid}/export", s.cardExport)
	mux.HandleFunc("POST /api/v1/users/{uid}/cards/{cid}/adopt", s.cardAdopt)
	mux.HandleFunc("POST /api/v1/users/{uid}/cards/{cid}/sync", s.cardSync)
}

func (s *server) cardList(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	writeJSON(w, map[string]any{"cards": u.ListCards()})
}

func (s *server) cardGet(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	c := u.St.CardOf(r.PathValue("cid"))
	if c == nil {
		writeError(w, http.StatusNotFound, "卡片不存在")
		return
	}
	writeJSON(w, map[string]any{"card": c})
}

// cardSave 表单/编辑器路径：body 就是卡字段（olany 裸卡）。
func (s *server) cardSave(w http.ResponseWriter, r *http.Request) {
	var in world.Card
	if err := json.NewDecoder(r.Body).Decode(&in); err != nil {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	out, err := u.SaveCard(&in)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "card": out, "view": u.View()})
}

func (s *server) cardDelete(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	if err := u.DeleteCard(r.PathValue("cid")); err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "view": u.View()})
}

// cardImport 收 PNG 或 JSON 字节流。?dry=1 只解析返回预览，不落库。
func (s *server) cardImport(w http.ResponseWriter, r *http.Request) {
	const maxCard = 8 << 20 // PNG 卡一般 <2MB，给 8MB 余量
	raw, err := io.ReadAll(io.LimitReader(r.Body, maxCard+1))
	if err != nil {
		writeError(w, http.StatusBadRequest, "读取请求体失败: "+err.Error())
		return
	}
	if len(raw) > maxCard {
		writeError(w, http.StatusRequestEntityTooLarge, "卡片文件超过 8MB")
		return
	}
	if len(raw) == 0 {
		writeError(w, http.StatusBadRequest, "empty body")
		return
	}
	c, err := world.ParseCardInput(raw)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	if r.URL.Query().Get("dry") == "1" {
		writeJSON(w, map[string]any{"ok": true, "card": c, "dry": true})
		return
	}
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	c.ID = "" // 导入一律建成新卡
	out, err := u.SaveCard(c)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "card": out, "view": u.View()})
}

func (s *server) cardExport(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	c := u.St.CardOf(r.PathValue("cid"))
	if c == nil {
		writeError(w, http.StatusNotFound, "卡片不存在")
		return
	}
	var raw []byte
	switch strings.ToLower(r.URL.Query().Get("fmt")) {
	case "st", "v2", "json":
		raw, err = world.ExportSTV2(c)
	case "png":
		raw, err = world.ExportSTV2PNG(c)
	default:
		raw, err = world.ExportOLY(c)
	}
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	name := c.Name + "-oly.json"
	switch {
	case strings.EqualFold(r.URL.Query().Get("fmt"), "png"):
		w.Header().Set("Content-Type", "image/png")
		name = c.Name + ".chara_card_v2.png"
	case r.URL.Query().Get("fmt") != "" && r.URL.Query().Get("fmt") != "oly":
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
		name = c.Name + ".chara_card_v2.json"
	default:
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
	}
	w.Header().Set("Content-Disposition", "attachment; filename*=UTF-8''"+strings.ReplaceAll(name, " ", "_"))
	_, _ = w.Write(raw)
}

func (s *server) cardAdopt(w http.ResponseWriter, r *http.Request) {
	var req struct {
		SceneID       string `json:"sceneId"`
		GreetingIndex int    `json:"greetingIndex"`
	}
	if r.Body != nil {
		_ = json.NewDecoder(r.Body).Decode(&req) // 空 body 允许
	}
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	pid, err := u.AdoptCard(r.PathValue("cid"), req.SceneID, req.GreetingIndex)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "personaId": pid, "view": u.View()})
}

func (s *server) cardSync(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	n, err := u.SyncCard(r.PathValue("cid"))
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "synced": n, "view": u.View()})
}
