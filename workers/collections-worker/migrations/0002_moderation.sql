-- Migration 0002: moderation support (hidden collections + banned pubkeys)
-- Apply to existing D1 database:
--   npx wrangler d1 execute pipensx-collections --remote --file=migrations/0002_moderation.sql

ALTER TABLE collections ADD COLUMN hidden INTEGER NOT NULL DEFAULT 0;

CREATE INDEX IF NOT EXISTS idx_collections_visible_rank ON collections(hidden, likes_count DESC, updated_at DESC, id ASC);
CREATE INDEX IF NOT EXISTS idx_collections_visible_new ON collections(hidden, updated_at DESC, id ASC);

CREATE TABLE IF NOT EXISTS banned_pubkeys (
  pubkey TEXT PRIMARY KEY,
  reason TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL
);
