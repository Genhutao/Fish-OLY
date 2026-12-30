package main

import (
	"bytes"
	"compress/gzip"
	"context"
	"io"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
)

func TestBackupRestore(t *testing.T) {
	h := setup(t, "", config{})
	c, u := h.register(t, "owner")
	expect(t, h.call(c, "POST", "/v1/personas", `{"name":"星野"}`, ""), 200)
	dir := t.TempDir()
	file, dest := filepath.Join(dir, "backup.db"), filepath.Join(dir, "recovered.db")
	ctx := context.Background()
	if err := backupDatabase(ctx, h.db, file); err != nil {
		t.Fatal(err)
	}
	if err := backupDatabase(ctx, h.db, file); err == nil {
		t.Fatal("overwrote existing backup")
	}
	expect(t, h.call(c, "POST", "/v1/personas", `{"name":"after"}`, ""), 200)
	if err := restoreDatabase(ctx, file, dest); err != nil {
		t.Fatal(err)
	}
	if err := restoreDatabase(ctx, file, dest); err == nil {
		t.Fatal("overwrote existing database")
	}
	recovered := setup(t, dest, config{})
	expect(t, recovered.call(c, "GET", "/v1/auth/me", "", ""), 401)
	state, err := recovered.load(ctx, u.ID)
	if err != nil || len(state.personas) != 3 {
		t.Fatalf("missing snapshot, %v", err)
	}
	if err = validateDatabase(ctx, recovered.db); err != nil {
		t.Fatal(err)
	}
}

func TestAssets(t *testing.T) {
	root := t.TempDir()
	if err := os.Mkdir(filepath.Join(root, "assets"), 0700); err != nil {
		t.Fatal(err)
	}
	data := bytes.Repeat([]byte("hello-world"), 500)
	for _, name := range []string{"index.html", "assets/index-123.js", "olyd.db"} {
		if err := os.WriteFile(filepath.Join(root, name), data, 0600); err != nil {
			t.Fatal(err)
		}
	}
	h := setup(t, "", config{WebRoot: root})
	w := h.call(nil, "GET", "/", "", "")
	expect(t, w, 200)
	if !bytes.Equal(w.Body.Bytes(), data) {
		t.Fatal("HTML mismatch")
	}
	for _, name := range []string{"/olyd.db", "/assets/", "/not-found"} {
		expect(t, h.call(nil, "GET", name, "", ""), 404)
	}
	req := httptest.NewRequest("GET", "/assets/index-123.js", nil)
	req.Header.Set("Accept-Encoding", "br, gzip")
	w = httptest.NewRecorder()
	h.h.ServeHTTP(w, req)
	expect(t, w, 200)
	if w.Header().Get("Content-Encoding") != "gzip" {
		t.Fatal("no compression")
	}
	unzipped, err := gzip.NewReader(w.Body)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := io.ReadAll(unzipped)
	if err != nil || !bytes.Equal(data, decoded) {
		t.Error("damaged script")
	}
	unzipped.Close()
	req.Header.Set("If-None-Match", w.Header().Get("ETag"))
	w = httptest.NewRecorder()
	h.h.ServeHTTP(w, req)
	expect(t, w, 304)
	if acceptsGzip("gzip;q=0.0") || acceptsGzip("br") {
		t.Error("wrong content negotiation")
	}
}

func TestBrowserBoundary(t *testing.T) {
	s := setup(t, "", config{})
	c, _ := s.register(t, "me")
	for _, tc := range []struct {
		origin, client, kind string
		want                 int
	}{
		{"https://other.example", "web", "application/json", 403},
		{"", "", "application/json", 403},
		{"", "web", "text/plain", 415},
		{"", "web", "application/json", 200},
	} {
		r := httptest.NewRequest("POST", "/v1/roam/step", bytes.NewBufferString("{}"))
		r.AddCookie(c)
		r.Header.Set("Origin", tc.origin)
		r.Header.Set("Content-Type", tc.kind)
		r.Header.Set("X-OLY-Client", tc.client)
		w := httptest.NewRecorder()
		s.h.ServeHTTP(w, r)
		expect(t, w, tc.want)
	}
}
