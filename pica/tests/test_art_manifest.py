"""test_art_manifest.py — the art ADDRESS, and that it names the pack's bytes.

Owner decision, 2026-11-09: cover art is upload-first. The pack already carries
the pixels (CATALOG.md §13.2, §7.5); what was missing was the
address, so the website could bind a cover but had nothing to bind it by.

`tools/picauthor/art_publish.py` now emits, per release and per SIZE, an entry
shaped like the audio entries —

    {id, sha256, key: 'art/<sha256>.rgb444', bytes, release, release_id,
     kind, kind_id, w, h, fmt, ...}

— and writes fixtures/art/<sha256>.rgb444. This module pins the four claims
that make that useful rather than decorative, and reads them from the WIRE and
the COMMITTED FILES rather than from the generator:

* the committed manifest REPRODUCES byte for byte from the committed master
  (determinism: same input, same manifest bytes, twice);
* every art entry's sha256 is the digest of the bytes the PACK carries for that
  release and that kind (an independent struct walk of fixtures/catalog.seed.pack
  — no picapack import), so a res_chunk sender and a device receive one file;
* every published artefact on disk hashes to its own name and equals the pack's
  bytes, and there are no orphan files;
* a missing / malformed / wrong-sized / hash-contradicted artefact is a NAMED
  refusal (ART_MISSING / ART_MALFORMED / ART_SIZE / ART_DIGEST_MISMATCH), never
  a skipped release and never a blank medallion.

Run: `cd tests && python3 -m unittest -v test_art_manifest`.
"""
import contextlib
import hashlib
import importlib.util
import json
import os
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TOOLS = os.path.join(ROOT, "tools", "picauthor")
PICAUTHOR = os.path.join(TOOLS, "picauthor.py")
AUDIO_FETCH = os.path.join(TOOLS, "audio_fetch.py")
ART_PUBLISH = os.path.join(TOOLS, "art_publish.py")
PACK = os.path.join(ROOT, "fixtures", "catalog.seed.pack")
CATALOG_JSONL = os.path.join(ROOT, "fixtures", "catalog.seed.jsonl")
MANIFEST = os.path.join(ROOT, "fixtures", "catalog.assets.json")
ART_DIR = os.path.join(ROOT, "fixtures", "art")

# The wire constants this test needs, from the docs (CATALOG.md §7.5,
# CATALOG.md §13.2) and NOT from the packer: an independent reader is the point.
ART_ENTRY_LEN = 36
ART_DESC_LEN = 16
ART_FMT_RGB444 = 1
ART_KINDS = ((0, "MEDALLION", 176), (1, "TILE", 52))
ART_BYTES = {0: 2 * 176 * 176, 1: 2 * 52 * 52}


