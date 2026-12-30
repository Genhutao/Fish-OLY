package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"fmt"
	"net/http"
	"strconv"
	"strings"
	"time"
)

type publicComment struct {
	ID        string `json:"id"`
	Author    string `json:"author"`
	Content   string `json:"content"`
	CreatedAt int64  `json:"createdAt"`
	Mine      bool   `json:"mine"`
}
type publicPost struct {
	publicComment
	Tags     []string        `json:"tags"`
	Likes    int             `json:"likes"`
	Liked    bool            `json:"liked"`
	Reported bool            `json:"reported"`
	Comments []publicComment `json:"comments"`
}
type feedPage struct {
	Items      []publicPost `json:"items"`
	NextCursor string       `json:"nextCursor,omitempty"`
}
type report struct {
	ID        string `json:"id"`
	PostID    string `json:"postId"`
	Reason    string `json:"reason"`
	Content   string `json:"content"`
	Author    string `json:"author"`
	CreatedAt int64  `json:"createdAt"`
}
type publishInput struct {
	Content string   `json:"content"`
	Tags    []string `json:"tags"`
}
type likeInput struct {
	Liked *bool `json:"liked"`
}
type publicReply struct {
	Content string `json:"content"`
}
type reportInput struct {
	Reason string `json:"reason"`
}
type resolveInput struct {
	Action string `json:"action"`
}

func erasePublicData(ctx context.Context, tx *sql.Tx, uid string) error {
	for _, stmt := range []string{
		"DELETE FROM feed_reports WHERE reporter=?", "DELETE FROM feed_likes WHERE author=?",
		"DELETE FROM feed_comments WHERE author=?", "DELETE FROM feed_posts WHERE author=?",
	} {
		if _, err := tx.ExecContext(ctx, stmt, uid); err != nil {
			return err
		}
	}
	return nil
}

type feedStore interface {
	QueryContext(context.Context, string, ...any) (*sql.Rows, error)
}

// The only identity exposed on the public timeline is a display name.
// Do not join account e-mails, prompts or any other private world data.
func selectFeed(ctx context.Context, db feedStore, uid string, onlyID, before int64, tag string) (feedPage, error) {
	rows, err := db.QueryContext(ctx, `SELECT p.id,u.name,p.content,p.created_at,p.author=?1,p.tags,
   (SELECT count(*) FROM feed_likes l WHERE l.post=p.id),
   EXISTS(SELECT 1 FROM feed_likes l WHERE l.post=p.id AND l.author=?1),
   EXISTS(SELECT 1 FROM feed_reports r WHERE r.post=p.id AND r.reporter=?1 AND r.resolved_by IS NULL),
   (SELECT json_group_array(json_object('id',CAST(c.id AS TEXT),'author',cu.name,'content',c.content,
     'createdAt',c.created_at,'mine',json(CASE WHEN c.author=?1 THEN 'true' ELSE 'false' END)) ORDER BY c.id)
     FROM feed_comments c JOIN users cu ON cu.id=c.author WHERE c.post=p.id AND cu.status='active')
 FROM feed_posts p JOIN users u ON u.id=p.author
 WHERE u.status='active' AND (?2=0 OR p.id=?2) AND p.id<?3
 AND (?4='' OR EXISTS (SELECT 1 FROM json_each(p.tags) WHERE value=?4))
 ORDER BY p.id DESC LIMIT 16`, uid, onlyID, before, tag)
	out := feedPage{Items: []publicPost{}}
	if err != nil {
		return out, err
	}
	defer rows.Close()
	for rows.Next() {
		if len(out.Items) == 15 {
			out.NextCursor = out.Items[len(out.Items)-1].ID
			break
		}
		var p publicPost
		var tags, comments []byte
		if err = rows.Scan(&p.ID, &p.Author, &p.Content, &p.CreatedAt, &p.Mine, &tags, &p.Likes, &p.Liked, &p.Reported, &comments); err != nil {
			return out, err
		}
		if err = json.Unmarshal(tags, &p.Tags); err != nil {
			return out, err
		}
		if err = json.Unmarshal(comments, &p.Comments); err != nil {
			return out, err
		}
		out.Items = append(out.Items, p)
	}
	return out, rows.Err()
}

func positiveID(v string) (int64, error) {
	n, err := strconv.ParseInt(v, 10, 64)
	if err != nil || n <= 0 {
		return 0, invalid
	}
	return n, nil
}

