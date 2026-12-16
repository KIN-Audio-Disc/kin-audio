"""test_cover_source.py — cover_source decodes real vendored JPEGs.

Run: cd pica/tools/picapack && python3 -m unittest -v test_cover_source
Also discovered by the pica/tests gate when run from there via the
picapack module import path below.

Pins the contract of the real decoder:
* cover_source(sha, src_px) reads the vendored JPEG whose sha256 is
  `sha` (fixtures/cover/*.jpg), decodes it to RGB rows, centre-crops
  to square and resamples to src_px;
* box_downscale + quantise444 are unchanged: art_payload is exactly
  box_downscale(cover_source(sha, 2*edge), edge) quantised to RGB444;
* a malformed hash and a hash with no vendored JPEG are named
  PackError refusals, never invented pixels.
"""
import hashlib
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import picapack  # noqa: E402

COVER_DIR = os.path.normpath(os.path.join(
    HERE, "..", "..", "fixtures", "cover"))
SLUGS = ["a-love-supreme", "bitches-brew", "dummy", "innervisions",
         "london-calling", "ok-computer", "remain-in-light", "rumours",
         "the-low-end-theory", "vespertine"]


def sha_of(slug):
    with open(os.path.join(COVER_DIR, slug + ".jpg"), "rb") as fh:
        return hashlib.sha256(fh.read()).hexdigest()


class CoverSourceTest(unittest.TestCase):
    def test_ten_vendored_masters_exist_and_are_jpegs(self):
        for slug in SLUGS:
            path = os.path.join(COVER_DIR, slug + ".jpg")
            self.assertTrue(os.path.isfile(path), path)
            with open(path, "rb") as fh:
                self.assertEqual(fh.read(2), b"\xff\xd8", slug)

    def test_cover_source_returns_square_rgb_rows(self):
        sha = sha_of("dummy")
        for src_px in (32, 104):
            rows = picapack.cover_source(sha, src_px)
            self.assertEqual(len(rows), src_px)
            for row in rows:
                self.assertEqual(len(row), src_px)
                for px in row:
                    self.assertEqual(len(px), 3)
                    self.assertTrue(all(0 <= v <= 255 for v in px))

    def test_cover_source_is_deterministic(self):
        sha = sha_of("rumours")
        self.assertEqual(picapack.cover_source(sha, 32),
                         picapack.cover_source(sha, 32))

    def test_cover_source_is_not_the_hash_band_standin(self):
        # The old stand-in produced at most 4 distinct colours. A real
        # sleeve produces hundreds at 104px; if this ever collapses to a
        # palette, the decoder has been replaced by the stand-in again.
        rows = picapack.cover_source(sha_of("innervisions"), 104)
        distinct = {px for row in rows for px in row}
        self.assertGreater(len(distinct), 100)

    def test_different_covers_give_different_rows(self):
        a = picapack.cover_source(sha_of("dummy"), 32)
        b = picapack.cover_source(sha_of("vespertine"), 32)
        self.assertNotEqual(a, b)

    def test_art_payload_is_box_and_quantise_of_cover_source(self):
        # The pipeline after cover_source is unchanged, exactly.
        sha = sha_of("ok-computer")
        for edge in (52, 176):
            want = picapack.box_downscale(
                picapack.cover_source(sha, edge * picapack.COVER_SRC_MULT),
                edge)
            payload = picapack.art_payload(sha, edge)
            self.assertEqual(len(payload), 2 * edge * edge)
            for i, row in enumerate(want):
                for j, (r, g, b) in enumerate(row):
                    p = payload[2 * (i * edge + j)] \
                        | (payload[2 * (i * edge + j) + 1] << 8)
                    self.assertEqual(
                        p, (picapack.quantise444(r) << 8)
                        | (picapack.quantise444(g) << 4)
                        | picapack.quantise444(b))

    def test_malformed_and_unknown_hashes_are_refused(self):
        with self.assertRaises(picapack.PackError):
            picapack.cover_source("not-a-hash", 32)
        with self.assertRaises(picapack.PackError) as caught:
            picapack.cover_source("ab" * 32, 32)
        self.assertIn("no vendored JPEG", str(caught.exception))

    # Pinned digests of cover_source(slug, 104), sha256 of the RGB bytes in
    # row-major order, re-derived from the declared Pillow/libjpeg version in
    # requirements.txt. They pin the crop/resample step independently of the
    # packer: any change to the chain moves these digests even if the pack
    # still looks plausible. Regenerate only by re-deriving from that pinned
    # decoder, never by copying the packer's own output.
    PINNED_104 = {
        "a-love-supreme": "8cf74a19e7137b21ccfed18a481407ddfb122252e02f71f882b447ecb28a48fc",
        "bitches-brew": "2950fe448f439355c3bfe80032b32b52fba3ef85e6c50e0efd47773d153f1f01",
        "dummy": "5d1634783625da6f37d5ed2a4d6e01547f7ed542539273b59da57436364f9348",
        "innervisions": "5ddff2d3c0e0756e6186b8d216eda77a138e1b9b17e3a69bbe8073cee07d33be",
        "london-calling": "ea4901c3eca300459dba2c020f78ee10f4403a568ddd4e5b504c7f5227351dc7",
        "ok-computer": "c6b4cc819f99ce7916ae2d4adfdb0f13458451afd921ef2b38a4d24fe6a6146f",
        "remain-in-light": "37b5f782abd86542f6b795adf4635746b0297f05fe906fec2fed65e105a333c9",
        "rumours": "43ea9224ae6cbc7cddca5b456c4c3fb89fab1c854e3ddda6e6b4157e2d74ee8d",
        "the-low-end-theory": "a0ba88b6c22e365542b914db647da026c93c64d6c531ad4ca6c020774c66ba50",
        "vespertine": "0dc53b192a81dd20b4610e615a00dec0131bca40cae7720a155c2f864926f456",
    }

    def test_cover_source_output_is_pinned(self):
        for slug, want in self.PINNED_104.items():
            rows = picapack.cover_source(sha_of(slug), 104)
            got = hashlib.sha256(
                bytes(v for row in rows for px in row for v in px)
            ).hexdigest()
            self.assertEqual(got, want, slug)


if __name__ == "__main__":
    unittest.main()
