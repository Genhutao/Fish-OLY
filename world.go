package main

import (
	"context"
	"database/sql"
	_ "embed"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"slices"
	"sync"
	"time"

	_ "modernc.org/sqlite"
)

//go:embed schema.sql
var schema string

func openDB(dsn string) (*sql.DB, error) {
	db, err := sql.Open("sqlite", dsn)
	if err != nil {
		return nil, err
	}
	// A single SQLite writer keeps both the ledger and world mutations ordered.
	// Model calls run outside transactions and can run concurrently across users.
	db.SetMaxOpenConns(1)
	if _, err = db.Exec("PRAGMA foreign_keys=ON;PRAGMA busy_timeout=5000;PRAGMA journal_mode=WAL;PRAGMA synchronous=FULL;" + schema); err != nil {
		db.Close()
		return nil, err
	}
	return db, nil
}

// A bounded, per-account snapshot stores the current character world. History
// lives in indexed, append-only rows. Credentials are injected after decoding.
type snapshot struct {
	Personas   map[string]*Persona         `json:"personas"`
	Snapshots  map[string][]MemorySnapshot `json:"snapshots"`
	Memories   map[string][]MemoryEntry    `json:"memories"`
	Stories    map[string]*StorySession    `json:"stories"`
	Posts      []OCPost                    `json:"posts"`
	Settings   AppSettings                 `json:"settings"`
	Roam       map[string]*RoamState       `json:"roam"`
	Events     []RoamEvent                 `json:"events"`
	Running    bool                        `json:"running"`
	Interval   int                         `json:"interval"`
	Ticks      int                         `json:"ticks"`
	Skills     []Skill                     `json:"skills"`
	Presets    []Preset                    `json:"presets"`
	Groups     map[string]*Group           `json:"groups"`
	Live       bool                        `json:"live"`
	GroupTicks int                         `json:"groupTicks"`
	Favorites  []string                    `json:"favorites"`
}

func (a *App) snapshot() snapshot {
	return snapshot{
		Personas: a.personas, Snapshots: a.snapshots, Memories: a.memories, Stories: a.stories,
		Posts: a.posts, Settings: a.settings, Roam: a.roamStates, Events: a.roamEvents, Running: a.roamRunning, Interval: a.roamInterval, Ticks: a.roamTicks,
		Skills: a.skills, Presets: a.presets, Groups: a.groups, Live: a.groupsLive, GroupTicks: a.groupsTick, Favorites: a.favorites}
}

func (w snapshot) app(ctx context.Context) *App {
	return &App{ctx: ctx, personas: w.Personas, snapshots: w.Snapshots, memories: w.Memories, stories: w.Stories, posts: w.Posts,
		settings: w.Settings, roamScenes: defaultRoamScenes(), roamStates: w.Roam, roamEvents: w.Events, roamRunning: w.Running,
		roamInterval: w.Interval, roamTicks: w.Ticks, skills: w.Skills, presets: w.Presets, personaChats: map[string][]ChatMessage{},
		groups: w.Groups, groupsLive: w.Live, groupsTick: w.GroupTicks, favorites: w.Favorites}
}

type world struct {
	*App
	indexed            map[string]string
	uid                string
	seq                int64
	nextRoam, nextRoom int64
	clearID            string
	removedRooms       []string
}

func (s *server) load(ctx context.Context, uid string) (*world, error) {
	w := &world{uid: uid}
	var data []byte
	err := s.db.QueryRowContext(ctx, "SELECT seq,body,next_roam,next_room FROM worlds WHERE user_id=?", uid).Scan(&w.seq, &data, &w.nextRoam, &w.nextRoom)
	if err != nil {
		return nil, err
	}
	var state snapshot
	if err = json.Unmarshal(data, &state); err != nil {
		return nil, err
	}
	w.App = state.app(ctx)
	w.indexed = w.directory()
	s.configure(w.App)
	return w, nil
}
func (s *server) configure(a *App) {
	a.settings.Model = s.config.Model
	a.settings.APIEndpoint = s.config.Endpoint
	a.settings.APIKey = s.config.Key
	a.settings.ModelReady = s.config.Key != ""
	a.settings.GitHubToken = s.config.GithubToken
}

func (w *world) schedule(now int64) {
	if !w.roamRunning {
		w.nextRoam = 0
	} else if w.nextRoam <= now {
		w.nextRoam = now + int64(w.roamInterval)
	}
	if !w.groupsLive || len(w.groups) == 0 {
		w.nextRoom = 0
	} else if w.nextRoom <= now {
		w.nextRoom = now + 9
	}
}

func (w *world) archive(ctx context.Context, tx *sql.Tx, msgs []ChatMessage) error {
	for i := range msgs {
		m := &msgs[i]
		if m.Seq > 0 {
			continue
		}
		body, err := json.Marshal(m)
		if err != nil {
			return err
		}
		if err = tx.QueryRowContext(ctx, "INSERT INTO messages(user_id,conversation_id,message_id,body) VALUES(?,?,?,?) RETURNING seq", w.uid, m.SessionID, m.ID, body).Scan(&m.Seq); err != nil {
			return err
		}
	}
	return nil
}

