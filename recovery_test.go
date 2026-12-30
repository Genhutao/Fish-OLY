package main

import (
	"context"
	"fmt"
	"net/http"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

const issuePayload = `{"password":"` + testPass + `"}`
const recoveryPath = "/v1/auth/recovery"

func issueCode(t *testing.T, h *harness, c *http.Cookie) string {
	t.Helper()
	response := h.call(c, "POST", recoveryPath, issuePayload, "")
	code := as[recoveryCode](t, response)
	if len(code.Code) != 39 || code.CreatedAt <= 0 || response.Header().Get("Cache-Control") != "no-store" {
		t.Fatal("invalid recovery response")
	}
	return code.Code
}
func resetBody(email, code, next string) string {
	return fmt.Sprintf(`{"email":%q,"code":%q,"next":%q}`, email, code, next)
}

func TestRecoveryCodeLifecycle(t *testing.T) {
	h := setup(t, "", config{})
	u, a := h.register(t, "first")
	v, b := h.register(t, "second")
	expect(t, h.call(nil, "POST", recoveryPath, issuePayload, ""), 401)
	expect(t, h.call(u, "POST", recoveryPath, `{"password":"wrong"}`, ""), 403)
	info := func(c *http.Cookie) recoveryInfo { return as[recoveryInfo](t, h.call(c, "GET", recoveryPath, "", "")) }
	if info(u).Active {
		t.Fatal("new account has a recovery code")
	}
	old := issueCode(t, h, u)
	fresh := issueCode(t, h, u)
	if fresh == old || !info(u).Active || info(v).Active {
		t.Fatal("recovery code isolation")
	}
	var hash []byte
	if err := h.db.QueryRow("SELECT digest FROM recovery_codes WHERE user_id=?", a.ID).Scan(&hash); err != nil || len(hash) != 32 || string(hash) == strings.ReplaceAll(fresh, "-", "") {
		t.Fatal("missing recovery digest")
	}
	for _, path := range []string{recoveryPath, "/v1/auth/export"} {
		raw := expect(t, h.call(u, "GET", path, "", ""), 200)
		if strings.Contains(raw, fresh) || strings.Contains(raw, old) || strings.Contains(raw, "digest") {
			t.Fatalf("secret in %s", path)
		}
	}
	next := "New-account-pass-01"
	reset := func(email, code, password string, status int) {
		t.Helper()
		expect(t, h.call(nil, "POST", "/v1/auth/reset", resetBody(email, code, password), ""), status)
	}
	reset(a.Email, old, next, 422)
	reset(b.Email, fresh, next, 422)
	reset(a.Email, fresh, "123", 422)
	expect(t, h.call(u, "DELETE", recoveryPath, issuePayload, ""), 200)
	reset(a.Email, fresh, next, 422)
	code := issueCode(t, h, u)
	login := func(password string, code int) *http.Cookie {
		result := h.call(nil, "POST", "/v1/auth/login", fmt.Sprintf(`{"email":%q,"password":%q}`, a.Email, password), "")
		expect(t, result, code)
		if code != 200 {
			return nil
		}
		return result.Result().Cookies()[0]
	}
	other := login(testPass, 200)
	reset(strings.ToUpper(a.Email), strings.ToLower(strings.ReplaceAll(code, "-", " ")), next, 200)
	reset(a.Email, code, "Should-not-work", 422)
	for _, c := range []*http.Cookie{u, other} {
		expect(t, h.call(c, "GET", "/v1/auth/me", "", ""), 401)
	}
	expect(t, h.call(v, "GET", "/v1/auth/me", "", ""), 200)
	login(testPass, 401)
	if info(login(next, 200)).Active {
		t.Fatal("reusable recovery code")
	}
}

func TestRecoverySingleUseConcurrent(t *testing.T) {
	h := setup(t, "", config{})
	c, a := h.register(t, "parallel")
	body := resetBody(a.Email, issueCode(t, h, c), "one-time-password")
	codes := make(chan int, 2)
	for range 2 {
		go func() { codes <- h.call(nil, "POST", "/v1/auth/reset", body, "").Code }()
	}
	got := []int{<-codes, <-codes}
	slices.Sort(got)
	if !slices.Equal(got, []int{200, 422}) {
		t.Fatal(got)
	}
}

func TestRecoveryRevokedOnRestoreAndRoleChange(t *testing.T) {
	h := setup(t, "", config{})
	c, a := h.register(t, "revoked")
	code := issueCode(t, h, c)
	ctx := context.Background()
	dir := t.TempDir()
	backup, restored := filepath.Join(dir, "save.db"), filepath.Join(dir, "restore.db")
	if err := backupDatabase(ctx, h.db, backup); err != nil {
		t.Fatal(err)
	}
	if err := restoreDatabase(ctx, backup, restored); err != nil {
		t.Fatal(err)
	}
	check := func(h *harness) {
		expect(t, h.call(nil, "POST", "/v1/auth/reset", resetBody(a.Email, code, "unwanted-reset"), ""), 422)
	}
	check(setup(t, restored, config{}))
	if err := changeAdmin(ctx, h.db, a.Email, true); err != nil {
		t.Fatal(err)
	}
	check(h)
}

func TestRecoveryRevokedOnPasswordChange(t *testing.T) {
	h := setup(t, "", config{})
	c, a := h.register(t, "changed")
	code := issueCode(t, h, c)
	expect(t, h.call(c, "POST", "/v1/auth/password", fmt.Sprintf(`{"password":%q,"next":"New-test-pass-456"}`, testPass), ""), 200)
	expect(t, h.call(nil, "POST", "/v1/auth/reset", resetBody(a.Email, code, "unwanted-reset"), ""), 422)
}
