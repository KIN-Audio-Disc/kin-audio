"""test_cover_ingest.py — gate `cover-ingest` (`pica-cover-ingest/1`).

Two halves, deliberately independent:

1. Each invalid fixture is refused BY NAME both by the shared validator and
   by picapack's user-file entry point, before Pillow's decoder is called.
2. Each accepted fixture's committed RGB444 (Pica authoring at 104 and 176)
   and RGB222 (52x52 panel plane) goldens are re-derived here with an
   integer implementation written in THIS file, not by calling picapack's
   crop/box/quantise. Pillow 13.0.0 supplies decoded 8-bit rows only; it is
   the pinned authoring oracle, not the arithmetic.

Crop/box/quantise rule (integer only, no float/RNG/clock/dither):
  * centre-crop the decoded native image to side = min(width, height),
    x0 = (w-side)//2, y0 = (h-side)//2;
  * for source size S = 2*edge and each target pixel t, average the box
    [t*side//S, (t+1)*side//S), widening a degenerate box by one, with
    round-half-up `(sum + n//2)//n` per channel;
  * RGB444 nibble = `(v*15 + 127)//255`, packed u16 LE as (r<<8)|(g<<4)|b;
  * the medallion is boxed 2x2 again from its 352x352 source before quantise;
  * the panel plane takes the 104x104 tile source's RGB444 nibbles n to
    2-bit levels `(3*n + 7)//15`, packed rrggbb, with NO Bayer dither and
    NO round-aperture mask (those are the blit's job, not the ingest's).

The shipped catalog seed pack is hashed here: the contract adds an admission
step, so existing goldens must stay byte-identical.
"""
import hashlib
import importlib.util
import io
import json
import os
import struct
import unittest
from unittest import mock

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PACKER = os.path.normpath(os.path.join(
    ROOT, "tools", "picapack", "picapack.py"))
TOOLS = os.path.dirname(PACKER)
FIXTURES = os.path.normpath(os.path.join(ROOT, "fixtures", "cover-ingest"))
SEED_PACK = os.path.normpath(os.path.join(ROOT, "fixtures", "catalog.seed.pack"))
SEED_PACK_SHA = (
    "0220035df81bf2a1f3c526fd5fc1de9af76bf329525cec425ba5f4336b490b4a"
)
TILE, MEDALLION = 52, 176

# Import by path, exactly as pica's gate does for other packer tests.
_spec = importlib.util.spec_from_file_location("picapack_cover_gate", PACKER)
picapack = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(picapack)
cover_ingest = picapack.cover_ingest

EXPECTED_REFUSALS = {
    "truncated.jpg": "COVER_TRUNCATED",
    "polyglot-png-as-jpg.jpg": "COVER_FORMAT_MISMATCH",
    "huge-dimensions.png": "COVER_DIMENSION_LIMIT",
    "pixel-budget.png": "COVER_PIXEL_BUDGET",
    "animated.webp": "COVER_ANIMATED_FORBIDDEN",
    "alpha.png": "COVER_ALPHA_FORBIDDEN",
    "exif-oriented.jpg": "COVER_EXIF_ORIENTATION_FORBIDDEN",
}
ACCEPTED = ("valid-sample.jpg", "valid-sample.png", "valid-sample.webp")


def fixture(name):
    with open(os.path.join(FIXTURES, name), "rb") as fh:
        return fh.read()


def golden(name):
    with open(os.path.join(FIXTURES, "golden", name), "rb") as fh:
        return fh.read()


