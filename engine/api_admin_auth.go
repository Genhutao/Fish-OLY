package main

// 管理台账号 API：登录/登出/会话/改密 + root 分配管理员与区域。

import (
	"net/http"
	"strings"
)

func (s *server) registerAdminAuthRoutes(mux *http.ServeMux) {
	mux.HandleFunc("POST /api/admin/login", s.adminLogin)
	mux.HandleFunc("POST /api/admin/logout", s.adminLogout)
	mux.HandleFunc("GET /api/admin/session", s.adminSession)
	mux.HandleFunc("POST /api/admin/password", s.adminPassword)
	mux.HandleFunc("GET /api/admin/admins", s.adminAdmins)
	mux.HandleFunc("GET /api/admin/users", s.adminUsersList)
	mux.HandleFunc("PUT /api/admin/users/{uid}/admin", s.adminSetUserAdmin)
}

func (s *server) adminSessionPayload(view adminView) map[string]any {
	return map[string]any{
		"ok":     true,
		"admin":  view,
		"scopes": adminScopeDefs,
		"model":  s.gen.c.EffectiveFor(""),
	}
}

func (s *server) adminLogin(w http.ResponseWriter, r *http.Request) {
	if s.auth == nil {
		writeError(w, http.StatusServiceUnavailable, "测试模式未启用账号登录")
		return
	}
	var req struct {
		Username string `json:"username"`
		Password string `json:"password"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	uid := strings.ToLower(strings.TrimSpace(req.Username))
	token, view, err := s.auth.Login(uid, req.Password)
	if err != nil {
		writeErrorCode(w, http.StatusUnauthorized, "bad_credentials", "用户名或密码错误")
		return
	}
	setAdminCookie(w, token)
	writeJSON(w, s.adminSessionPayload(view))
}

func (s *server) adminLogout(w http.ResponseWriter, r *http.Request) {
	if s.auth != nil {
		s.auth.Logout(sessionToken(r))
	}
	clearAdminCookie(w)
	writeJSON(w, map[string]any{"ok": true})
}

func (s *server) adminSession(w http.ResponseWriter, r *http.Request) {
	if s.auth == nil { // 测试/嵌入模式：当成 root 放行
		writeJSON(w, s.adminSessionPayload(adminView{UID: "admin", Role: adminRoleRoot, Scopes: []string{}}))
		return
	}
	view, ok := adminFrom(r)
	if !ok {
		writeErrorCode(w, http.StatusUnauthorized, "login_required", "请先登录管理台")
		return
	}
	writeJSON(w, s.adminSessionPayload(view))
}

func (s *server) adminPassword(w http.ResponseWriter, r *http.Request) {
	if s.auth == nil {
		writeError(w, http.StatusServiceUnavailable, "测试模式未启用账号登录")
		return
	}
	view, ok := adminFrom(r)
	if !ok {
		writeErrorCode(w, http.StatusUnauthorized, "login_required", "请先登录管理台")
		return
	}
	var req struct {
		OldPassword string `json:"oldPassword"`
		NewPassword string `json:"newPassword"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	updated, err := s.auth.ChangePassword(view.UID, req.OldPassword, req.NewPassword)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, s.adminSessionPayload(updated))
}

type adminUserListRow struct {
	ID                 string   `json:"id"`
	Tick               int      `json:"tick"`
	Day                int      `json:"day"`
	Model              string   `json:"model"`
	Admin              bool     `json:"admin"`
	Role               string   `json:"role,omitempty"`
	Scopes             []string `json:"scopes,omitempty"`
	MustChangePassword bool     `json:"mustChangePassword,omitempty"`
}

// adminUsersList 给「用户管理」页用：普通用户 + 管理员徽标。
// 不经过总览接口，所以只有 users 区域权限的管理员也能正常看列表。
func (s *server) adminUsersList(w http.ResponseWriter, r *http.Request) {
	rows := []adminUserListRow{}
	for _, uid := range s.reg.List() {
		u, err := s.sc.World(uid)
		if err != nil {
			continue
		}
		model := ""
		if u.Gen != nil {
			model = u.Gen.LabelFor(uid)
		}
		row := adminUserListRow{ID: uid, Tick: u.St.Tick, Day: u.Day(), Model: model}
		if a := s.adminInfoOf(uid); a != nil {
			row.Admin = true
			row.Role = a.Role
			row.Scopes = a.Scopes
			row.MustChangePassword = a.MustChangePassword
		}
		rows = append(rows, row)
	}
	writeJSON(w, map[string]any{"users": rows, "default": s.reg.Default()})
}

type adminAccountRow struct {
	UID                string   `json:"uid"`
	Role               string   `json:"role"`
	Scopes             []string `json:"scopes"`
	MustChangePassword bool     `json:"mustChangePassword"`
	UserExists         bool     `json:"userExists"`
}

func (s *server) adminAccounts() []adminAccountRow {
	if s.auth == nil {
		return []adminAccountRow{}
	}
	out := []adminAccountRow{}
	for _, a := range s.auth.Accounts() {
		out = append(out, adminAccountRow{
			UID: a.UID, Role: a.Role, Scopes: a.Scopes,
			MustChangePassword: a.MustChangePassword,
			UserExists:         s.reg.Has(a.UID),
		})
	}
	return out
}

func (s *server) adminAdmins(w http.ResponseWriter, r *http.Request) {
	view, _ := adminFrom(r)
	if s.auth != nil && !s.auth.IsRoot(view.UID) {
		writeErrorCode(w, http.StatusForbidden, "root_only", "只有 root 管理员能查看管理员账户")
		return
	}
	writeJSON(w, map[string]any{"admins": s.adminAccounts()})
}

func (s *server) adminSetUserAdmin(w http.ResponseWriter, r *http.Request) {
	if s.auth == nil {
		writeError(w, http.StatusServiceUnavailable, "测试模式未启用账号登录")
		return
	}
	view, _ := adminFrom(r)
	if !s.auth.IsRoot(view.UID) {
		writeErrorCode(w, http.StatusForbidden, "root_only", "只有 root 管理员能分配管理权限")
		return
	}
	uid := strings.ToLower(strings.TrimSpace(r.PathValue("uid")))
	if !s.reg.Has(uid) {
		writeError(w, http.StatusNotFound, "用户不存在（管理员必须先是一个普通用户）")
		return
	}
	var req struct {
		Role     string   `json:"role"`
		Scopes   []string `json:"scopes"`
		Password string   `json:"password"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	updated, err := s.auth.SetAdmin(uid, strings.TrimSpace(req.Role), req.Scopes, req.Password)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "admin": updated, "admins": s.adminAccounts()})
}

// canManageAccount 普通「用户管理」管理员不能改 root/其他管理员的关键配置。
func (s *server) canManageAccount(r *http.Request, uid string) bool {
	if s.auth == nil || !s.auth.IsAdmin(uid) {
		return true
	}
	view, ok := adminFrom(r)
	return ok && s.auth.IsRoot(view.UID)
}

// 给用户列表/详情补管理员徽标用。
func (s *server) adminInfoOf(uid string) *adminView {
	if s.auth == nil {
		return nil
	}
	return s.auth.Info(uid)
}
