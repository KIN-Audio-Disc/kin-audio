-- 0003_audio.sql — per-recording audio descriptor (CATALOG.md §7.6,
-- §14.6).
--
-- Forward-only; never edited after landing. Applies on top of
-- 0002_cover_featuring.sql via `picauthor migrate`, which records the
-- version in schema_migrations.
--
-- Why these columns exist: the AUDIO frame (0x000A) carries codec u8,
-- channels u8 and sample_rate u32 per record, but the fixed core carries
-- only `audio_asset` — an id, which says WHERE bytes are, never WHAT they
-- are. Until this migration the master had no channel column at all, so
-- `export_jsonl` (a plain SELECT *) could not state one and every record
-- packed from the documented default. See CATALOG.md §14.6.
--
--   recording.audio_codec       TEXT     'MP3' | 'NONE' — the frame's two
--                                        values, because minimp3 is the only
--                                        decoder the device has
--   recording.audio_sample_rate INTEGER  BARE Hz (44100, never 44 or 44.1)
--   recording.audio_channels    INTEGER  1 (mono) | 2 (stereo)
--
-- NULL means NOT DECLARED, and the two paths treat it differently on
-- purpose (CATALOG.md §14.6):
--   * the packer may apply its documented default (MP3 / 44100 / 2) so a
--     hand-written master still packs;
--   * the reader still REFUSES playback for a record with no AUDIO frame or
--     with codec NONE (CATALOG.md §14.4) — absence is never a licence to
--     guess at the decoder.
--
-- The seeder writes all three for every recording it creates, derived from
-- the recorded fixture: `formats[].descriptions` states Mono positively
-- (4 of the 20 pressings, 28 of the 213 records), everything else in this
-- set is stereo, and the fixture set's encoder descriptor is MP3 at
-- 44100 Hz (the stand-in's byte count states 44100 x 2 ch x 2 B/s).
-- VALUES, not literals on the wire: the wire layout is unchanged by this
-- migration, and a row may still say NONE.

ALTER TABLE recording ADD COLUMN audio_codec TEXT;
ALTER TABLE recording ADD COLUMN audio_sample_rate INTEGER;
ALTER TABLE recording ADD COLUMN audio_channels INTEGER;
