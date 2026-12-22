"""Canonical → Pica projection tests. No binaries and no pica source edits.

The golden cover is removed (the packer needs a vendored RGB444 source image,
not just a hash) and 15 ASCII filler tags are appended so the vocabulary has
17 entries and the v2 TAGS bitmask must be ceil(17/8) == 3 bytes.
"""

import copy
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from src.project_pica import ProjectionRefusal, project
from src.validate import validate

CATALOG = Path(__file__).resolve().parent.parent
GOLDEN = CATALOG / "fixtures" / "golden" / "canonical-1.json"
SCHEMA = json.loads((CATALOG / "schema" / "kin-release-song-1.json").read_text(encoding="utf-8"))
CLI = CATALOG / "tools" / "project_pica.py"

PICA_PACKER = CATALOG.parent / "pica" / "tools" / "picapack"
if str(PICA_PACKER) not in sys.path:
    sys.path.insert(0, str(PICA_PACKER))
import picapack  # noqa: E402  (frozen pica source, imported read-only)

F_TAGS = 0x0007
F_AUDIO = 0x000A
F_AUDIO2 = 0x000B
CORE_SIZE = 36
_AUDIO_SHA = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"


def canonical() -> dict:
    """Golden document, cover-free, with a 17-term controlled vocabulary."""
    doc = json.loads(GOLDEN.read_text(encoding="utf-8"))
    doc["release"].pop("cover", None)
    doc["songs"][0]["tags"].extend(f"fill-{n:02d}" for n in range(1, 16))
    return doc


def wire_rows(image: bytes) -> list[tuple[int, int, dict[int, list[bytes]]]]:
    """Independent record/frame walk: (record id, core asset, frames by id)."""
    nrec = struct.unpack_from("<I", image, 16)[0]
    at = struct.unpack_from("<I", image, 32)[0]
    rows = []
    for _ in range(nrec):
        rid = struct.unpack_from("<I", image, at)[0]
        core_asset = struct.unpack_from("<I", image, at + 30)[0]
        nframes = struct.unpack_from("<H", image, at + 34)[0]
        at += CORE_SIZE
        frames: dict[int, list[bytes]] = {}
        for _ in range(nframes):
            fid, size = struct.unpack_from("<HH", image, at)
            frames.setdefault(fid, []).append(image[at + 4:at + 4 + size])
            at += 4 + size
        rows.append((rid, core_asset, frames))
    return rows


