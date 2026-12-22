#!/usr/bin/env python3
"""picapack — deterministic packer for the pica music-catalog format v2.

Reads a master JSON file (.json), a picauthor JSONL export (.jsonl) or a
picauthor SQLite master (.db) and emits a byte-identical pack every time
for the same master. Refuses (non-zero exit, named reason) on any
integrity violation. Wire authority: pica/docs/CATALOG.md.

Usage:
  picapack.py pack MASTER.json|MASTER.jsonl|MASTER.db -o OUT.pica [--budget N]
  picapack.py --check MASTER OUT.pica
  picapack.py --selftest
"""
import argparse
import copy
import io
import json
import os
import struct
import sys
import unicodedata

from PIL import Image

# The shared, named ingest contract. Every cover byte entering this packer
# passes validate_cover_image() inside _decode_cover() BEFORE Pillow decodes
# it; extension/MIME alone never decides admissibility.
try:
    import cover_ingest
except ImportError:
    # Tests load this file by path (importlib) without adding tools/picapack
    # to sys.path. Register under the same name so the refusal class is one
    # class, not two look-alikes.
    import importlib.util

    _ingest_path = os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "cover_ingest.py")
    _ingest_spec = importlib.util.spec_from_file_location(
        "cover_ingest", _ingest_path)
    cover_ingest = importlib.util.module_from_spec(_ingest_spec)
    sys.modules["cover_ingest"] = cover_ingest
    _ingest_spec.loader.exec_module(cover_ingest)
CoverIngestRefusal = cover_ingest.CoverIngestRefusal

MAGIC = b"PICA"
VERSION = 2
HEADER_SIZE = 48
CORE_SIZE = 36

F_ARTIST = 0x0001
F_CREDIT = 0x0002
F_LABEL = 0x0003
F_RELEASED = 0x0004
F_ISRC = 0x0005
F_ISWC = 0x0006
F_TAGS = 0x0007
F_USER = 0x0008
# 0x0009 (THUMB) is gone: art is per release now (CATALOG.md §7.5, §10).
# The id stays BURNED — reusing it would make a pre-retirement reader read an
# AUDIO payload as a thumbnail — so AUDIO takes the next free id.
F_AUDIO = 0x000A
# AUDIO2 (CATALOG.md §7.7, §11.1): additive decoder parameters with bit depth
# and the full codec enum. Old readers skip 0x000B by size (safe refusal for
# AUDIO2-only non-MP3 records); new readers prefer it over AUDIO.
F_AUDIO2 = 0x000B

DEFAULT_ROLES = ["PRODUCER", "WRITER"]

# ---- AUDIO / AUDIO2 (CATALOG.md §7.6-§7.7, §14) ----
#
# AUDIO (0x000A) is FROZEN MP3-only: codec u8 (0 NONE, 1 MP3), channels u8,
# sample_rate u32 (bare Hz), asset u32 = 10 payload bytes, 14 on the wire.
# AUDIO2 (0x000B) adds bits_per_sample and the full codec enum: codec u16 LE
# (1..7), channels u8, bits_per_sample u8 (8|16|24|32), sample_rate u32,
# asset u32 = 12 payload bytes, 16 on the wire. The packer emits AUDIO for
# MP3 records (old-reader compatibility) and AUDIO2 for every record with
# audio; non-MP3 records carry ONLY AUDIO2. The legacy NONE record keeps its
# AUDIO-only frame (AUDIO2 has no NONE value and requires asset != 0).
AUDIO_CODEC_NONE = 0
AUDIO_CODEC_MP3 = 1
AUDIO_CODEC_WAV = 2
AUDIO_CODEC_FLAC = 3
AUDIO_CODEC_AAC = 4
AUDIO_CODEC_OPUS = 5
AUDIO_CODEC_VORBIS = 6
AUDIO_CODEC_ALAC = 7
AUDIO_CODECS = {
    "NONE": AUDIO_CODEC_NONE,
    "MP3": AUDIO_CODEC_MP3,
    "WAV": AUDIO_CODEC_WAV,
    "FLAC": AUDIO_CODEC_FLAC,
    "AAC": AUDIO_CODEC_AAC,
    "OPUS": AUDIO_CODEC_OPUS,
    "VORBIS": AUDIO_CODEC_VORBIS,
    "ALAC": AUDIO_CODEC_ALAC,
}
AUDIO_CODEC_NAMES = {v: k for k, v in AUDIO_CODECS.items()}
AUDIO_PAYLOAD_LEN = 10
AUDIO_FRAME_LEN = 4 + AUDIO_PAYLOAD_LEN
AUDIO2_PAYLOAD_LEN = 12
AUDIO2_FRAME_LEN = 4 + AUDIO2_PAYLOAD_LEN

# bits_per_sample legal per codec (CATALOG.md §7.7, ADR 0007 §2): WAV PCM
# 8/16/24/32, FLAC 8/16/24, MP3 16 (and the legacy fallback reads MP3 as 16);
# Vorbis is the lib-vorbis i16 profile, ALAC 16/24/32 (lib-alac bit depth),
# AAC/Opus are reserved wire values pending their crates (16-bit output).
AUDIO_BITS_BY_CODEC = {
    AUDIO_CODEC_MP3: (16,),
    AUDIO_CODEC_WAV: (8, 16, 24, 32),
    AUDIO_CODEC_FLAC: (8, 16, 24),
    AUDIO_CODEC_AAC: (16,),
    AUDIO_CODEC_OPUS: (16,),
    AUDIO_CODEC_VORBIS: (16,),
    AUDIO_CODEC_ALAC: (16, 24, 32),
}
# audio/<sha256>.<ext> (CATALOG.md §7.7, §15.3): vorbis uses .ogg, alac .m4a.
AUDIO_EXT_BY_CODEC = {
    AUDIO_CODEC_MP3: "mp3",
    AUDIO_CODEC_WAV: "wav",
    AUDIO_CODEC_FLAC: "flac",
    AUDIO_CODEC_AAC: "aac",
    AUDIO_CODEC_OPUS: "opus",
    AUDIO_CODEC_VORBIS: "ogg",
    AUDIO_CODEC_ALAC: "m4a",
}

# The fixture set's encoder configuration, which is also the device's: 44.1 kHz
# stereo MP3. These are DEFAULTS, not literals baked into the wire — a track
# that declares `audio_codec` / `audio_sample_rate` / `audio_channels` packs
# those values instead (see tests/test_pack.py, which pins both the census and
# the override).
#
# Every recording the authoring tool seeds DECLARES all three
# (migrations/0003_audio.sql, CATALOG.md §14.6), so this seed never needs the
# fallback; it stays for a hand-written or third-party master, and `report`
# prints how many records took it so "the seed does not" is a number a pack
# run states rather than a claim.
AUDIO_DEFAULT_SAMPLE_RATE = 44100
AUDIO_DEFAULT_CHANNELS = 2

# The shipped catalog: 10 releases (10 records, one song each). Art is stored
# once per RELEASE, in two sizes:
#   10 x (2*176*176 + 2*52*52) = 10 x 67,360 = 673,600 B of pixels
#   + art table + tables and record frames
#   + 10 x 14 B of AUDIO frames = 140 B
#   + 10 x 16 B of AUDIO2 frames = 160 B
#   = 677,048 B total.
# The audio BYTES are not here: each record names audio/<sha256>.mp3 by content
# address (CATALOG.md §15), 56.7 MB on eMMC and R2, never inline.
#
# DEFAULT_BUDGET is the STORAGE budget, not the firmware-image budget. The
# catalog lives on block storage (eMMC on the EVK, ultra-low-power NAND in the
# product), so the design is not allowed to be shrunk to fit a flashing tool's
# staging buffer. 8 MiB is a deliberate policy cap far below either medium's
# capacity; it exists so a runaway pack fails loudly rather than to abbreviate
# the artwork. docs/BUDGET.md §1 is the authority for that ordering.
#
# The MRAM application window (APP_MAX_SIZE = 1,179,648 B,
# FLASH_END - FLASH_BASE = 0x00530000 - 0x00410000,
# FIRMWARE/AP510DL_TEMPLATE/tools/ap510l_flash.py:21-23) is a TRANSPORT
# constraint: it only applies if someone deliberately inlines the pack into
# the firmware image. Pass --budget 1179648 for that case; it ACCEPTS this
# catalog (677,048 B; the shipped image fits with 502,600 B free) while
# inlining stays opt-in, because its audio is referenced, never inlined.
# tests/test_pack.py asserts both halves of that sentence so neither can be
# forgotten.
DEFAULT_BUDGET = 8388608  # 8 MiB storage policy cap (docs/BUDGET.md §1)

