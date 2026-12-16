#!/usr/bin/env python3
"""Deterministically generate the committed cover-ingest corpus and goldens.

Run from this directory:
    python3 gen_cover_ingest_fixtures.py

No RNG, clock, network or external bytes: every fixture is a pure function of
its own integer pattern and the pinned Pillow 13.0.0 encoder. The golden
pixel derivation below is an INDEPENDENT integer implementation of
pica/docs/COVER-INGEST.md — it does not import picapack's crop/box/quantise.
pica/tests/test_cover_ingest.py re-derives the same bytes with a third copy.
"""
import hashlib
import io
import json
import os
import struct
import sys
import zlib

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cover_ingest  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.normpath(os.path.join(
    HERE, "..", "..", "fixtures", "cover-ingest"))
GOLDEN = os.path.join(OUT, "golden")
EDGE_SRC = 400
MEDALLION = 176
TILE = 52
PANEL_LEVELS = (0, 1, 2, 3)  # 2-bit values in the packed panel byte

ACCEPTED = ("valid-sample.jpg", "valid-sample.png", "valid-sample.webp")
INVALID = {
    "truncated.jpg": "COVER_TRUNCATED",
    "polyglot-png-as-jpg.jpg": "COVER_FORMAT_MISMATCH",
    "huge-dimensions.png": "COVER_DIMENSION_LIMIT",
    "pixel-budget.png": "COVER_PIXEL_BUDGET",
    "animated.webp": "COVER_ANIMATED_FORBIDDEN",
    "alpha.png": "COVER_ALPHA_FORBIDDEN",
    "exif-oriented.jpg": "COVER_EXIF_ORIENTATION_FORBIDDEN",
}


def pattern(width, height, alpha=False):
    """Band + gradient integer pattern; no random source anywhere."""
    rows = []
    for y in range(height):
        row = []
        for x in range(width):
            r = (x * 3 + y * 7 + 20) & 255
            g = (x * 11 + y * 5 + 70) & 255
            b = (x * 17 + y * 13 + 140) & 255
            row.append((r, g, b, (x + y) & 255) if alpha else (r, g, b))
        rows.append(row)
    return rows


def image_of(rows):
    im = Image.new("RGB" if len(rows[0][0]) == 3 else "RGBA",
                   (len(rows[0]), len(rows)))
    px = im.load()
    for y, row in enumerate(rows):
        for x, value in enumerate(row):
            px[x, y] = value
    return im


def png_chunk(kind, body):
    return (struct.pack(">I", len(body)) + kind + body
            + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF))


def write_fixtures():
    os.makedirs(OUT, exist_ok=True)
    os.makedirs(GOLDEN, exist_ok=True)
    src = image_of(pattern(EDGE_SRC, EDGE_SRC))
    artifacts = {}

    jpg = io.BytesIO()
    src.save(jpg, format="JPEG", quality=90, optimize=False)
    artifacts["valid-sample.jpg"] = jpg.getvalue()

    png = io.BytesIO()
    src.save(png, format="PNG", compress_level=6)
    artifacts["valid-sample.png"] = png.getvalue()

    webp = io.BytesIO()
    src.save(webp, format="WEBP", quality=90, method=6)
    artifacts["valid-sample.webp"] = webp.getvalue()

    # A real JPEG cut inside a header segment: the validator names the
    # truncation before Pillow ever sees it.
    artifacts["truncated.jpg"] = artifacts["valid-sample.jpg"][:48]

    # PNG magic and payload under a .jpg name: the extension is a lie and
    # the magic sniff wins.
    artifacts["polyglot-png-as-jpg.jpg"] = artifacts["valid-sample.png"]

    ihdr = struct.pack(">IIBBBBB", 100000, 100000, 8, 2, 0, 0, 0)
    artifacts["huge-dimensions.png"] = (
        b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr))

    budget = Image.new("RGB", (2300, 2300), (7, 11, 19))
    budget_png = io.BytesIO()
    budget.save(budget_png, format="PNG", compress_level=6)
    artifacts["pixel-budget.png"] = budget_png.getvalue()

    frames = [Image.new("RGB", (EDGE_SRC, EDGE_SRC),
                        (i * 60 & 255, 20, 40)) for i in range(3)]
    anim = io.BytesIO()
    frames[0].save(anim, format="WEBP", save_all=True,
                   append_images=frames[1:], duration=100, loop=0)
    artifacts["animated.webp"] = anim.getvalue()

    alpha = io.BytesIO()
    image_of(pattern(EDGE_SRC, EDGE_SRC, alpha=True)).save(
        alpha, format="PNG", compress_level=6)
    artifacts["alpha.png"] = alpha.getvalue()

    exif = Image.Exif()
    exif[274] = 6  # rotate 90 CW: identity-only policy must refuse
    oriented = io.BytesIO()
    src.save(oriented, format="JPEG", quality=90, exif=exif)
    artifacts["exif-oriented.jpg"] = oriented.getvalue()

    for name, data in artifacts.items():
        with open(os.path.join(OUT, name), "wb") as fh:
            fh.write(data)
    return artifacts


