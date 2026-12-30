-- All timestamps in application tables are Unix seconds unless suffixed _ms.
CREATE TABLE IF NOT EXISTS users (
  id TEXT PRIMARY KEY,
  email TEXT NOT NULL UNIQUE,
  name TEXT NOT NULL,
  password_hash BLOB NOT NULL,
  admin INTEGER NOT NULL DEFAULT 0 CHECK (admin IN (0,1)),
  status TEXT NOT NULL DEFAULT 'active' CHECK (status IN ('active','suspended','deleted')),
  created_at INTEGER NOT NULL,
  last_seen INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS sessions (
  id TEXT PRIMARY KEY,
  token_hash BLOB NOT NULL UNIQUE,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  agent TEXT NOT NULL,
  issued_at INTEGER NOT NULL,
  seen_at INTEGER NOT NULL,
  expires_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS sessions_owner ON sessions(user_id, seen_at DESC);
CREATE INDEX IF NOT EXISTS sessions_expiry ON sessions(expires_at);
-- A recovery code is a second way to sign in. Keep only a digest and
-- invalidate it even when the account is changed by a maintenance command.
CREATE TABLE IF NOT EXISTS recovery_codes (
  user_id TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
  digest BLOB NOT NULL UNIQUE CHECK(length(digest)=32),
  created_at INTEGER NOT NULL
);
CREATE TRIGGER IF NOT EXISTS invalidate_recovery
AFTER UPDATE OF password_hash,admin,status ON users
WHEN OLD.password_hash<>NEW.password_hash OR OLD.admin<>NEW.admin OR OLD.status<>NEW.status
BEGIN
  DELETE FROM recovery_codes WHERE user_id=OLD.id;
END;
CREATE TABLE IF NOT EXISTS worlds (
  user_id TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
  seq INTEGER NOT NULL,
  body BLOB NOT NULL,
  next_roam INTEGER NOT NULL DEFAULT 0,
  next_room INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS worlds_roam ON worlds(next_roam) WHERE next_roam>0;
CREATE INDEX IF NOT EXISTS worlds_room ON worlds(next_room) WHERE next_room>0;
-- Build a small conversation directory once for pre-upgrade databases. Chat
-- previews and paging never need to decode an entire account snapshot.
CREATE TABLE IF NOT EXISTS conversation_index (
  user_id TEXT NOT NULL REFERENCES worlds(user_id) ON DELETE CASCADE,
  conversation_id TEXT NOT NULL,
  kind TEXT NOT NULL CHECK(kind IN ('persona','room','story')),
  PRIMARY KEY(user_id,conversation_id)
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS server_migrations (
  name TEXT PRIMARY KEY,
  applied_at INTEGER NOT NULL
);
BEGIN IMMEDIATE;
INSERT OR IGNORE INTO conversation_index
SELECT w.user_id,j.key,'persona' FROM worlds w,json_each(w.body,'$.personas') j
WHERE NOT EXISTS(SELECT 1 FROM server_migrations WHERE name='conversation_index');
INSERT OR IGNORE INTO conversation_index
SELECT w.user_id,j.key,'room' FROM worlds w,json_each(w.body,'$.groups') j
WHERE NOT EXISTS(SELECT 1 FROM server_migrations WHERE name='conversation_index');
INSERT OR IGNORE INTO conversation_index
SELECT w.user_id,j.key,'story' FROM worlds w,json_each(w.body,'$.stories') j
WHERE NOT EXISTS(SELECT 1 FROM server_migrations WHERE name='conversation_index');
INSERT OR IGNORE INTO server_migrations VALUES('conversation_index',unixepoch());
COMMIT;
CREATE TABLE IF NOT EXISTS messages (
  seq INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  conversation_id TEXT NOT NULL,
  message_id TEXT NOT NULL,
  body BLOB NOT NULL,
  UNIQUE(user_id, message_id)
);
CREATE INDEX IF NOT EXISTS messages_by_chat ON messages(user_id,conversation_id,seq DESC);
CREATE INDEX IF NOT EXISTS messages_by_account ON messages(user_id,seq);
CREATE INDEX IF NOT EXISTS messages_incoming ON messages(user_id,conversation_id,seq) WHERE json_extract(body,'$.role')='assistant';
CREATE TABLE IF NOT EXISTS read_markers (
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  conversation_id TEXT NOT NULL,
  seq INTEGER NOT NULL REFERENCES messages(seq) ON DELETE CASCADE,
  PRIMARY KEY(user_id,conversation_id)
);
CREATE TABLE IF NOT EXISTS receipts (
  user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  request_id TEXT NOT NULL,
  resource_id TEXT NOT NULL,
  fingerprint BLOB NOT NULL,
  response BLOB NOT NULL,
  created_at INTEGER NOT NULL,
  PRIMARY KEY(user_id,request_id)
);
CREATE INDEX IF NOT EXISTS receipts_expiry ON receipts(created_at);
CREATE TABLE IF NOT EXISTS audit (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  actor TEXT NOT NULL,
  action TEXT NOT NULL,
  target TEXT NOT NULL,
  created_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS announcements (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  title TEXT NOT NULL,
  content TEXT NOT NULL,
  published_by TEXT NOT NULL REFERENCES users(id),
  created_at INTEGER NOT NULL,
  withdrawn_at INTEGER
);
-- Public posts are opt-in and never reference private world content.
CREATE TABLE IF NOT EXISTS feed_posts (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  author TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  content TEXT NOT NULL,
  tags TEXT NOT NULL CHECK(json_valid(tags)),
  created_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS feed_by_author ON feed_posts(author);
CREATE TABLE IF NOT EXISTS feed_comments (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  post INTEGER NOT NULL REFERENCES feed_posts(id) ON DELETE CASCADE,
  author TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  content TEXT NOT NULL,
  created_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS feed_comments_by_post ON feed_comments(post,id);
CREATE INDEX IF NOT EXISTS feed_comments_by_author ON feed_comments(author);
CREATE TABLE IF NOT EXISTS feed_likes (
  post INTEGER NOT NULL REFERENCES feed_posts(id) ON DELETE CASCADE,
  author TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  PRIMARY KEY(post,author)
);
CREATE INDEX IF NOT EXISTS feed_likes_by_author ON feed_likes(author,post);
CREATE TABLE IF NOT EXISTS feed_reports (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  post INTEGER NOT NULL REFERENCES feed_posts(id) ON DELETE CASCADE,
  reporter TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  reason TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  resolved_by TEXT REFERENCES users(id),
  UNIQUE(post,reporter)
);
CREATE INDEX IF NOT EXISTS feed_reports_open ON feed_reports(id) WHERE resolved_by IS NULL;
