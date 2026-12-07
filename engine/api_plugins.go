package main

// api_plugins.go — DSH 插件管理面 API。
//
//   GET    /api/admin/plugins              插件列表 + Node/宿主状态
//   POST   /api/admin/plugins              安装/更新插件 {source, config}
//   PATCH  /api/admin/plugins/{id}         启停/改配置 {enabled?, config?, resetConfig?}
//   DELETE /api/admin/plugins/{id}         卸载插件
//   POST   /api/admin/plugins/reload       重载宿主（改完外部文件/排障用）
//
// 安装来源：npm 包名、本地目录、.tgz、link:绝对路径。插件是任意 JS，
// 等同本机权限；这些接口受管理台登录保护。

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"time"
)

func (s *server) registerPluginRoutes(mux *http.ServeMux) {
	mux.HandleFunc("GET /api/admin/plugins", s.adminPluginsList)
	mux.HandleFunc("POST /api/admin/plugins", s.adminPluginInstall)
	mux.HandleFunc("POST /api/admin/plugins/reload", s.adminPluginsReload)
	mux.HandleFunc("PATCH /api/admin/plugins/{id}", s.adminPluginUpdate)
	mux.HandleFunc("DELETE /api/admin/plugins/{id}", s.adminPluginRemove)
}

func (s *server) pluginManagerOrError(w http.ResponseWriter) *pluginManager {
	if s.plugins == nil {
		writeError(w, http.StatusServiceUnavailable, "当前进程没有接入 DSH 插件管理器")
		return nil
	}
	return s.plugins
}

func (s *server) adminPluginsList(w http.ResponseWriter, r *http.Request) {
	pm := s.pluginManagerOrError(w)
	if pm == nil {
		return
	}
	writeJSON(w, pm.List())
}

func (s *server) adminPluginInstall(w http.ResponseWriter, r *http.Request) {
	pm := s.pluginManagerOrError(w)
	if pm == nil {
		return
	}
	var req struct {
		Source string          `json:"source"`
		Config json.RawMessage `json:"config"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	cfg, err := pluginConfigOrNil(req.Config)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), pluginInstallTimeout+30*time.Second)
	defer cancel()
	view, err := pm.Install(ctx, req.Source, cfg)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "plugin": view, "list": pm.List()})
}

func (s *server) adminPluginUpdate(w http.ResponseWriter, r *http.Request) {
	pm := s.pluginManagerOrError(w)
	if pm == nil {
		return
	}
	var req struct {
		Enabled     *bool           `json:"enabled"`
		Config      json.RawMessage `json:"config"`
		ResetConfig bool            `json:"resetConfig"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	if req.Enabled == nil && req.Config == nil && !req.ResetConfig {
		writeError(w, http.StatusBadRequest, "没有要修改的字段（enabled / config / resetConfig）")
		return
	}
	cfg, err := pluginConfigOrNil(req.Config)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), pluginHostInitTimeout+10*time.Second)
	defer cancel()
	view, err := pm.Update(ctx, r.PathValue("id"), req.Enabled, cfg, req.ResetConfig)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "plugin": view, "list": pm.List()})
}

func (s *server) adminPluginRemove(w http.ResponseWriter, r *http.Request) {
	pm := s.pluginManagerOrError(w)
	if pm == nil {
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), pluginInstallTimeout+10*time.Second)
	defer cancel()
	if err := pm.Remove(ctx, r.PathValue("id")); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "list": pm.List()})
}

func (s *server) adminPluginsReload(w http.ResponseWriter, r *http.Request) {
	pm := s.pluginManagerOrError(w)
	if pm == nil {
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), pluginHostInitTimeout+10*time.Second)
	defer cancel()
	if err := pm.Reload(ctx); err != nil {
		// 宿主没起来不影响引擎；把真实错误回给管理台排障。
		writeJSONStatus(w, http.StatusBadGateway, map[string]any{
			"ok": false, "error": err.Error(), "list": pm.List(),
		})
		return
	}
	writeJSON(w, map[string]any{"ok": true, "list": pm.List()})
}

// pluginConfigOrNil 只接受 JSON 对象或 null。数组/字符串会让插件 apply 直接炸，
// 在管理面提前拦住并给出人话错误。
func pluginConfigOrNil(raw json.RawMessage) (json.RawMessage, error) {
	if len(raw) == 0 {
		return nil, nil
	}
	var v any
	if err := json.Unmarshal(raw, &v); err != nil {
		return nil, errors.New("config 不是合法 JSON")
	}
	if v == nil {
		return nil, nil
	}
	if _, ok := v.(map[string]any); !ok {
		return nil, errors.New("config 必须是 JSON 对象（或 null）")
	}
	compact, err := json.Marshal(v)
	if err != nil {
		return nil, err
	}
	return compact, nil
}
