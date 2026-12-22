"""test_audio_authoring.py — the AUDIO frame carries DATA, not a default.

The frame (CATALOG.md §7.6, §14.6) can state codec, channels and
sample rate per record, but until `migrations/0003_audio.sql` the authoring
master had no column to put them in: `export_jsonl` is a plain `SELECT *`, so a
value with no column could never reach the review surface, and every packed
record took the packer's documented default (`picapack.AUDIO_DEFAULT_*`).

This module pins the other end of that sentence:

* the three columns exist and are nullable (NULL = not declared);
* `seed` writes all three on EVERY recording it creates, derived from the
  recorded fixture — the channel count from `formats[].descriptions`, never
  from the packer's default;
* a re-exported master carries them on every `recording` row and the mapping
  (`rows_to_master`) hands them to the packer;
* the packer's census therefore reports zero records on the fallback for our
  seed, while the fallback still applies to a master that declares nothing;
* the values reach the wire and the mono/stereo split equals the fixtures'
  28 / 185 for a full `seed-all`, read here from the fixtures, not from the
  pack.

The SHIPPED catalog is not that full seed: it is ten songs — one per release —
with REAL audio vendored under `fixtures/audio/mp3/`, produced by
`seed-all` -> `audio_fetch select/fetch` -> `audio_fetch prune`, and the fetch
step overwrites each recording's descriptor with what the transcoded bytes
actually are (ffprobe), which is why the shipped pack is ten stereo records
rather than the seeder's 28-mono split. `test_committed_master_equals_the_pipeline`
reproduces that whole pipeline from the recorded artefacts, so the committed
JSONL is still a machine product and not a hand edit.

Run: `cd tests && python3 -m unittest -v test_audio_authoring`.

The packer's own census is a second implementation's view (test_pack.py parses
the bytes); this file checks the authoring path that produces them. Both read
the recorded fixtures rather than trusting each other.
"""
import json
import os
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest
import hashlib
import importlib.util
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PICAUTHOR = os.path.join(ROOT, "tools", "picauthor", "picauthor.py")
PACKER = os.path.join(ROOT, "tools", "picapack", "picapack.py")
MIGRATIONS = os.path.join(ROOT, "tools", "picauthor", "migrations")
SEED_DIR = os.path.join(ROOT, "fixtures", "discogs")
CATALOG_JSONL = os.path.join(ROOT, "fixtures", "catalog.seed.jsonl")
AUDIO_FETCH = os.path.join(ROOT, "tools", "picauthor", "audio_fetch.py")
SELECTION_JSON = os.path.join(ROOT, "fixtures", "audio", "selection.json")
PROVENANCE_JSON = os.path.join(ROOT, "fixtures", "audio", "provenance.json")
MP3_DIR = os.path.join(ROOT, "fixtures", "audio", "mp3")

# The ONE track vendored in git (.gitignore negates exactly this path). The other
# nine are fetched locally; the suite verifies whichever are present and REPORTS
# the absent ones, so a clean clone can still prove the pipeline end to end.
SAMPLED_SHA = "b2e7330a1d44c60b8192af1b584675b0e734e798670b35f9e765ee30cb7115ba"
FIXTURE_AUDIO_RATE = 44100  # bare Hz, never kHz
AUDIO_CODEC_VALUES = {"MP3", "NONE"}


def run(tool, *argv):
    return subprocess.run(
        [sys.executable, tool] + list(argv),
        capture_output=True, text=True,
    )


# The full-catalog pack below is independent of the DB/seeder CLI work in the
# other tests, so submit it at import and let it overlap them. The assertion
# site checks a LITERAL argv, not a restatement of _SEED_ARGV, and the wait is
# time-bounded; tearDownModule shuts the executor down and fails if the future
# was never collected.
AUDIO_CLI_TIMEOUT = 180
_SEED_TMP = tempfile.TemporaryDirectory(prefix="pica-audio-cli-")
_SEED_OUT = os.path.join(_SEED_TMP.name, "seed.pack")
_SEED_ARGV = [sys.executable, PACKER, "pack", CATALOG_JSONL, "-o", _SEED_OUT]
_SEED_POOL = ThreadPoolExecutor(max_workers=1)
_SEED_CONSUMED = set()
_SEED_JOB = (_SEED_ARGV,
             _SEED_POOL.submit(subprocess.run, _SEED_ARGV,
                               capture_output=True, text=True,
                               timeout=AUDIO_CLI_TIMEOUT))