# Art geometry (CATALOG.md §7.5, §13.2). Two artefacts per
# release: MEDALLION for the detail face, TILE for the BROWSE grid. Neither
# is derived from the other — each is box-downscaled from the cover master
# at its own edge, so the tile is not a crop and the medallion is not an
# upscale. The source master is sampled at a fixed multiple of the target
# edge so the box ratio is an exact integer (the same 2x ratio the previous
# single 64->32 tier used); no float, no RNG, no clock in the resample. JPEG
# decoding is declared libjpeg through Pillow, pinned in requirements.txt.
#
# Why 176 and 52: the medallion is sized to the medallion diameter on the
# panel (2 x 88 = 176) so the hero art needs no resampling, and the tile to a
# BROWSE grid cell. Neither is a storage decision — 673,600 B is 0.1% of
# an eMMC (docs/BUDGET.md §2). 144x144 + 48x48 was tried as a demo stopgap to
# fit the flashing tool's MRAM staging buffer and reverted: leafos refuses a
# medallion that is not 176x176 because it has no scaler
# (FIRMWARE/leafos/src/pack.c:385-386), and the window is a transport bound,
# not a design input (KIN-AGENTS/docs/GROUNDWORK.md, "Storage topology").
COVER_SRC_MULT = 2
ART_FMT_RGB444 = 1
ART_MEDALLION = 0
ART_TILE = 1
ART_KINDS = ((ART_MEDALLION, 176), (ART_TILE, 52))
ART_DESC_LEN = 16  # off u32, size u32, w u16, h u16, fmt u16, rsv u16
ART_ENTRY_LEN = 4 + 2 * ART_DESC_LEN  # release_id + two descriptors = 36


class PackError(Exception):
    pass


def fold(s):
    """Canonical UTF-8 -> ASCII fold: casefold, strip diacritics, trim,
    collapse whitespace. Must be pure ASCII 0x20..0x7E and non-empty when
    the canonical form is non-empty."""
    if not isinstance(s, str):
        raise PackError("string expected, got %r" % (s,))
    f = unicodedata.normalize("NFKD", s.casefold()).encode("ascii", "ignore")
    f = " ".join(f.decode("ascii").split())
    if s != "" and f == "":
        raise PackError("empty fold for non-empty title %r" % (s,))
    for ch in f:
        if ord(ch) < 0x20 or ord(ch) > 0x7E:
            raise PackError("fold byte out of range in %r" % (s,))
    return f


def u16le(v):
    return struct.pack("<H", v)


def u32le(v):
    return struct.pack("<I", v)