func (w *world) directory() map[string]string {
	list := make(map[string]string, len(w.personas)+len(w.groups)+len(w.stories))
	for id := range w.personas {
		list[id] = "persona"
	}
	for id := range w.groups {
		list[id] = "room"
	}
	for id := range w.stories {
		list[id] = "story"
	}
	return list
}

func (w *world) syncDirectory(ctx context.Context, tx *sql.Tx) error {
	current := w.directory()
	for id, kind := range current {
		if w.indexed[id] == kind {
			continue
		}
		if _, err := tx.ExecContext(ctx, "INSERT INTO conversation_index(user_id,conversation_id,kind) VALUES(?,?,?)", w.uid, id, kind); err != nil {
			return err
		}
	}
	for id := range w.indexed {
		if current[id] != "" {
			continue
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM conversation_index WHERE user_id=? AND conversation_id=?", w.uid, id); err != nil {
			return err
		}
	}
	w.indexed = current
	return nil
}

func (w *world) save(ctx context.Context, tx *sql.Tx) error {
	for _, id := range append(w.removedRooms, w.clearID) {
		if id == "" {
			continue
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM messages WHERE user_id=? AND conversation_id=?", w.uid, id); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM receipts WHERE user_id=? AND resource_id=?", w.uid, id); err != nil {
			return err
		}
	}
	for _, messages := range w.personaChats {
		if err := w.archive(ctx, tx, messages); err != nil {
			return err
		}
	}
	for _, g := range w.groups {
		if err := w.archive(ctx, tx, g.Messages); err != nil {
			return err
		}
		// Only the context needed for generation belongs in the world. All
		// messages, including older turns, are in the paginated SQL archive.
		g.Messages = g.Messages[max(0, len(g.Messages)-12):]
	}
	for _, story := range w.stories {
		if err := w.archive(ctx, tx, story.Messages); err != nil {
			return err
		}
		story.Messages = story.Messages[max(0, len(story.Messages)-12):]
	}
	data, err := json.Marshal(w.snapshot())
	if err != nil {
		return err
	}
	if len(data) > 16<<20 {
		return fail(409, "storage_limit", "角色空间已满，请先整理不再使用的内容")
	}
	w.schedule(time.Now().Unix())
	if w.seq == 0 {
		_, err = tx.ExecContext(ctx, "INSERT INTO worlds(user_id,seq,body,next_roam,next_room) VALUES(?,1,?,?,?)", w.uid, data, w.nextRoam, w.nextRoom)
	} else {
		var res sql.Result
		res, err = tx.ExecContext(ctx, "UPDATE worlds SET seq=seq+1,body=?,next_roam=?,next_room=? WHERE user_id=? AND seq=?", data, w.nextRoam, w.nextRoom, w.uid, w.seq)
		if err == nil {
			count, e := res.RowsAffected()
			if e != nil {
				return e
			}
			if count != 1 {
				return fail(409, "conflict", "数据已更新，请刷新后重试")
			}
		}
	}
	if err == nil {
		w.seq++
		return w.syncDirectory(ctx, tx)
	}
	return err
}

type messageQuery struct {
	After, Before int64
	Limit         int
}

func (s *server) history(ctx context.Context, uid, conversation string, q messageQuery) ([]ChatMessage, error) {
	var rows *sql.Rows
	var err error
	if q.After > 0 {
		rows, err = s.db.QueryContext(ctx, "SELECT seq,body FROM messages WHERE user_id=? AND conversation_id=? AND seq>? ORDER BY seq LIMIT ?", uid, conversation, q.After, q.Limit)
	} else {
		before := q.Before
		if before == 0 {
			before = 1<<63 - 1
		}
		rows, err = s.db.QueryContext(ctx, "SELECT seq,body FROM messages WHERE user_id=? AND conversation_id=? AND seq<? ORDER BY seq DESC LIMIT ?", uid, conversation, before, q.Limit)
	}
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := []ChatMessage{}
	for rows.Next() {
		var m ChatMessage
		var raw []byte
		if err = rows.Scan(&m.Seq, &raw); err != nil {
			return nil, err
		}
		if err = json.Unmarshal(raw, &m); err != nil {
			return nil, err
		}
		out = append(out, m)
	}
	if q.After == 0 {
		slices.Reverse(out)
	}
	return out, rows.Err()
}

type conversationPreview struct {
	PersonaID string       `json:"personaId"`
	Last      *ChatMessage `json:"lastMessage,omitempty"`
	Unread    int          `json:"unread"`
}

