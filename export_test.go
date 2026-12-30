package main

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"runtime"
	"strconv"
	"strings"
	"testing"
	"time"
)

type exportRecorder struct {
	*httptest.ResponseRecorder
	beforeWrite func()
	writeErr    error
	deadlines   []time.Time
	writes      int
}

func (w *exportRecorder) SetWriteDeadline(d time.Time) error {
	w.deadlines = append(w.deadlines, d)
	return nil
}

func (w *exportRecorder) Write(p []byte) (int, error) {
	w.writes++
	if w.writes == 1 && w.beforeWrite != nil {
		w.beforeWrite()
	}
	if w.writeErr != nil {
		return 0, w.writeErr
	}
	return w.ResponseRecorder.Write(p)
}

func isolateExportFiles(t *testing.T) func() {
	t.Helper()
	dir := t.TempDir()
	for _, variable := range []string{"TMPDIR", "TMP", "TEMP"} {
		t.Setenv(variable, dir)
	}
	return func() {
		t.Helper()
		files, err := os.ReadDir(dir)
		if err != nil {
			t.Fatal(err)
		}
		for _, f := range files {
			if strings.HasPrefix(f.Name(), "oly-export-") {
				t.Errorf("temporary export remains after request: %s", f.Name())
			}
		}
	}
}

func TestExportFilePrivateAndDeleteOnClose(t *testing.T) {
	clean := isolateExportFiles(t)
	f, err := newExportFile()
	if err != nil {
		t.Fatal(err)
	}
	defer clean()
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		t.Fatal(err)
	}
	if runtime.GOOS != "windows" && info.Mode().Perm()&0077 != 0 {
		t.Fatalf("unexpected export permissions: %v", info.Mode())
	}
	if leaked, err := os.Open(f.Name()); err == nil {
		leaked.Close()
		t.Fatal("temporary export could be reopened by path")
	}
}

func TestExportPagesAndUnlocksBeforeDownload(t *testing.T) {
	h := setup(t, ":memory:", config{Key: "server-key-never-in-export"})
	c, u := h.register(t, "archive")
	clean := isolateExportFiles(t)
	// Deliberately use a stale embedded sequence. Pagination must use SQLite's
	// row id, even if an older record carries a different sequence in its JSON.
	for _, q := range []string{
		`DELETE FROM messages WHERE user_id=?`, // Remove the welcome messages.
		`WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<201)
		 INSERT INTO messages(seq,user_id,conversation_id,message_id,body)
		 SELECT i,?,'chat',i,json_object('id',CAST(i AS TEXT),'seq',-1,'content',hex(zeroblob(220))) FROM n`,
		`INSERT INTO feed_posts(author,content,tags,created_at)
		 SELECT ?,'帖子','["标签"]',seq FROM messages ORDER BY seq`,
		`INSERT INTO feed_comments(post,author,content,created_at)
		 SELECT id,?,'评论',created_at FROM feed_posts ORDER BY id`,
		`INSERT INTO feed_likes(post,author) SELECT id,? FROM feed_posts`,
	} {
		if _, err := h.db.Exec(q, u.ID); err != nil {
			t.Fatal(err)
		}
	}

	w := &exportRecorder{ResponseRecorder: httptest.NewRecorder()}
	w.beforeWrite = func() {
		// The first byte may block indefinitely at the network layer. Both
		// the account and the single SQL connection must already be free.
		ctx, cancel := context.WithTimeout(t.Context(), 2*time.Second)
		defer cancel()
		unlock, err := h.locks.lock(ctx, u.ID, false)
		if err != nil {
			t.Fatalf("download retained the account lock: %v", err)
		}
		defer unlock()
		if _, err = h.db.ExecContext(ctx, "DELETE FROM messages WHERE user_id=?", u.ID); err != nil {
			t.Fatalf("download retained the SQL connection: %v", err)
		}
	}
	r := httptest.NewRequest("GET", "/v1/auth/export", nil)
	r.AddCookie(c)
	h.h.ServeHTTP(w, r)
	clean()
	data := expect(t, w.ResponseRecorder, http.StatusOK)
	if w.Header().Get("Content-Disposition") != `attachment; filename="oly-export.json"` ||
		w.Header().Get("Content-Length") != strconv.Itoa(len(data)) ||
		w.Header().Get("Content-Type") != "application/json" ||
		strings.Contains(data, "server-key-never-in-export") {
		t.Fatal("invalid download headers or private configuration in export")
	}
	if w.writes < 2 || len(w.deadlines) != w.writes+1 || !w.deadlines[len(w.deadlines)-1].IsZero() {
		t.Fatalf("expected bounded writes and deadline reset, got %d writes and %v", w.writes, w.deadlines)
	}
	for _, d := range w.deadlines[:w.writes] {
		if d.IsZero() || d.After(time.Now().Add(time.Minute)) {
			t.Fatalf("missing or unbounded write deadline: %v", d)
		}
	}
	var result struct {
		Version    int
		Account    account
		World      snapshot
		History    []ChatMessage
		PublicData struct {
			Posts        []struct{ ID string }
			Comments     []struct{ PostID string }
			LikedPostIDs []string
		}
	}
	if err := json.Unmarshal([]byte(data), &result); err != nil {
		t.Fatal(err)
	}
	public := result.PublicData
	if result.Version != 1 || result.Account.ID != u.ID || result.World.Personas == nil ||
		len(result.History) != 201 || len(public.Posts) != 201 || len(public.Comments) != 201 || len(public.LikedPostIDs) != 201 {
		t.Fatal("incomplete archive")
	}
	for i, msg := range result.History {
		id := strconv.Itoa(i + 1)
		if msg.ID != id || msg.Seq != int64(i+1) || public.Posts[i].ID != id ||
			public.Comments[i].PostID != id || public.LikedPostIDs[i] != id {
			t.Fatalf("archive skipped, duplicated or reordered row %d", i+1)
		}
	}
}

