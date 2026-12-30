package main

import (
	"context"
	"encoding/json"
	"net/http"
	"strings"
	"time"
	"unicode/utf8"
)

type messageSearch struct {
	Query     string `json:"query"`
	BeforeSeq int64  `json:"beforeSeq,omitempty"`
	Limit     int    `json:"limit,omitempty"`
}

// Keep private search terms out of URLs and proxy access logs. All queries are
// scoped to one authenticated account and one existing conversation.
func (s *server) searchMessages(w http.ResponseWriter, r *http.Request) (any, error) {
	uid, id := actor(r).ID, r.PathValue("id")
	if !s.rates.allow("search/"+uid, 30, time.Minute) {
		return nil, tooFast
	}
	q, err := read[messageSearch](r)
	if err != nil {
		return nil, err
	}
	q.Query = strings.TrimSpace(q.Query)
	if q.Query == "" || utf8.RuneCountInString(q.Query) > 80 || q.BeforeSeq < 0 || q.Limit < 0 || q.Limit > 50 {
		return nil, fail(422, "invalid_search", "搜索内容需为 1 至 80 个字符，每次最多读取 50 条")
	}
	if q.Limit == 0 {
		q.Limit = 20
	}
	if q.BeforeSeq == 0 {
		q.BeforeSeq = 1<<63 - 1
	}
	ctx, cancel := context.WithTimeout(r.Context(), 5*time.Second)
	defer cancel()
	var exists int
	if err = s.db.QueryRowContext(ctx, "SELECT 1 FROM conversation_index WHERE user_id=? AND conversation_id=?", uid, id).Scan(&exists); err != nil {
		return nil, err
	}
	// Release SQLite between blocks, even for a query that matches nothing.
	// instr treats %, _ and quotes literally. SQLite lower folds ASCII and
	// leaves non-ASCII characters such as CJK and emoji intact.
	out := make([]ChatMessage, 0, q.Limit)
	const batch = 256
	for len(out) < q.Limit {
		rows, err := s.db.QueryContext(ctx, `SELECT seq,
    CASE WHEN instr(lower(json_extract(body,'$.content')),lower(?))>0 THEN body END
    FROM messages WHERE user_id=? AND conversation_id=? AND seq<? ORDER BY seq DESC LIMIT ?`,
			q.Query, uid, id, q.BeforeSeq, batch)
		if err != nil {
			return nil, err
		}
		count := 0
		for len(out) < q.Limit && rows.Next() {
			count++
			var raw []byte
			if err = rows.Scan(&q.BeforeSeq, &raw); err != nil {
				rows.Close()
				return nil, err
			}
			if raw == nil {
				continue
			}
			var m ChatMessage
			if err = json.Unmarshal(raw, &m); err != nil {
				rows.Close()
				return nil, err
			}
			m.Seq = q.BeforeSeq
			out = append(out, m)
		}
		if err = rows.Close(); err != nil {
			return nil, err
		}
		if err = rows.Err(); err != nil {
			return nil, err
		}
		if count < batch {
			break
		}
	}
	return out, nil
}
