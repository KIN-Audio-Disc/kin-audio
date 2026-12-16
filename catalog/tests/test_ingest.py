"""Ingest, digest, loss-report and CLI tests. Fixtures are bytes built here."""

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from src.ingest import IngestRefusal, ingest
from src.id3 import parse_id3, strip_id3
from src.validate import validate
from test_id3 import frame_bytes, tag, text_payload, v1_block

CATALOG = Path(__file__).resolve().parent.parent
SCHEMA = json.loads((CATALOG / "schema" / "kin-release-song-1.json").read_text(encoding="utf-8"))
CLI = CATALOG / "tools" / "id3_import.py"
AUDIO = b"\xff\xfb\x90\x00" + bytes(range(64))
IMAGE = b"\x89PNG\r\n\x1a\nimage-bytes"
ART = {"kind": "TILE", "w": 2, "h": 2, "sha256": "11" * 32}


def apic_payload(image=IMAGE):
    return b"\x03image/png\x00\x03front\x00" + image


def frames(*, title="Nuit blanche", artists=("Ada Étoile", "Björk"),
           date="2026-03-14", year="2026", track="9"):
    return [
        frame_bytes("TIT2", text_payload(title)),
        frame_bytes("TPE1", text_payload("\x00".join(artists))),
        frame_bytes("TPE2", text_payload(artists[0])),
        frame_bytes("TALB", text_payload("Nocturnes")),
        frame_bytes("TDRC", text_payload(date)),
        frame_bytes("TYER", text_payload(year)),
        frame_bytes("TCON", text_payload("ambient\x00nuit")),
        frame_bytes("TSRC", text_payload("USAAA2600001")),
        frame_bytes("TXXX", b"\x03mood\x00nocturne"),
        frame_bytes("COMM", b"\x03engnote\x00text"),
        frame_bytes("POPM", b"user@example.com\x00\xfa" + (10).to_bytes(4, "big")),
        frame_bytes("APIC", apic_payload()),
        frame_bytes("TRCK", text_payload(track)),
    ]


def good_data():
    return tag(frames()) + AUDIO


PINS = dict(release_id=1030, track_no=1, duration_s=223, channels=2, sample_rate_hz=44100)