func (s *server) feedRoutes(m *http.ServeMux) {
	route(m, "GET /v1/feed", func(w http.ResponseWriter, r *http.Request) (any, error) {
		if s.config.DisableFeed {
			return nil, fail(403, "feed_closed", "此服务器暂未开放社区广场")
		}
		q := r.URL.Query()
		tag := q.Get("tag")
		if !fits(tag, 24) {
			return nil, invalid
		}
		var cursor int64 = 1<<63 - 1
		if v := q.Get("cursor"); v != "" {
			var err error
			cursor, err = positiveID(v)
			if err != nil {
				return nil, err
			}
		}
		return selectFeed(r.Context(), s.db, actor(r).ID, 0, cursor, tag)
	})
	route(m, "POST /v1/feed", s.editFeed("post"))
	route(m, "DELETE /v1/feed/{id}", s.editFeed("delete"))
	route(m, "PUT /v1/feed/{id}/like", s.editFeed("like"))
	route(m, "POST /v1/feed/{id}/comments", s.editFeed("comment"))
	route(m, "DELETE /v1/feed/{id}/comments/{comment}", s.editFeed("remove-comment"))
	route(m, "POST /v1/feed/{id}/report", s.editFeed("report"))
	route(m, "GET /v1/admin/reports", s.openReports)
	route(m, "POST /v1/admin/reports/{id}/resolve", s.resolveReport)
}

func (s *server) editFeed(action string) apiHandler {
	return func(w http.ResponseWriter, r *http.Request) (any, error) {
		ctx := r.Context()
		u := actor(r)
		if s.config.DisableFeed && action != "delete" && action != "remove-comment" {
			return nil, fail(403, "feed_closed", "此服务器暂未开放社区广场")
		}
		limit := 30
		if action == "post" || action == "report" {
			limit = 5
		}
		if !s.rates.allow("feed/"+action+"/"+u.ID, limit, time.Minute) {
			return nil, tooFast
		}
		var id int64
		var err error
		if action != "post" {
			id, err = positiveID(r.PathValue("id"))
			if err != nil {
				return nil, err
			}
		}
		// Buffer before starting the transaction. A slow HTTP upload must never
		// hold up the SQLite writer.
		body, err := readFeedBody(r, action)
		if err != nil {
			return nil, err
		}
		tx, err := s.db.BeginTx(ctx, nil)
		if err != nil {
			return nil, err
		}
		defer tx.Rollback()
		if err = stillActive(ctx, tx, u); err != nil {
			return nil, err
		}
		var owner string
		if id != 0 {
			err = tx.QueryRowContext(ctx, "SELECT p.author FROM feed_posts p JOIN users u ON p.author=u.id WHERE p.id=? AND (u.status='active' OR p.author=?)", id, u.ID).Scan(&owner)
			if err != nil {
				return nil, err
			}
		}
		var resp any = true
		switch action {
		case "post":
			p := body.(publishInput)
			if p.Tags == nil {
				p.Tags = []string{}
			}
			tags, _ := json.Marshal(p.Tags)
			err = tx.QueryRowContext(ctx, "INSERT INTO feed_posts(author,content,tags,created_at) VALUES(?,?,?,unixepoch()) RETURNING id", u.ID, strings.TrimSpace(p.Content), string(tags)).Scan(&id)
		case "delete":
			if owner != u.ID {
				return nil, forbidden
			}
			_, err = tx.ExecContext(ctx, "DELETE FROM feed_posts WHERE id=? AND author=?", id, u.ID)
		case "like":
			if *body.(likeInput).Liked {
				_, err = tx.ExecContext(ctx, "INSERT OR IGNORE INTO feed_likes(post,author) VALUES(?,?)", id, u.ID)
			} else {
				_, err = tx.ExecContext(ctx, "DELETE FROM feed_likes WHERE post=? AND author=?", id, u.ID)
			}
		case "comment":
			var count int
			if err = tx.QueryRowContext(ctx, "SELECT count(*) FROM feed_comments WHERE post=?", id).Scan(&count); err != nil {
				return nil, err
			}
			if count >= 50 {
				return nil, fail(409, "comments_limit", "这条动态的评论区已满")
			}
			_, err = tx.ExecContext(ctx, "INSERT INTO feed_comments(post,author,content,created_at) VALUES(?,?,?,unixepoch())", id, u.ID, strings.TrimSpace(body.(publicReply).Content))
		case "remove-comment":
			commentID, e := positiveID(r.PathValue("comment"))
			if e != nil {
				return nil, e
			}
			res, e := tx.ExecContext(ctx, "DELETE FROM feed_comments WHERE id=? AND post=? AND (author=? OR ?=?)", commentID, id, u.ID, owner, u.ID)
			if e != nil {
				return nil, e
			}
			if n, _ := res.RowsAffected(); n != 1 {
				return nil, missing
			}
		case "report":
			if owner == u.ID {
				return nil, invalid
			}
			_, err = tx.ExecContext(ctx, "INSERT INTO feed_reports(post,reporter,reason,created_at) VALUES(?,?,?,unixepoch()) ON CONFLICT(post,reporter) DO UPDATE SET reason=excluded.reason,created_at=excluded.created_at,resolved_by=NULL WHERE feed_reports.resolved_by IS NOT NULL", id, u.ID, body.(reportInput).Reason)
		default:
			return nil, invalid
		}
		if err != nil {
			return nil, err
		}
		if action == "post" || action == "comment" || action == "like" {
			data, e := selectFeed(ctx, tx, u.ID, id, 1<<63-1, "")
			if e != nil {
				return nil, e
			}
			if len(data.Items) == 0 {
				return nil, missing
			}
			resp = data.Items[0]
		}
		if err = tx.Commit(); err != nil {
			return nil, err
		}
		audience := ""
		if action == "report" {
			audience = u.ID
		}
		s.events.notify(audience, "feed", 0)
		return resp, nil
	}
}