class ProjectionTest(unittest.TestCase):
    def test_golden_master_fields_and_losses(self):
        doc = canonical()
        self.assertEqual(validate(SCHEMA, doc), [])
        before = copy.deepcopy(doc)
        master, losses = project(doc)

        self.assertEqual(doc, before)  # projection does not mutate canonical input
        self.assertEqual(losses, ["UNMAPPED_CREDIT_ROLE"])
        self.assertEqual(master["format_version"], 2)
        self.assertEqual(master["roles"], ["PRODUCER", "WRITER"])
        self.assertEqual(master["releases"], [{"id": 1030, "title": "Nocturnes"}])
        self.assertEqual(len(master["vocabulary"]), 17)
        self.assertEqual(master["vocabulary"], sorted(
            {tag for song in doc["songs"] for tag in song["tags"]}))
        self.assertEqual(master["assets"], [_AUDIO_SHA])
        self.assertEqual([t["id"] for t in master["tracks"]], [1, 2])

        first, second = master["tracks"]
        self.assertEqual((first["album_id"], first["track_no"]), (1030, 1))
        self.assertEqual((second["album_id"], second["track_no"]), (1030, 2))
        self.assertEqual(first["title"], "Nuit blanche")
        self.assertEqual(first["line"], "Ada Étoile")
        self.assertEqual(first["duration_s"], 223)
        self.assertEqual(first["artists"], ["Ada Étoile"])
        self.assertEqual(first["credits"], [
            {"role": "PRODUCER", "name": "Ada Étoile"},
            {"role": "WRITER", "name": "Ada Étoile"},
        ])
        self.assertEqual(first["label"], "Spike Records")
        self.assertEqual(first["released"], {"y": 2026, "m": 3, "d": 14})
        self.assertEqual(first["isrc"], "USAAA2600001")
        self.assertEqual(first["iswc"], "T0123456789")
        self.assertEqual(first["tags"], sorted(doc["songs"][0]["tags"]))
        self.assertEqual(first["custom"], {
            "mood": "nocturne",
            "source_note": "fixture seed",
            "credit:featuring": "M. Sable",
        })
        self.assertEqual(first["artist_id"], 0)
        self.assertEqual(first["art"], 0)
        self.assertEqual(first["audio"], 19088743)
        self.assertEqual(first["audio_codec"], "MP3")
        self.assertEqual(first["audio_channels"], 2)
        self.assertEqual(first["audio_sample_rate"], 44100)
        self.assertEqual(first["audio_bits_per_sample"], 16)
        self.assertEqual(first["audio_sha256"], _AUDIO_SHA)

        self.assertEqual(second["credits"], [{"role": "WRITER", "name": "Ada Étoile"}])
        self.assertEqual(second["audio"], 0)
        self.assertEqual(second["audio_codec"], "NONE")
        self.assertEqual(second["audio_channels"], 0)
        self.assertEqual(second["audio_sample_rate"], 0)
        self.assertNotIn("audio_bits_per_sample", second)
        self.assertNotIn("audio_sha256", second)
        self.assertNotIn("custom", second)
        self.assertNotIn("isrc", second)
        self.assertNotIn("iswc", second)

    def test_cover_hash_and_source_loss(self):
        doc = canonical()
        original = json.loads(GOLDEN.read_text(encoding="utf-8"))
        doc["release"]["cover"] = original["release"]["cover"]
        cover_sha = doc["release"]["cover"]["sha256"]
        master, losses = project(doc)
        self.assertIn("ART_SOURCE_REQUIRED", losses)
        self.assertEqual(master["releases"][0]["cover_sha256"], cover_sha)
        self.assertIn(cover_sha, master["assets"])

    def test_projected_custom_name_collision_refuses(self):
        doc = canonical()
        doc["songs"][0]["custom"].append({"name": "credit:featuring", "value": "x"})
        with self.assertRaises(ProjectionRefusal) as caught:
            project(doc)
        self.assertIn("DUPLICATE_PROJECTED_CUSTOM_NAME", caught.exception.codes)
        self.assertEqual(caught.exception.codes, ["DUPLICATE_PROJECTED_CUSTOM_NAME"])

        doc = canonical()
        doc["songs"][0]["credits"].append(copy.deepcopy(doc["songs"][0]["credits"][2]))
        with self.assertRaises(ProjectionRefusal) as caught:
            project(doc)
        self.assertIn("DUPLICATE_PROJECTED_CUSTOM_NAME", caught.exception.codes)

    def test_invalid_canonical_document_refuses(self):
        doc = canonical()
        doc["schema"] = "kin-release-song/2"
        with self.assertRaises(ProjectionRefusal) as caught:
            project(doc)
        self.assertIn("CONST", caught.exception.codes)