class IngestTest(unittest.TestCase):
    def test_golden_ingest_validates(self):
        document, losses = ingest(good_data(), cover_art_json=ART, **PINS)
        self.assertEqual(validate(SCHEMA, document), [])
        song = document["songs"][0]
        self.assertEqual(song["title"], {"canon": "Nuit blanche", "fold": "Nuit blanche"})
        self.assertEqual([artist["name"]["fold"] for artist in song["artists"]],
                         ["Ada Etoile", "Bjork"])
        self.assertEqual(song["line"]["canon"], "Ada Étoile")
        self.assertEqual(document["release"]["display_artist"]["fold"], "Ada Etoile")
        self.assertEqual(document["release"]["released"], {"y": 2026, "m": 3, "d": 14})
        self.assertEqual(song["tags"], ["ambient", "nuit"])
        self.assertEqual(song["identifiers"]["isrc"], "USAAA2600001")
        self.assertEqual(song["custom"], [{"name": "mood", "value": "nocturne"}])
        self.assertIn("UNMAPPED_COMM", losses)
        self.assertIn("UNMAPPED_POPM", losses)
        self.assertNotIn("UNMAPPED_APIC", losses)
        self.assertEqual(document["release"]["cover"]["sha256"],
                         hashlib.sha256(IMAGE).hexdigest())
        self.assertEqual(document["release"]["cover"]["art"][0]["bytes"], 8)

    def test_provenance_rows_and_pins(self):
        document, losses = ingest(good_data(), cover_art_json=ART, **PINS)
        provenance = document["songs"][0]["provenance"]
        self.assertEqual(provenance["source_refs"], [
            {"system": "pin", "key": "release_id=1030"},
            {"system": "pin", "key": "track_no=1"},
        ])
        self.assertEqual([row["id"] for row in provenance["id3"]],
                         [frame.id for frame in parse_id3(good_data()).frames])
        self.assertIn("AMBIGUOUS_TRACK_KEY", losses)  # TRCK 9 is not track_no 1
        self.assertEqual(document["songs"][0]["track_no"], 1)

    def test_digest_is_over_stripped_audio(self):
        other = tag(frames(title="Different title")) + AUDIO
        first, _ = ingest(good_data(), cover_art_json=ART, **PINS)
        second, _ = ingest(other, cover_art_json=ART, **PINS)
        self.assertEqual(first["songs"][0]["audio"]["sha256"],
                         second["songs"][0]["audio"]["sha256"])
        self.assertEqual(first["songs"][0]["audio"]["sha256"],
                         hashlib.sha256(AUDIO).hexdigest())
        self.assertNotEqual(first["songs"][0]["audio"]["sha256"],
                            hashlib.sha256(good_data()).hexdigest())
        self.assertEqual(strip_id3(good_data()), AUDIO)
        changed, _ = ingest(tag(frames()) + AUDIO + b"x", cover_art_json=ART, **PINS)
        self.assertNotEqual(changed["songs"][0]["audio"]["sha256"],
                            first["songs"][0]["audio"]["sha256"])

    def test_identity_pins_required(self):
        with self.assertRaises(IngestRefusal) as caught:
            ingest(good_data(), cover_art_json=ART, release_id=None, track_no=1,
                   duration_s=223, channels=2, sample_rate_hz=44100)
        self.assertIn("MISSING_PIN", caught.exception.codes)
        with self.assertRaises(IngestRefusal) as caught:
            ingest(good_data(), cover_art_json=ART, release_id=1030, track_no=0,
                   duration_s=223, channels=2, sample_rate_hz=44100)
        self.assertIn("MISSING_PIN", caught.exception.codes)
        with self.assertRaises(IngestRefusal) as caught:
            ingest(good_data(), cover_art_json=ART, **{**PINS, "duration_s": 0})
        self.assertIn("MISSING_PIN", caught.exception.codes)

    def test_missing_required_reaches_validator(self):
        stripped = tag([
            frame_bytes("TDRC", text_payload("2026-03-14")),
            frame_bytes("TYER", text_payload("2026")),
        ]) + AUDIO
        with self.assertRaises(IngestRefusal) as caught:
            ingest(stripped, **PINS)
        self.assertIn("REQUIRED", caught.exception.codes)

    def test_date_conflict_refuses(self):
        raw = tag(frames(date="2020-01-01", year="2026-01-01")) + AUDIO
        with self.assertRaises(IngestRefusal) as caught:
            ingest(raw, cover_art_json=ART, **PINS)
        self.assertIn("AMBIGUOUS_DATE", caught.exception.codes)

    def test_apic_loss_unless_art_supplied(self):
        without, losses = ingest(good_data(), **PINS)
        self.assertIn("UNMAPPED_APIC", losses)
        self.assertNotIn("cover", without["release"])
        with_art, _ = ingest(good_data(), cover_art_json={"art": [ART]}, **PINS)
        self.assertEqual(validate(SCHEMA, with_art), [])
        self.assertEqual(with_art["release"]["cover"]["art"][0]["sha256"], ART["sha256"])

    def test_losses_for_empty_tag_and_v1(self):
        raw = tag(frames()) + AUDIO + v1_block()
        denied, losses = ingest(raw, cover_art_json=ART, **PINS)
        self.assertIn("UNMAPPED_ID3V1", losses)
        allowed, losses = ingest(raw, cover_art_json=ART, allow_v1=True, **PINS)
        self.assertNotIn("UNMAPPED_ID3V1", losses)
        self.assertEqual(allowed["songs"][0]["title"]["canon"], "Nuit blanche")
        self.assertEqual(denied["songs"][0]["audio"]["sha256"],
                         allowed["songs"][0]["audio"]["sha256"])

        v1_only, losses = ingest(AUDIO + v1_block(track=7), allow_v1=True, **PINS)
        self.assertEqual(validate(SCHEMA, v1_only), [])
        self.assertEqual(v1_only["songs"][0]["title"]["canon"], "Ada Étoile")
        self.assertEqual(v1_only["release"]["title"]["canon"], "Nocturnes")
        self.assertNotIn("released", v1_only["release"])
        self.assertIn("UNMAPPED_TDRC", losses)
        self.assertIn("AMBIGUOUS_TRACK_KEY", losses)

    def test_empty_genre_loss_not_refusal(self):
        raw = tag([
            frame_bytes("TIT2", text_payload("Nuit blanche")),
            frame_bytes("TPE1", text_payload("Ada Étoile")),
            frame_bytes("TPE2", text_payload("Ada Étoile")),
            frame_bytes("TALB", text_payload("Nocturnes")),
            frame_bytes("TCON", text_payload("ambient\x00歌")),
        ]) + AUDIO
        document, losses = ingest(raw, **PINS)
        self.assertIn("UNMAPPED_TAG", losses)
        self.assertEqual(document["songs"][0]["tags"], ["ambient"])
        self.assertEqual(validate(SCHEMA, document), [])


class CliTest(unittest.TestCase):
    def test_ok_is_byte_identical_and_refusal_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            audio_path = root / "song.mp3"
            audio_path.write_bytes(good_data())
            art_path = root / "art.json"
            art_path.write_text(json.dumps(ART), encoding="utf-8")
            outputs = []
            for name in ("first.json", "second.json"):
                out = root / name
                result = subprocess.run([
                    sys.executable, str(CLI), str(audio_path),
                    "--release-id", "1030", "--track-no", "1",
                    "--duration-s", "223", "--channels", "2", "--sample-rate", "44100",
                    "--art-json", str(art_path), "--out", str(out),
                ], capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(result.stdout.startswith(f"OK {audio_path}\n"))
                outputs.append(out.read_bytes())
            self.assertEqual(outputs[0], outputs[1])
            self.assertTrue(outputs[0].endswith(b"\n"))
            self.assertEqual(json.loads(outputs[0])["schema"], "kin-release-song/1")

            bad = root / "bad.mp3"
            bad.write_bytes(b"ID3\x05\x00\x00" + b"\x00" * 4)
            refused = root / "refused.json"
            result = subprocess.run([
                sys.executable, str(CLI), str(bad),
                "--release-id", "1030", "--track-no", "1",
                "--duration-s", "223", "--channels", "2", "--sample-rate", "44100",
                "--out", str(refused),
            ], capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertTrue(result.stdout.startswith(f"REFUSAL {bad}: UNSUPPORTED_VERSION"))
            self.assertFalse(refused.exists())


if __name__ == "__main__":
    unittest.main()