# ---- independent integer pixel pipeline (NOT picapack's) ----
def crop_box(rows, target):
    """Centre-crop the decoded native rows, then integer box to `target`.

    Boundaries are floor-divided, a degenerate box is widened by one, and
    each channel average is round-half-up: (sum + n//2)//n. No float.
    """
    height, width = len(rows), len(rows[0])
    side = min(width, height)
    x0, y0 = (width - side) // 2, (height - side) // 2
    out = []
    for ty in range(target):
        ya = y0 + (ty * side) // target
        yb = y0 + ((ty + 1) * side) // target
        if yb <= ya:
            yb = ya + 1
        row = []
        for tx in range(target):
            xa = x0 + (tx * side) // target
            xb = x0 + ((tx + 1) * side) // target
            if xb <= xa:
                xb = xa + 1
            total = [0, 0, 0]
            for y in range(ya, yb):
                for x in range(xa, xb):
                    for c in range(3):
                        total[c] += rows[y][x][c]
            n = (xb - xa) * (yb - ya)
            row.append(tuple((v + n // 2) // n for v in total))
        out.append(row)
    return out


def quant444(v):
    return (v * 15 + 127) // 255


def rgb444_bytes(rows):
    data = bytearray()
    for row in rows:
        for r, g, b in row:
            data += struct.pack("<H", (quant444(r) << 8)
                                | (quant444(g) << 4) | quant444(b))
    return bytes(data)


def box_half_rgb(rows):
    """Exact 2x2 box over 8-bit RGB rows, round half up, before quantise."""
    edge = len(rows)
    assert edge % 2 == 0
    out = []
    for ty in range(edge // 2):
        row = []
        for tx in range(edge // 2):
            acc = [0, 0, 0]
            for dy in (0, 1):
                for dx in (0, 1):
                    for c in range(3):
                        acc[c] += rows[ty * 2 + dy][tx * 2 + dx][c]
            row.append(tuple((v + 2) // 4 for v in acc))
        out.append(row)
    return out


def panel_rgb222(rgb444, edge):
    """Device plane: nibble n -> level (3n+7)//15, rrggbb, no dither."""
    out = bytearray()
    for i in range(edge * edge):
        word = rgb444[2 * i] | (rgb444[2 * i + 1] << 8)
        level = lambda n: (3 * n + 7) // 15
        out.append((level((word >> 8) & 15) << 4)
                   | (level((word >> 4) & 15) << 2)
                   | level(word & 15))
    assert set(out) <= set(range(64)) and all(
        ((b >> 4) in PANEL_LEVELS and (b >> 2) & 3 in PANEL_LEVELS
         and b & 3 in PANEL_LEVELS) for b in out)
    return bytes(out)


def write_goldens(artifacts):
    written = {}
    for name in ACCEPTED:
        data = artifacts[name]
        cover_ingest.validate_cover_image(data, name)
        with Image.open(io.BytesIO(data)) as im:
            px = im.convert("RGB").load()
            rows = [[px[x, y] for x in range(im.width)]
                    for y in range(im.height)]
        authoring104 = rgb444_bytes(crop_box(rows, 2 * TILE))
        medallion = rgb444_bytes(box_half_rgb(crop_box(rows, 2 * MEDALLION)))
        panel = panel_rgb222(authoring104, TILE)
        base, ext = os.path.splitext(name)
        stem = "%s-%s" % (base, ext[1:])
        for suffix, payload in (
                ("rgb444-104", authoring104),
                ("rgb444-176", medallion),
                ("rgb222-52", panel)):
            path = os.path.join(GOLDEN, "%s.%s.bin" % (stem, suffix))
            with open(path, "wb") as fh:
                fh.write(payload)
            written[os.path.basename(path)] = payload
    return written


def sha(data):
    return hashlib.sha256(data).hexdigest()


def main():
    artifacts = write_fixtures()
    goldens = write_goldens(artifacts)
    manifest = {
        "contract": cover_ingest.CONTRACT_ID,
        "generation": "gen_cover_ingest_fixtures.py (deterministic, no RNG)",
        "pillow_oracle": "Pillow==13.0.0",
        "rule": ("crop largest centred square; floor-divided integer box "
                 "to 2*edge with round-half-up means; RGB444 nibble "
                 "(v*15+127)//255; panel level (3n+7)//15"),
        "fixtures": {
            name: {"sha256": sha(data), "bytes": len(data),
                   "expected_refusal": INVALID.get(name, "ACCEPT")}
            for name, data in sorted(artifacts.items())
        },
        "goldens": {
            name: {"sha256": sha(data), "bytes": len(data)}
            for name, data in sorted(goldens.items())
        },
    }
    with open(os.path.join(OUT, "manifest.json"), "w", encoding="utf-8") as fh:
        fh.write(json.dumps(manifest, sort_keys=True, indent=2) + "\n")
    print("wrote %d fixtures and %d goldens to %s"
          % (len(artifacts), len(goldens), OUT))


if __name__ == "__main__":
    main()
