-- 0002_cover_featuring.sql — release cover linkage + per-recording featurings.
--
-- Forward-only; never edited after landing. Applies on top of
-- 0001_initial.sql via `picauthor migrate` (recorded in schema_migrations).
--
--   release_cover       — one row per release naming the cover art asset
--                          (asset.sha256). The asset rows for covers are
--                          fixture stand-ins minted by the seeder from the
--                          recorded primary image URI
--                          (sha256("pica-fixture-cover:" + uri), bytes 0,
--                          path fixture/cover/<slug>.jpg); they reserve the
--                          content-addressed slot until real binaries are
--                          vendored. See docs/SEEDING.md.
--   recording_featuring — billed AFTER the primary artist, in pos order.
--                          Sourced from per-track artists[1:] and from
--                          extraartists roles containing "feat" (Featuring,
--                          Featured Vocals, ...). Producer/Writer-only rule
--                          for credits is unchanged: featurings ride ARTIST
--                          frames, never CREDIT frames.
--
-- REFERENCES clauses document intent; SQLite leaves them unenforced unless
-- PRAGMA foreign_keys=ON, so orphans are caught by `picauthor check`
-- (and therefore `pack`), not by the DB — same posture as 0001.

CREATE TABLE release_cover (
  release_id   INTEGER PRIMARY KEY REFERENCES release (id),
  cover_sha256 TEXT NOT NULL REFERENCES asset (sha256)
);

CREATE TABLE recording_featuring (
  recording_id INTEGER NOT NULL REFERENCES recording (id),
  pos          INTEGER NOT NULL,
  artist_id    INTEGER NOT NULL REFERENCES artist (id),
  PRIMARY KEY (recording_id, pos)
);
