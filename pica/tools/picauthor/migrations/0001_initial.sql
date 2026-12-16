-- 0001_initial.sql — pica master-catalog initial schema (forward-only).
--
-- Applied by tools/picauthor/picauthor.py `migrate`, recorded in
-- schema_migrations, never edited after landing (later changes ship as
-- 0002_*.sql and up). Tables:
--   artist / work / recording / release / release_track — the catalog core
--   work_right        — per-writer shares; the check gate requires SUM=100
--                       per work whenever rights rows are present
--   recording_credit  — PRODUCER/WRITER/... billing rows per recording
--   tag / recording_tag — the controlled vocabulary; recording_tag.tag must
--                       name a row in tag (checked before packing)
--   asset             — content-addressed blobs keyed by sha256; a recording
--                       naming an audio_sha256 with no asset row is refused
--
-- Identifiers are typed columns: recording.isrc, work.iswc, release.upc,
-- release.discogs_release_id. REFERENCES clauses document intent; SQLite
-- does not enforce them unless PRAGMA foreign_keys=ON, so the picauthor
-- `check` gate (not the database) is what refuses orphans before packing.

CREATE TABLE schema_migrations (
  version    TEXT PRIMARY KEY,
  applied_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now'))
);

CREATE TABLE artist (
  id   INTEGER PRIMARY KEY,
  name TEXT NOT NULL
);

CREATE TABLE work (
  id    INTEGER PRIMARY KEY,
  title TEXT NOT NULL,
  iswc  TEXT
);

CREATE TABLE work_right (
  work_id INTEGER NOT NULL REFERENCES work (id),
  writer  TEXT NOT NULL,
  share   INTEGER NOT NULL,
  PRIMARY KEY (work_id, writer)
);

CREATE TABLE asset (
  sha256 TEXT PRIMARY KEY,
  path   TEXT NOT NULL,
  bytes  INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE recording (
  id           INTEGER PRIMARY KEY,
  work_id      INTEGER REFERENCES work (id),
  artist_id    INTEGER REFERENCES artist (id),
  title        TEXT NOT NULL,
  isrc         TEXT,
  duration_s   INTEGER NOT NULL,
  audio_sha256 TEXT REFERENCES asset (sha256)
);

CREATE TABLE recording_credit (
  recording_id INTEGER NOT NULL REFERENCES recording (id),
  role         TEXT NOT NULL,
  name         TEXT NOT NULL
);

CREATE TABLE release (
  id                 INTEGER PRIMARY KEY,
  title              TEXT NOT NULL,
  upc                TEXT,
  discogs_release_id INTEGER UNIQUE,
  label              TEXT,
  y                  INTEGER,
  m                  INTEGER,
  d                  INTEGER
);

CREATE TABLE release_track (
  id           INTEGER PRIMARY KEY,
  release_id   INTEGER NOT NULL REFERENCES release (id),
  recording_id INTEGER NOT NULL REFERENCES recording (id),
  track_no     INTEGER NOT NULL,
  UNIQUE (release_id, track_no)
);

CREATE TABLE tag (
  name TEXT PRIMARY KEY
);

CREATE TABLE recording_tag (
  recording_id INTEGER NOT NULL REFERENCES recording (id),
  tag          TEXT NOT NULL REFERENCES tag (name),
  PRIMARY KEY (recording_id, tag)
);
