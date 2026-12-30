package main

import (
	"encoding/json"
	"fmt"
	"net/http"
	"sync"
	"time"
)

type streamWriter struct {
	w       http.ResponseWriter
	started bool
}

func (s *streamWriter) send(event string, payload any) error {
	if !s.started {
		h := s.w.Header()
		h.Set("Content-Type", "text/event-stream; charset=utf-8")
		h.Set("X-Accel-Buffering", "no")
		h.Set("Cache-Control", "no-store, no-transform")
		s.started = true
	}
	data, err := json.Marshal(payload)
	if err != nil {
		return err
	}
	rc := http.NewResponseController(s.w)
	_ = rc.SetWriteDeadline(time.Now().Add(10 * time.Second))
	defer rc.SetWriteDeadline(time.Time{})
	if _, err = fmt.Fprintf(s.w, "event: %s\ndata: %s\n\n", event, data); err != nil {
		return err
	}
	return rc.Flush()
}

type change struct {
	Scope string `json:"scope"`
	Seq   int64  `json:"seq"`
}
type eventHub struct {
	sync.Mutex
	streams map[string]map[chan change]struct{}
}

func (h *eventHub) subscribe(id string) (chan change, func()) {
	h.Lock()
	defer h.Unlock()
	if h.streams == nil {
		h.streams = map[string]map[chan change]struct{}{}
	}
	if h.streams[id] == nil {
		h.streams[id] = map[chan change]struct{}{}
	}
	if len(h.streams[id]) >= 16 {
		return nil, nil
	}
	ch := make(chan change, 16)
	h.streams[id][ch] = struct{}{}
	return ch, func() {
		h.Lock()
		defer h.Unlock()
		delete(h.streams[id], ch)
		if len(h.streams[id]) == 0 {
			delete(h.streams, id)
		}
	}
}
func (h *eventHub) notify(id, scope string, seq int64) {
	h.Lock()
	defer h.Unlock()
	deliver := func(listeners map[chan change]struct{}) {
		for ch := range listeners {
			select {
			case ch <- change{scope, seq}:
			default:
				// A slow subscriber must resync all views after a lost notification.
				select {
				case <-ch:
				default:
				}
				ch <- change{"all", seq}
			}
		}
	}
	// A private edit only needs this account's subscribers. Only public
	// changes (e.g. announcements) need to visit every online account.
	if id != "" {
		deliver(h.streams[id])
		return
	}
	for _, listeners := range h.streams {
		deliver(listeners)
	}
}
func (s *server) stream(w http.ResponseWriter, r *http.Request) {
	u := actor(r)
	ch, closeSubscription := s.events.subscribe(u.ID)
	if ch == nil {
		reject(w, tooFast)
		return
	}
	defer closeSubscription()
	out := streamWriter{w: w}
	var seq int64
	if err := s.db.QueryRowContext(r.Context(), "SELECT seq FROM worlds WHERE user_id=?", u.ID).Scan(&seq); err != nil {
		reject(w, err)
		return
	}
	if out.send("sync", change{"all", seq}) != nil {
		return
	}
	heartbeat := time.NewTicker(25 * time.Second)
	defer heartbeat.Stop()
	valid := func() bool {
		fresh, err := s.authenticate(r)
		if err != nil || fresh.Session != u.Session {
			_ = out.send("expired", true)
			return false
		}
		return true
	}
	for {
		select {
		case <-r.Context().Done():
			return
		case <-heartbeat.C:
			if !valid() || out.send("ping", time.Now().Unix()) != nil {
				return
			}
		case c := <-ch:
			if (c.Scope == "sessions" || c.Scope == "all") && !valid() {
				return
			}
			if out.send("sync", c) != nil {
				return
			}
		}
	}
}
