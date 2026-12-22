"""test_pack.py — gate `pack-layout`, and the sole runner of the packer selftest.

PackTest.setUpClass runs tools/picapack/picapack.py --selftest in a subprocess
(which proves byte-identical repack and names each refusal case);
test_selftest_names_every_refusal asserts that every refusal is named. CTest
registers this module as `pack-layout`, so there is no second
`pack-determinism` row running the same subprocess. Then independently
parses the packed fixtures/master.sample.json output with struct — no
packer code paths — and pins the layout against docs/CATALOG.md:
magic, version, header CRC, section offsets, vocabulary entries, role
names, string folds, record cores in id order, ARTIST billing order,
CREDIT roles, LABEL, RELEASED, ISRC, TAGS bits, the USER escape hatch and
the AUDIO/AUDIO2 frames (§7.6-§7.7: 10/12 payload bytes, bare-Hz sample rate,
the asset id the core names, AUDIO2 preferred with legacy AUDIO fallback).

It then does the same for the shipped catalog (fixtures/catalog.seed.pack):
every release carries two art entries (176x176 MEDALLION, 52x52 TILE) and no
record carries art at all, the two pack runs hash equal, and the stored pixels
equal §13.4's box_downscale + quantise444 reimplemented here in integer
Python over picapack.cover_source's decoded vendored JPEG — which is what
proves the pack did not dither, stored RGB444
rather than panel levels, and did not derive either size from the other. Every
record carries exactly one AUDIO frame naming a NON-ZERO content-addressed
asset id, and the counts, the ids and the (codec, channels, rate) census are
all checked against values DERIVED from the committed fixtures
(fixtures/catalog.seed.jsonl, fixtures/catalog.assets.json,
fixtures/audio/provenance.json) instead of literals a catalogue change would
have to re-type. The numbers a catalogue change must still re-type are the
ones the docs quote, so drift stays visible — see SHIPPED_SIZE and
CommittedDocsTest. Every seeded recording row DECLARES its three audio fields
(so the packer's fallback is not load-bearing — see SeededAudioTest and the
packer's own census line), and CommittedDocsTest keeps the three-doc drift
visible.
"""
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PACKER = os.path.join(ROOT, "tools", "picapack", "picapack.py")
FIXTURE = os.path.join(ROOT, "fixtures", "master.sample.json")
SEED_JSONL = os.path.join(ROOT, "fixtures", "catalog.seed.jsonl")
SEED_PACK = os.path.join(ROOT, "fixtures", "catalog.seed.pack")

# Every CLI check below re-packs the committed fixtures into its OWN output
# file, in THIS run's temp dir. They are independent, so setUpModule submits
# them together and lets their (identical) JPEG decode and box averages
# overlap. `cli` refuses to hand a result to a call site whose argv differs
# from the submitted one, so no command is dropped or substituted: each
# assertion still runs against the result of its own unchanged subprocess.
# Both the subprocess and the wait for its future are time-bounded, and
# tearDownModule refuses to finish while any prewarmed key went unasserted.
CLI_TIMEOUT = 180  # seconds, per subprocess and per future.result()


class _CliSession:
    def __init__(self, workdir, max_workers=8):
        self.workdir = workdir
        self.pool = ThreadPoolExecutor(max_workers=max_workers)
        self.jobs = {}
        self.consumed = set()

    def out(self, name):
        return os.path.join(self.workdir, name)

    def prewarm(self, key, argv):
        if key in self.jobs:
            raise AssertionError("duplicate prewarm key %s" % key)
        self.jobs[key] = (list(argv),
                          self.pool.submit(subprocess.run, argv,
                                           capture_output=True, text=True,
                                           timeout=CLI_TIMEOUT))

    def cli(self, key, argv):
        want, future = self.jobs[key]
        if list(argv) != want:
            raise AssertionError("prewarmed CLI argv drift for %s" % key)
        self.consumed.add(key)
        return future.result(timeout=CLI_TIMEOUT)


_CLI = None
_TMP = None


def cli(key, argv):
    return _CLI.cli(key, argv)

# ---- release art, reimplemented from CATALOG.md §13.4 (integer only) ----
# This is deliberately a second implementation of the documented pipeline,
# not an import of the packer: the point is to check the bytes the packer
# wrote, so it must not share the packer's code.
COVER_SRC_MULT = 2
ART_MEDALLION, ART_TILE = 0, 1
ART_KINDS = ((ART_MEDALLION, 176), (ART_TILE, 52))
# These must equal ART_KINDS in tools/picapack/picapack.py, and they must equal
# what the wire says. They are duplicated on purpose (this file is a second
# implementation and must not import the packer), so test_art_kinds_match_the_wire
# below is the guard that keeps the duplicate honest: a mismatch is caught, not
# silently absorbed into a mis-strided crop test.
ART_FMT_RGB444 = 1
ART_DESC_LEN = 16
ART_ENTRY_LEN = 36
PANEL_LEVELS = {0, 5, 10, 15}  # an RGB222 panel level per channel

# ---- AUDIO, reimplemented from CATALOG.md §14.2 (the §7.6 wire) ----
# Duplicated on purpose, like the art constants: this file parses the bytes the
# packer wrote and must not share its code. test_audio_constants_match_the_wire
# keeps the duplicate honest.
F_AUDIO = 0x000A
F_AUDIO2 = 0x000B
AUDIO_CODEC_NONE, AUDIO_CODEC_MP3 = 0, 1
AUDIO_CODEC_WAV, AUDIO_CODEC_FLAC = 2, 3
AUDIO_PAYLOAD_LEN = 10  # codec u8, channels u8, sample_rate u32, asset u32
AUDIO_FRAME_LEN = 4 + AUDIO_PAYLOAD_LEN  # 14 bytes per record on the wire
AUDIO2_PAYLOAD_LEN = 12  # codec u16, ch u8, bits u8, rate u32, asset u32
AUDIO2_FRAME_LEN = 4 + AUDIO2_PAYLOAD_LEN  # 16 bytes per record on the wire
AUDIO_CHANNELS_MONO, AUDIO_CHANNELS_STEREO = 1, 2
AUDIO_FIXTURE_RATE = 44100  # bare Hz, never kHz
AUDIO_FIXTURE_BITS = 16


# cover_source is a JPEG decoder (picapack.cover_source): it decodes
# the vendored bytes keyed by sha256. It is imported, not reimplemented
# here — a second JPEG decoder would be a same-author copy, not an
# independent oracle. The independence that matters for the dither gate
# is in box_downscale + quantise444 below, which ARE reimplemented here
# (see the header comment). The declared libjpeg decoder is pinned by
# tools/picapack/test_cover_source.py's PINNED_104 digests for all ten
# masters, plus SeededArtTest's comparison of a repack against the
# committed catalog.seed.pack — so a decoder change fails even though
# this file's pixel oracle shares the decoder.
import importlib.util as _ilu


def _load_picapack_cover_source():
    spec = _ilu.spec_from_file_location("picapack_for_test", PACKER)
    mod = _ilu.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.cover_source


cover_source = _load_picapack_cover_source()

def setUpModule():
    """One private output directory per run; no fixed pica/build paths."""
    global _CLI, _TMP
    _TMP = tempfile.TemporaryDirectory(prefix="pica-pack-cli-")
    _CLI = _CliSession(_TMP.name)
    _CLI.prewarm("selftest", [sys.executable, PACKER, "--selftest"])
    _CLI.prewarm("sample", [sys.executable, PACKER, "pack", FIXTURE,
                            "-o", _CLI.out("sample.pica")])
    for i in range(2):
        _CLI.prewarm("seed%d" % i,
                     [sys.executable, PACKER, "pack", SEED_JSONL, "-o",
                      _CLI.out("catalog.seed.run%d.pack" % i)])
    _CLI.prewarm("check", [sys.executable, PACKER, "check", SEED_JSONL,
                           SEED_PACK])
    _CLI.prewarm("inline",
                 [sys.executable, PACKER, "--budget", "1179648", "pack",
                  SEED_JSONL, "-o", _CLI.out("inline.pack")])
    # The short budget is one byte below the committed pack; read its size
    # here only to build the same argv the assertion below builds from
    # self.committed.
    _CLI.prewarm("short",
                 [sys.executable, PACKER, "--budget",
                  str(os.path.getsize(SEED_PACK) - 1), "pack", SEED_JSONL,
                  "-o", _CLI.out("inline.short.pack")])
    _CLI.prewarm("census",
                 [sys.executable, PACKER, "pack", SEED_JSONL, "-o",
                  _CLI.out("census.declared.pack")])


def tearDownModule():
    """No future is left running, and no prewarmed assertion was skipped."""
    global _CLI, _TMP
    try:
        missing = sorted(set(_CLI.jobs) - _CLI.consumed)
        assert not missing, ("prewarmed CLI keys never asserted: %s"
                             % ", ".join(missing))
    finally:
        _CLI.pool.shutdown(wait=True)
        _CLI = None
        _TMP.cleanup()
        _TMP = None