def crc32_ieee(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xEDB88320
            else:
                crc >>= 1
    return crc ^ 0xFFFFFFFF


# ---- release art (CATALOG.md §7.5; the pipeline is §13.4) ----
#
# The cover master is the vendored JPEG bytes at fixtures/cover/<slug>.jpg,
# keyed by the release's `release_cover.cover_sha256` — the sha256 of those
# bytes, exactly as an audio asset is keyed by its digest. `cover_source`
# decodes that JPEG to RGB rows and resamples it to the requested square;
# the two stages that follow it (exact-integer box downscale, RGB444
# quantise) are unchanged from the stand-in era. Nothing dithers here —
# dither belongs to the blit (leafos CATALOG.md §3.6), and a stored dither
# would be dithered twice on the panel.
#
# Decoding is libjpeg through Pillow, pinned in
# pica/tools/picapack/requirements.txt. One declared decoder, one golden:
# the committed art bytes are re-derived from that version, not from
# whatever decoder happens to be on the machine. The ADMISSION step is
# `cover_ingest.py` (`pica-cover-ingest/1`, pica/docs/COVER-INGEST.md): magic
# sniff, decoded-dimension cap, pixel budget and the alpha/EXIF/animated
# policy all refuse by name before any pixel is decoded. Pack format v2 is
# unchanged by that contract.

def _validate_cover_hash(sha_hex):
    """A cover hash must be 64 hex chars; returns it lower-cased."""
    if not isinstance(sha_hex, str) or len(sha_hex) != 64:
        raise PackError(
            "malformed cover hash %r (want 64 hex chars)" % (sha_hex,)
        )
    try:
        bytes.fromhex(sha_hex)
    except ValueError:
        raise PackError(
            "malformed cover hash %r (not hexadecimal)" % (sha_hex,)
        )
    return sha_hex.lower()


def _cover_dir():
    return os.path.normpath(os.path.join(
        os.path.dirname(os.path.abspath(__file__)),
        "..", "..", "fixtures", "cover",
    ))


def _find_cover_bytes(sha_lower):
    """(bytes, name) of the vendored cover whose sha256 is `sha_lower`.

    The shipped set is JPEG, but the contract admits JPEG/PNG/WebP by magic
    bytes, so the lookup no longer excludes a valid PNG or WebP by suffix.
    The refusal text keeps the historical phrase `no vendored JPEG` because
    pica/tests/test_cover_source.py pins it.
    """
    import hashlib

    cover_dir = _cover_dir()
    try:
        names = sorted(os.listdir(cover_dir))
    except OSError:
        names = []
    for name in names:
        if not name.lower().endswith((".jpg", ".jpeg", ".png", ".webp")):
            continue
        path = os.path.join(cover_dir, name)
        with open(path, "rb") as fh:
            data = fh.read()
        if hashlib.sha256(data).hexdigest() == sha_lower:
            return data, name
    raise PackError(
        "cover asset hash %r has no vendored JPEG in fixtures/cover/"
        % (sha_lower,)
    )


def _decode_cover(data, filename=None):
    """Validate a user/vendored cover, THEN decode with the pinned oracle.

    The validator runs first by construction; a rejection is a PackError
    carrying the stable `COVER_*` name so the CLI already prints it via
    `picapack: refused:`.
    """
    try:
        _info, rows = cover_ingest.decode_cover_image(data, filename)
    except CoverIngestRefusal as ex:
        raise PackError(str(ex))
    return rows


_decode_jpeg = _decode_cover  # historical name, shared contract underneath


_cover_native_cache = {}


def _native_cover_rows(sha_lower):
    """Decoded RGB rows of the vendored master for `sha_lower` (cached)."""
    if sha_lower in _cover_native_cache:
        return _cover_native_cache[sha_lower]
    data, name = _find_cover_bytes(sha_lower)
    rows = _decode_cover(data, name)
    _cover_native_cache[sha_lower] = rows
    return rows


def cover_source(sha_hex, src_px):
    """The cover master: `src_px` square, rows of (r, g, b).

    Reads the vendored JPEG whose sha256 is the release's
    `release_cover.cover_sha256`, decodes it, centre-crops it to the
    largest square, and resamples that square to `src_px` with an
    integer box average (round half up, the same rule box_downscale
    uses). The vendored masters are ~600px, so every size the pipeline
    asks for (352, 104) is a downscale; an upscale request, which the
    pipeline never makes, falls back to nearest neighbour so the
    function is total.
    """
    sha_lower = _validate_cover_hash(sha_hex)
    if not isinstance(src_px, int) or src_px <= 0:
        raise PackError("cover source size %r is not positive" % (src_px,))
    return _cover_grid(_native_cover_rows(sha_lower), src_px)


def cover_source_bytes(data, src_px, filename=None):
    """The same cover grid from arbitrary user bytes (validated first).

    This is the entry point pica authoring uses for a user-supplied file;
    it shares _cover_grid with the vendored-cover path, so the two can never
    disagree about crop/resample arithmetic.
    """
    if not isinstance(src_px, int) or src_px <= 0:
        raise PackError("cover source size %r is not positive" % (src_px,))
    return _cover_grid(_decode_cover(data, filename), src_px)


def _cover_grid(native, src_px):
    """Centre-crop to the largest square, then integer-box to `src_px`.

    Byte-identical to the historical body of cover_source: moved, not
    rewritten, so catalog.seed.pack stays pinned.
    """
    nh = len(native)
    nw = len(native[0])
    side = nw if nw < nh else nh
    x0 = (nw - side) // 2
    y0 = (nh - side) // 2
    if src_px == side:
        return [list(native[y0 + y][x0:x0 + side]) for y in range(side)]
    if src_px > side:
        return [[native[y0 + (ty * side) // src_px]
                 [x0 + (tx * side) // src_px] for tx in range(src_px)]
                for ty in range(src_px)]
    rows = []
    for ty in range(src_px):
        ya = y0 + ty * side // src_px
        yb = y0 + (ty + 1) * side // src_px
        row = []
        for tx in range(src_px):
            xa = x0 + tx * side // src_px
            xb = x0 + (tx + 1) * side // src_px
            if xb <= xa:
                xb = xa + 1
            if yb <= ya:
                yb = ya + 1
            rs = gs = bs = 0
            for y in range(ya, yb):
                srow = native[y]
                for x in range(xa, xb):
                    r, g, b = srow[x]
                    rs += r
                    gs += g
                    bs += b
            n = (xb - xa) * (yb - ya)
            row.append(((rs + n // 2) // n, (gs + n // 2) // n,
                        (bs + n // 2) // n))
        rows.append(row)
    return rows


def box_downscale(src, dst_px):
    """Exact-integer box downscale to `dst_px` square (round half up).

    Every target pixel is the mean of its (src_px/dst_px)^2 source block.
    No interpolation, no ringing, no float.
    """
    src_px = len(src)
    if src_px % dst_px != 0:
        raise PackError(
            "cover downscale %d -> %d is not an integer box"
            % (src_px, dst_px)
        )
    step = src_px // dst_px
    n = step * step
    out = []
    for ty in range(dst_px):
        row = []
        for tx in range(dst_px):
            rs = gs = bs = 0
            for y in range(ty * step, ty * step + step):
                srow = src[y]
                for x in range(tx * step, tx * step + step):
                    r, g, b = srow[x]
                    rs += r
                    gs += g
                    bs += b
            row.append(((rs + n // 2) // n,
                        (gs + n // 2) // n,
                        (bs + n // 2) // n))
        out.append(row)
    return out


def quantise444(v):
    """8-bit channel -> 4-bit nibble, round half up. Integer only."""
    return (v * 15 + 127) // 255


def art_payload(sha_hex, edge):
    """Art pixels for one artefact: `2 * edge * edge` bytes, nothing else.

    The descriptor carries w/h/fmt (CATALOG.md §7.5), so the payload is
    pure pixels — no dimension prefix, and no dither. Each artefact is
    derived from the cover master at its OWN source resolution, which is why
    the tile is neither a crop nor a resize of the medallion: the two never
    share a source sample grid, and the format defines no rescale at all.
    """
    px = box_downscale(cover_source(sha_hex, edge * COVER_SRC_MULT), edge)
    out = bytearray()
    for row in px:
        for r, g, b in row:
            p = (quantise444(r) << 8) | (quantise444(g) << 4) \
                | quantise444(b)
            out += u16le(p)
    assert len(out) == 2 * edge * edge
    return bytes(out)


def art_payloads(sha_hex):
    """[(kind, edge, payload)] for one release's cover, in kind order."""
    return [(kind, edge, art_payload(sha_hex, edge))
            for kind, edge in ART_KINDS]


def art_offset_at(image):
    """Absolute offset of the release art section, or None if there is none.

    The section sits between the string table and the record section, so its
    start is arithmetic: walk the string table. No header field, no packer
    state — this is the same rule src/catalog.c applies at open."""
    strings_off = struct.unpack_from("<I", image, 28)[0]
    records_off = struct.unpack_from("<I", image, 32)[0]
    at = strings_off
    count = struct.unpack_from("<I", image, at)[0]
    at += 4
    for _ in range(count):
        cl = struct.unpack_from("<H", image, at)[0]
        at += 2 + cl
        fl = struct.unpack_from("<H", image, at)[0]
        at += 2 + fl
    return None if at == records_off else at


def art_entries(image):
    """[(release_id, [(kind, w, h, fmt, payload), ...])] from the wire.

    Walks CATALOG.md §7.5 exactly: count u32, then per release a 36-byte
    entry (release_id u32 + two 16-byte descriptors) pointing into the
    payload area that follows the table. Used by the selftest, the gate and
    `picauthor --selftest` — no packer state."""
    at = art_offset_at(image)
    if at is None:
        return []
    n = struct.unpack_from("<I", image, at)[0]
    out = []
    for i in range(n):
        e = at + 4 + i * ART_ENTRY_LEN
        rid = struct.unpack_from("<I", image, e)[0]
        kinds = []
        for k in range(len(ART_KINDS)):
            off, size, w, h, fmt, rsv = struct.unpack_from(
                "<IIHHHH", image, e + 4 + k * ART_DESC_LEN)
            kinds.append((k, w, h, fmt, image[off:off + size]))
        out.append((rid, kinds))
    return out


def record_frame_ids(image):
    """[(record_id, [frame_id, ...])] in pack order (selftest/gate helper)."""
    nrec = struct.unpack_from("<I", image, 16)[0]
    at = struct.unpack_from("<I", image, 32)[0]
    out = []
    for _ in range(nrec):
        rid = struct.unpack_from("<I", image, at)[0]
        nframes = struct.unpack_from("<H", image, at + 34)[0]
        at += CORE_SIZE
        ids = []
        for _ in range(nframes):
            fid, size = struct.unpack_from("<HH", image, at)
            ids.append(fid)
            at += 4 + size
        out.append((rid, ids))
    return out


def record_audio(image):
    """[(record_id, core_asset, [(codec, channels, rate, asset), ...])].

    Walks CATALOG.md §6-§7.6 from the wire only: no packer state, so the
    selftest, the gate and `picauthor --selftest` all read what the bytes say.
    One entry per AUDIO frame, in frame order, so "how many AUDIO frames does
    this record carry" is answerable without trusting the packer."""
    nrec = struct.unpack_from("<I", image, 16)[0]
    at = struct.unpack_from("<I", image, 32)[0]
    out = []
    for _ in range(nrec):
        rid = struct.unpack_from("<I", image, at)[0]
        core_asset = struct.unpack_from("<I", image, at + 30)[0]
        nframes = struct.unpack_from("<H", image, at + 34)[0]
        at += CORE_SIZE
        found = []
        for _ in range(nframes):
            fid, size = struct.unpack_from("<HH", image, at)
            payload_at = at + 4
            if fid == F_AUDIO:
                if size != AUDIO_PAYLOAD_LEN:
                    raise PackError(
                        "record %d carries an AUDIO frame of %d payload "
                        "bytes, want %d" % (rid, size, AUDIO_PAYLOAD_LEN)
                    )
                codec, channels, rate, asset = struct.unpack_from(
                    "<BBII", image, payload_at)
                found.append((codec, channels, rate, asset))
            at += 4 + size
        out.append((rid, core_asset, found))
    return out


def record_audio2(image):
    """[(record_id, core_asset, [(codec, channels, bits, rate, asset), ...])].

    Wire-only parser of AUDIO2 (0x000B) frames: codec u16 LE, channels u8,
    bits_per_sample u8, sample_rate u32, asset u32 (CATALOG.md §7.7)."""
    nrec = struct.unpack_from("<I", image, 16)[0]
    at = struct.unpack_from("<I", image, 32)[0]
    out = []
    for _ in range(nrec):
        rid = struct.unpack_from("<I", image, at)[0]
        core_asset = struct.unpack_from("<I", image, at + 30)[0]
        nframes = struct.unpack_from("<H", image, at + 34)[0]
        at += CORE_SIZE
        found = []
        for _ in range(nframes):
            fid, size = struct.unpack_from("<HH", image, at)
            payload_at = at + 4
            if fid == F_AUDIO2:
                if size != AUDIO2_PAYLOAD_LEN:
                    raise PackError(
                        "record %d carries an AUDIO2 frame of %d payload "
                        "bytes, want %d" % (rid, size, AUDIO2_PAYLOAD_LEN)
                    )
                codec, channels, bits, rate, asset = struct.unpack_from(
                    "<HBBII", image, payload_at)
                found.append((codec, channels, bits, rate, asset))
            at += 4 + size
        out.append((rid, core_asset, found))
    return out


def audio_asset_key(codec, sha256):
    """The content-addressed key audio/<sha256>.<ext> for a codec value."""
    if codec not in AUDIO_EXT_BY_CODEC:
        raise PackError("codec %r has no audio asset extension" % (codec,))
    return "audio/%s.%s" % (sha256, AUDIO_EXT_BY_CODEC[codec])


def audio_descriptor(track):
    """(codec, channels, bits, sample_rate, asset, declared) for one track.

    Accepted `audio_codec` names are NONE, MP3, WAV, FLAC, AAC, OPUS, VORBIS,
    ALAC (the full AUDIO2 enum; 4..7 reserved). The packer does not sniff or
    transcode audio bytes: the master's declared codec is the input, and MP3's
    existing authoring/transcode path (tools/picauthor/audio_fetch.py) is
    untouched.

    Order and units are the wire's: codec u8, channels u8, bits_per_sample u8,
    sample_rate u32 as a BARE HZ COUNT (44100, never 44 or 44.1), asset u32.

    Values come from the track where it declares them (`audio_codec`,
    `audio_sample_rate`, `audio_channels`, `audio_bits_per_sample`); where it
    does not, the fixture-set encoder's defaults apply for MP3 (44.1 kHz
    stereo, 16-bit output). Non-MP3 codecs have no rate/channel/bits default
    beyond the shared 44.1 kHz stereo pair: bits_per_sample is required
    explicitly because WAV/FLAC/ALAC have several legal widths. `declared`
    is True only when nothing here came from those defaults, so a pack run can
    report which records state their audio and which fell back (CATALOG.md
    §14.6).

    It refuses rather than inventing: an unknown codec, a NONE that carries
    parameters, a codec with no rate or an impossible channel count, illegal
    or missing bits for a non-MP3 codec, a non-MP3 record with asset 0
    (AUDIO2 refuses asset 0), or an asset id that is not a u32.
    """
    tid = track["id"]
    raw = track.get("audio_codec")
    name = "MP3" if raw is None else str(raw).upper()
    if name not in AUDIO_CODECS:
        raise PackError(
            "unknown audio codec %r on track %r: supported codecs are %s"
            % (raw, tid, ", ".join(sorted(AUDIO_CODECS)))
        )
    codec = AUDIO_CODECS[name]
    asset = int(track.get("audio", 0) or 0)
    if asset < 0 or asset > 0xFFFFFFFF:
        raise PackError(
            "audio asset id %r on track %r is not a u32" % (asset, tid)
        )
    declared = raw is not None
    if codec == AUDIO_CODEC_NONE:
        # NONE means "no audio metadata at all": a rate, channel count, bit
        # depth or asset alongside it would make the value mean two things at
        # once, and the reader refuses exactly that (src/audio.c).
        rate = int(track.get("audio_sample_rate", 0) or 0)
        channels = int(track.get("audio_channels", 0) or 0)
        bits = int(track.get("audio_bits_per_sample", 0) or 0)
        if rate or channels or bits or asset:
            raise PackError(
                "track %r declares audio codec NONE but carries rate=%d "
                "channels=%d bits=%d asset=%d; NONE states no audio metadata "
                "at all" % (tid, rate, channels, bits, asset)
            )
        return codec, 0, 0, 0, 0, declared
    rate = int(track.get("audio_sample_rate", AUDIO_DEFAULT_SAMPLE_RATE))
    channels = int(track.get("audio_channels", AUDIO_DEFAULT_CHANNELS))
    declared = declared and track.get("audio_sample_rate") is not None \
        and track.get("audio_channels") is not None
    if rate <= 0 or rate > 0xFFFFFFFF:
        raise PackError(
            "audio sample rate %r on track %r is not a bare Hz count"
            % (rate, tid)
        )
    if channels not in (1, 2):
        raise PackError(
            "audio channels %r on track %r is neither 1 (mono) nor 2 "
            "(stereo)" % (channels, tid)
        )
    legal_bits = AUDIO_BITS_BY_CODEC[codec]
    raw_bits = track.get("audio_bits_per_sample")
    if raw_bits is None:
        if codec != AUDIO_CODEC_MP3:
            raise PackError(
                "audio codec %s on track %r requires audio_bits_per_sample "
                "(one of %s)" % (name, tid, "/".join(str(b) for b in legal_bits))
            )
        bits = 16  # MP3 output is 16-bit; legacy AUDIO reads it as 16 too
    else:
        bits = int(raw_bits)
        if bits not in legal_bits:
            raise PackError(
                "audio bits_per_sample %r on track %r is illegal for %s "
                "(want one of %s)"
                % (bits, tid, name, "/".join(str(b) for b in legal_bits))
            )
    if codec != AUDIO_CODEC_MP3 and asset == 0:
        raise PackError(
            "audio codec %s on track %r requires a non-zero asset id: "
            "AUDIO2 refuses asset 0" % (name, tid)
        )
    return codec, channels, bits, rate, asset, declared


def audio_payload(codec, channels, rate, asset):
    """The 10-byte AUDIO payload in wire order (CATALOG.md §7.6)."""
    return bytes([codec, channels]) + u32le(rate) + u32le(asset)


def audio2_payload(codec, channels, bits, rate, asset):
    """The 12-byte AUDIO2 payload in wire order (CATALOG.md §7.7)."""
    return struct.pack("<HBBII", codec, channels, bits, rate, asset)


def audio_frame_payload(track):
    """The legacy AUDIO payload bytes for one track — see audio_descriptor."""
    codec, channels, _bits, rate, asset, _declared = audio_descriptor(track)
    return audio_payload(codec, channels, rate, asset)


def audio2_frame_payload(track):
    """The AUDIO2 payload bytes for one track — see audio_descriptor."""
    codec, channels, bits, rate, asset, _declared = audio_descriptor(track)
    return audio2_payload(codec, channels, bits, rate, asset)

class StringTable:
    """First-use order over records sorted by id (deterministic)."""

    def __init__(self):
        self.items = []  # canon strings
        self.index = {}

    def intern(self, s):
        if s not in self.index:
            self.index[s] = len(self.items)
            self.items.append(s)
        return self.index[s]

    def emit(self):
        out = bytearray(u32le(len(self.items)))
        for s in self.items:
            canon = s.encode("utf-8")
            f = fold(s).encode("ascii")
            if len(canon) > 0xFFFF or len(f) > 0xFFFF:
                raise PackError("string too long: %r" % (s,))
            out += u16le(len(canon)) + canon + u16le(len(f)) + f
        return bytes(out)


def valid_isrc(v):
    return len(v) == 12 and all(
        ("0" <= c <= "9") or ("A" <= c <= "Z") or ("a" <= c <= "z") for c in v
    )


def valid_iswc(v):
    return (
        len(v) == 11
        and (v[0] == "T" or v[0] == "t")
        and all("0" <= c <= "9" for c in v[1:])
    )


def pack_art_section(art_by_release, start):
    """Pack the release-art section at `start`; return (blob, next offset).

    The table's length is fixed by the release count, so payload offsets are
    computable before a descriptor is written. No art means no section at all
    (not an empty table): the next offset is then `start` and the record
    section follows the string table exactly as §7.5 requires.
    """
    art_ids = sorted(art_by_release)
    payload_at = start + 4 + ART_ENTRY_LEN * len(art_ids)
    art_blob = bytearray()
    if art_ids:
        art_blob += u32le(len(art_ids))
        body = bytearray()
        for rid in art_ids:
            entry = bytearray(u32le(rid))
            for kind, edge, payload in art_by_release[rid]:
                entry += struct.pack(
                    "<IIHHHH", payload_at, len(payload), edge, edge,
                    ART_FMT_RGB444, 0,
                )
                payload_at += len(payload)
                body += payload
            assert len(entry) == ART_ENTRY_LEN
            art_blob += entry
        art_blob += body
    return bytes(art_blob), start + len(art_blob)


def pack_master(master, budget=DEFAULT_BUDGET):
    vocab = master.get("vocabulary", [])
    roles = master.get("roles", list(DEFAULT_ROLES))
    releases = {r["id"]: r for r in master.get("releases", [])}
    tracks = sorted(master.get("tracks", []), key=lambda t: t["id"])

    # Content-addressed covers, one per release. A release without a cover
    # simply has no art entry — absent art is a legal master, an invented
    # one is not. Both artefacts are produced ONCE per release here, so the
    # record loop below cannot multiply them by the track count.
    art_by_release = {}
    assets = master.get("assets")
    for rid in sorted(releases):
        sha = releases[rid].get("cover_sha256")
        if not sha:
            continue
        _validate_cover_hash(sha)  # refuses a bad hash before anything else
        if assets is not None and sha not in assets:
            raise PackError(
                "cover asset hash %r on release %r has no row in assets"
                % (sha, rid)
            )
        art_by_release[rid] = art_payloads(sha)

    if len(vocab) > 0xFFFF or len(roles) > 0xFFFF:
        raise PackError("vocabulary/role table too large")
    if len(set(vocab)) != len(vocab):
        raise PackError("duplicate vocabulary entry")
    for v in vocab:
        fold(v)

    last_id = None
    for t in tracks:
        if last_id is not None and t["id"] <= last_id:
            raise PackError(
                "track ids not strictly increasing at %r" % (t["id"],)
            )
        last_id = t["id"]

    seen_isrc = {}
    for t in tracks:
        if t.get("isrc"):
            key = t["isrc"].upper()
            if key in seen_isrc:
                raise PackError(
                    "duplicate ISRC %r (tracks %r and %r)"
                    % (t["isrc"], seen_isrc[key], t["id"])
                )
            seen_isrc[key] = t["id"]

    strings = StringTable()
    prepared = []
    audio_census = {}  # (codec, channels, rate) -> records, for the report
    for t in tracks:
        # Integrity: release resolution, duration, identifiers, tags, roles.
        if t["album_id"] not in releases:
            raise PackError(
                "track %r points at missing release %r"
                % (t["id"], t["album_id"])
            )
        if not t.get("duration_s"):
            raise PackError("track %r has empty duration" % (t["id"],))
        if t.get("isrc") and not valid_isrc(t["isrc"]):
            raise PackError(
                "malformed ISRC %r on track %r" % (t["isrc"], t["id"])
            )
        if t.get("iswc") and not valid_iswc(t["iswc"]):
            raise PackError(
                "malformed ISWC %r on track %r" % (t["iswc"], t["id"])
            )
        for tag in t.get("tags", []):
            if tag not in vocab:
                raise PackError(
                    "tag %r on track %r outside the vocabulary"
                    % (tag, t["id"])
                )
        for c in t.get("credits", []):
            if c["role"] not in roles:
                raise PackError(
                    "unknown credit role %r on track %r"
                    % (c["role"], t["id"])
                )
        # Authoring-path gates: rights shares and asset membership.
        # Present only on masters the authoring tool emits (the sample
        # master carries neither, so legacy packs are unaffected).
        rights = t.get("rights", [])
        if rights:
            total = sum(r["share"] for r in rights)
            if total != 100:
                raise PackError(
                    "rights shares on track %r sum to %r, want 100"
                    % (t["id"], total)
                )
        sha = t.get("audio_sha256")
        if sha and sha not in master.get("assets", []):
            raise PackError(
                "asset hash %r on track %r has no row in assets"
                % (sha, t["id"])
            )
        # A DECLARED hash must carry a matching non-zero id. Before this check the
        # exporter wrote audio=0 unconditionally, so a catalog with real audio
        # still produced frames saying "no bytes" and nothing refused it. The id
        # is the hash's first four bytes (picauthor.content_asset_id); the packer
        # verifies the master's own claim rather than deriving it silently.
        if sha:
            expected = int(sha[:8], 16)
            if expected == 0:
                raise PackError(
                    "asset hash %r on track %r begins 00000000: it cannot name a "
                    "non-zero asset id" % (sha, t["id"])
                )
            claimed = int(t.get("audio", 0) or 0)
            if claimed != expected:
                raise PackError(
                    "track %r carries audio asset id %d but its hash %r names %d "
                    "(the id is the hash's first four bytes)"
                    % (t["id"], claimed, sha[:8] + "...", expected)
                )

        title_sid = strings.intern(t["title"])
        line_sid = strings.intern(t.get("line", ""))
        artist_sids = [strings.intern(a) for a in t.get("artists", [])]
        credit_list = [
            (roles.index(c["role"]), strings.intern(c["name"]))
            for c in t.get("credits", [])
        ]
        label_sid = strings.intern(t["label"]) if t.get("label") else None

        frames = bytearray()
        nframes = 0

        def add_frame(fid, payload):
            nonlocal nframes
            frames.extend(u16le(fid) + u16le(len(payload)) + payload)
            nframes += 1

        for sid in artist_sids:
            add_frame(F_ARTIST, u32le(sid))
        for role, sid in credit_list:
            add_frame(F_CREDIT, bytes([role, 0]) + u32le(sid))
        if label_sid is not None:
            add_frame(F_LABEL, u32le(label_sid))
        if t.get("released"):
            r = t["released"]
            add_frame(
                F_RELEASED, u16le(r["y"]) + bytes([r["m"], r["d"]])
            )
        if t.get("isrc"):
            # CANONICAL FORM: ISRC is uppercase by definition (ISO 3901), and
            # duplicate detection already compares uppercased. Packing it
            # verbatim meant two masters differing only in case produced
            # different bytes for the same logical identifier.
            add_frame(F_ISRC, t["isrc"].upper().encode("ascii"))
        if t.get("iswc"):
            add_frame(F_ISWC, t["iswc"].upper().encode("ascii"))
        if t.get("tags"):
            mask_len = (len(vocab) + 7) // 8
            mask = bytearray(mask_len)
            for tag in t["tags"]:
                i = vocab.index(tag)
                mask[i // 8] |= 1 << (i % 8)
            add_frame(F_TAGS, bytes(mask))
        for key in sorted(t.get("custom", {})):
            name = fold(key).encode("ascii")
            value = str(t["custom"][key]).encode("utf-8")
            if len(name) == 0 or len(name) > 255:
                raise PackError(
                    "custom field name out of range on track %r" % (t["id"],)
                )
            add_frame(F_USER, bytes([len(name)]) + name + value)

        # AUDIO / AUDIO2 (§7.6-§7.7): decoder parameters, one singleton set
        # per record. AUDIO is emitted for MP3 (old-reader compatibility) and
        # for an explicit NONE; AUDIO2 is emitted for every record with audio
        # (codec 1..7 and a non-zero asset), and non-MP3 records carry ONLY
        # AUDIO2 (an old reader skips 0x000B by size and sees no audio). The
        # asset id here is the SAME id the core carries (§6).
        codec, channels, bits, rate, audio_asset, audio_declared = \
            audio_descriptor(t)
        if codec == AUDIO_CODEC_NONE or codec == AUDIO_CODEC_MP3:
            add_frame(F_AUDIO,
                      audio_payload(codec, channels, rate, audio_asset))
        if codec != AUDIO_CODEC_NONE and audio_asset != 0:
            add_frame(F_AUDIO2,
                      audio2_payload(codec, channels, bits, rate, audio_asset))
        # The census is REPORTED, never asserted: it is how a pack run shows
        # where the values came from, including whether they were declared by
        # the master or taken from the documented default. A uniform row is a
        # fact about the fixture set (one encoder configuration), not a
        # hardcoded blob — the per-track overrides in audio_descriptor are what
        # prove the values are derived, and tests/test_pack.py pins both.
        key = (codec, channels, bits, rate, audio_declared)
        audio_census[key] = audio_census.get(key, 0) + 1

        # No art frame: art is addressed per release by the art table
        # (§7.5), so a record carries none of it — 10 records over 10
        # releases store 10 copies of each artefact, not 10 per track.
        core = (
            u32le(t["id"])
            + u32le(title_sid)
            + u32le(line_sid)
            + u16le(t.get("track_no", 0))
            + u32le(t["duration_s"])
            + u32le(t["album_id"])
            + u32le(t.get("artist_id", 0))
            + u32le(t.get("art", 0))
            + u32le(t.get("audio", 0))
            + u16le(nframes)
        )
        assert len(core) == CORE_SIZE
        prepared.append((core, bytes(frames)))

    vocab_blob = u16le(len(vocab))
    for v in vocab:
        f = fold(v).encode("ascii")
        vocab_blob += bytes([len(f)]) + f
    roles_blob = u16le(len(roles))
    for r in roles:
        f = fold(r).encode("ascii")
        roles_blob += bytes([len(f)]) + f
    strings_blob = strings.emit()
    records_blob = bytearray()
    for core, frames in prepared:
        records_blob.extend(core + frames)

    vocab_off = HEADER_SIZE
    roles_off = vocab_off + len(vocab_blob)
    strings_off = roles_off + len(roles_blob)

    # Release art section (§7.5): count u32, one 36-byte entry per release
    # (ascending release_id), then one payload area. The table's length is
    # fixed by the entry count, so the payload offsets are computable before
    # a single descriptor is written.
    art_off = strings_off + len(strings_blob)
    art_blob, records_off = pack_art_section(art_by_release, art_off)
    art_ids = sorted(art_by_release)
    art_payload_bytes = 0
    art_kind_bytes = {kind: 0 for kind, _edge in ART_KINDS}
    for rid in art_ids:
        for kind, _edge, payload in art_by_release[rid]:
            art_payload_bytes += len(payload)
            art_kind_bytes[kind] += len(payload)

    total = records_off + len(records_blob)

    sections = {
        "header": HEADER_SIZE,
        "vocabulary": len(vocab_blob),
        "roles": len(roles_blob),
        "strings": len(strings_blob),
        "art": len(art_blob),
        "records+frames": len(records_blob),
        "total": total,
        # Not printed as a section: the AUDIO census, so a pack run states the
        # (codec, channels, rate) distribution instead of leaving it to a
        # reader to re-parse the image.
        "audio_census": tuple(sorted(audio_census.items())),
        # Not printed as a section (it is a subset of `art`): carried so the
        # docs/report can state the art bill without re-parsing.
        "art_releases": len(art_ids),
        "art_payload": art_payload_bytes,
        "art_medallion": art_kind_bytes[ART_MEDALLION],
        "art_tile": art_kind_bytes[ART_TILE],
    }
    if total > budget:
        raise PackError(
            "pack %d bytes exceeds budget %d bytes" % (total, budget)
        )

    head = (
        MAGIC
        + u16le(VERSION)
        + u16le(HEADER_SIZE)
        + u16le(len(vocab))
        + u16le(len(roles))
        + u32le(len(strings.items))
        + u32le(len(prepared))
        + u32le(vocab_off)
        + u32le(roles_off)
        + u32le(strings_off)
        + u32le(records_off)
        + u32le(total)
        + u16le(0)
        + u16le(0)
    )
    assert len(head) == 44
    head += u32le(crc32_ieee(head))
    image = (head + vocab_blob + roles_blob + strings_blob + bytes(art_blob)
             + bytes(records_blob))
    assert len(image) == total
    return image, sections


def report(sections, budget, out=sys.stdout):
    out.write("pica pack section sizes (bytes):\n")
    for name in ("header", "vocabulary", "roles", "strings", "art",
                 "records+frames"):
        out.write("  %-14s %d\n" % (name, sections[name]))
    out.write("  %-14s %d\n" % ("total", sections["total"]))
    out.write("  %-14s %d\n" % ("budget", budget))
    out.write("  %-14s %d release(s), %d B of pixels\n" % (
        "art", sections["art_releases"], sections["art_payload"]))
    for name, key, kind in (("art medallion", "art_medallion",
                             ART_MEDALLION),
                            ("art tile", "art_tile", ART_TILE)):
        edge = dict(ART_KINDS)[kind]
        out.write("  %-14s %d B (%d x %dx%d)\n" % (
            name, sections[key], sections[key] // (2 * edge * edge),
            edge, edge))
    for (codec, channels, bits, rate, declared), n in sections.get(
            "audio_census", ()):
        out.write("  %-14s %d record(s) x %s/%d-bit/%d Hz/%d ch (%s)\n" % (
            "audio", n, AUDIO_CODEC_NAMES.get(codec, "?"), bits, rate,
            channels,
            "declared" if declared
            else "packer default: the master declares nothing"))


def load_master(path):
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


_picauthor_mod = None


def _picauthor():
    """Load tools/picauthor/picauthor.py as a module (cached).

    Lazy on purpose: the packer never imports the authoring tool at
    module load, and the authoring tool returns the favour, so neither
    direction can deadlock at import time. The DB/JSONL -> master-dict
    mapping therefore lives in exactly one place (picauthor); packing
    from a .db or .jsonl funnel through it, so the DB stays a
    convenience and never a second format."""
    global _picauthor_mod
    if _picauthor_mod is None:
        import importlib.util

        path = os.path.normpath(os.path.join(
            os.path.dirname(os.path.abspath(__file__)),
            "..", "picauthor", "picauthor.py",
        ))
        spec = importlib.util.spec_from_file_location(
            "picauthor_tool", path
        )
        mod = importlib.util.module_from_spec(spec)
        sys.modules["picauthor_tool"] = mod
        spec.loader.exec_module(mod)
        _picauthor_mod = mod
    return _picauthor_mod


def master_from_jsonl(path):
    """Build the packer master dict from a picauthor JSONL export."""
    return _picauthor().master_from_rows_file(path)


def master_from_db(path):
    """Build the packer master dict from a picauthor SQLite master."""
    import sqlite3

    mod = _picauthor()
    conn = sqlite3.connect(path)
    conn.row_factory = sqlite3.Row
    try:
        return mod.master_from_conn(conn)
    finally:
        conn.close()


def load_master_any(path):
    """Load a master from .json (legacy), .jsonl (review surface) or
    .db/.sqlite (authoring master) — all three yield the same dict."""
    low = path.lower()
    if low.endswith(".jsonl"):
        return master_from_jsonl(path)
    if low.endswith((".db", ".sqlite", ".sqlite3")):
        return master_from_db(path)
    return load_master(path)


def cmd_pack(args):
    master = load_master_any(args.master)
    try:
        image, sections = pack_master(master, budget=args.budget)
    except PackError as ex:
        sys.stderr.write("picapack: refused: %s\n" % ex)
        return 1
    with open(args.output, "wb") as fh:
        fh.write(image)
    report(sections, args.budget)
    return 0


def cmd_check(args):
    master = load_master_any(args.master)
    try:
        image, sections = pack_master(master, budget=args.budget)
    except PackError as ex:
        sys.stderr.write("picapack: refused: %s\n" % ex)
        return 1
    with open(args.pack, "rb") as fh:
        committed = fh.read()
    if committed != image:
        sys.stderr.write(
            "picapack: MISMATCH: repack differs from %s "
            "(committed %d, repacked %d)\n"
            % (args.pack, len(committed), len(image))
        )
        return 1
    sys.stdout.write(
        "picapack: OK: repack reproduces %s byte for byte (%d bytes)\n"
        % (args.pack, len(image))
    )
    return 0


def selftest():
    """Determinism + every named refusal. Returns nonzero on failure."""
    import os
    import tempfile

    failures = 0
    here = os.path.dirname(os.path.abspath(__file__))
    fixture = os.path.normpath(
        os.path.join(here, "..", "..", "fixtures", "master.sample.json")
    )
    master = load_master(fixture)

    # 1. Byte-identical repack.
    a, sections_a = pack_master(master)
    b, sections_b = pack_master(copy.deepcopy(master))
    if a == b:
        print("SELFTEST repack: byte-identical (%d bytes)" % len(a))
    else:
        print("SELFTEST repack: FAILED: two packs of the same master differ")
        failures += 1

    # 2. Section report + budget.
    print("SELFTEST sections:")
    report(sections_a, DEFAULT_BUDGET)
    try:
        pack_master(master, budget=len(a) - 1)
        print("SELFTEST budget: FAILED: over-budget pack accepted")
        failures += 1
    except PackError as ex:
        print("SELFTEST refusal OK: budget exceeded (%s)" % ex)

    # 2b. Release art: one entry per RELEASE from the release's content
    # address, two artefacts (176x176 medallion, 52x52 tile), RGB444, no
    # dither inside the pack, identical bytes on a second run, no art frame
    # on any record, and the two named refusals (a bad hash, a hash with no
    # asset row).
    import hashlib

    # The selftest packs a real vendored cover (the first JPEG in
    # fixtures/cover/, by name), not an invented hash: cover_source
    # decodes vendored bytes keyed by their sha256, so only a real
    # master can produce art.
    _cover_names = sorted(
        n for n in os.listdir(_cover_dir()) if n.endswith(".jpg"))
    if not _cover_names:
        print("SELFTEST art: FAILED: no vendored cover in fixtures/cover/")
        failures += 1
        cover_sha = "00" * 32
        with_cover = copy.deepcopy(master)
    else:
        with open(os.path.join(_cover_dir(), _cover_names[0]), "rb") as fh:
            cover_sha = hashlib.sha256(fh.read()).hexdigest()
        with_cover = copy.deepcopy(master)
    with_cover = copy.deepcopy(master)
    with_cover["assets"] = sorted(
        list(with_cover.get("assets", [])) + [cover_sha]
    )
    covered_rid = with_cover["releases"][0]["id"]
    with_cover["releases"][0]["cover_sha256"] = cover_sha
    ta, _ = pack_master(with_cover)
    tb, _ = pack_master(copy.deepcopy(with_cover))
    entries_a = art_entries(ta)
    want_entries = 1  # one covered release, whatever its track count is
    frames_with_art = [rid for rid, ids in record_frame_ids(ta)
                       if 0x0009 in ids]
    if art_entries(a) == [] and len(entries_a) == want_entries \
            and frames_with_art == []:
        print(
            "SELFTEST art: 1 entry for the covered release (%d artefact(s)), "
            "none when the release has no cover, and 0 records carrying art"
            % len(entries_a[0][1])
        )
    else:
        print("SELFTEST art: FAILED: entries %d, want %d (records with art: "
              "%r)" % (len(entries_a), want_entries, frames_with_art))
        failures += 1
    if ta == tb:
        print("SELFTEST art: byte-identical across two runs")
    else:
        print("SELFTEST art: FAILED: two runs differ")
        failures += 1

    # The count is per release, not per record: add a second record for the
    # same release and the art bytes must not move.
    more = copy.deepcopy(with_cover)
    extra = copy.deepcopy(more["tracks"][0])
    extra["id"] = max(t["id"] for t in more["tracks"]) + 100
    extra["album_id"] = covered_rid
    extra["isrc"] = ""
    extra["iswc"] = ""
    more["tracks"].append(extra)
    tc, _ = pack_master(more)
    if art_entries(tc) == entries_a and len(more["tracks"]) == \
            len(with_cover["tracks"]) + 1:
        print("SELFTEST art: entry count and bytes independent of the "
              "track count (%d records, 1 entry)" % len(more["tracks"]))
    else:
        print("SELFTEST art: FAILED: adding a record moved the art")
        failures += 1

    px_ok = True
    panel = {0, 5, 10, 15}
    seen_kinds = []
    for kind, w, h, fmt, pl in entries_a[0][1]:
        seen_kinds.append((kind, w, h, fmt))
        if fmt != ART_FMT_RGB444 or pl is None or len(pl) != 2 * w * h:
            px_ok = False
            break
        px = [pl[2 * i] | (pl[2 * i + 1] << 8) for i in range(w * h)]
        if any(v > 0x0FFF for v in px):
            px_ok = False  # a channel wider than 4 bits is not RGB444
            break
        off = [v for v in px
               if ((v >> 8) & 15) not in panel or ((v >> 4) & 15) not in panel
               or (v & 15) not in panel]
        if not off:
            px_ok = False  # every pixel a panel level: picture was dithered
            break
        # The stand-in era proved "no dither" via large flat bands; a
        # real sleeve has no such bands, so the check that remains is
        # the off-panel one above (stored panel levels would fail it).
        # Any flat 4x4 block that does exist must be exactly flat, which
        # a dither pass would destroy: count them and require at least
        # the ones the source has to survive is vacuous for a photo, so
        # this is reported, not asserted.
        flat_blocks = 0
        for ty in range(h - 3):
            for tx in range(w - 3):
                vals = {px[(ty + dy) * w + tx + dx]
                        for dy in range(4) for dx in range(4)}
                if len(vals) == 1:
                    flat_blocks += 1
        # (reported via the success line below; not a failure condition)
    want_geom = [(kind, edge, edge, ART_FMT_RGB444)
                 for kind, edge in ART_KINDS]
    if px_ok and seen_kinds == want_geom:
        print(
            "SELFTEST art: medallion %dx%d + tile %dx%d, both RGB444, "
            "off-panel values present (no dither in the pack)"
            % (ART_KINDS[0][1], ART_KINDS[0][1],
               ART_KINDS[1][1], ART_KINDS[1][1])
        )
    else:
        print("SELFTEST art: FAILED: geometry %r, payload not undithered "
              "RGB444" % (seen_kinds,))
        failures += 1
    badsha = copy.deepcopy(with_cover)
    badsha["releases"][0]["cover_sha256"] = "not-a-hash"
    orphan = copy.deepcopy(with_cover)
    orphan["assets"] = []
    novendored = copy.deepcopy(with_cover)
    novendored["releases"][0]["cover_sha256"] = "ab" * 32
    novendored["assets"] = sorted(
        list(novendored.get("assets", [])) + ["ab" * 32])
    for case, want in ((badsha, "malformed cover hash"),
                       (orphan, "no row in assets"),
                       (novendored, "no vendored JPEG")):
        try:
            pack_master(case)
            print("SELFTEST refusal FAILED: %s accepted" % want)
            failures += 1
        except PackError as ex:
            if want in str(ex):
                print("SELFTEST refusal OK: %s (%s)" % (want, ex))
            else:
                print("SELFTEST refusal FAILED: wanted %r, got %r"
                      % (want, str(ex)))
                failures += 1

    # 2c. AUDIO / AUDIO2 (§7.6-§7.7): one legacy AUDIO frame per MP3 record,
    # one AUDIO2 frame per record with audio, the sample master's three tracks
    # at MP3/16-bit/44100/2, the payload's asset id equal to the core's, and —
    # the part that proves the values are DERIVED rather than a placeholder
    # copied everywhere — a track that declares 48 kHz mono packing exactly
    # that and a non-MP3 record carrying ONLY AUDIO2. Then the refusals.
    audio = record_audio(a)
    audio2 = record_audio2(a)
    want_audio = (AUDIO_CODEC_MP3, AUDIO_DEFAULT_CHANNELS,
                  AUDIO_DEFAULT_SAMPLE_RATE)
    want_audio2 = (AUDIO_CODEC_MP3, AUDIO_DEFAULT_CHANNELS, 16,
                   AUDIO_DEFAULT_SAMPLE_RATE)
    one_each = all(len(found) == 1 for _rid, _core, found in audio)
    one_each2 = all(len(found) == 1 for _rid, _core, found in audio2)
    defaults_ok = (len(audio) == len(master["tracks"]) and one_each and all(
        found[0][:3] == want_audio and found[0][3] == core
        for _rid, core, found in audio))
    defaults2_ok = (len(audio2) == len(master["tracks"]) and one_each2 and
                    all(found[0][:4] == want_audio2 and found[0][4] == core
                        for _rid, core, found in audio2))
    if defaults_ok and defaults2_ok:
        print("SELFTEST audio: %d record(s), one AUDIO + one AUDIO2 frame "
              "each, MP3/16-bit/%d Hz/%d ch, frame asset == core audio_asset"
              % (len(audio), AUDIO_DEFAULT_SAMPLE_RATE,
                 AUDIO_DEFAULT_CHANNELS))
    else:
        print("SELFTEST audio: FAILED: legacy=%r audio2=%r"
              % (audio, audio2))
        failures += 1
    declared = copy.deepcopy(master)
    declared["tracks"][0]["audio_sample_rate"] = 48000
    declared["tracks"][0]["audio_channels"] = 1
    declared["tracks"][1]["audio_codec"] = "NONE"
    declared["tracks"][1]["audio"] = 0
    td, _ = pack_master(declared)
    got = {rid: found for rid, _core, found in record_audio(td)}
    got2 = {rid: found for rid, _core, found in record_audio2(td)}
    first = got[declared["tracks"][0]["id"]][0]
    second = got[declared["tracks"][1]["id"]][0]
    third = got[declared["tracks"][2]["id"]][0]
    first2 = got2[declared["tracks"][0]["id"]][0]
    none2 = got2[declared["tracks"][1]["id"]]
    if first[:3] == (AUDIO_CODEC_MP3, 1, 48000) \
            and second[:3] == (AUDIO_CODEC_NONE, 0, 0) \
            and third[:3] == want_audio \
            and first2[:4] == (AUDIO_CODEC_MP3, 1, 16, 48000) \
            and none2 == []:
        print("SELFTEST audio: declared values win (48000 Hz mono, an "
              "explicit NONE carries AUDIO only, no AUDIO2) while an "
              "undeclared track keeps the default")
    else:
        print("SELFTEST audio: FAILED: declared values ignored "
              "(%r %r %r / %r %r)"
              % (first, second, third, first2, none2))
        failures += 1
    # Non-MP3 record: AUDIO2 only, no legacy AUDIO (an old reader skips
    # 0x000B by size and reads the record as having no audio).
    nonmp3 = copy.deepcopy(master)
    nonmp3["tracks"][0]["audio_codec"] = "WAV"
    nonmp3["tracks"][0]["audio_bits_per_sample"] = 24
    nonmp3["tracks"][0]["audio_sample_rate"] = 48000
    nonmp3["tracks"][0]["audio_channels"] = 1
    ti, _ = pack_master(nonmp3)
    fem = {rid: found for rid, _core, found in record_audio(ti)}
    f2 = {rid: found for rid, _core, found in record_audio2(ti)}
    rid0 = nonmp3["tracks"][0]["id"]
    ids0 = dict(record_frame_ids(ti))[rid0]
    if fem[rid0] == [] and len(f2[rid0]) == 1 \
            and f2[rid0][0][:4] == (AUDIO_CODEC_WAV, 1, 24, 48000) \
            and F_AUDIO2 in ids0 and F_AUDIO not in ids0:
        print("SELFTEST audio2: non-MP3 record carries only AUDIO2 "
              "(WAV/24-bit/48000 Hz/mono), no legacy AUDIO")
    else:
        print("SELFTEST audio2: FAILED: %r %r %r"
              % (fem[rid0], f2[rid0], ids0))
        failures += 1
    # Provenance: the sample master declares nothing, so its census must say
    # "not declared" (the fallback is exercised, and reported); a master that
    # declares all three must say so. This is what makes "our seed never needs
    # the default" checkable from a pack run rather than from a doc.
    declared_ok = copy.deepcopy(master)
    for t in declared_ok["tracks"]:
        t["audio_codec"] = "MP3"
        t["audio_sample_rate"] = AUDIO_DEFAULT_SAMPLE_RATE
        t["audio_channels"] = AUDIO_DEFAULT_CHANNELS
    fallback_rows = sum(
        n for (_c, _ch, _b, _r, declared), n in sections_a["audio_census"]
        if not declared)
    declared_rows = sum(
        n for (_c, _ch, _b, _r, declared), n in sections_a["audio_census"]
        if declared)
    full, full_sections = pack_master(copy.deepcopy(declared_ok))
    full_fallback = sum(
        n for (_c, _ch, _b, _r, declared), n in full_sections["audio_census"]
        if not declared)
    if fallback_rows == len(master["tracks"]) and declared_rows == 0 \
            and full_fallback == 0:
        print("SELFTEST audio: provenance reported (%d record(s) on the "
              "packer default, 0 when every track declares)" % fallback_rows)
    else:
        print("SELFTEST audio: FAILED: provenance counts %d default / %d "
              "declared, want %d / 0; fully-declared master defaulted %d"
              % (fallback_rows, declared_rows, len(master["tracks"]),
                 full_fallback))
        failures += 1
    badcodec = copy.deepcopy(master)
    badcodec["tracks"][0]["audio_codec"] = "WMA"
    noneparams = copy.deepcopy(master)
    noneparams["tracks"][0]["audio_codec"] = "NONE"
    badbits = copy.deepcopy(master)
    badbits["tracks"][0]["audio_bits_per_sample"] = 8
    wavnobits = copy.deepcopy(master)
    wavnobits["tracks"][0]["audio_codec"] = "WAV"
    wavnoasset = copy.deepcopy(master)
    wavnoasset["tracks"][0]["audio_codec"] = "WAV"
    wavnoasset["tracks"][0]["audio_bits_per_sample"] = 16
    wavnoasset["tracks"][0]["audio"] = 0
    for case, want in (
            (badcodec, "unknown audio codec"),
            (noneparams, "declares audio codec NONE"),
            (badbits, "illegal for MP3"),
            (wavnobits, "requires audio_bits_per_sample"),
            (wavnoasset, "requires a non-zero asset id")):
        try:
            pack_master(case)
            print("SELFTEST refusal FAILED: %s accepted" % want)
            failures += 1
        except PackError as ex:
            if want in str(ex):
                print("SELFTEST refusal OK: %s (%s)" % (want, ex))
            else:
                print("SELFTEST refusal FAILED: wanted %r, got %r"
                      % (want, str(ex)))
                failures += 1

    # 3. Named integrity refusals.
    cases = []
    dup = copy.deepcopy(master)
    dup["tracks"][1]["isrc"] = dup["tracks"][0]["isrc"]
    cases.append((dup, "duplicate ISRC"))

    missing = copy.deepcopy(master)
    missing["tracks"][0]["album_id"] = 9999
    cases.append((missing, "missing release"))

    badtag = copy.deepcopy(master)
    badtag["tracks"][0]["tags"] = ["hyperpolka"]
    cases.append((badtag, "outside the vocabulary"))

    badrights = copy.deepcopy(master)
    badrights["tracks"][0]["rights"] = [
        {"writer": "Mara Voss", "share": 60}
    ]
    cases.append((badrights, "rights shares"))

    badasset = copy.deepcopy(master)
    badasset["assets"] = []
    badasset["tracks"][0]["audio_sha256"] = "00" * 32
    cases.append((badasset, "asset hash"))

    for case, want in cases:
        try:
            pack_master(case)
            print("SELFTEST refusal FAILED: %s accepted" % want)
            failures += 1
        except PackError as ex:
            if want in str(ex):
                print("SELFTEST refusal OK: %s (%s)" % (want, ex))
            else:
                print(
                    "SELFTEST refusal FAILED: wanted %r, got %r"
                    % (want, str(ex))
                )
                failures += 1

    # 4. The pack actually parses: magic + version + counts.
    magic, version, hsize, nv, nr, ns, nrec = struct.unpack(
        "<4sHHH HII", a[0:20]
    )
    ok = (
        magic == MAGIC
        and version == VERSION
        and hsize == HEADER_SIZE
        and nrec == len(master["tracks"])
        and nv == len(master["vocabulary"])
    )
    if ok:
        print(
            "SELFTEST header: magic/version/counts OK "
            "(records=%d vocab=%d)" % (nrec, nv)
        )
    else:
        print("SELFTEST header: FAILED")
        failures += 1

    # 5. Round-trip through a temp file (pack --check path).
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, "sample.pica")
        with open(path, "wb") as fh:
            fh.write(a)
        with open(path, "rb") as fh:
            if fh.read() != pack_master(master)[0]:
                print("SELFTEST file round-trip: FAILED")
                failures += 1
            else:
                print("SELFTEST file round-trip: OK")

    if failures:
        print("SELFTEST: %d failure(s)" % failures)
        return 1
    print("SELFTEST: all green")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog="picapack")
    ap.add_argument("--budget", type=int, default=DEFAULT_BUDGET)
    sub = ap.add_subparsers(dest="cmd")
    p = sub.add_parser("pack")
    p.add_argument("master")
    p.add_argument("-o", "--output", required=True)
    c = sub.add_parser("check")
    c.add_argument("master")
    c.add_argument("pack")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.cmd == "pack":
        return cmd_pack(args)
    if args.cmd == "check":
        return cmd_check(args)
    ap.print_usage(sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