type failedExportDisk struct{ err error }

func (d failedExportDisk) Write([]byte) (int, error) { return 0, d.err }

func TestExportRejectsIncompleteSnapshot(t *testing.T) {
	h := setup(t, ":memory:", config{})
	c, u := h.register(t, "incomplete")
	clean := isolateExportFiles(t)
	full := errors.New("disk full")
	if err := h.writeExport(t.Context(), u, failedExportDisk{full}); !errors.Is(err, full) {
		t.Fatalf("discarded file write failure: %v", err)
	}
	_, err := h.db.Exec(`WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<101)
		INSERT INTO messages(user_id,conversation_id,message_id,body)
		SELECT ?,'chat',i,CASE WHEN i=101 THEN '{"content":99}' ELSE '{"content":"private history"}' END FROM n`, u.ID)
	if err != nil {
		t.Fatal(err)
	}
	w := h.call(c, "GET", "/v1/auth/export", "", "")
	clean()
	data := expect(t, w, http.StatusInternalServerError)
	if !json.Valid([]byte(data)) || strings.Contains(data, "private history") ||
		w.Header().Get("Content-Disposition") != "" || w.Header().Get("Content-Length") != "" {
		t.Fatal("partial archive or download headers sent after failed second page")
	}
	unlock, err := h.locks.lock(t.Context(), u.ID, false)
	if err != nil {
		t.Fatalf("failed export retained lock: %v", err)
	}
	unlock()
}

func TestExportHeadAndInterruptedDownload(t *testing.T) {
	h := setup(t, ":memory:", config{})
	c, _ := h.register(t, "interrupted")
	clean := isolateExportFiles(t)
	head := h.call(c, "HEAD", "/v1/auth/export", "", "")
	expect(t, head, http.StatusOK)
	if n, err := strconv.Atoi(head.Header().Get("Content-Length")); err != nil || n <= 0 || head.Body.Len() != 0 {
		t.Fatal("HEAD must describe the file without sending it")
	}
	clean()
	r := httptest.NewRequest("GET", "/v1/auth/export", nil)
	r.AddCookie(c)
	w := &exportRecorder{ResponseRecorder: httptest.NewRecorder(), writeErr: io.ErrClosedPipe}
	func() {
		defer func() {
			if got := recover(); got != http.ErrAbortHandler {
				t.Fatalf("expected net/http to abort the stream, got %v", got)
			}
		}()
		h.h.ServeHTTP(w, r)
	}()
	clean()
	if w.writes != 1 || w.Body.Len() != 0 || len(w.deadlines) != 2 || !w.deadlines[1].IsZero() {
		t.Fatal("continued sending data or retained a deadline after client disconnect")
	}
}