def box_downscale(src, dst_px):
    src_px = len(src)
    step = src_px // dst_px
    n = step * step
    out = []
    for ty in range(dst_px):
        row = []
        for tx in range(dst_px):
            rs = gs = bs = 0
            for y in range(ty * step, ty * step + step):
                for x in range(tx * step, tx * step + step):
                    r, g, b = src[y][x]
                    rs += r
                    gs += g
                    bs += b
            row.append(((rs + n // 2) // n, (gs + n // 2) // n,
                        (bs + n // 2) // n))
        out.append(row)
    return out


def quantise444(v):
    return (v * 15 + 127) // 255


def art_payload(sha_hex, edge):
    """One artefact: 2*edge*edge bytes of u16 LE RGB444 pixels, no header."""
    px = box_downscale(cover_source(sha_hex, edge * COVER_SRC_MULT), edge)
    out = bytearray()
    for row in px:
        for r, g, b in row:
            out += struct.pack(
                "<H",
                (quantise444(r) << 8) | (quantise444(g) << 4)
                | quantise444(b),
            )
    return bytes(out)


def art_offset_of(img):
    """Start of the release art section, or None (CATALOG.md §7.5).

    It sits between the string table and the record section, so its start is
    arithmetic: walk the string table. Independent of the packer's code.
    """
    strings_off, records_off = u32(img, 28), u32(img, 32)
    at = strings_off
    count = u32(img, at)
    at += 4
    for _ in range(count):
        cl = u16(img, at)
        at += 2 + cl
        fl = u16(img, at)
        at += 2 + fl
    return None if at == records_off else at


def art_entries_of(img):
    """[(release_id, [(kind, w, h, fmt, payload), ...])] from the wire."""
    at = art_offset_of(img)
    if at is None:
        return []
    n = u32(img, at)
    out = []
    for i in range(n):
        e = at + 4 + i * ART_ENTRY_LEN
        rid = u32(img, e)
        kinds = []
        for k in range(len(ART_KINDS)):
            off, size = u32(img, e + 4 + k * ART_DESC_LEN), \
                u32(img, e + 8 + k * ART_DESC_LEN)
            w = u16(img, e + 12 + k * ART_DESC_LEN)
            h = u16(img, e + 14 + k * ART_DESC_LEN)
            fmt = u16(img, e + 16 + k * ART_DESC_LEN)
            kinds.append((k, w, h, fmt, img[off:off + size]))
        out.append((rid, kinds))
    return out


def records_of(img):
    """[(record_id, album_id, {frame_id: [payload, ...]})] in pack order."""
    nrec = u32(img, 16)
    at = u32(img, 32)
    out = []
    for _ in range(nrec):
        rid, album = u32(img, at), u32(img, at + 18)
        nframes = u16(img, at + 34)
        at += 36
        frames = {}
        for _ in range(nframes):
            fid, size = u16(img, at), u16(img, at + 2)
            frames.setdefault(fid, []).append(img[at + 4:at + 4 + size])
            at += 4 + size
        out.append((rid, album, frames))
    return out


def seeded_covers():
    """release_id -> cover sha256, from the committed JSONL review surface."""
    covers = {}
    with open(SEED_JSONL, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            if obj.get("table") == "release_cover":
                covers[obj["row"]["release_id"]] = \
                    obj["row"]["cover_sha256"]
    return covers


def seeded_rows(table):
    """Rows of one table from the committed JSONL review surface."""
    out = []
    with open(SEED_JSONL, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            if obj.get("table") == table:
                out.append(obj["row"])
    return out


ASSETS_JSON = os.path.join(ROOT, "fixtures", "catalog.assets.json")
PROVENANCE_JSON = os.path.join(ROOT, "fixtures", "audio", "provenance.json")


def seeded_audio_assets():
    """The committed audio manifest: fixtures/catalog.assets.json.

    The manifest is the only place the 32-bit id and the full digest appear
    together (CATALOG.md §15.2), so it is also the only honest source
    for "which ids should the wire carry" — a literal set here would pass
    while the manifest said something else.
    """
    with open(ASSETS_JSON, "r", encoding="utf-8") as fh:
        return json.load(fh)["assets"]


def recorded_audio_descriptors():
    """{recording_id: (codec, channels, rate)} of the bytes actually vendored.

    fixtures/audio/provenance.json is what the fetch step recorded about each
    file it vendored (ffprobe of the transcoded bytes), so the wire's decoder
    parameters are checked against the BYTES rather than against Discogs'
    `Mono`/`Stereo` wording — the two disagree for one track, and
    test_discogs_pressings_do_not_override_the_encoded_channels records that.
    The tuple order is the WIRE order (CATALOG.md §7.6), not the JSON's.
    """
    with open(PROVENANCE_JSON, "r", encoding="utf-8") as fh:
        prov = json.load(fh)
    out = {}
    for entry in prov.values():
        enc = entry["encoded"]
        codec = {"MP3": AUDIO_CODEC_MP3, "NONE": AUDIO_CODEC_NONE,
                 "WAV": AUDIO_CODEC_WAV, "FLAC": AUDIO_CODEC_FLAC}[enc["codec"]]
        out[entry["recording_id"]] = (codec, enc["channels"],
                                      enc["sample_rate"])
    return out


def recorded_audio_sha256():
    """{recording_id: sha256} of the bytes actually vendored.

    The manifest carries the same pair (id, sha256) and
    test_frame_asset_agrees_with_the_core checks the two agree; this map is
    the per-record view the census test needs.
    """
    with open(PROVENANCE_JSON, "r", encoding="utf-8") as fh:
        prov = json.load(fh)
    return {entry["recording_id"]: sha for sha, entry in prov.items()}


def fixture_mono_discogs_ids():
    """Discogs release ids whose recorded fixture marks the pressing `Mono`.

    The only per-release channel fact the fixtures record: the medium's
    `formats[].descriptions` (`Mono` / `Stereo`), read here verbatim rather
    than inferred.
    """
    ids = set()
    discogs = os.path.join(ROOT, "fixtures", "discogs")
    for name in sorted(os.listdir(discogs)):
        if not (name.startswith("seed-") and name.endswith(".json")):
            continue
        with open(os.path.join(discogs, name), "r", encoding="utf-8") as fh:
            data = json.load(fh)
        descriptions = [str(x).lower() for f in data.get("formats", [])
                        for x in f.get("descriptions", [])]
        if "mono" in descriptions:
            ids.add(data["id"])
    return ids


def seeded_channel_split():
    """(mono records, stereo records) the shipped catalog implies.

    Derived from the committed review surface + the recorded Discogs
    fixtures only: release -> discogs_release_id, release_track counts, and
    the `Mono` description. Nothing is assumed about the pack.
    """
    discogs_to_release = {}
    for row in seeded_rows("release"):
        if row.get("discogs_release_id") is not None:
            discogs_to_release[row["discogs_release_id"]] = row["id"]
    per_release = {}
    for row in seeded_rows("release_track"):
        per_release[row["release_id"]] = \
            per_release.get(row["release_id"], 0) + 1
    mono = sum(per_release.get(discogs_to_release[d], 0)
               for d in fixture_mono_discogs_ids() if d in discogs_to_release)
    total = sum(per_release.values())
    return mono, total - mono


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def audio_frames_of(img):
    """[(record_id, core_audio_asset, [(codec, ch, rate, asset), ...])].

    A second implementation of CATALOG.md §6 + §7.6 (no packer import), so
    the census below is read off the wire rather than out of the tool that
    wrote it.
    """
    nrec = u32(img, 16)
    at = u32(img, 32)
    out = []
    for _ in range(nrec):
        rid, core_asset = u32(img, at), u32(img, at + 30)
        nframes = u16(img, at + 34)
        at += 36
        found = []
        for _ in range(nframes):
            fid, size = u16(img, at), u16(img, at + 2)
            if fid == F_AUDIO:
                if size != AUDIO_PAYLOAD_LEN:
                    raise AssertionError(
                        "record %d AUDIO size %d, want %d"
                        % (rid, size, AUDIO_PAYLOAD_LEN))
                codec, channels, rate, asset = struct.unpack_from(
                    "<BBII", img, at + 4)
                found.append((codec, channels, rate, asset))
            at += 4 + size
        out.append((rid, core_asset, found))
    return out


def audio2_frames_of(img):
    """[(record_id, core_audio_asset, [(codec, ch, bits, rate, asset)...])].

    A second implementation of CATALOG.md §7.7 (no packer import), independent
    of the legacy AUDIO walk above."""
    nrec = u32(img, 16)
    at = u32(img, 32)
    out = []
    for _ in range(nrec):
        rid, core_asset = u32(img, at), u32(img, at + 30)
        nframes = u16(img, at + 34)
        at += 36
        found = []
        for _ in range(nframes):
            fid, size = u16(img, at), u16(img, at + 2)
            if fid == F_AUDIO2:
                if size != AUDIO2_PAYLOAD_LEN:
                    raise AssertionError(
                        "record %d AUDIO2 size %d, want %d"
                        % (rid, size, AUDIO2_PAYLOAD_LEN))
                codec, channels, bits, rate, asset = struct.unpack_from(
                    "<HBBII", img, at + 4)
                found.append((codec, channels, bits, rate, asset))
            at += 4 + size
        out.append((rid, core_asset, found))
    return out


def audio_census(img):
    """{(codec, channels, rate): records} — the reported distribution."""
    census = {}
    for _rid, _core, found in audio_frames_of(img):
        for codec, channels, rate, _asset in found:
            key = (codec, channels, rate)
            census[key] = census.get(key, 0) + 1
    return census


def crc32_ieee(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0xEDB88320 if crc & 1 else crc >> 1
    return crc ^ 0xFFFFFFFF


def folded_entries(blob, off, count):
    n = u16(blob, off)
    assert n == count, (n, count)
    at = off + 2
    names = []
    for _ in range(n):
        ln = blob[at]
        at += 1
        names.append(blob[at:at + ln].decode("ascii"))
        at += ln
    return names, at


class PackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # The single selftest invocation in the suite: CTest's `pack-layout`
        # row runs this module. Do not add a CTest `pack-determinism` row.
        r = cli("selftest", [sys.executable, PACKER, "--selftest"])
        cls.selftest_out = r.stdout + r.stderr
        assert r.returncode == 0, cls.selftest_out
        cls.pack_path = _CLI.out("sample.pica")
        r = cli("sample",
                [sys.executable, PACKER, "pack", FIXTURE,
                 "-o", cls.pack_path])
        assert r.returncode == 0, r.stdout + r.stderr
        with open(cls.pack_path, "rb") as fh:
            cls.img = fh.read()
        img = cls.img
        cls.sections = (u32(img, 20), u32(img, 24), u32(img, 28),
                        u32(img, 32), u32(img, 36))

    def test_selftest_names_every_refusal(self):
        for marker in ("byte-identical", "duplicate ISRC",
                       "missing release", "outside the vocabulary",
                       "budget", "header", "SELFTEST art:",
                       "SELFTEST audio:", "SELFTEST audio2:",
                       "unknown audio codec", "illegal for MP3",
                       "requires audio_bits_per_sample",
                       "requires a non-zero asset id"):
            self.assertIn(marker, self.selftest_out)

    def test_audio_constants_match_the_wire(self):
        # The constants at the top of this file are a second implementation;
        # if they drift from include/pica/pica.h the audio tests below would
        # compare two wrong things and pass for no reason.
        pica_h = os.path.join(ROOT, "include", "pica", "pica.h")
        with open(pica_h, "r", encoding="utf-8") as fh:
            header = fh.read()
        self.assertIn("#define PICA_FRAME_AUDIO    ((uint16_t)0x000A)",
                      header)
        self.assertIn("#define PICA_FRAME_AUDIO2   ((uint16_t)0x000B)",
                      header)
        self.assertIn("#define PICA_AUDIO_PAYLOAD_SIZE ((uint16_t)10)",
                      header)
        self.assertIn("#define PICA_AUDIO_FRAME_SIZE   ((uint16_t)14)",
                      header)
        self.assertIn("#define PICA_AUDIO2_PAYLOAD_SIZE ((uint16_t)12)",
                      header)
        self.assertIn("#define PICA_AUDIO2_FRAME_SIZE   ((uint16_t)16)",
                      header)
        self.assertIn("#define PICA_AUDIO_CODEC_MP3    ((uint8_t)1)",
                      header)
        self.assertIn(
            "#define PICA_AUDIO_DEFAULT_SAMPLE_RATE ((uint32_t)44100)", header)

    def test_sample_master_audio_frames(self):
        """One AUDIO + one AUDIO2 frame per MP3 record; the core's asset.

        fixtures/master.sample.json declares audio ids 201/202/203 and no
        parameters, so each frame is the fixture-set encoder configuration
        (MP3/16-bit/44100/stereo) and the asset id the record already named.
        """
        frames = audio_frames_of(self.img)
        frames2 = audio2_frames_of(self.img)
        self.assertEqual([rid for rid, _c, _f in frames], [1, 2, 3])
        self.assertEqual([rid for rid, _c, _f in frames2], [1, 2, 3])
        want_assets = {1: 201, 2: 202, 3: 203}
        for rid, core_asset, found in frames:
            self.assertEqual(len(found), 1, "record %d: %d AUDIO frames"
                             % (rid, len(found)))
            codec, channels, rate, asset = found[0]
            self.assertEqual((codec, channels, rate),
                             (AUDIO_CODEC_MP3, AUDIO_CHANNELS_STEREO,
                              AUDIO_FIXTURE_RATE),
                             "record %d" % rid)
            self.assertEqual(core_asset, want_assets[rid])
            self.assertEqual(asset, core_asset,
                             "record %d: frame asset != core asset" % rid)
        for rid, core_asset, found in frames2:
            self.assertEqual(len(found), 1, "record %d: %d AUDIO2 frames"
                             % (rid, len(found)))
            codec, channels, bits, rate, asset = found[0]
            self.assertEqual((codec, channels, bits, rate),
                             (AUDIO_CODEC_MP3, AUDIO_CHANNELS_STEREO,
                              AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE),
                             "record %d" % rid)
            self.assertEqual(core_asset, want_assets[rid])
            self.assertEqual(asset, core_asset,
                             "record %d: AUDIO2 asset != core asset" % rid)

    def test_sample_master_has_no_art_section(self):
        # fixtures/master.sample.json records no cover, so there is no art
        # section: the record section starts where the string table ends.
        self.assertIsNone(art_offset_of(self.img))
        self.assertEqual(art_entries_of(self.img), [])

    def test_header(self):
        img = self.img
        self.assertEqual(img[0:4], b"PICA")
        self.assertEqual(u16(img, 4), 2)  # version
        self.assertEqual(u16(img, 6), 48)  # header_size
        nv, nr = u16(img, 8), u16(img, 10)
        ns, nrec = u32(img, 12), u32(img, 16)
        vo, ro, so, reco = (u32(img, 20), u32(img, 24),
                            u32(img, 28), u32(img, 32))
        total = u32(img, 36)
        self.assertEqual((nv, nr, ns, nrec), (8, 2, 7, 3))
        self.assertEqual(vo, 48)
        self.assertLess(ro, so)
        self.assertLess(so, reco)
        self.assertEqual(total, len(img))
        self.assertEqual(u16(img, 40), 0)  # flags
        self.assertEqual(crc32_ieee(img[0:44]), u32(img, 44))
        self.sections = (vo, ro, so, reco, total)

    def test_tables(self):
        img = self.img
        vo, ro, so, reco, _ = self.sections
        vocab, end = folded_entries(img, vo, 8)
        self.assertEqual(vocab[:3], ["rock", "pop", "ambient"])
        self.assertEqual(end, ro)
        roles, end = folded_entries(img, ro, 2)
        self.assertEqual(roles, ["producer", "writer"])
        self.assertEqual(end, so)
        count = u32(img, so)
        self.assertEqual(count, 7)
        at = so + 4
        folds = []
        for _ in range(count):
            cl = u16(img, at)
            canon = img[at + 2:at + 2 + cl]
            at += 2 + cl
            fl = u16(img, at)
            fold = img[at + 2:at + 2 + fl]
            at += 2 + fl
            self.assertTrue(canon)
            self.assertTrue(fold)  # non-empty fold
            self.assertTrue(all(0x20 <= c <= 0x7E for c in fold))
            folds.append(fold.decode("ascii"))
        self.assertEqual(at, reco)
        self.assertIn("night signals", folds)
        self.assertIn("spike records", folds)
        self.strings = folds

    def test_records(self):
        img = self.img
        _, _, _, reco, _ = self.sections
        at = reco
        ids = []
        for _ in range(3):
            rid, tsid, lsid = u32(img, at), u32(img, at + 4), u32(img, at + 8)
            tno, dur = u16(img, at + 12), u32(img, at + 14)
            album, artist = u32(img, at + 18), u32(img, at + 22)
            nframes = u16(img, at + 34)
            ids.append(rid)
            at += 36
            frames = {}
            for _ in range(nframes):
                fid, size = u16(img, at), u16(img, at + 2)
                frames.setdefault(fid, []).append(img[at + 4:at + 4 + size])
                at += 4 + size
            if rid == 1:
                # billing order: 2 ARTIST frames; PRODUCER + WRITER credits
                self.assertEqual(len(frames[0x0001]), 2)
                self.assertEqual(len(frames[0x0002]), 2)
                roles = sorted(f[0] for f in frames[0x0002])
                self.assertEqual(roles, [0, 1])
                self.assertIn(0x0003, frames)  # LABEL
                self.assertIn(0x0004, frames)  # RELEASED
                y, m, d = struct.unpack("<HBB", frames[0x0004][0])
                self.assertEqual((y, m, d), (2025, 3, 14))
                self.assertEqual(frames[0x0005][0], b"CHSKR2500001")
                mask = frames[0x0007][0]
                self.assertEqual(len(mask), 1)  # 8 vocab entries
                self.assertTrue(mask[0] & 0x01)  # rock
                self.assertFalse(mask[0] & 0x02)  # pop clear
                user = frames[0x0008][0]
                nl = user[0]
                self.assertEqual(user[1:1 + nl], b"mood-note")
                self.assertEqual(user[1 + nl:], b"first take")
                self.assertTrue(dur and tno and album)
            if rid == 3:
                self.assertEqual(len(frames[0x0001]), 3)  # 3 featurings
        self.assertEqual(ids, [1, 2, 3])  # strictly increasing, id order
        self.assertEqual(at, len(img))


class SeededArtTest(unittest.TestCase):
    """The shipped catalog's release art (CATALOG.md §7.5, §13.4).

    Packs fixtures/catalog.seed.jsonl twice in two subprocesses and parses the
    result with struct only. The pixel comparison against the reimplemented
    pipeline is the dither gate: any dither inside the pack, or any stored
    panel level instead of an RGB444 quantisation, changes the bytes.
    """

    @classmethod
    def setUpClass(cls):
        cls.runs = []
        for i in range(2):
            out = _CLI.out("catalog.seed.run%d.pack" % i)
            r = cli("seed%d" % i,
                    [sys.executable, PACKER, "pack", SEED_JSONL, "-o", out])
            assert r.returncode == 0, r.stdout + r.stderr
            with open(out, "rb") as fh:
                cls.runs.append(fh.read())
        with open(SEED_PACK, "rb") as fh:
            cls.committed = fh.read()
        cls.img = cls.committed
        cls.covers = seeded_covers()
        cls.art = art_entries_of(cls.img)

    def test_two_runs_and_the_committed_pack_hash_equal(self):
        digests = {hashlib.sha256(r).hexdigest() for r in self.runs}
        self.assertEqual(len(digests), 1, "two pack runs differ")
        self.assertEqual(hashlib.sha256(self.committed).hexdigest(),
                         digests.pop())

    def test_every_release_holds_a_medallion_and_a_tile(self):
        """Each covered release -> one medallion + one tile, however many records.

        The release count is read from the committed review surface, which is
        the same file the pack was built from, and the record count from the
        image header; a catalogue that shrinks or grows therefore moves this
        test with it instead of failing on a stale literal. What must NOT
        scale with the record count is the art bill — that is the assertion
        with teeth, and it is stated per release below.
        """
        recs = records_of(self.img)
        self.assertEqual(len(recs), len(seeded_rows("release_track")))
        self.assertEqual(len(recs), u32(self.img, 16))
        self.assertEqual(len(self.covers), len(seeded_rows("release")))
        self.assertEqual([rid for rid, _k in self.art], sorted(self.covers))
        med = [(w, h, fmt, len(pl))
               for _rid, kinds in self.art
               for (k, w, h, fmt, pl) in kinds if k == ART_MEDALLION]
        tile = [(w, h, fmt, len(pl))
                for _rid, kinds in self.art
                for (k, w, h, fmt, pl) in kinds if k == ART_TILE]
        self.assertEqual(len(med), len(self.covers))
        self.assertEqual(len(tile), len(self.covers))
        self.assertEqual(set(med), {(176, 176, ART_FMT_RGB444, 2 * 176 * 176)})
        self.assertEqual(set(tile), {(52, 52, ART_FMT_RGB444, 2 * 52 * 52)})
        # not one record carries art: the bill is per release, not per track
        for rid, _album, frames in recs:
            self.assertNotIn(0x0009, frames, "record %d still carries art" % rid)

    def test_tile_and_medallion_differ_in_both_dimensions(self):
        for rid, kinds in self.art:
            med = [k for k in kinds if k[0] == ART_MEDALLION][0]
            tile = [k for k in kinds if k[0] == ART_TILE][0]
            self.assertNotEqual(med[1], tile[1], "release %d width" % rid)
            self.assertNotEqual(med[2], tile[2], "release %d height" % rid)
            self.assertEqual((med[1], med[2]), (176, 176))
            self.assertEqual((tile[1], tile[2]), (52, 52))
            # No integer ratio is asserted here on purpose: 176:52 is not a
            # multiple, and the property that matters is that neither artefact
            # is produced from the other — proven by the pixel test below.
            self.assertNotEqual(med[1] % tile[1], 0)
            write_med = ART_KINDS[0][1]
            write_tile = ART_KINDS[1][1]
            self.assertEqual((med[1], tile[1]), (write_med, write_tile),
                             "test constants disagree with the wire")
            for _k, w, h, _f, pl in (med, tile):
                px = [pl[2 * i] | (pl[2 * i + 1] << 8) for i in range(w * h)]
                self.assertTrue(all(v <= 0x0FFF for v in px),
                                "release %d: a channel wider than 4 bits" % rid)

    def test_stored_pixels_are_undithered_rgb444_from_the_documented_pipeline(self):
        cache = {}
        for rid, kinds in self.art:
            sha = self.covers[rid]
            for kind, w, h, fmt, pl in kinds:
                self.assertEqual(fmt, ART_FMT_RGB444)
                if (sha, kind) not in cache:
                    cache[(sha, kind)] = art_payload(sha, w)
                self.assertEqual(
                    pl, cache[(sha, kind)],
                    "release %d kind %d != documented pipeline (dithered?)"
                    % (rid, kind),
                )
        # One picture of each size is enough for the dither proof: panel
        # levels only would mean the image was stored for an RGB222 panel, and
        # a flat source area coming back noisy would mean a dither pass ran.
        for kind, _edge in ART_KINDS:
            _k, w, h, _f, pl = [k for k in self.art[0][1] if k[0] == kind][0]
            px = [pl[2 * i] | (pl[2 * i + 1] << 8) for i in range(w * h)]
            off_panel = [
                v for v in px
                if ((v >> 8) & 15) not in PANEL_LEVELS
                or ((v >> 4) & 15) not in PANEL_LEVELS
                or (v & 15) not in PANEL_LEVELS
            ]
            self.assertTrue(off_panel,
                            "every pixel is an RGB222 panel level: dithered")
            flat_blocks = 0
            for ty in range(h - 3):
                for tx in range(w - 3):
                    vals = {px[(ty + dy) * w + tx + dx]
                            for dy in range(4) for dx in range(4)}
                    if len(vals) == 1:
                        flat_blocks += 1
            self.assertGreater(flat_blocks, 32,
                               "no flat area survived: a dither pass ran")

    def test_tile_is_not_derived_from_the_medallion(self):
        """Neither a centre crop of the medallion nor a resize of it.

        The crop and the nearest-neighbour resize are built HERE, from the
        stored 176x176 medallion, and must both differ from the stored 52x52
        tile: the tile is box-downscaled from its own 104x104 cover master, so
        it never shares the medallion's sample grid (CATALOG.md §13.4).

        The two sizes come from the wire, not from ART_KINDS: reading a
        176-stride raster at a 144 stride would make this test compare two
        wrong-shaped buffers and pass for no reason. If ART_KINDS ever drifts
        from the wire, this raises instead of going vacuous.
        """
        med_px = ART_KINDS[0][1]
        tile_px = ART_KINDS[1][1]
        crop0 = (med_px - tile_px) // 2
        self.assertNotEqual(crop0 * 2 + tile_px, tile_px,
                            "degenerate geometry: the crop would be the whole")
        for rid, kinds in self.art:
            med = [k for k in kinds if k[0] == ART_MEDALLION][0]
            tile = [k for k in kinds if k[0] == ART_TILE][0]
            # The fixture is the wire: if these disagree with the constants,
            # every offset below is wrong and the test proves nothing.
            self.assertEqual((med[1], med[2]), (med_px, med_px),
                             "release %d medallion %dx%d, constants say %d"
                             % (rid, med[1], med[2], med_px))
            self.assertEqual((tile[1], tile[2]), (tile_px, tile_px),
                             "release %d tile %dx%d, constants say %d"
                             % (rid, tile[1], tile[2], tile_px))
            self.assertEqual(len(med[4]), 2 * med_px * med_px)
            self.assertEqual(len(tile[4]), 2 * tile_px * tile_px)
            mp = [med[4][2 * i] | (med[4][2 * i + 1] << 8)
                  for i in range(med_px * med_px)]
            tp = [tile[4][2 * i] | (tile[4][2 * i + 1] << 8)
                  for i in range(tile_px * tile_px)]
            # centre tile_px x tile_px crop of the medallion
            crop = []
            for y in range(crop0, crop0 + tile_px):
                crop.extend(mp[y * med_px + crop0:y * med_px + crop0 + tile_px])
            self.assertEqual(len(crop), len(tp))
            self.assertNotEqual(tp, crop, "release %d tile is a crop" % rid)
            # nearest-neighbour downscale of the medallion to tile_px
            nn = []
            for y in range(tile_px):
                for x in range(tile_px):
                    nn.append(mp[(y * med_px) // tile_px * med_px
                                 + (x * med_px) // tile_px])
            self.assertNotEqual(tp, nn,
                                "release %d tile is a resized medallion" % rid)

    def test_regen_command_accepts_the_committed_pack(self):
        r = cli("check",
                [sys.executable, PACKER, "check", SEED_JSONL, SEED_PACK])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("OK", r.stdout)

    def test_shipped_image_size_and_storage_budget(self):
        """Pin the size, the storage budget, and the inline-tool arithmetic.

        DEFAULT_BUDGET is a STORAGE policy cap, not the flashing tool's
        application window (docs/BUDGET.md §1): the catalog ships to block
        storage. Both numbers are pinned here, and so is the consequence that
        makes the distinction real. The consequence CHANGED when the catalog
        became ten songs with real audio: the pack (677,048 B) now fits the
        1,179,648 B window with 502,600 B to spare, so the opt-in inline path
        SUCCEEDS where it used to be refused. The inversion is asserted, not
        deleted — a shrink under the window and a quiet budget change still
        have to be told apart, and `len(self.img)` is the only literal here.

        Everything else is derived: the section arithmetic from the header
        offsets, the record count from the header, the art entry count from
        the art table, and the per-artefact cost from ART_KINDS (which the
        wire is checked against in SeededArtTest above).
        """
        img = self.img
        nrec = u32(img, 16)  # records on the wire
        nart = len(self.art)  # art entries on the wire
        art_at = art_offset_of(img)
        reco = u32(img, 32)
        # header + vocabulary + roles + strings + records+frames. The art
        # section is the gap between the string table and the records, so it
        # is what is left over (CATALOG.md §7.5).
        SECTIONS_OTHER_THAN_ART = art_at + (len(img) - reco)
        AUDIO_BYTES = nrec * AUDIO_FRAME_LEN  # 14 bytes per record on the wire
        AUDIO2_BYTES = nrec * AUDIO2_FRAME_LEN  # 16 bytes per record
        med_px, tile_px = ART_KINDS[0][1], ART_KINDS[1][1]
        ART_TABLE = 4 + nart * ART_ENTRY_LEN  # count + n entries
        ART_PIXELS = nart * (2 * med_px * med_px + 2 * tile_px * tile_px)
        DECLARED_BUDGET = 8388608  # tools/picapack/picapack.py DEFAULT_BUDGET
        # FIRMWARE/AP510DL_TEMPLATE/tools/ap510l_flash.py:21-23
        APP_MAX_SIZE = 1179648
        SHIPPED_BYTES = 677048  # DELIBERATE literal: the docs quote it

        self.assertEqual(len(self.img), SHIPPED_BYTES)
        self.assertEqual(len(self.img),
                         SECTIONS_OTHER_THAN_ART + ART_TABLE + ART_PIXELS)
        self.assertEqual(nrec, 10)
        self.assertEqual(AUDIO_BYTES, 140)  # 10 x 14, stated, not implied
        self.assertEqual(AUDIO2_BYTES, 160)  # 10 x 16, stated, not implied
        self.assertEqual(ART_PIXELS, nart * 67360)  # 67,360 B per release
        # The AUDIO + AUDIO2 bill is already inside SECTIONS_OTHER_THAN_ART:
        # 14 B + 16 B per MP3 record, so 2784 + 140 + 160 == 3084.
        self.assertEqual(SECTIONS_OTHER_THAN_ART,
                         2784 + AUDIO_BYTES + AUDIO2_BYTES)
        self.assertGreaterEqual(DECLARED_BUDGET, len(self.img))
        self.assertEqual(DECLARED_BUDGET - len(self.img), 7711560)
        # The window applies to an INLINED pack. This catalog now FITS it:
        # 502,600 B free. docs/BUDGET.md §1 still keeps inlining opt-in — the
        # window is the LAST consideration, not a reason to shrink art.
        self.assertLessEqual(len(self.img), APP_MAX_SIZE)
        self.assertEqual(APP_MAX_SIZE - len(self.img), 502600)

    def test_the_inline_path_now_fits_and_the_refusal_still_bites(self):
        """`--budget 1179648` now succeeds; a budget under the pack still refuses.

        This is the OPT-IN inline path from docs/BUDGET.md §1. Two statements
        are checked: (a) an inlined pack of this catalog is legal — the budget
        gate accepts it and does not change one byte of the image, so
        "inlining" is a transport choice and never a repack; (b) the gate
        itself still refuses, with a named reason and the pack's byte count,
        when the budget is one byte short. (b) is the negative control that
        (a) would otherwise lose: without it the inline path could stop
        checking the budget at all and both tests would pass.
        """
        out = _CLI.out("inline.pack")
        r = cli("inline",
                [sys.executable, PACKER, "--budget", "1179648", "pack",
                 SEED_JSONL, "-o", out])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn("exceeds budget", r.stderr)
        with open(out, "rb") as fh:
            inlined = fh.read()
        self.assertEqual(hashlib.sha256(inlined).hexdigest(),
                         hashlib.sha256(self.committed).hexdigest(),
                         "--budget changed the image, not just the gate")

        short = len(self.committed) - 1
        r = cli("short",
                [sys.executable, PACKER, "--budget", str(short), "pack",
                 SEED_JSONL, "-o", _CLI.out("inline.short.pack")])
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("exceeds budget %d" % short, r.stderr)
        self.assertIn(str(len(self.committed)), r.stderr)


class SeededAudioTest(unittest.TestCase):
    """The shipped catalog's AUDIO frames (CATALOG.md §7.6, §14).

    Reads the committed pack; SeededArtTest above proves that file equals a
    fresh two-run repack byte for byte, so these are the bytes a pack writes.
    """

    @classmethod
    def setUpClass(cls):
        with open(SEED_PACK, "rb") as fh:
            cls.img = fh.read()
        cls.frames = audio_frames_of(cls.img)
        cls.frames2 = audio2_frames_of(cls.img)
        cls.census = audio_census(cls.img)
        cls.assets = seeded_audio_assets()
        cls.recorded = recorded_audio_descriptors()
        cls.sha_by_rid = recorded_audio_sha256()

    def test_every_record_carries_one_audio_frame(self):
        # The record count comes from the image header and is cross-checked
        # against the review surface it was packed from: one number, two
        # independent readings, and neither of them a literal.
        self.assertEqual(len(self.frames), u32(self.img, 16))
        self.assertEqual(len(self.frames), len(seeded_rows("release_track")))
        bad = [(rid, len(found)) for _rid, _c, found in self.frames
               if len(found) != 1]
        self.assertEqual(bad, [], "records without exactly one AUDIO frame")

    def test_every_record_carries_one_audio2_frame(self):
        # ADR 0007 §2: the packer emits AUDIO for MP3 records (old-reader
        # compatibility) and AUDIO2 for every record that has audio. All ten
        # shipped records are MP3, so every one carries both.
        self.assertEqual(len(self.frames2), u32(self.img, 16))
        bad = [(rid, len(found)) for _rid, _c, found in self.frames2
               if len(found) != 1]
        self.assertEqual(bad, [], "records without exactly one AUDIO2 frame")
        by_rid = {rid: found[0] for rid, _c, found in self.frames}
        for rid, core, found in self.frames2:
            codec, channels, bits, rate, asset = found[0]
            self.assertEqual((codec, channels, bits, rate, asset),
                             (AUDIO_CODEC_MP3, AUDIO_CHANNELS_STEREO,
                              AUDIO_FIXTURE_BITS, AUDIO_FIXTURE_RATE, core),
                             "record %d AUDIO2" % rid)
            self.assertEqual(asset, by_rid[rid][3],
                             "record %d: AUDIO2 and AUDIO disagree" % rid)

    def test_frame_asset_agrees_with_the_core(self):
        disagree = [(rid, core, found[0][3])
                    for rid, core, found in self.frames
                    if found[0][3] != core]
        self.assertEqual(disagree, [])
        # One fact, two places: the core's audio_asset and the frame's asset
        # are the SAME id, and every one of them is a real content address.
        # The expected set comes from the manifest, which is where the id and
        # the digest appear together (CATALOG.md §15.2) — so a manifest
        # that disagreed with the wire fails here instead of passing on a
        # literal.
        want = {int(a["sha256"][:8], 16) for a in self.assets}
        self.assertEqual(want, {a["id"] for a in self.assets})
        self.assertEqual({core for _rid, core, _f in self.frames}, want)
        # 0 means "no audio" (CATALOG.md §6). A record naming it while the
        # store holds bytes is the exact bug this stage fixed, so it is
        # asserted absent rather than assumed.
        self.assertNotIn(0, want)
        # The manifest's `key` is the ONE-KEY-TWO-MEDIA claim (docs/AUDIO-
        # ASSETS.md §3): the same string on eMMC and on R2, derived from the
        # digest and nothing else. Nothing else in the tree checks it, and a
        # hand-typed key is exactly the kind of row that goes stale.
        self.assertEqual({a["key"] for a in self.assets},
                         {AUDIO_KEY_SHAPE.replace("<sha256>", a["sha256"])
                          for a in self.assets})

    def test_audio_census_is_complete(self):
        """Every record contributes exactly one row; the enum is respected.

        The row count is not the assertion that matters — the split test
        below is, and it passes against the shipped pack because the
        authoring master declares the descriptor per recording
        (migrations/0003_audio.sql, CATALOG.md §14.6).
        """
        self.assertEqual(sum(self.census.values()), u32(self.img, 16))
        self.assertTrue(
            {codec for codec, _ch, _rate in self.census}
            <= {AUDIO_CODEC_MP3, AUDIO_CODEC_NONE})
        self.assertTrue(
            {rate for _c, _ch, rate in self.census} <= {AUDIO_FIXTURE_RATE})

    def test_every_seeded_recording_row_declares_its_audio(self):
        """The seed must not lean on the packer's default (deliverable 3).

        This is the assertion that fails if a seeded recording row lacks
        audio_codec / audio_sample_rate / audio_channels: the values have a
        column of their own (migrations/0003_audio.sql), the seeder writes
        them, `audio_fetch` overwrites them from the bytes it vendored, and
        `rows_to_master` carries them into the master. A row that omits one
        would pack from picapack.AUDIO_DEFAULT_*, which is what this test
        forbids.
        """
        rows = seeded_rows("recording")
        self.assertEqual(len(rows), u32(self.img, 16))
        missing = [r["id"] for r in rows
                   if r.get("audio_codec") is None
                   or r.get("audio_sample_rate") is None
                   or r.get("audio_channels") is None]
        self.assertEqual(missing, [], "recording rows with no descriptor")
        self.assertEqual({r["audio_codec"] for r in rows},
                         {"MP3"})
        self.assertEqual({r["audio_sample_rate"] for r in rows},
                         {AUDIO_FIXTURE_RATE})
        # The enum is respected (`0` offline, `3` channels offline) and the
        # value is the BYTES' value per record. Both `1` and `2` still being
        # legal is asserted where it belongs — the packer's override test and
        # the sample master, which declares a mono track; this catalogue is
        # uniformly stereo because its transcodes are.
        self.assertTrue(
            {r["audio_channels"] for r in rows}
            <= {AUDIO_CHANNELS_MONO, AUDIO_CHANNELS_STEREO})
        # The declared channel count is the one the BYTES have, per record —
        # the set above only says the enum is respected. This catalogue is
        # uniformly stereo (the vendored transcodes are), so a mono row here
        # would mean a row kept a pressing description instead of what a
        # decoder will receive.
        self.assertEqual({r["id"]: r["audio_channels"] for r in rows},
                         {rid: ch for rid, (_c, ch, _r)
                          in self.recorded.items()})
        # And the wire's per-record values are THESE, not merely some member
        # of the enum: one row per record, (codec, channels, rate) equal.
        by_rid = {r["id"]: (r["audio_codec"], r["audio_channels"],
                            r["audio_sample_rate"]) for r in rows}
        for rid, _core, found in self.frames:
            codec, channels, rate, _asset = found[0]
            self.assertEqual((["NONE", "MP3"][codec], channels, rate),
                             by_rid[rid],
                             "record %d: wire != seeded row" % rid)

    def test_packer_census_reports_no_record_on_the_default(self):
        """The fallback still exists, and our seed does not use it.

        `picapack pack` prints one line per distinct census row (codec,
        channels, rate, provenance). The expected LINE COUNT is therefore
        derived from the master: one line per distinct (codec, channels,
        rate) among the seeded recording rows, which is what changed when the
        catalog became ten songs — it is one uniform encoder configuration
        now, not two. For the committed master every line must say
        `declared`; for a master that declares nothing the same line must say
        `packer default`, which is what proves the fallback is retained for
        third-party masters rather than removed.
        """
        rows = seeded_rows("recording")
        want_lines = {(r["audio_codec"], r["audio_channels"],
                       r["audio_sample_rate"]) for r in rows}
        self.assertEqual(len(want_lines), 1)  # one encode, one row
        out = _CLI.out("census.declared.pack")
        r = cli("census",
                [sys.executable, PACKER, "pack", SEED_JSONL, "-o", out])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        audio_lines = [ln for ln in r.stdout.splitlines()
                       if ln.strip().startswith("audio")]
        self.assertEqual(len(audio_lines), len(want_lines), r.stdout)
        self.assertTrue(all("(declared)" in ln for ln in audio_lines),
                        audio_lines)
        self.assertNotIn("packer default", r.stdout)

        with open(FIXTURE, "r", encoding="utf-8") as fh:
            bare = json.load(fh)
        for track in bare["tracks"]:
            for key in ("audio_codec", "audio_sample_rate",
                        "audio_channels"):
                track.pop(key, None)
        src = _CLI.out("census.bare.json")
        with open(src, "w", encoding="utf-8") as fh:
            json.dump(bare, fh, indent=2, sort_keys=True)
        r = subprocess.run(
            [sys.executable, PACKER, "pack", src, "-o",
             _CLI.out("census.bare.pack")],
            capture_output=True, text=True, timeout=CLI_TIMEOUT,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("packer default", r.stdout)

    def test_recorded_audio_is_countable_from_the_fixtures(self):
        """The derivation the census comparison below relies on.

        Kept separate so a broken derivation fails HERE, loudly, instead of
        hiding inside the census comparison. The source is
        fixtures/audio/provenance.json — what the fetch step recorded about
        the bytes it vendored (ffprobe: codec, rate, channels) — not the
        pressing description, because those two disagree for one track and the
        wire follows the BYTES.
        """
        split = {}
        for codec, channels, rate in self.recorded.values():
            split[(codec, channels, rate)] = \
                split.get((codec, channels, rate), 0) + 1
        self.assertEqual(split, {(AUDIO_CODEC_MP3, AUDIO_CHANNELS_STEREO,
                                  AUDIO_FIXTURE_RATE): len(self.recorded)})
        self.assertEqual(len(self.recorded), u32(self.img, 16))

    def test_audio_census_equals_the_recorded_audio_descriptors(self):
        """The shipped census IS the recorded audio's descriptor, per record.

        Every recording in the catalog has ONE vendored file, its id is that
        file's content address, and its decoder parameters come from the
        transcoded bytes (fixtures/audio/provenance.json). The catalogue
        happens to be uniform — MP3/44100/stereo, ten times — but that is a
        fact about this fixture set, not an assumption: the expectation is
        built from the provenance, so a mono track or a 48 kHz one would move
        it without editing a number here.

        The per-record form is checked too: the census alone would pass if two
        records swapped descriptors.
        """
        want = {(codec, channels, rate)
                for codec, channels, rate in self.recorded.values()}
        self.assertEqual({k for k in self.census}, want)
        for rid, _core, found in self.frames:
            codec, channels, rate, asset = found[0]
            self.assertEqual((codec, channels, rate), self.recorded[rid],
                             "record %d" % rid)
            self.assertEqual(asset, int(self.sha_by_rid[rid][:8], 16),
                             "record %d asset id is not its digest" % rid)

    def test_discogs_pressings_do_not_override_the_encoded_channels(self):
        """The one place the pressing description and the bytes disagree.

        A Love Supreme's recorded fixture marks the medium `Mono`, so the
        seeder's derivation (seeded_channel_split, read from
        `formats[].descriptions`) calls that track mono. The vendored transcode
        is STEREO (provenance: 2 ch), and the wire states what a decoder will
        receive, so the shipped census has no mono row at all.

        This test exists so the change of source of truth is a checked
        statement: if the audio is ever re-encoded to mono, the numbers move
        and someone has to re-derive both sides instead of finding a silently
        orphaned helper here.
        """
        discogs_mono, discogs_stereo = seeded_channel_split()
        self.assertGreater(discogs_mono, 0,
                           "no fixture marks a Mono pressing any more: this "
                           "test has lost its subject")
        mono_records = [rid for rid, _c, f in self.frames
                        if f[0][1] == AUDIO_CHANNELS_MONO]
        self.assertEqual(mono_records, [])
        self.assertEqual(discogs_mono + discogs_stereo, len(seeded_rows("recording")))

    def test_audio_bytes_are_fourteen_per_record(self):
        # audio_frames_of/audio2_frames_of already refuse a frame whose size
        # field is wrong, so every record reaching here costs 14 + 16 bytes.
        frames = [found for _rid, _core, found in self.frames]
        frames2 = [found for _rid, _core, found in self.frames2]
        nrec = u32(self.img, 16)
        self.assertEqual(len(frames), nrec)
        self.assertEqual(len(frames2), nrec)
        self.assertEqual(sum(len(f) for f in frames), nrec)
        self.assertEqual(sum(len(f) for f in frames2), nrec)
        self.assertEqual(nrec * AUDIO_FRAME_LEN, 140)  # 10 x 14
        self.assertEqual(nrec * AUDIO2_FRAME_LEN, 160)  # 10 x 16
        self.assertEqual(nrec * (AUDIO_FRAME_LEN + AUDIO2_FRAME_LEN), 300)
        # The records section is the only place these live: 30 B per MP3
        # record against a 1,290 B records+frames section, and the ART is not
        # in here at all.
        records_bytes = u32(self.img, 36) - u32(self.img, 32)
        self.assertEqual(records_bytes, 1290)
        self.assertLess(nrec * (AUDIO_FRAME_LEN + AUDIO2_FRAME_LEN),
                        records_bytes)

    def test_audio_values_are_derived(self):
        """A master that declares 48 kHz mono and an explicit NONE packs both.

        If the packer wrote one constant payload for every record, this fails:
        the three tracks below must disagree on (codec, channels, rate).
        """
        with open(FIXTURE, "r", encoding="utf-8") as fh:
            master = json.load(fh)
        master["tracks"][0]["audio_sample_rate"] = 48000
        master["tracks"][0]["audio_channels"] = 1
        master["tracks"][1]["audio_codec"] = "NONE"
        master["tracks"][1]["audio"] = 0
        out = _CLI.out("audio.override.pack")
        src = _CLI.out("audio.override.json")
        with open(src, "w", encoding="utf-8") as fh:
            json.dump(master, fh, indent=2, sort_keys=True)
        r = subprocess.run(
            [sys.executable, PACKER, "pack", src, "-o", out],
            capture_output=True, text=True, timeout=CLI_TIMEOUT,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with open(out, "rb") as fh:
            img = fh.read()
        got = {rid: found[0] for rid, _c, found in audio_frames_of(img)}
        got2 = {rid: found for rid, _c, found in audio2_frames_of(img)}
        self.assertEqual(got[1][:3], (AUDIO_CODEC_MP3, AUDIO_CHANNELS_MONO,
                                      48000))
        self.assertEqual(got[2][:3], (AUDIO_CODEC_NONE, 0, 0))
        self.assertEqual(got[3][:3], (AUDIO_CODEC_MP3,
                                      AUDIO_CHANNELS_STEREO,
                                      AUDIO_FIXTURE_RATE))
        self.assertEqual(len({got[k][:3] for k in (1, 2, 3)}), 3)
        # AUDIO2 is emitted for both MP3 tracks; the NONE track keeps AUDIO
        # only (AUDIO2 has no NONE codec and requires asset != 0).
        self.assertEqual(got2[1], [(AUDIO_CODEC_MP3, AUDIO_CHANNELS_MONO,
                                    AUDIO_FIXTURE_BITS, 48000, 201)])
        self.assertEqual(got2[2], [])
        self.assertEqual(got2[3], [(AUDIO_CODEC_MP3,
                                   AUDIO_CHANNELS_STEREO,
                                   AUDIO_FIXTURE_BITS,
                                   AUDIO_FIXTURE_RATE, 203)])

    def test_non_mp3_record_carries_only_audio2(self):
        """A WAV record has AUDIO2 and no legacy AUDIO (old-reader safe)."""
        with open(FIXTURE, "r", encoding="utf-8") as fh:
            master = json.load(fh)
        master["tracks"][0]["audio_codec"] = "WAV"
        master["tracks"][0]["audio_bits_per_sample"] = 24
        master["tracks"][0]["audio_channels"] = 1
        master["tracks"][0]["audio_sample_rate"] = 48000
        src = _CLI.out("audio.wav.json")
        out = _CLI.out("audio.wav.pack")
        with open(src, "w", encoding="utf-8") as fh:
            json.dump(master, fh, indent=2, sort_keys=True)
        r = subprocess.run(
            [sys.executable, PACKER, "pack", src, "-o", out],
            capture_output=True, text=True, timeout=CLI_TIMEOUT,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with open(out, "rb") as fh:
            img = fh.read()
        legacy = {rid: found for rid, _c, found in audio_frames_of(img)}
        modern = {rid: found for rid, _c, found in audio2_frames_of(img)}
        self.assertEqual(legacy[1], [], "WAV record carries legacy AUDIO")
        self.assertEqual(modern[1], [(AUDIO_CODEC_WAV, 1, 24, 48000, 201)])
        # A pre-000B reader skips 0x000B by size and finds no AUDIO frame on
        # record 1: safe refusal, never a wrong decode.
        self.assertEqual(legacy[2][0][:3],
                         (AUDIO_CODEC_MP3, AUDIO_CHANNELS_STEREO,
                          AUDIO_FIXTURE_RATE))

    def test_old_format_pack_vector_still_reads_as_legacy_audio(self):
        """The pre-AUDIO2 pack is a committed compatibility vector."""
        compat = os.path.join(ROOT, "fixtures", "catalog.seed.audio-v1.pack")
        with open(compat, "rb") as fh:
            old = fh.read()
        self.assertEqual(
            hashlib.sha256(old).hexdigest(),
            "0220035df81bf2a1f3c526fd5fc1de9af76bf329525cec425ba5f4336b490b4a")
        self.assertEqual(len(old), 676888)
        self.assertEqual(len(self.img), len(old) + 10 * AUDIO2_FRAME_LEN)
        old_frames = audio_frames_of(old)
        self.assertEqual(len(old_frames), u32(old, 16))
        self.assertEqual([len(f) for _r, _c, f in old_frames], [1] * 10)
        self.assertEqual(audio2_frames_of(old), [(r, c, []) for r, c, _f in old_frames])
        # every old-format frame is the frozen 10-byte MP3/44100/stereo one
        for _rid, _core, found in old_frames:
            codec, channels, rate, _asset = found[0]
            self.assertEqual((codec, channels, rate),
                             (AUDIO_CODEC_MP3, AUDIO_CHANNELS_STEREO,
                              AUDIO_FIXTURE_RATE))

    def test_unknown_codec_is_refused_before_packing(self):
        with open(FIXTURE, "r", encoding="utf-8") as fh:
            master = json.load(fh)
        master["tracks"][0]["audio_codec"] = "WMA"
        src = _CLI.out("audio.bad.json")
        with open(src, "w", encoding="utf-8") as fh:
            json.dump(master, fh, indent=2, sort_keys=True)
        r = subprocess.run(
            [sys.executable, PACKER, "pack", src,
             "-o", _CLI.out("audio.bad.pack")],
            capture_output=True, text=True, timeout=CLI_TIMEOUT,
        )
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("unknown audio codec", r.stderr)
        self.assertIn("WMA", r.stderr)


# Figures that belonged to a catalogue this repository no longer ships. Each
# one must be ABSENT from the three docs that pin the SHIPPED image. The rule
# is about BYTE COUNTS: in those three docs every figure must describe the
# 677,048 B image (or an unchanged hardware constant), because a reader cannot
# tell which artefact a bare number refers to. Figures that describe a
# different artefact — the 20-release master, the pre-AUDIO image, the 16-release
# image — are therefore out, even when they are still reproducible: those docs
# are not where a different artefact's arithmetic belongs. `docs/CATALOG.md`
# states the full seed's PACK DIGEST instead (see RETIRED_PACK_SHAS below),
# which is the falsifiable identifier and not a byte count.
STALE_DOC_LITERALS = (
    # the pre-AUDIO2 image and the AUDIO/AUDIO2 totals that replaced it
    "676,888", "676888",
    # the pre-AUDIO image and the AUDIO-frame total that replaced it
    "1,382,037", "1382037", "1,385,019", "1385019",
    # the 20-release image's over-window arithmetic and its headroom
    "202,389", "202389", "205,371", "205371",
    "7006571", "7,003,589",
    # the 20-release art bill, and the 20-release record/string bills
    "1,347,924", "1347924", "1,347,200", "1347200",
    "22,423", "22423", "11,314", "11314",
    # the 16-release shipped image that preceded the 20-release one
    "1,103,671", "1103671", "75,977", "75977",
)
# Pack digests the packer can no longer produce, so a doc that quotes one is
# quoting bytes nothing in this tree builds.
#
# `9545baa6…` is the pack from BEFORE the AUDIO frame, and it is unreachable by
# construction: `picapack.py` adds `add_frame(F_AUDIO, ...)` for every track
# unconditionally, so even a master with `audio_codec: NONE` costs 14 bytes a
# record and no flag re-creates the old image.
#
# `b08825d6…` (the pre-AUDIO2 20-release master's pack) is also retired by
# AUDIO2: the packer now emits a 16-byte AUDIO2 frame for every audio record,
# and not all twenty of that unshipped master's covers are vendored here, so
# the digest is no longer quoted in docs/CATALOG.md.
RETIRED_PACK_SHAS = (
    "b08825d6528576afb6810f2fa1d50dcd59a3085d17a33797e24c535faf62d814",
    "9545baa696b7d279db12ca29349082d7bbecdef83a86193ffc6b07c0aded3976",
    # the pre-AUDIO2 golden, retained only as fixtures/catalog.seed.audio-v1.pack
    "0220035df81bf2a1f3c526fd5fc1de9af76bf329525cec425ba5f4336b490b4a",
)
# DELIBERATE literals: the docs in SHIPPED_IMAGE_DOCS quote the shipped image
# so that a pack change which forgets them fails in the same run as the pack
# gate. A number
# derived here could not do that job — it would follow the pack silently.
SHIPPED_SIZE = "677,048"
SHIPPED_AUDIO = "56.7 MB"  # 56,683,742 B of vendored MP3, never inline
AUDIO_KEY_SHAPE = "audio/<sha256>.mp3"  # the SAME key on eMMC and on R2
# Documents that pin the SHIPPED image as evidence. `README.md` was added with
# the ten-song catalogue because it states the size, the audio volume and the
# key shape; `docs/BUDGET.md` carries the same three in its section table.
#
# `docs/CATALOG.md` is the single authority and carries the measurements block,
# so it joins this tuple. `docs/ART.md`, `docs/SEEDING.md` and
# `docs/AUDIO-ASSETS.md` were REDUCED TO POINTERS to it: they absorbed into
# `docs/CATALOG.md` §13, §12 and §15 and now say so in ten lines each. They
# therefore leave this tuple — a pointer stub cannot satisfy the assertIn below,
# and keeping them here would either force the figures to be duplicated in four
# more places (the drift this class exists to catch) or force the documents to
# be deleted to make a test pass, which is the one move this file forbids.
# The reason is recorded here rather than in a commit message because the next
# reader of this tuple is the person who needs it.
SHIPPED_IMAGE_DOCS = ("README.md", "docs/BUDGET.md", "docs/CATALOG.md")
DOCS_PINNING_THE_SHIPPED_IMAGE = SHIPPED_IMAGE_DOCS
# `docs/CATALOG.md` also quotes the digest as evidence, so the live one is
# required there (docs/BUDGET.md and README.md state the size and the audio
# line only). `docs/ART.md` and `docs/SEEDING.md` quoted it and are now
# pointers, which is why they left this tuple with the tuple above.
DOCS_QUOTING_THE_DIGEST = ("docs/CATALOG.md",)
# There is no exemption any more. `FULL_SEED_TOTALS`/`FULL_SEED_TOTALS_DOC` used
# to allow the 20-release master's byte totals in `docs/SEEDING.md` on the
# grounds that they are reproducible. They were removed with the consolidation:
# `docs/CATALOG.md` §12.7 carries that master's determinism claim as its DIGEST
# (which is the falsifiable form, and `b08825d6…` stays a live fact per
# RETIRED_PACK_SHAS) and states the over-window fact in words rather than as a
# second byte total in the same document as the shipped one. A shipped total
# and an unshipped total in one file is exactly the ambiguity this class exists
# to catch, so the exemption is gone and the rule is now absolute.
# Documents that ALSO state a byte total for an image, but are OUTSIDE the doc
# set this file pins. The tuple is EMPTY, and the emptiness is the checked
# fact: the two documents that used to drift here absorbed into
# `docs/CATALOG.md` (`docs/AUDIO.md` -> §14, the frozen wire contract -> this
# same file) and were reduced to pointers, so neither carries a retired figure
# any more. The test below still runs, and it fails in both directions: a
# document that is NOT on this list may not start quoting a retired figure, and
# a document that IS on it must still quote one. Empty is therefore a claim
# that nothing in docs/ drifts, not an allowance nobody re-reads.
DOCS_OUTSIDE_THE_WRITE_SET_STILL_DRIFTING = ()
# The same gap in SOURCE FILES that are outside this file's reach, and which
# no test can correct without editing them. Listed so the debt is checked
# rather than remembered: the test below fails the moment one of these stops
# quoting the retired figure, which means the comment was fixed and this entry
# must be deleted. The tuple is EMPTY: the debt it used to record
# (`tools/picapack/picapack.py` describing the 20-release image) was paid when
# that header was rewritten to the shipped ten-song arithmetic, and an empty
# tuple here says so instead of leaving a stale allowance behind.
SOURCES_OUTSIDE_THE_WRITE_SET_QUOTING_A_RETIRED_IMAGE = ()


class CommittedDocsTest(unittest.TestCase):
    """The committed docs must pin the SHIPPED image, and they do.

    `README.md`, `docs/BUDGET.md` and `docs/CATALOG.md` are the documents in
    this tree that quote the pack's size, its audio line or its digest as
    evidence. They drifted twice: once when the
    AUDIO frame landed, and again when the catalog became ten songs with real
    audio. A third drift is not hypothetical — the consolidation move that
    created `docs/CATALOG.md` had to correct four stale stretches of prose in
    the document it was renamed from, and the two documents that were carrying
    a retired total at the time (`docs/AUDIO.md` and the frozen wire contract)
    were the reason this class stopped claiming a fixed list of "the three
    docs". `docs/AUDIO.md` is now a pointer to `CATALOG.md` §14 and the wire
    contract IS `CATALOG.md`, so DOCS_OUTSIDE_THE_WRITE_SET_STILL_DRIFTING is
    empty — and the test below still checks both directions of that emptiness.

    A drift is made VISIBLE by these tests, never absorbed by an
    expectedFailure: a future change that alters the pack and forgets the docs
    fails here, in the same run as the pack gate, instead of leaving documents
    quoting a byte count nothing produces.

    The rule they encode: a fix must STATE the new figure, not delete the old
    one. Removing a stale number is not the same as documenting the current
    one. So each literal below is a deliberately hardcoded, current fact — a
    number derived from the pack could not detect the pack having changed.
    """

    def test_committed_docs_pin_the_shipped_image(self):
        import hashlib
        with open(SEED_PACK, "rb") as fh:
            live = hashlib.sha256(fh.read()).hexdigest()
        self.assertNotIn(live, RETIRED_PACK_SHAS)
        for rel in DOCS_PINNING_THE_SHIPPED_IMAGE:
            path = os.path.join(ROOT, rel)
            with open(path, "r", encoding="utf-8") as fh:
                text = fh.read()
            for literal in STALE_DOC_LITERALS:
                self.assertNotIn(
                    literal, text,
                    "%s still pins a retired figure %s" % (rel, literal))
            for dead in RETIRED_PACK_SHAS:
                self.assertNotIn(
                    dead, text,
                    "%s still prints a retired pack sha256" % rel)
            # A fix must state the new figure, not delete the old one.
            self.assertIn(SHIPPED_SIZE, text,
                          "%s does not state the shipped size" % rel)
            # ...and the audio line, because "the pack is 676 KB" is a very
            # different claim from "the pack is 676 KB and the 56.7 MB of
            # audio is beside it, addressed by content".
            self.assertIn(SHIPPED_AUDIO, text,
                          "%s does not state the vendored audio volume" % rel)
            self.assertIn(AUDIO_KEY_SHAPE, text,
                          "%s does not state the one-key-two-media shape" % rel)

    def test_docs_quoting_the_digest_quote_the_live_one(self):
        import hashlib
        with open(SEED_PACK, "rb") as fh:
            live = hashlib.sha256(fh.read()).hexdigest()
        for rel in DOCS_QUOTING_THE_DIGEST:
            path = os.path.join(ROOT, rel)
            with open(path, "r", encoding="utf-8") as fh:
                self.assertIn(live, fh.read(),
                              "%s does not print the shipped pack digest" % rel)

    def test_docs_outside_the_write_set_are_the_ones_that_drift(self):
        """Bound the documented gap: NOTHING outside the pin set may drift.

        Both lists are empty now, and this test is what keeps that honest. The
        documents that used to drift (`docs/AUDIO.md`, and the frozen wire
        contract that became `docs/CATALOG.md`) absorbed into `CATALOG.md` and
        were reduced to pointers; the packer's header comment was rewritten to
        the shipped ten-song arithmetic. Nothing in this tree should quote a
        retired figure any more, so a single offender appearing here is a real
        regression, not an allowance being spent.

        So the gap is pinned from both ends:
          * a document or source file NOT on these lists may not quote a
            retired figure (a new one cannot join a club that has no members);
          * one that IS listed must still quote one, so the lists cannot
            outlive the debt — an entry added here without a live debt fails
            immediately.
        """
        here = os.path.join(ROOT, "docs")
        offenders = []
        for name in sorted(os.listdir(here)):
            if not name.endswith(".md"):
                continue
            rel = "docs/" + name
            if rel in DOCS_PINNING_THE_SHIPPED_IMAGE:
                continue
            with open(os.path.join(here, name), "r", encoding="utf-8") as fh:
                text = fh.read()
            carried = [lit for lit in STALE_DOC_LITERALS if lit in text]
            carried += [sha[:8] for sha in RETIRED_PACK_SHAS
                        if sha[:8] in text]
            if carried:
                offenders.append(rel)
        self.assertEqual(
            offenders, sorted(DOCS_OUTSIDE_THE_WRITE_SET_STILL_DRIFTING),
            "a document outside SHIPPED_IMAGE_DOCS quotes a retired figure "
            "(fix it and add it to that tuple), or one that was listed is now "
            "clean (delete it from "
            "DOCS_OUTSIDE_THE_WRITE_SET_STILL_DRIFTING)")
        for rel, literals in SOURCES_OUTSIDE_THE_WRITE_SET_QUOTING_A_RETIRED_IMAGE:
            with open(os.path.join(ROOT, rel), "r", encoding="utf-8") as fh:
                text = fh.read()
            self.assertEqual(
                [lit for lit in literals if lit in text], list(literals),
                "%s no longer quotes %s, so its comment was corrected: delete "
                "it from "
                "SOURCES_OUTSIDE_THE_WRITE_SET_QUOTING_A_RETIRED_IMAGE and keep "
                "it from drifting again" % (rel, ", ".join(literals)))


class ArtSectionHelperTest(unittest.TestCase):
    """pack_art_section owns the offsets the header and CRC depend on."""

    @classmethod
    def setUpClass(cls):
        spec = _ilu.spec_from_file_location("picapack_art_helper", PACKER)
        mod = _ilu.module_from_spec(spec)
        spec.loader.exec_module(mod)
        cls.mod = mod

    def test_returns_blob_and_next_offset(self):
        art = {7: [(ART_MEDALLION, 176, b"ABC"), (ART_TILE, 52, b"DE")]}
        start = 100
        blob, nxt = self.mod.pack_art_section(art, start)
        self.assertEqual(nxt, start + len(blob))
        self.assertEqual(len(blob), 4 + ART_ENTRY_LEN + 5)
        self.assertEqual(struct.unpack_from("<I", blob, 0)[0], 1)
        payload_at = start + 4 + ART_ENTRY_LEN
        self.assertEqual(
            struct.unpack_from("<IIHHHH", blob, 8),
            (payload_at, 3, 176, 176, ART_FMT_RGB444, 0))
        self.assertEqual(
            struct.unpack_from("<IIHHHH", blob, 4 + 4 + 16),
            (payload_at + 3, 2, 52, 52, ART_FMT_RGB444, 0))
        self.assertEqual(blob[-5:], b"ABCDE")

    def test_no_art_means_no_section(self):
        self.assertEqual(self.mod.pack_art_section({}, 100), (b"", 100))


if __name__ == "__main__":
    unittest.main()