def tearDownModule():
    try:
        assert "seed" in _SEED_CONSUMED, \
            "prewarmed CLI key 'seed' was never asserted"
    finally:
        _SEED_POOL.shutdown(wait=True)
        _SEED_TMP.cleanup()


def load_picauthor():
    """tools/picauthor/picauthor.py as a module (no install, no PYTHONPATH)."""
    spec = importlib.util.spec_from_file_location("picauthor_under_test",
                                                  PICAUTHOR)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def read_rows(path):
    rows = []
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            if "format" in obj:
                continue
            rows.append(obj)
    return rows


def provenance():
    """fixtures/audio/provenance.json: sha -> what the fetch step recorded.

    This is the recorded AUDIT of the vendored bytes (source video, ffprobe
    facts, size, which recording it was attached to), so it is both the
    manifest of what exists and the reason `fetch` never has to be re-run to
    reproduce the shipped master.
    """
    with open(PROVENANCE_JSON, "r", encoding="utf-8") as fh:
        return json.load(fh)


def attach_recorded_audio(db):
    """Apply the recorded audio to a seeded store — the effect of `fetch`.

    `audio_fetch fetch` is the one pipeline step that cannot run offline: it
    downloads. What it WROTE is fully recorded though — the asset row and the
    recording's `audio_sha256` / codec / rate / channels / duration — so the
    same rows are applied here from `fixtures/audio/provenance.json`, and
    `export` then has the same input it had when the committed JSONL was
    produced. Nothing is invented: every value is read out of the provenance,
    including the byte count, which is cross-checked against the vendored file.
    """
    prov = provenance()
    conn = sqlite3.connect(db)
    try:
        for sha, entry in sorted(prov.items()):
            path = os.path.relpath(os.path.join(MP3_DIR, sha + ".mp3"), ROOT)
            vendored = os.path.join(MP3_DIR, sha + ".mp3")
            if os.path.isfile(vendored):
                size = os.path.getsize(vendored)
                # Not `assert`: under `python3 -O` an assert vanishes and this
                # cross-check would silently replay any provenance entry.
                if size != entry["bytes"]:
                    raise AssertionError(
                        "%s is %d B on disk but provenance says %d"
                        % (sha, size, entry["bytes"]))
            else:
                # Not vendored: the size was recorded when it was fetched, and the
                # committed master was exported from that same run. A missing file
                # is a fact to report, not an error — but the SAMPLE must exist.
                size = entry["bytes"]
                if sha == SAMPLED_SHA:
                    raise AssertionError(
                        "%s is the vendored sample and must be in git" % path)
            enc = entry["encoded"]
            conn.execute(
                "INSERT OR REPLACE INTO asset (sha256, path, bytes)"
                " VALUES (?, ?, ?)", (sha, path, size))
            conn.execute(
                "UPDATE recording SET audio_sha256 = ?, audio_codec = ?,"
                " audio_sample_rate = ?, audio_channels = ?, duration_s = ?"
                " WHERE id = ?",
                (sha, enc["codec"], enc["sample_rate"], enc["channels"],
                 max(1, int(round(entry["duration_s"]))),
                 entry["recording_id"]))
        conn.commit()
    finally:
        conn.close()


def catalog_descriptors():
    """{(codec, channels, rate): rows} of the committed catalog's rows.

    Read from `fixtures/catalog.seed.jsonl`, which is the file the pack is
    built from, so the packer's census line count can be DERIVED instead of
    hardcoded: one line per distinct census row.
    """
    out = {}
    for obj in read_rows(CATALOG_JSONL):
        if obj.get("table") != "recording":
            continue
        row = obj["row"]
        key = (row["audio_codec"], row["audio_channels"],
               row["audio_sample_rate"])
        out[key] = out.get(key, 0) + 1
    return out


