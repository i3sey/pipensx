-- Migration 0003: user reports for community collections
-- Apply to existing D1 database:
--   npx wrangler d1 execute pipensx-collections --remote --file=migrations/0003_reports.sql

CREATE TABLE IF NOT EXISTS collection_reports (
  collection_id TEXT NOT NULL,
  pubkey TEXT NOT NULL,
  reason TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  PRIMARY KEY (collection_id, pubkey),
  FOREIGN KEY (collection_id) REFERENCES collections(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_collection_reports_created ON collection_reports(created_at);