func (s *server) conversations(ctx context.Context, uid string) ([]conversationPreview, error) {
	// Count only incoming messages since the account's latest read marker.
	rows, err := s.db.QueryContext(ctx, `SELECT p.conversation_id,m.seq,m.body,
 (SELECT count(*) FROM messages unread WHERE unread.user_id=p.user_id AND unread.conversation_id=p.conversation_id
  AND unread.seq>coalesce(marker.seq,0) AND json_extract(unread.body,'$.role')='assistant')
 FROM conversation_index p
 LEFT JOIN read_markers marker ON marker.user_id=p.user_id AND marker.conversation_id=p.conversation_id
 LEFT JOIN messages m ON m.seq=(SELECT seq FROM messages WHERE user_id=p.user_id AND conversation_id=p.conversation_id ORDER BY seq DESC LIMIT 1)
 WHERE p.user_id=? AND p.kind='persona' ORDER BY m.seq DESC,p.conversation_id`, uid)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := []conversationPreview{}
	for rows.Next() {
		var c conversationPreview
		var seq sql.NullInt64
		var raw []byte
		if err = rows.Scan(&c.PersonaID, &seq, &raw, &c.Unread); err != nil {
			return nil, err
		}
		if seq.Valid {
			c.Last = &ChatMessage{Seq: seq.Int64}
			if err = json.Unmarshal(raw, c.Last); err != nil {
				return nil, err
			}
		}
		out = append(out, c)
	}
	return out, rows.Err()
}

// Serialize writes to one account, without holding a connection across
// network calls, without blocking reads and without retaining idle accounts.
type accountLocks struct {
	mu   sync.Mutex
	busy map[string]chan struct{}
}

func (l *accountLocks) lock(ctx context.Context, id string, wait bool) (func(), error) {
	for {
		l.mu.Lock()
		if l.busy == nil {
			l.busy = map[string]chan struct{}{}
		}
		ch := l.busy[id]
		if ch == nil {
			ch = make(chan struct{})
			l.busy[id] = ch
			l.mu.Unlock()
			return func() { l.mu.Lock(); delete(l.busy, id); close(ch); l.mu.Unlock() }, nil
		}
		l.mu.Unlock()
		if !wait {
			return nil, errBusy
		}
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-ch:
		}
	}
}

var errBusy = errors.New("busy")

func (s *server) scheduler(ctx context.Context) {
	tick := time.NewTicker(time.Second)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case now := <-tick.C:
			if err := s.advance(ctx, now.Unix()); err != nil && ctx.Err() == nil {
				log.Printf("world scheduler: %v", err)
			}
			if now.Unix()%300 == 0 {
				if _, err := s.db.ExecContext(ctx, "DELETE FROM sessions WHERE expires_at<=unixepoch();DELETE FROM receipts WHERE created_at<unixepoch()-86400*7;"); err != nil && ctx.Err() == nil {
					log.Printf("cleanup: %v", err)
				}
			}
		}
	}
}

func (s *server) advance(ctx context.Context, now int64) error {
	// Roaming continues on the server. Idle ambient chatter pauses when all
	// devices have gone away, so old accounts do not accumulate synthetic traffic.
	rows, err := s.db.QueryContext(ctx, `SELECT w.user_id, u.last_seen FROM worlds w JOIN users u ON u.id=w.user_id
 WHERE u.status='active' AND ((next_roam>0 AND next_roam<=?) OR (next_room>0 AND next_room<=? AND u.last_seen>?))
 ORDER BY MIN(CASE WHEN next_roam=0 THEN ? ELSE next_roam END,CASE WHEN next_room=0 OR u.last_seen<=? THEN ? ELSE next_room END) LIMIT 128`, now, now, now-180, now+3600, now-180, now+3600)
	if err != nil {
		return err
	}
	due := map[string]int64{}
	for rows.Next() {
		var id string
		var seen int64
		if err = rows.Scan(&id, &seen); err != nil {
			rows.Close()
			return err
		}
		due[id] = seen
	}
	rows.Close()
	if err = rows.Err(); err != nil {
		return err
	}
	for uid, seen := range due {
		err := s.tickAccount(ctx, uid, now, seen > now-180)
		if err != nil && !errors.Is(err, errBusy) && !errors.Is(err, sql.ErrNoRows) {
			log.Printf("background update: %v", err)
		}
	}
	return nil
}

func (s *server) tickAccount(ctx context.Context, uid string, now int64, active bool) error {
	unlock, err := s.locks.lock(ctx, uid, false)
	if err != nil {
		return err
	}
	defer unlock()
	w, err := s.load(ctx, uid)
	if err != nil {
		return err
	}
	scope := ""
	if active && w.nextRoom > 0 && w.nextRoom <= now && w.groupsLive {
		w.groupTickLocked()
		w.nextRoom = now + 9
		scope = "rooms"
	}
	if w.nextRoam > 0 && w.nextRoam <= now && w.roamRunning {
		// A scheduled room line already used this tick's ambient allowance.
		w.advanceRoaming(active && scope != "rooms")
		w.nextRoam = now + int64(w.roamInterval)
		scope = "roam"
	}
	if scope == "" {
		return nil
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err = w.save(ctx, tx); err != nil {
		return fmt.Errorf("tick: %w", err)
	}
	if err = tx.Commit(); err != nil {
		return err
	}
	s.events.notify(uid, scope, w.seq)
	return nil
}