def fixture_descriptors():
    """{discogs_release_id: (codec, rate, channels)} from the recorded fixtures.

    Derived from what the fixture itself records: `formats[].descriptions`
    marks a MONO pressing positively, and this fixture set's encoder
    descriptor is MP3 at 44100 Hz (the stand-in's byte count states
    44100 x 2 ch x 2 B/s of decoded PCM). Everything else in the set is
    stereo — a CD is Red Book stereo by definition and Discogs states Mono
    when a release is mono.
    """
    out = {}
    for name in sorted(os.listdir(SEED_DIR)):
        if not (name.startswith("seed-") and name.endswith(".json")):
            continue
        with open(os.path.join(SEED_DIR, name), "r", encoding="utf-8") as fh:
            data = json.load(fh)
        tokens = {str(d).strip().lower()
                  for f in data.get("formats", []) or []
                  for d in f.get("descriptions", []) or []}
        out[data["id"]] = ("MP3", FIXTURE_AUDIO_RATE,
                           1 if "mono" in tokens else 2)
    return out


class MigrationTest(unittest.TestCase):
    def test_0003_adds_three_nullable_columns(self):
        """NULL must be expressible: it is "not declared", not a default."""
        with tempfile.TemporaryDirectory() as td:
            conn = sqlite3.connect(os.path.join(td, "m.db"))
            for name in sorted(os.listdir(MIGRATIONS)):
                if name.endswith(".sql"):
                    with open(os.path.join(MIGRATIONS, name),
                              "r", encoding="utf-8") as fh:
                        conn.executescript(fh.read())
            cols = {r[1]: r for r in conn.execute(
                "PRAGMA table_info(recording)")}
            conn.close()
        for name in ("audio_codec", "audio_sample_rate", "audio_channels"):
            self.assertIn(name, cols)
            self.assertEqual(cols[name][3], 0, "%s must be nullable" % name)


