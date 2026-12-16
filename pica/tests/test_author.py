"""test_author.py — gate the picauthor authoring path.

Runs tools/picauthor/picauthor.py --selftest in a subprocess (which proves
migrate-from-scratch, fixture-seed idempotency with sockets blocked, JSONL
round-trip byte-equality, the named refusals, DB-pack == JSONL-pack bytes,
the AUDIO descriptor on every recording, and one passing run of every
subcommand), then independently re-verifies against the committed artefacts
with the stdlib only: the migration files' tables, the recorded Discogs
fixture, the committed fixtures/master.seed.jsonl (imports clean,
re-exports byte-identical carrying the audio fields, packs from DB and from
JSONL to identical bytes).
"""
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PICAUTHOR = os.path.join(ROOT, "tools", "picauthor", "picauthor.py")
PICAPACK = os.path.join(ROOT, "tools", "picapack", "picapack.py")
MIGRATION = os.path.join(
    ROOT, "tools", "picauthor", "migrations", "0001_initial.sql"
)
MIGRATIONS_DIR = os.path.join(ROOT, "tools", "picauthor", "migrations")
AUDIO_DDL = os.path.join(MIGRATIONS_DIR, "0003_audio.sql")
FIXTURE = os.path.join(ROOT, "fixtures", "discogs", "kind-of-blue.json")
SEED_JSONL = os.path.join(ROOT, "fixtures", "master.seed.jsonl")

EXPECTED_TABLES = {
    "artist",
    "work",
    "work_right",
    "recording",
    "recording_credit",
    "release",
    "release_track",
    "tag",
    "recording_tag",
    "asset",
}


def run_picauthor(*argv):
    return subprocess.run(
        [sys.executable, PICAUTHOR] + list(argv),
        capture_output=True,
        text=True,
    )


class AuthorTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        r = run_picauthor("--selftest")
        cls.selftest_out = r.stdout + r.stderr
        assert r.returncode == 0, cls.selftest_out

    def test_selftest_names_every_gate(self):
        for marker in (
            "duplicate ISRC",
            "missing release",
            "outside the vocabulary",
            "rights shares",
            "asset hash",
            "round-trip",
            "identical pack",
        ):
            self.assertIn(marker, self.selftest_out)

    def test_selftest_runs_every_subcommand(self):
        for cmd in ("migrate", "seed", "export", "import", "pack", "check"):
            self.assertIn("cmd OK: %s" % cmd, self.selftest_out)

    def test_migration_creates_expected_tables(self):
        with open(MIGRATION, "r", encoding="utf-8") as fh:
            sql = fh.read()
        with tempfile.TemporaryDirectory() as td:
            db = os.path.join(td, "m.db")
            conn = sqlite3.connect(db)
            conn.executescript(sql)
            got = {
                r[0]
                for r in conn.execute(
                    "SELECT name FROM sqlite_master WHERE type = 'table'"
                    " AND name NOT LIKE 'sqlite_%'"
                )
            }
            cols = {
                r[1] for r in conn.execute("PRAGMA table_info(release)")
            }
            conn.close()
        self.assertTrue(EXPECTED_TABLES <= got, (EXPECTED_TABLES - got))
        for ident in ("isrc", "iswc", "upc", "discogs_release_id"):
            with open(MIGRATION, "r", encoding="utf-8") as fh:
                self.assertIn(ident, fh.read())
        self.assertIn("discogs_release_id", cols)

    def test_fixture_is_recorded_discogs_shape(self):
        with open(FIXTURE, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        self.assertEqual(data["title"], "Kind Of Blue")
        self.assertIsInstance(data["id"], int)
        self.assertEqual(len(data["tracklist"]), 5)
        isrcs = set()
        for tr in data["tracklist"]:
            ids = {
                i["type"]: i["value"] for i in tr.get("identifiers", [])
            }
            self.assertEqual(len(ids["ISRC"]), 12)
            self.assertTrue(ids["ISWC"].startswith("T"))
            isrcs.add(ids["ISRC"])
        self.assertEqual(len(isrcs), 5)

    def test_seed_jsonl_imports_and_packs_identically(self):
        with tempfile.TemporaryDirectory() as td:
            db = os.path.join(td, "s.db")
            r = run_picauthor("--db", db, "migrate")
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = run_picauthor("--db", db, "import", SEED_JSONL)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            ntracks = sqlite3.connect(db).execute(
                "SELECT COUNT(*) FROM release_track"
            ).fetchone()[0]
            self.assertEqual(ntracks, 5)

            # Re-export is byte-identical to the committed review surface.
            reexport = os.path.join(td, "re.jsonl")
            r = run_picauthor("--db", db, "export", "-o", reexport)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            with open(SEED_JSONL, "rb") as fh:
                committed = fh.read()
            with open(reexport, "rb") as fh:
                self.assertEqual(fh.read(), committed)

            # Deliverable 1's check: the re-exported master states the audio
            # descriptor on EVERY recording row, and the values are the
            # fixture's (MP3 / 44100 Hz bare / a channel count per pressing),
            # not the packer's documented default.
            records = []
            with open(reexport, "r", encoding="utf-8") as fh:
                for line in fh:
                    obj = json.loads(line)
                    if obj.get("table") == "recording":
                        records.append(obj["row"])
            self.assertEqual(len(records), 5)
            missing = [r["id"] for r in records
                       if r.get("audio_codec") is None
                       or r.get("audio_sample_rate") is None
                       or r.get("audio_channels") is None]
            self.assertEqual(missing, [])
            self.assertEqual({r["audio_codec"] for r in records}, {"MP3"})
            self.assertEqual({r["audio_sample_rate"] for r in records},
                             {44100})
            # the sample fixture records `formats: []` — no Mono marking, so
            # the fixture set's stereo descriptor applies to all five
            self.assertEqual({r["audio_channels"] for r in records}, {2})
            # 0003 carries them, and a NULL is "not declared" rather than a
            # value the packer had to invent.
            with open(AUDIO_DDL, "r", encoding="utf-8") as fh:
                ddl = fh.read()
            for col in ("audio_codec", "audio_sample_rate",
                        "audio_channels"):
                self.assertIn(col, ddl)

            # Pack from the DB and from the JSONL: identical bytes.
            from_db = os.path.join(td, "from_db.pica")
            from_jl = os.path.join(td, "from_jl.pica")
            r = run_picauthor("--db", db, "pack", "-o", from_db)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = run_picauthor(
                "--db", db, "pack", "--jsonl", SEED_JSONL,
                "-o", from_jl,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            with open(from_db, "rb") as fh:
                img_db = fh.read()
            with open(from_jl, "rb") as fh:
                self.assertEqual(fh.read(), img_db)
            self.assertTrue(len(img_db) > 0)
            self.assertEqual(img_db[0:4], b"PICA")

    def test_jsonl_pack_refuses_orphan_track(self):
        # Regression: the --jsonl pack path must run check_conn, not
        # silently drop release_track rows whose release is missing.
        with tempfile.TemporaryDirectory() as td:
            bad = os.path.join(td, "bad.jsonl")
            with open(SEED_JSONL, "rb") as fh:
                clean = fh.read()
            with open(bad, "wb") as fh:
                fh.write(clean)
                fh.write((json.dumps(
                    {"table": "release_track",
                     "row": {"id": 999, "release_id": 9999,
                               "recording_id": 1, "track_no": 99}},
                    sort_keys=True) + "\n").encode("utf-8"))
            r = run_picauthor(
                "--db", os.path.join(td, "unused.db"),
                "pack", "--jsonl", bad,
                "-o", os.path.join(td, "bad.pica"),
            )
            self.assertNotEqual(r.returncode, 0,
                                r.stdout + r.stderr)
            self.assertIn("missing release", r.stdout + r.stderr)

    def test_packer_accepts_db_and_jsonl_masters(self):        # The picapack change: load_master_any resolves .json/.jsonl/.db to
        # the same master dict (single mapping lives in picauthor).
        with tempfile.TemporaryDirectory() as td:
            db = os.path.join(td, "s.db")
            r = run_picauthor("--db", db, "import", SEED_JSONL)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            out = os.path.join(td, "p.pica")
            r = subprocess.run(
                [sys.executable, PICAPACK, "pack", db, "-o", out],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            with open(out, "rb") as fh:
                self.assertEqual(fh.read()[0:4], b"PICA")


if __name__ == "__main__":
    unittest.main()
