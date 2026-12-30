package main

import (
	"context"
	"database/sql"
	"net/http"
	"strings"
)

type adminUser struct {
	account
	Status  string `json:"status"`
	Created int64  `json:"createdAt"`
	Last    int64  `json:"lastSeen"`
}
type auditEntry struct {
	ID      int64  `json:"id"`
	Actor   string `json:"actor"`
	Action  string `json:"action"`
	Target  string `json:"target"`
	Created int64  `json:"createdAt"`
}
type activity struct {
	Accounts  int `json:"accounts"`
	Active    int `json:"active"`
	Suspended int `json:"suspended"`
	Sessions  int `json:"sessions"`
}
type notice struct {
	ID      int64  `json:"id"`
	Title   string `json:"title"`
	Content string `json:"content"`
	Created int64  `json:"createdAt"`
}

func (s *server) adminRoutes(m *http.ServeMux) {
	route(m, "GET /v1/admin/overview", func(w http.ResponseWriter, r *http.Request) (any, error) {
		var a activity
		err := s.db.QueryRowContext(r.Context(), `SELECT count(*),count(*) FILTER(WHERE last_seen>=unixepoch()-86400 AND status='active'),
       count(*) FILTER(WHERE status='suspended'),(SELECT count(*) FROM sessions WHERE expires_at>unixepoch())
       FROM users WHERE status!='deleted'`).Scan(&a.Accounts, &a.Active, &a.Suspended, &a.Sessions)
		return a, err
	})
	route(m, "GET /v1/admin/users", func(w http.ResponseWriter, r *http.Request) (any, error) {
		q := strings.TrimSpace(r.URL.Query().Get("q"))
		offset, err := intParam(r, "offset", 0, 0, 10000000)
		if err != nil || !fits(q, 254) {
			return nil, invalid
		}
		rows, err := s.db.QueryContext(r.Context(), `SELECT id,email,name,admin,status,created_at,last_seen FROM users
      WHERE status!='deleted' AND (instr(email,lower(?))>0 OR instr(lower(name),lower(?))>0 OR id=?)
      ORDER BY created_at DESC,id LIMIT 50 OFFSET ?`, q, q, q, offset)
		if err != nil {
			return nil, err
		}
		defer rows.Close()
		out := []adminUser{}
		for rows.Next() {
			var u adminUser
			if err = rows.Scan(&u.ID, &u.Email, &u.Name, &u.Admin, &u.Status, &u.Created, &u.Last); err != nil {
				return nil, err
			}
			out = append(out, u)
		}
		return out, rows.Err()
	})
	route(m, "PATCH /v1/admin/users/{id}", func(w http.ResponseWriter, r *http.Request) (any, error) {
		p, err := read[struct{ Status string }](r)
		if err != nil || !(p.Status == "active" || p.Status == "suspended") {
			return nil, invalid
		}
		ctx := r.Context()
		id := r.PathValue("id")
		if id == actor(r).ID {
			return nil, forbidden
		}
		tx, err := s.db.BeginTx(ctx, nil)
		if err != nil {
			return nil, err
		}
		defer tx.Rollback()
		res, err := tx.ExecContext(ctx, "UPDATE users SET status=? WHERE id=? AND status!='deleted' AND admin=0", p.Status, id)
		if err != nil {
			return nil, err
		}
		if n, _ := res.RowsAffected(); n != 1 {
			return nil, missing
		}
		if p.Status == "suspended" {
			if _, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id=?", id); err != nil {
				return nil, err
			}
		}
		if err = writeAudit(ctx, tx, actor(r).ID, "status."+p.Status, id); err != nil {
			return nil, err
		}
		if err = tx.Commit(); err != nil {
			return nil, err
		}
		s.events.notify(id, "sessions", 0)
		s.events.notify("", "feed", 0)
		return true, nil
	})
	route(m, "GET /v1/admin/audit", func(w http.ResponseWriter, r *http.Request) (any, error) {
		rows, err := s.db.QueryContext(r.Context(), "SELECT id,actor,action,target,created_at FROM audit ORDER BY id DESC LIMIT 100")
		if err != nil {
			return nil, err
		}
		defer rows.Close()
		out := []auditEntry{}
		for rows.Next() {
			var a auditEntry
			if err = rows.Scan(&a.ID, &a.Actor, &a.Action, &a.Target, &a.Created); err != nil {
				return nil, err
			}
			out = append(out, a)
		}
		return out, rows.Err()
	})
	route(m, "GET /v1/announcements", func(w http.ResponseWriter, r *http.Request) (any, error) {
		rows, err := s.db.QueryContext(r.Context(), "SELECT id,title,content,created_at FROM announcements WHERE withdrawn_at IS NULL ORDER BY id DESC LIMIT 30")
		if err != nil {
			return nil, err
		}
		defer rows.Close()
		out := []notice{}
		for rows.Next() {
			var a notice
			if err = rows.Scan(&a.ID, &a.Title, &a.Content, &a.Created); err != nil {
				return nil, err
			}
			out = append(out, a)
		}
		return out, rows.Err()
	})
	route(m, "POST /v1/admin/announcements", s.announcement(false))
	route(m, "DELETE /v1/admin/announcements/{id}", s.announcement(true))
	m.HandleFunc("GET /v1/auth/export", s.export)
}

func (s *server) announcement(remove bool) apiHandler {
	return func(w http.ResponseWriter, r *http.Request) (any, error) {
		var n notice
		if !remove {
			p, err := read[struct{ Title, Content string }](r)
			if err != nil || !hasText(p.Title, 80) || !hasText(p.Content, 2000) {
				return nil, invalid
			}
			n.Title, n.Content = p.Title, p.Content
		}
		ctx := r.Context()
		u := actor(r)
		tx, err := s.db.BeginTx(ctx, nil)
		if err != nil {
			return nil, err
		}
		defer tx.Rollback()
		action := "announcement.publish"
		target := r.PathValue("id")
		if remove {
			res, err := tx.ExecContext(ctx, "UPDATE announcements SET withdrawn_at=unixepoch() WHERE id=? AND withdrawn_at IS NULL", target)
			if err != nil {
				return nil, err
			}
			if count, _ := res.RowsAffected(); count != 1 {
				return nil, missing
			}
			action = "announcement.withdraw"
		} else {
			if err = tx.QueryRowContext(ctx, "INSERT INTO announcements(title,content,published_by,created_at) VALUES(?,?,?,unixepoch()) RETURNING id", n.Title, n.Content, u.ID).Scan(&target); err != nil {
				return nil, err
			}
		}
		if err = writeAudit(ctx, tx, u.ID, action, target); err != nil {
			return nil, err
		}
		if err = tx.Commit(); err != nil {
			return nil, err
		}
		s.events.notify("", "announcements", 0)
		return true, nil
	}
}

func changeAdmin(ctx context.Context, db *sql.DB, email string, admin bool) error {
	tx, err := db.BeginTx(ctx, nil)
	if err != nil {
		return err
	}
	defer tx.Rollback()
	var id string
	if err = tx.QueryRowContext(ctx, "UPDATE users SET admin=? WHERE email=? AND status='active' RETURNING id", admin, strings.ToLower(strings.TrimSpace(email))).Scan(&id); err != nil {
		return err
	}
	if _, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id=?", id); err != nil {
		return err
	}
	action := "admin.revoke"
	if admin {
		action = "admin.grant"
	}
	if err = writeAudit(ctx, tx, "console", action, id); err != nil {
		return err
	}
	return tx.Commit()
}