class SeedTest(unittest.TestCase):
    """`seed-all` off the recorded fixtures, twice, in a scratch DB."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.td = cls.tmp.name
        cls.conns = []
        cls.exports = []
        for i in range(2):
            db = os.path.join(cls.td, "c%d.db" % i)
            cls.conns.append(db)
            r = run(PICAUTHOR, "--db", db, "migrate")
            assert r.returncode == 0, r.stdout + r.stderr
            r = run(PICAUTHOR, "--db", db, "seed-all")
            assert r.returncode == 0, r.stdout + r.stderr
            out = os.path.join(cls.td, "c%d.jsonl" % i)
            r = run(PICAUTHOR, "--db", db, "export", "-o", out)
            assert r.returncode == 0, r.stdout + r.stderr
            cls.exports.append(out)
        with open(cls.exports[0], "rb") as fh:
            cls.master_bytes = fh.read()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def db(self):
        return sqlite3.connect(self.conns[0])

    def test_every_recording_declares_the_descriptor(self):
        conn = self.db()
        try:
            rows = conn.execute(
                "SELECT id, audio_codec, audio_sample_rate, audio_channels"
                " FROM recording ORDER BY id").fetchall()
        finally:
            conn.close()
        self.assertEqual(len(rows), 213)
        undeclared = [r[0] for r in rows
                      if r[1] is None or r[2] is None or r[3] is None]
        self.assertEqual(undeclared, [])
        self.assertEqual({r[1] for r in rows} & AUDIO_CODEC_VALUES,
                         {"MP3"})
        self.assertEqual({r[2] for r in rows}, {FIXTURE_AUDIO_RATE})
        self.assertEqual({r[3] for r in rows}, {1, 2})

    def test_channels_match_the_fixture_descriptors(self):
        """28 mono / 185 stereo, counted from the fixtures, per release."""
        want = fixture_descriptors()
        conn = self.db()
        try:
            rows = conn.execute(
                "SELECT r.id AS rid, rel.discogs_release_id AS did,"
                " r.audio_codec AS codec, r.audio_sample_rate AS rate,"
                " r.audio_channels AS ch FROM recording r"
                " JOIN release_track rt ON rt.recording_id = r.id"
                " JOIN release rel ON rel.id = rt.release_id").fetchall()
        finally:
            conn.close()
        self.assertEqual(len(rows), 213)
        for _rid, did, codec, rate, ch in rows:
            self.assertEqual((codec, rate, ch), want[did])
        mono = sum(1 for r in rows if r[4] == 1)
        self.assertEqual((mono, len(rows) - mono), (28, 185))

    def test_reseed_is_byte_identical(self):
        with open(self.exports[1], "rb") as fh:
            self.assertEqual(self.master_bytes, fh.read())

    def test_reexported_master_carries_the_fields_on_every_row(self):
        """Export is the review surface: the fields must be IN the rows."""
        rows = [r for r in read_rows(self.exports[0])
                if r.get("table") == "recording"]
        self.assertEqual(len(rows), 213)
        missing = [r["row"]["id"] for r in rows
                   if r["row"].get("audio_codec") is None
                   or r["row"].get("audio_sample_rate") is None
                   or r["row"].get("audio_channels") is None]
        self.assertEqual(missing, [])

    def test_committed_master_equals_the_pipeline(self):
        """The committed JSONL is the pipeline's output, not a hand edit.

        The shipped review surface is `seed-all` -> `audio_fetch prune` (the
        catalog is ten songs, one per release) -> the recorded audio attached
        -> `export`. Every step runs here except the download, and the
        download's EFFECT is replayed from its own audit file
        (`fixtures/audio/provenance.json`), which is why the comparison can
        still be byte-for-byte instead of "close enough":

          * `seed-all` and `prune` are the shipped tools, invoked as tools;
          * `attach_recorded_audio` writes the rows `fetch` wrote, from the
            values `fetch` recorded, and refuses if a file's size disagrees;
          * `export` is the shipped exporter.

        Byte equality is the assertion in kind: a hand-edit, a stale export, a
        different selection or a re-encoded file all break it.
        """
        with tempfile.TemporaryDirectory() as td:
            db = os.path.join(td, "pipeline.db")
            r = run(PICAUTHOR, "--db", db, "migrate")
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = run(PICAUTHOR, "--db", db, "seed-all")
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = run(AUDIO_FETCH, "prune", "--db", db,
                    "--selection", SELECTION_JSON)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            attach_recorded_audio(db)
            out = os.path.join(td, "pipeline.jsonl")
            r = run(PICAUTHOR, "--db", db, "export", "-o", out)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            with open(out, "rb") as fh:
                got = fh.read()
            with open(CATALOG_JSONL, "rb") as fh:
                self.assertEqual(got, fh.read())

    def test_committed_master_carries_the_vendored_audio(self):
        """Every shipped recording names a file that exists, by its digest.

        The property the pack depends on: `audio = int(sha256[:8], 16)` is a
        CONTENT address, so the digest on the row must be the digest of the
        bytes on disk. Recomputed here rather than trusted: a re-encode that
        forgot to rename the file would leave both rows "consistent" and the
        device reading the wrong bytes.
        """
        prov = provenance()
        rows = [o["row"] for o in read_rows(CATALOG_JSONL)
                if o.get("table") == "recording"]
        missing = []
        self.assertEqual(len(rows), len(prov))
        for row in rows:
            sha = row["audio_sha256"]
            self.assertIn(sha, prov, "recording %r has no recorded audio"
                          % row["id"])
            self.assertEqual(prov[sha]["recording_id"], row["id"])
            path = os.path.join(MP3_DIR, sha + ".mp3")
            if not os.path.isfile(path):
                missing.append(sha)
                continue
            with open(path, "rb") as fh:
                data = fh.read()
            self.assertEqual(hashlib.sha256(data).hexdigest(), sha,
                             "%s is not its own name" % path)
            self.assertEqual(os.path.getsize(path), prov[sha]["bytes"])
        # The sample is the reason a clean clone can run this at all.
        self.assertIn(SAMPLED_SHA, [r["audio_sha256"] for r in rows],
                      "the vendored sample is not referenced by the master")
        self.assertTrue(os.path.isfile(os.path.join(MP3_DIR, SAMPLED_SHA + ".mp3")),
                        "the vendored sample %s.mp3 must be committed" % SAMPLED_SHA)
        verified = len(rows) - len(missing)
        self.assertGreaterEqual(verified, 1, "no audio file was verified")
        if missing:
            print("NOTE %d of %d audio files are not vendored (fetched locally); "
                  "%d verified byte-for-byte, including the sample"
                  % (len(missing), len(rows), verified))

    def test_mapping_hands_them_to_the_packer(self):
        """rows_to_master is the single DB/JSONL -> master mapping."""
        master = load_picauthor().master_from_rows_file(self.exports[0])
        tracks = master["tracks"]
        self.assertEqual(len(tracks), 213)
        self.assertEqual(
            {(t["audio_codec"], t["audio_sample_rate"],
              t["audio_channels"]) for t in tracks},
            {("MP3", FIXTURE_AUDIO_RATE, 1), ("MP3", FIXTURE_AUDIO_RATE, 2)},
        )


class PackerDefaultTest(unittest.TestCase):
    """The fallback survives for third-party masters, and never fires here."""

    def test_seed_packs_with_zero_records_on_the_default(self):
        submitted, job = _SEED_JOB
        # Literal argv, independent of _SEED_ARGV: a change of tool,
        # subcommand, input, output name or flag must fail this assertion.
        self.assertEqual(submitted[0], sys.executable)
        self.assertTrue(submitted[1].endswith(
            os.path.join("tools", "picapack", "picapack.py")))
        self.assertEqual(submitted[2], "pack")
        self.assertTrue(submitted[3].endswith(
            os.path.join("fixtures", "catalog.seed.jsonl")))
        self.assertEqual(submitted[4], "-o")
        self.assertEqual(os.path.basename(submitted[5]), "seed.pack")
        self.assertEqual(len(submitted), 6)
        _SEED_CONSUMED.add("seed")
        r = job.result(timeout=AUDIO_CLI_TIMEOUT)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        audio_lines = [ln for ln in r.stdout.splitlines()
                       if ln.strip().startswith("audio")]
        # One census line per distinct (codec, channels, rate) among the
        # seeded rows, DERIVED from the master. It was two (one mono row,
        # one stereo row) while the catalog was the 213-track seed; the
        # ten shipped songs are one uniform encoder configuration, so one
        # line is the truth and a second one would mean a row disagrees.
        want_lines = catalog_descriptors()
        self.assertGreaterEqual(len(want_lines), 1)
        self.assertEqual(len(audio_lines), len(want_lines), r.stdout)
        for line in audio_lines:
            self.assertIn("(declared)", line)
        self.assertNotIn("packer default", r.stdout)

    def test_hand_written_master_still_gets_the_documented_default(self):
        """A master with no descriptor packs, and says so, at 44100/2."""
        master = {
            "format_version": 2,
            "vocabulary": [], "roles": ["PRODUCER", "WRITER"],
            "releases": [{"id": 1, "title": "No Descriptor"}],
            "tracks": [{
                "id": 1, "title": "Untitled", "line": "Nobody",
                "track_no": 1, "duration_s": 90, "album_id": 1,
                "artist_id": 1, "audio": 77,
            }],
            "assets": [],
        }
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "bare.json")
            with open(src, "w", encoding="utf-8") as fh:
                json.dump(master, fh, indent=2, sort_keys=True)
            out = os.path.join(td, "bare.pack")
            r = run(PACKER, "pack", src, "-o", out)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("packer default", r.stdout)
            self.assertIn("MP3/16-bit/%d Hz/2 ch" % FIXTURE_AUDIO_RATE, r.stdout)
            with open(out, "rb") as fh:
                img = fh.read()
        # the frame is still present and says MP3 / 16-bit / 44100 / 2 ch / 77
        nrec = struct.unpack_from("<I", img, 16)[0]
        at = struct.unpack_from("<I", img, 32)[0]
        self.assertEqual(nrec, 1)
        nframes = struct.unpack_from("<H", img, at + 34)[0]
        at += 36
        payloads = []
        for _ in range(nframes):
            fid, size = struct.unpack_from("<HH", img, at)
            if fid == 0x000A:
                payloads.append(struct.unpack_from("<HBBII", img, at + 4))
            at += 4 + size
        self.assertEqual(payloads, [(1, 2, 16, FIXTURE_AUDIO_RATE, 77)])


if __name__ == "__main__":
    unittest.main()
