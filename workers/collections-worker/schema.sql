CREATE TABLE IF NOT EXISTS collections (
  id TEXT PRIMARY KEY,
  pubkey TEXT NOT NULL,
  title TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  author TEXT NOT NULL,
  title_ids_json TEXT NOT NULL,
  notes_json TEXT NOT NULL DEFAULT '{}',
  likes_count INTEGER NOT NULL DEFAULT 0,
  hidden INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_collections_pubkey ON collections(pubkey);
CREATE INDEX IF NOT EXISTS idx_collections_rank ON collections(likes_count DESC, updated_at DESC, id ASC);
CREATE INDEX IF NOT EXISTS idx_collections_visible_rank ON collections(hidden, likes_count DESC, updated_at DESC, id ASC);
CREATE INDEX IF NOT EXISTS idx_collections_visible_new ON collections(hidden, updated_at DESC, id ASC);

CREATE TABLE IF NOT EXISTS banned_pubkeys (
  pubkey TEXT PRIMARY KEY,
  reason TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS collection_likes (
  collection_id TEXT NOT NULL,
  pubkey TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  PRIMARY KEY (collection_id, pubkey),
  FOREIGN KEY (collection_id) REFERENCES collections(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_collection_likes_pubkey ON collection_likes(pubkey);

CREATE TABLE IF NOT EXISTS collection_reports (
  collection_id TEXT NOT NULL,
  pubkey TEXT NOT NULL,
  reason TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  PRIMARY KEY (collection_id, pubkey),
  FOREIGN KEY (collection_id) REFERENCES collections(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_collection_reports_created ON collection_reports(created_at);

CREATE TABLE IF NOT EXISTS rate_limits (
  bucket_key TEXT PRIMARY KEY,
  window_start INTEGER NOT NULL,
  count INTEGER NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_rate_limits_window ON rate_limits(window_start);
