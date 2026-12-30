package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net/http"
	"strconv"
	"time"
)

const exportBatchSize = 100

func (s *server) export(w http.ResponseWriter, r *http.Request) {
	u := actor(r)
	if !s.rates.allow("export/"+u.ID, 3, time.Minute) {
		reject(w, tooFast)
		return
	}

	file, err := newExportFile()
	if err != nil {
		reject(w, err)
		return
	}
	defer func() {
		if err := file.Close(); err != nil {
			log.Printf("close account export: %v", err)
		}
	}()

	ctx, cancel := context.WithTimeout(r.Context(), 90*time.Second)
	defer cancel()
	if err = s.writeExport(ctx, u, file); err != nil {
		reject(w, err)
		return
	}
	// Check deferred disk errors before committing the download headers.
	if err = file.Sync(); err != nil {
		reject(w, err)
		return
	}
	info, err := file.Stat()
	if err != nil {
		reject(w, err)
		return
	}
	// A session can be revoked while a large archive is being prepared.
	current, err := s.authenticate(r.WithContext(ctx))
	if err != nil {
		reject(w, err)
		return
	}
	if current.ID != u.ID || current.Session != u.Session {
		reject(w, unauthorized)
		return
	}
	cancel()
	sendExport(w, r, file, info.Size())
}

// Hold the account lock only while assembling the snapshot. Each query
// releases the sole SQLite connection before any file or network writes.
func (s *server) writeExport(ctx context.Context, u account, dst io.Writer) error {
	unlock, err := s.locks.lock(ctx, u.ID, false)
	if err != nil {
		return err
	}
	defer unlock()
	state, err := s.load(ctx, u.ID)
	if err != nil {
		return err
	}

	// bufio.Writer retains the first write error, including errors writing
	// delimiters. Both the encoder and the final Flush report that error.
	buf := bufio.NewWriterSize(dst, 64<<10)
	enc := json.NewEncoder(buf)
	buf.WriteString(`{"version":1,"account":`)
	if err = enc.Encode(u); err != nil {
		return err
	}
	buf.WriteString(`,"world":`)
	if err = enc.Encode(state.snapshot()); err != nil {
		return err
	}
	for _, section := range []struct{ name, query string }{
		{"history", `SELECT seq,body FROM messages
		 WHERE user_id=? AND seq>? ORDER BY seq LIMIT ?`},
		{"posts", `SELECT id,json_object('id',CAST(id AS TEXT),'content',content,'tags',json(tags),'createdAt',created_at)
		 FROM feed_posts WHERE author=? AND id>? ORDER BY id LIMIT ?`},
		{"comments", `SELECT id,json_object('id',CAST(id AS TEXT),'postId',CAST(post AS TEXT),'content',content,'createdAt',created_at)
		 FROM feed_comments WHERE author=? AND id>? ORDER BY id LIMIT ?`},
		{"likedPostIds", `SELECT post,json_quote(CAST(post AS TEXT))
		 FROM feed_likes WHERE author=? AND post>? ORDER BY post LIMIT ?`},
	} {
		if section.name == "posts" {
			buf.WriteString(`,"publicData":{`)
		} else {
			buf.WriteByte(',')
		}
		buf.WriteString(`"` + section.name + `":[`)
		var cursor int64
		for {
			batch, err := s.exportBatch(ctx, section.query, u.ID, cursor)
			if err != nil {
				return err
			}
			for _, item := range batch {
				if cursor != 0 {
					buf.WriteByte(',')
				}
				if section.name == "history" {
					var msg ChatMessage
					if err := json.Unmarshal(item.body, &msg); err != nil {
						return err
					}
					msg.Seq = item.id
					err = enc.Encode(msg)
				} else {
					err = enc.Encode(item.body)
				}
				if err != nil {
					return err
				}
				cursor = item.id
			}
			if len(batch) < exportBatchSize {
				break
			}
		}
		buf.WriteByte(']')
	}
	buf.WriteString("}}")
	if err = ctx.Err(); err != nil {
		return err
	}
	return buf.Flush()
}

type exportRow struct {
	id   int64
	body json.RawMessage
}

func (s *server) exportBatch(ctx context.Context, query, uid string, last int64) ([]exportRow, error) {
	rows, err := s.db.QueryContext(ctx, query, uid, last, exportBatchSize)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	page := make([]exportRow, 0, exportBatchSize)
	for rows.Next() {
		var id int64
		var raw []byte
		if err := rows.Scan(&id, &raw); err != nil {
			return nil, err
		}
		page = append(page, exportRow{id, raw})
	}
	return page, rows.Err()
}

// Keep memory bounded for large histories. A stalled client can retain its
// temporary file for at most one write deadline, and never a SQL connection.
func sendExport(w http.ResponseWriter, r *http.Request, file io.ReaderAt, size int64) {
	rc := http.NewResponseController(w)
	defer rc.SetWriteDeadline(time.Time{})
	buf := make([]byte, 64<<10)
	for offset := int64(0); offset < size; {
		chunk := buf[:min(int64(len(buf)), size-offset)]
		_, err := file.ReadAt(chunk, offset)
		if err == nil {
			err = r.Context().Err()
		}
		if err == nil {
			err = rc.SetWriteDeadline(time.Now().Add(30 * time.Second))
			if errors.Is(err, http.ErrNotSupported) {
				err = nil // e.g. httptest.ResponseRecorder
			}
		}
		if err != nil {
			if offset == 0 {
				reject(w, err)
				return
			}
			panic(http.ErrAbortHandler)
		}
		if offset == 0 {
			w.Header().Set("Content-Disposition", `attachment; filename="oly-export.json"`)
			w.Header().Set("Content-Type", "application/json")
			w.Header().Set("Content-Length", strconv.FormatInt(size, 10))
			if r.Method == http.MethodHead {
				w.WriteHeader(http.StatusOK)
				return
			}
		}
		if n, err := w.Write(chunk); err != nil || n != len(chunk) {
			// net/http aborts the stream. Never append an error body to JSON.
			panic(http.ErrAbortHandler)
		}
		offset += int64(len(chunk))
	}
	if err := rc.Flush(); err != nil && !errors.Is(err, http.ErrNotSupported) {
		panic(http.ErrAbortHandler)
	}
}