def load_art_publish():
    """tools/picauthor/art_publish.py as a module (it imports `picauthor`)."""
    if TOOLS not in sys.path:
        sys.path.insert(0, TOOLS)
    spec = importlib.util.spec_from_file_location("art_publish_under_test",
                                                  ART_PUBLISH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run(tool, *argv):
    return subprocess.run([sys.executable, tool] + list(argv),
                          capture_output=True, text=True,
                          timeout=CLI_TIMEOUT)


# The generator CLI runs below each re-derive all ten covers from the same
# committed master. They are independent (separate output directories, and
# the JSONL calls write nothing), so setUpModule submits them together and
# the assertions collect their own results. `cli` checks the argv at the
# assertion site against the submitted one: no call is dropped or swapped.
CLI_TIMEOUT = 180  # seconds, per subprocess and per future.result()
_CLI_JOBS = {}
_CLI_CONSUMED = set()
_CLI_POOL = None
_WORK = None
_REFUSAL_DB = None


def prewarm_cli(key, argv):
    if key in _CLI_JOBS or _CLI_POOL is None:
        raise AssertionError("prewarm outside setUpModule or duplicate key %s"
                             % key)
    _CLI_JOBS[key] = (list(argv),
                      _CLI_POOL.submit(subprocess.run, argv,
                                       capture_output=True, text=True,
                                       timeout=CLI_TIMEOUT))


def cli(key, argv):
    want, future = _CLI_JOBS[key]
    if list(argv) != want:
        raise AssertionError("prewarmed CLI argv drift for %s" % key)
    _CLI_CONSUMED.add(key)
    return future.result(timeout=CLI_TIMEOUT)


def job_dir(key):
    path = os.path.join(_WORK, key)
    os.makedirs(path, exist_ok=True)
    return path


def job_out(key, name="assets.json"):
    return os.path.join(job_dir(key), name)


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def art_section(img):
    """(start, end) of the art section, walked from the header alone.

    The section sits between the string table and the record section, and its
    start is arithmetic — the same rule `src/catalog.c` applies at open
    (CATALOG.md §13.5: "the section's start is `strings_off +
    pica_strings_bytes(cat)`, so the header needed no new field").
    """
    at = u32(img, 28)           # strings_off
    end = u32(img, 32)          # records_off
    count = u32(img, at)
    at += 4
    for _ in range(count):
        clen = u16(img, at)
        at += 2 + clen
        flen = u16(img, at)
        at += 2 + flen
    if at == end:
        raise AssertionError("the pack carries no art section")
    return at, end


def wire_art(img):
    """{(release_id, kind): {'w','h','fmt','payload'}} straight off the bytes.

    A second implementation of CATALOG.md §7.5 with no packer code, so the
    manifest is checked against what a device would actually be sent.
    """
    lo, hi = art_section(img)
    count = u32(img, lo)
    out = {}
    for i in range(count):
        entry = lo + 4 + i * ART_ENTRY_LEN
        rid = u32(img, entry)
        for kind, _name, _edge in ART_KINDS:
            at = entry + 4 + kind * ART_DESC_LEN
            off, size = u32(img, at), u32(img, at + 4)
            w, h, fmt, rsv = (u16(img, at + 8), u16(img, at + 10),
                              u16(img, at + 12), u16(img, at + 14))
            if rsv != 0:
                raise AssertionError("release %d kind %d: rsv = %d"
                                     % (rid, kind, rsv))
            if size != 2 * w * h:
                raise AssertionError("release %d kind %d: size %d != 2*%dx%d"
                                     % (rid, kind, size, w, h))
            if off + size > hi:
                raise AssertionError("release %d kind %d: payload outside the"
                                     " art section" % (rid, kind))
            out[(rid, kind)] = {"w": w, "h": h, "fmt": fmt,
                                "payload": img[off:off + size]}
    return out


def master_rows():
    """(releases, covers) from the committed review surface, not from a DB."""
    titles, covers = {}, {}
    with open(CATALOG_JSONL, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            if obj.get("table") == "release":
                titles[int(obj["row"]["id"])] = obj["row"].get("title")
            elif obj.get("table") == "release_cover":
                covers[int(obj["row"]["release_id"])] = \
                    obj["row"]["cover_sha256"]
    return titles, covers


def committed_manifest():
    with open(MANIFEST, "r", encoding="utf-8") as fh:
        return json.load(fh)


def seeded_db(path):
    """A master DB with the committed catalog imported into it."""
    r = run(PICAUTHOR, "--db", path, "migrate")
    assert r.returncode == 0, r.stdout + r.stderr
    r = run(PICAUTHOR, "--db", path, "import", CATALOG_JSONL)
    assert r.returncode == 0, r.stdout + r.stderr
    return path


# Seeding is the same deterministic migrate + import for every test that needs a
# master. Do it ONCE per module, keep the fixture read-only, and let the two
# tests that must mutate rows work on a private copy: shared setup, independent
# state. The byte-equality and repeat-run assertions below are unchanged.
_SHARED_TMP = None
_SHARED_DB = None


def setUpModule():
    global _SHARED_TMP, _SHARED_DB, _WORK, _REFUSAL_DB, _CLI_POOL
    _CLI_POOL = ThreadPoolExecutor(max_workers=8)
    _SHARED_TMP = tempfile.mkdtemp(prefix="pica-art-shared-")
    _SHARED_DB = seeded_db(os.path.join(_SHARED_TMP, "master.sqlite"))
    os.chmod(_SHARED_DB, 0o444)
    _WORK = tempfile.mkdtemp(prefix="pica-art-cli-")

    for key in ("manifest1", "manifest2", "artefacts"):
        job_out(key)
        prewarm_cli(key, [sys.executable, AUDIO_FETCH, "manifest",
                          "--db", _SHARED_DB, "--out", job_out(key),
                          "--art-dir", os.path.join(job_dir(key), "art")])
    for key in ("jsonl1", "jsonl2"):
        prewarm_cli(key, [sys.executable, ART_PUBLISH, "--jsonl",
                          CATALOG_JSONL, "--no-write", "--json"])

    # The refusal pair needs a DB with cover 3 gone. Seed it here, where the
    # other CLI jobs are submitted, so both runs can overlap too.
    _REFUSAL_DB = os.path.join(job_dir("refuse"), "master.sqlite")
    shutil.copyfile(_SHARED_DB, _REFUSAL_DB)
    conn = sqlite3.connect(_REFUSAL_DB)
    try:
        conn.execute("DELETE FROM release_cover WHERE release_id = 3")
        conn.commit()
    finally:
        conn.close()
    prewarm_cli("refuse",
                [sys.executable, AUDIO_FETCH, "manifest", "--db",
                 _REFUSAL_DB, "--out", job_out("refuse"),
                 "--art-dir", os.path.join(job_dir("refuse"), "art")])
    prewarm_cli("allow",
                [sys.executable, AUDIO_FETCH, "manifest", "--db",
                 _REFUSAL_DB, "--out", job_out("allow"),
                 "--art-dir", os.path.join(job_dir("allow"), "art"),
                 "--allow-missing-art", "3"])


def tearDownModule():
    global _SHARED_TMP, _SHARED_DB, _WORK, _REFUSAL_DB, _CLI_POOL
    try:
        missing = sorted(set(_CLI_JOBS) - _CLI_CONSUMED)
        assert not missing, ("prewarmed CLI keys never asserted: %s"
                             % ", ".join(missing))
    finally:
        if _CLI_POOL is not None:
            _CLI_POOL.shutdown(wait=True)
            _CLI_POOL = None
        if _SHARED_TMP is not None:
            os.chmod(_SHARED_DB, 0o644)
            shutil.rmtree(_SHARED_TMP)
            _SHARED_TMP = None
            _SHARED_DB = None
        if _WORK is not None:
            shutil.rmtree(_WORK)
            _WORK = None
        _REFUSAL_DB = None


@contextlib.contextmanager
def scratch_db():
    """(tmp dir, writable DB) copied from the read-only shared master."""
    tmp = tempfile.mkdtemp(prefix="pica-art-")
    try:
        db = os.path.join(tmp, "master.sqlite")
        shutil.copyfile(_SHARED_DB, db)
        yield tmp, db
    finally:
        shutil.rmtree(tmp)


class WireArtTest(unittest.TestCase):
    """The committed manifest against the committed pack."""

    @classmethod
    def setUpClass(cls):
        with open(PACK, "rb") as fh:
            cls.img = fh.read()
        cls.wire = wire_art(cls.img)
        cls.doc = committed_manifest()
        cls.art = cls.doc["art"]
        cls.titles, cls.covers = master_rows()

    def test_one_entry_per_release_and_kind_and_nothing_else(self):
        # Both directions: an entry the pack does not carry and an artefact the
        # manifest forgot are the same defect (a cover with no address).
        self.assertEqual({(e["release_id"], e["kind_id"]) for e in self.art},
                         set(self.wire))
        self.assertEqual(len(self.art), len(self.wire))
        self.assertEqual(len(self.art), len(self.titles) * len(ART_KINDS))

    def test_every_entry_hashes_to_the_bytes_in_the_pack(self):
        for entry in self.art:
            key = (entry["release_id"], entry["kind_id"])
            art = self.wire[key]
            digest = hashlib.sha256(art["payload"]).hexdigest()
            self.assertEqual(entry["sha256"], digest, key)
            self.assertEqual(entry["bytes"], len(art["payload"]), key)
            self.assertEqual(entry["w"], art["w"], key)
            self.assertEqual(entry["h"], art["h"], key)
            self.assertEqual(entry["fmt"], art["fmt"], key)
            self.assertEqual(entry["fmt"], ART_FMT_RGB444, key)

    def test_key_and_id_are_both_derived_from_the_digest(self):
        for entry in self.art:
            self.assertEqual(entry["key"], "art/%s.rgb444" % entry["sha256"])
            self.assertEqual(entry["id"], int(entry["sha256"][:8], 16))
            # 0 means "none" (CATALOG.md §15.1), so it cannot name art.
            self.assertNotEqual(entry["id"], 0)

    def test_kind_carries_the_doc_name_and_the_pack_geometry(self):
        names = {kind: name for kind, name, _edge in ART_KINDS}
        for entry in self.art:
            kind = entry["kind_id"]
            self.assertEqual(entry["kind"], names[kind])
            self.assertEqual((entry["w"], entry["h"]), (self.wire[
                (entry["release_id"], kind)]["w"],
                self.wire[(entry["release_id"], kind)]["h"]))
        # The two sizes are NOT derived from each other (CATALOG.md §13.4), so
        # their byte counts differ and both are the pack's own totals.
        self.assertEqual(
            sorted({e["kind"]: e["bytes"] for e in self.art}.items()),
            [("MEDALLION", 61952), ("TILE", 5408)])

    def test_entry_names_the_release_it_belongs_to(self):
        for entry in self.art:
            self.assertEqual(entry["release"], self.titles[entry["release_id"]])
            # `source_sha256` is the cover MASTER (a source), never the address.
            self.assertEqual(entry["source_sha256"],
                             self.covers[entry["release_id"]])
            self.assertNotEqual(entry["source_sha256"], entry["sha256"])

    def test_art_is_a_separate_section_from_audio(self):
        # `assets[]` is the audio section the website's mount resolves and
        # tests/test_pack.py holds to the AUDIO frames; an art row in it would
        # be a record with no audio, and the site's parseManifest rejects a row
        # whose key is not audio/<sha>.mp3.
        self.assertIn("art", self.doc)
        for row in self.doc["assets"]:
            self.assertTrue(row["key"].startswith("audio/"))
            self.assertNotIn("kind", row)
        for row in self.art:
            self.assertTrue(row["key"].startswith("art/"))


class PublishedArtefactTest(unittest.TestCase):
    """The files on disk are what a res_chunk sender would read."""

    @classmethod
    def setUpClass(cls):
        with open(PACK, "rb") as fh:
            cls.wire = wire_art(fh.read())
        cls.art = committed_manifest()["art"]

    def test_every_published_file_hashes_to_its_own_name(self):
        for entry in self.art:
            path = os.path.join(ART_DIR, entry["sha256"] + ".rgb444")
            self.assertTrue(os.path.isfile(path), path)
            with open(path, "rb") as fh:
                data = fh.read()
            self.assertEqual(len(data), entry["bytes"], path)
            self.assertEqual(hashlib.sha256(data).hexdigest(),
                             entry["sha256"], path)

    def test_published_bytes_equal_the_pack_bytes(self):
        # THE rule behind "close to where KDP can access it": publish-time
        # bytes are the device's bytes. No re-quantise, no resize, no dither.
        for entry in self.art:
            payload = self.wire[(entry["release_id"], entry["kind_id"])]["payload"]
            path = os.path.join(ART_DIR, entry["sha256"] + ".rgb444")
            with open(path, "rb") as fh:
                self.assertEqual(fh.read(), payload, path)

    def test_no_orphan_artefacts(self):
        want = {e["sha256"] + ".rgb444" for e in self.art}
        have = {n for n in os.listdir(ART_DIR) if n.endswith(".rgb444")}
        self.assertEqual(have, want)


class GeneratedManifestTest(unittest.TestCase):
    """The manifest is DERIVED: regenerating it changes nothing."""

    def test_committed_manifest_reproduces_from_the_committed_master(self):
        def argv(key):
            return [sys.executable, AUDIO_FETCH, "manifest",
                    "--db", _SHARED_DB, "--out", job_out(key),
                    "--art-dir", os.path.join(job_dir(key), "art")]

        r = cli("manifest1", argv("manifest1"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with open(job_out("manifest1"), "rb") as fh:
            got = fh.read()
        with open(MANIFEST, "rb") as fh:
            want = fh.read()
        self.assertEqual(got, want,
                         "the committed manifest is not reproduced by the"
                         " generator (audio AND art sections)")
        # And a second run is the same bytes: the digests come from the
        # pipeline, not from a clock, an RNG or a row order.
        r = cli("manifest2", argv("manifest2"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with open(job_out("manifest2"), "rb") as fh:
            self.assertEqual(fh.read(), want)

    def test_regenerated_artefacts_match_the_committed_ones(self):
        r = cli("artefacts",
                [sys.executable, AUDIO_FETCH, "manifest", "--db",
                 _SHARED_DB, "--out", job_out("artefacts"),
                 "--art-dir", os.path.join(job_dir("artefacts"), "art")])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        art_dir = os.path.join(job_dir("artefacts"), "art")
        self.assertEqual(sorted(os.listdir(art_dir)),
                         sorted(os.listdir(ART_DIR)))
        for name in sorted(os.listdir(ART_DIR)):
            with open(os.path.join(ART_DIR, name), "rb") as fh:
                want = fh.read()
            with open(os.path.join(art_dir, name), "rb") as fh:
                self.assertEqual(fh.read(), want, name)

    def test_section_is_json_from_the_review_surface_alone(self):
        # No DB, no network: the committed JSONL is enough, which is what makes
        # the section reproducible in a clean clone.
        argv = [sys.executable, ART_PUBLISH, "--jsonl", CATALOG_JSONL,
                "--no-write", "--json"]
        first = cli("jsonl1", argv)
        second = cli("jsonl2", argv)
        self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
        self.assertEqual(second.returncode, 0, second.stdout + second.stderr)
        out = [first.stdout, second.stdout]
        self.assertEqual(out[0], out[1])
        self.assertEqual(json.loads(out[0]), committed_manifest()["art"])


class RefusalTest(unittest.TestCase):
    """Absent, malformed, wrong-sized or contradicted art is NAMED."""

    @classmethod
    def setUpClass(cls):
        cls.art = load_art_publish()

    def test_absent_cover_is_named_not_skipped(self):
        with self.assertRaises(self.art.ArtRefusal) as caught:
            self.art.build_pairs([
                {"release_id": 42, "release": "No Sleeve", "cover_sha256": None},
            ])
        bad = caught.exception
        self.assertEqual(bad.code, self.art.ART_MISSING)
        self.assertEqual(bad.release_id, 42)
        self.assertIn("No Sleeve", bad.describe())
        self.assertIn("42", bad.describe())

    def test_absent_cover_can_be_declared_artless(self):
        # Absence is a decision, not an oversight: named in allow_missing it is
        # skipped, and the caller has said so out loud.
        self.assertEqual(
            self.art.build_pairs(
                [{"release_id": 42, "release": "No Sleeve",
                  "cover_sha256": None}],
                allow_missing=[42]), [])

    def test_malformed_cover_hash_is_named(self):
        # An EMPTY hash is not malformed, it is absent (`ART_MISSING`, below):
        # there is no source to derive pixels from and no address to publish.
        for bad_hash in ("not-hex", "A" * 64, "0" * 63, "ab" * 31):
            with self.assertRaises(self.art.ArtRefusal) as caught:
                self.art.build_pairs([
                    {"release_id": 7, "release": "Bad Hash",
                     "cover_sha256": bad_hash}])
            self.assertEqual(caught.exception.code, self.art.ART_MALFORMED,
                             bad_hash)
            self.assertEqual(caught.exception.release_id, 7)

    def test_wrong_size_payload_is_named(self):
        short = [(0, 176, b"\x00" * 16), (1, 52, b"\x00" * ART_BYTES[1])]
        with self.assertRaises(self.art.ArtRefusal) as caught:
            self.art.build_pairs(
                [{"release_id": 3, "release": "Short",
                  "cover_sha256": "ab" * 32}],
                payload_source=lambda _sha: short)
        self.assertEqual(caught.exception.code, self.art.ART_SIZE)
        self.assertIn("61952", caught.exception.describe())  # 2*176*176

    def test_a_missing_kind_is_named(self):
        with self.assertRaises(self.art.ArtRefusal) as caught:
            self.art.build_pairs(
                [{"release_id": 4, "release": "Half",
                  "cover_sha256": "cd" * 32}],
                payload_source=lambda _sha: [(0, 176, b"\x00" * ART_BYTES[0])])
        self.assertEqual(caught.exception.code, self.art.ART_MALFORMED)

    def test_a_declared_digest_is_verified_never_copied(self):
        sha = "ab" * 32
        pairs = self.art.build_pairs(
            [{"release_id": 5, "release": "Claimed", "cover_sha256": sha}],
            payload_source=lambda _s: [(0, 176, b"\x01" * ART_BYTES[0]),
                                       (1, 52, b"\x02" * ART_BYTES[1])])
        real = {entry["kind_id"]: entry["sha256"] for entry, _p in pairs}
        # The honest claim passes ...
        self.assertEqual(len(self.art.build_pairs(
            [{"release_id": 5, "release": "Claimed", "cover_sha256": sha}],
            declared={(5, 0): real[0], (5, 1): real[1]},
            payload_source=lambda _s: [
                (0, 176, b"\x01" * ART_BYTES[0]),
                (1, 52, b"\x02" * ART_BYTES[1])])), 2)
        # ... and a contradictory one is refused rather than trusted.
        with self.assertRaises(self.art.ArtRefusal) as caught:
            self.art.build_pairs(
                [{"release_id": 5, "release": "Claimed", "cover_sha256": sha}],
                declared={(5, 0): "0" * 64},
                payload_source=lambda _s: [
                    (0, 176, b"\x01" * ART_BYTES[0]),
                    (1, 52, b"\x02" * ART_BYTES[1])])
        self.assertEqual(caught.exception.code, self.art.ART_DIGEST_MISMATCH)
        self.assertIn("refused rather than copied",
                      caught.exception.describe())

    def test_a_pinned_art_digest_in_the_master_is_checked(self):
        # The shipped schema has no art digest; if a migration adds one it must
        # be held to the bytes. Simulated with the table `declared_art_digests`
        # reads, so the check is exercised rather than assumed.
        with scratch_db() as (tmp, db):
            conn = sqlite3.connect(db)
            conn.row_factory = sqlite3.Row
            try:
                self.assertEqual(self.art.declared_art_digests(conn), {})
                conn.execute("CREATE TABLE release_art (release_id INTEGER,"
                             " kind INTEGER, sha256 TEXT)")
                conn.execute("INSERT INTO release_art VALUES (1, 0, ?)",
                             ("0" * 64,))
                conn.commit()
                declared = self.art.declared_art_digests(conn)
                self.assertEqual(declared, {(1, 0): "0" * 64})
                with self.assertRaises(self.art.ArtRefusal) as caught:
                    self.art.manifest_section(self.art.releases_from_db(conn),
                                              write=False, declared=declared)
                self.assertEqual(caught.exception.code,
                                 self.art.ART_DIGEST_MISMATCH)
                self.assertEqual(caught.exception.release_id, 1)
                # A table with the wrong columns is refused, not ignored.
                conn.execute("DROP TABLE release_art")
                conn.execute("CREATE TABLE release_art (release_id INTEGER)")
                conn.commit()
                with self.assertRaises(self.art.ArtRefusal) as caught:
                    self.art.declared_art_digests(conn)
                self.assertEqual(caught.exception.code,
                                 self.art.ART_MALFORMED)
            finally:
                conn.close()

    def test_publish_refuses_a_file_that_belies_its_name(self):
        tmp = tempfile.mkdtemp(prefix="pica-art-")
        try:
            entry = {"sha256": "ee" * 32, "release_id": 6, "release": "Served",
                     "bytes": 4}
            path = os.path.join(tmp, entry["sha256"] + ".rgb444")
            with open(path, "wb") as fh:
                fh.write(b"junk")
            with self.assertRaises(self.art.ArtRefusal) as caught:
                self.art.publish([(entry, b"good")], out_dir=tmp)
            self.assertEqual(caught.exception.code,
                             self.art.ART_DIGEST_MISMATCH)
        finally:
            shutil.rmtree(tmp)

    def test_the_manifest_cli_refuses_and_writes_nothing(self):
        # End to end: a release whose cover row is gone cannot produce a
        # manifest — the generator names it and exits non-zero. The DB with
        # cover 3 gone is seeded in setUpModule with the other CLI jobs.
        r = cli("refuse",
                [sys.executable, AUDIO_FETCH, "manifest", "--db",
                 _REFUSAL_DB, "--out", job_out("refuse"),
                 "--art-dir", os.path.join(job_dir("refuse"), "art")])
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn(self.art.ART_MISSING, r.stderr)
        self.assertIn("'Bitches Brew'", r.stderr)
        self.assertIn("3", r.stderr)
        self.assertFalse(os.path.exists(job_out("refuse")),
                         "a refused run must not leave a manifest behind")
        # …unless the absence is declared, in which case it is skipped.
        r = cli("allow",
                [sys.executable, AUDIO_FETCH, "manifest", "--db",
                 _REFUSAL_DB, "--out", job_out("allow"),
                 "--art-dir", os.path.join(job_dir("allow"), "art"),
                 "--allow-missing-art", "3"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with open(job_out("allow"), "r", encoding="utf-8") as fh:
            doc = json.load(fh)
        self.assertEqual({e["release_id"] for e in doc["art"]},
                         {1, 6, 9, 11, 13, 15, 16, 18, 19})


if __name__ == "__main__":
    unittest.main()