# ---- this file's independent integer implementation ----
def own_crop_box(rows, target):
    """Centre crop + floor-boundary integer box + half-up mean."""
    height, width = len(rows), len(rows[0])
    side = min(width, height)
    ox, oy = (width - side) // 2, (height - side) // 2
    out = []
    for ty in range(target):
        ya, yb = oy + ty * side // target, oy + (ty + 1) * side // target
        yb = max(yb, ya + 1)
        row = []
        for tx in range(target):
            xa, xb = ox + tx * side // target, ox + (tx + 1) * side // target
            xb = max(xb, xa + 1)
            sums = [0, 0, 0]
            for y in range(ya, yb):
                for x in range(xa, xb):
                    pixel = rows[y][x]
                    for c in range(3):
                        sums[c] += pixel[c]
            count = (xb - xa) * (yb - ya)
            row.append(tuple((value + count // 2) // count
                             for value in sums))
        out.append(row)
    return out


def own_box2(rows):
    edge = len(rows)
    out = []
    for ty in range(edge // 2):
        row = []
        for tx in range(edge // 2):
            sums = [0, 0, 0]
            for y in (ty * 2, ty * 2 + 1):
                for x in (tx * 2, tx * 2 + 1):
                    for c in range(3):
                        sums[c] += rows[y][x][c]
            row.append(tuple((value + 2) // 4 for value in sums))
        out.append(row)
    return out


def own_nibble(v):
    return (v * 15 + 127) // 255


def own_rgb444(rows):
    out = bytearray()
    for row in rows:
        for r, g, b in row:
            out.extend(struct.pack(
                "<H", (own_nibble(r) << 8) | (own_nibble(g) << 4)
                | own_nibble(b)))
    return bytes(out)


def own_panel(rgb444, edge):
    level = lambda n: (3 * n + 7) // 15
    out = bytearray()
    for i in range(edge * edge):
        word = rgb444[2 * i] | (rgb444[2 * i + 1] << 8)
        out.append((level((word >> 8) & 15) << 4)
                   | (level((word >> 4) & 15) << 2) | level(word & 15))
    return bytes(out)


def decoded_rows(name):
    """Pillow decodes bytes AFTER the shared validator has accepted them."""
    data = fixture(name)
    info = cover_ingest.validate_cover_image(data, name)
    with Image.open(io.BytesIO(data)) as image:
        rgb = image.convert("RGB")
        px = rgb.load()
        rows = [[px[x, y] for x in range(info.width)]
                for y in range(info.height)]
    return info, rows


class RefusalTest(unittest.TestCase):
    def test_every_invalid_case_is_refused_by_name(self):
        for name, want in EXPECTED_REFUSALS.items():
            data = fixture(name)
            with self.subTest(fixture=name):
                # The validator itself names the refusal...
                with self.assertRaises(cover_ingest.CoverIngestRefusal) as got:
                    cover_ingest.validate_cover_image(data, name)
                self.assertEqual(got.exception.name, want)
                # ...and picapack's user-file entry point carries the SAME
                # stable name into its PackError (CLI prints it).
                with self.assertRaises(picapack.PackError) as packed:
                    picapack.cover_source_bytes(data, 2 * TILE, name)
                self.assertTrue(str(packed.exception).startswith(want),
                                str(packed.exception))

    def test_invalid_bytes_never_reach_the_decoder(self):
        for name, want in EXPECTED_REFUSALS.items():
            with self.subTest(fixture=name):
                with mock.patch.object(
                        cover_ingest.Image, "open",
                        side_effect=AssertionError("decoded before validation")):
                    with self.assertRaises(picapack.PackError) as packed:
                        picapack.cover_source_bytes(fixture(name), 2 * TILE, name)
                self.assertTrue(str(packed.exception).startswith(want), name)

    def test_catalog_seed_golden_did_not_move(self):
        with open(SEED_PACK, "rb") as fh:
            got = hashlib.sha256(fh.read()).hexdigest()
        self.assertEqual(got, SEED_PACK_SHA)


class GoldenTest(unittest.TestCase):
    def test_manifest_hashes_match_committed_bytes(self):
        with open(os.path.join(FIXTURES, "manifest.json"), encoding="utf-8") as fh:
            manifest = json.load(fh)
        self.assertEqual(manifest["contract"], cover_ingest.CONTRACT_ID)
        self.assertEqual(manifest["pillow_oracle"], "Pillow==13.0.0")
        self.assertEqual(Image.__version__, "13.0.0")
        self.assertEqual(set(manifest["fixtures"]),
                         set(ACCEPTED) | set(EXPECTED_REFUSALS))
        for name, entry in manifest["fixtures"].items():
            data = fixture(name)
            self.assertEqual(hashlib.sha256(data).hexdigest(),
                             entry["sha256"], name)
            self.assertEqual(len(data), entry["bytes"], name)
        for name, entry in manifest["goldens"].items():
            data = golden(name)
            self.assertEqual(hashlib.sha256(data).hexdigest(),
                             entry["sha256"], name)

    def test_accepted_goldens_are_rederived_by_integer_arithmetic(self):
        for name in ACCEPTED:
            with self.subTest(fixture=name):
                _info, rows = decoded_rows(name)
                base, ext = os.path.splitext(name)
                stem = "%s-%s" % (base, ext[1:])  # valid-sample-jpg
                tile_src = own_rgb444(own_crop_box(rows, 2 * TILE))
                med_rows = own_crop_box(rows, 2 * MEDALLION)
                medallion = own_rgb444(own_box2(med_rows))
                panel = own_panel(tile_src, TILE)

                want = {
                    "%s.rgb444-104.bin" % stem: (tile_src, 2 * 104 * 104),
                    "%s.rgb444-176.bin" % stem: (medallion, 2 * 176 * 176),
                    "%s.rgb222-52.bin" % stem: (panel, 52 * 52),
                }
                for golden_name, (expected, size) in want.items():
                    self.assertEqual(golden(golden_name), expected,
                                     golden_name)
                    self.assertEqual(len(expected), size, golden_name)

    def test_picapack_agrees_with_the_independent_integer_oracle(self):
        for name in ACCEPTED:
            with self.subTest(fixture=name):
                data = fixture(name)
                _info, rows = decoded_rows(name)
                self.assertEqual(picapack.cover_source_bytes(data, 2 * TILE),
                                 own_crop_box(rows, 2 * TILE))
                self.assertEqual(picapack.cover_source_bytes(data, 2 * MEDALLION),
                                 own_crop_box(rows, 2 * MEDALLION))
                # The medallion artefact is a second integer 2x2 box of the
                # 352x352 source, then RGB444 quantise. Compare the PACKER's
                # box and quantise against this file's independent versions.
                pack_src = picapack.cover_source_bytes(data, 2 * MEDALLION)
                pack_box = picapack.box_downscale(pack_src, MEDALLION)
                want_box = own_box2(own_crop_box(rows, 2 * MEDALLION))
                self.assertEqual(pack_box, want_box)
                self.assertTrue(all(
                    picapack.quantise444(v) == own_nibble(v)
                    for row in want_box for pixel in row for v in pixel))


if __name__ == "__main__":
    unittest.main()