class PicaPackTest(unittest.TestCase):
    def test_pack_is_pure_and_wire_matches_master(self):
        doc = canonical()
        master, losses = project(doc)
        self.assertEqual(losses, ["UNMAPPED_CREDIT_ROLE"])
        before = copy.deepcopy(master)

        image1, sections1 = picapack.pack_master(master)
        image2, sections2 = picapack.pack_master(master)
        self.assertEqual(image1, image2)
        self.assertEqual(sections1, sections2)
        self.assertEqual(master, before)

        self.assertEqual(sections1["art_releases"], 0)
        self.assertEqual(picapack.art_entries(image1), [])
        rows = wire_rows(image1)
        self.assertEqual([rid for rid, _, _ in rows], [1, 2])

        parsed_audio = []
        parsed_audio2 = []
        for rid, core_asset, frames in rows:
            self.assertEqual(len(frames[F_AUDIO]), 1)
            audio_payload = frames[F_AUDIO][0]
            self.assertEqual(len(audio_payload), picapack.AUDIO_PAYLOAD_LEN)
            self.assertEqual(len(audio_payload), 10)
            self.assertEqual(len(frames[F_TAGS]), 1)
            self.assertEqual(len(frames[F_TAGS][0]), 3)  # ceil(17 vocab entries / 8)
            parsed_audio.append((rid, core_asset,
                                 [struct.unpack_from("<BBII", audio_payload)]))
            self.assertEqual(core_asset, struct.unpack_from("<I", audio_payload, 6)[0])
            if rid == 1:
                # MP3 record: AUDIO2 is present too (ADR 0007 §2).
                self.assertEqual(len(frames[F_AUDIO2]), 1)
                a2 = frames[F_AUDIO2][0]
                self.assertEqual(len(a2), picapack.AUDIO2_PAYLOAD_LEN)
                self.assertEqual(len(a2), 12)
                parsed_audio2.append((rid, core_asset,
                                      [struct.unpack_from("<HBBII", a2)]))
            else:
                # NONE record: AUDIO only; AUDIO2 has no NONE codec.
                self.assertNotIn(F_AUDIO2, frames)
                parsed_audio2.append((rid, core_asset, []))

        # picapack.record_audio/record_audio2 are second, wire-only parsers.
        self.assertEqual(picapack.record_audio(image1), parsed_audio)
        self.assertEqual(picapack.record_audio2(image1), parsed_audio2)
        self.assertEqual(parsed_audio, [
            (1, 19088743, [(1, 2, 44100, 19088743)]),
            (2, 0, [(0, 0, 0, 0)]),
        ])
        self.assertEqual(parsed_audio2, [
            (1, 19088743, [(1, 2, 16, 44100, 19088743)]),
            (2, 0, []),
        ])

    def test_wav_projection_carries_bits_and_audio2_only(self):
        doc = canonical()
        audio = doc["songs"][0]["audio"]
        audio.update({
            "codec": "WAV", "channels": 1, "sample_rate_hz": 48000,
            "bits_per_sample": 24,
            "key": "audio/" + _AUDIO_SHA + ".wav",
        })
        self.assertEqual(validate(SCHEMA, doc), [])
        master, _losses = project(doc)
        first = master["tracks"][0]
        self.assertEqual(first["audio_codec"], "WAV")
        self.assertEqual(first["audio_bits_per_sample"], 24)
        image, _sections = picapack.pack_master(master)
        rows = {rid: frames for rid, _c, frames in wire_rows(image)}
        self.assertNotIn(F_AUDIO, rows[1])
        self.assertEqual(len(rows[1][F_AUDIO2]), 1)
        self.assertEqual(
            struct.unpack_from("<HBBII", rows[1][F_AUDIO2][0]),
            (2, 1, 24, 48000, 19088743))


class CliTest(unittest.TestCase):
    def test_cli_bytes_are_identical_and_refusal_writes_nothing(self):
        doc = canonical()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "canonical.json"
            source.write_text(json.dumps(doc, sort_keys=True, indent=2) + "\n",
                              encoding="utf-8")
            outputs, loss_files = [], []
            for name in ("first.json", "second.json"):
                out = root / name
                loss_out = root / (name + ".losses")
                result = subprocess.run([
                    sys.executable, str(CLI), str(source),
                    "-o", str(out), "--loss-out", str(loss_out),
                ], cwd=CATALOG, capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(result.stdout.startswith(f"OK {source}\n"), result.stdout)
                self.assertIn("LOSS UNMAPPED_CREDIT_ROLE\n", result.stdout)
                outputs.append(out.read_bytes())
                loss_files.append(loss_out.read_bytes())

            self.assertEqual(outputs[0], outputs[1])
            self.assertEqual(loss_files[0], loss_files[1])
            self.assertTrue(outputs[0].endswith(b"\n"))
            self.assertEqual(json.loads(outputs[0]), project(doc)[0])

            bad = root / "bad.json"
            bad.write_text(json.dumps({**doc, "schema": "kin-release-song/2"}),
                           encoding="utf-8")
            refused = root / "refused.json"
            refused_losses = root / "refused.losses"
            result = subprocess.run([
                sys.executable, str(CLI), str(bad),
                "-o", str(refused), "--loss-out", str(refused_losses),
            ], cwd=CATALOG, capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertTrue(result.stdout.startswith(f"REFUSAL {bad}: "), result.stdout)
            self.assertIn("CONST", result.stdout)
            self.assertFalse(refused.exists())
            self.assertFalse(refused_losses.exists())


if __name__ == "__main__":
    unittest.main()