func readFeedBody(r *http.Request, action string) (any, error) {
	switch action {
	case "post":
		p, e := read[publishInput](r)
		if e != nil || !hasText(p.Content, 4000) || !tagsOK(p.Tags) {
			return nil, invalid
		}
		return p, nil
	case "like":
		p, e := read[likeInput](r)
		if e != nil || p.Liked == nil {
			return nil, invalid
		}
		return p, nil
	case "comment":
		p, e := read[publicReply](r)
		if e != nil || !hasText(p.Content, 1000) {
			return nil, invalid
		}
		return p, nil
	case "report":
		p, e := read[reportInput](r)
		if e != nil || !hasText(p.Reason, 500) {
			return nil, invalid
		}
		return p, nil
	}
	return nil, nil
}

func (s *server) openReports(w http.ResponseWriter, r *http.Request) (any, error) {
	rows, err := s.db.QueryContext(r.Context(), `SELECT f.id,p.id,f.reason,p.content,u.name,f.created_at
  FROM feed_reports f JOIN feed_posts p ON p.id=f.post JOIN users u ON p.author=u.id WHERE f.resolved_by IS NULL ORDER BY f.id LIMIT 50`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	list := []report{}
	for rows.Next() {
		var v report
		if err = rows.Scan(&v.ID, &v.PostID, &v.Reason, &v.Content, &v.Author, &v.CreatedAt); err != nil {
			return nil, err
		}
		list = append(list, v)
	}
	return list, rows.Err()
}
func (s *server) resolveReport(w http.ResponseWriter, r *http.Request) (any, error) {
	p, err := read[resolveInput](r)
	if err != nil || !(p.Action == "dismiss" || p.Action == "remove") {
		return nil, invalid
	}
	ctx := r.Context()
	id, err := positiveID(r.PathValue("id"))
	if err != nil {
		return nil, err
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	u := actor(r)
	if err = stillActive(ctx, tx, u); err != nil {
		return nil, err
	}
	var post int64
	if err = tx.QueryRowContext(ctx, "UPDATE feed_reports SET resolved_by=? WHERE id=? AND resolved_by IS NULL RETURNING post", u.ID, id).Scan(&post); err != nil {
		return nil, err
	}
	if p.Action == "remove" {
		if _, err = tx.ExecContext(ctx, "DELETE FROM feed_posts WHERE id=?", post); err != nil {
			return nil, err
		}
	}
	if err = writeAudit(ctx, tx, u.ID, "report."+p.Action, fmt.Sprintf("post/%d", post)); err != nil {
		return nil, err
	}
	if err = tx.Commit(); err != nil {
		return nil, err
	}
	s.events.notify("", "feed", 0)
	return true, nil
}
