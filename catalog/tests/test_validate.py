"""Tests for kin-release-song/1. Every instance under test is a deep copy of
fixtures/golden/canonical-1.json with one targeted mutation."""

import copy
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from src.validate import (
    SUPPORTED_KEYWORDS, _DOCUMENT_CHECKS, _KEYWORD_ORDER, _KEYWORD_RULES,
    UnsupportedKeywordError, validate,
)

CATALOG = Path(__file__).resolve().parent.parent
SCHEMA_PATH = CATALOG / "schema" / "kin-release-song-1.json"
GOLDEN_PATH = CATALOG / "fixtures" / "golden" / "canonical-1.json"
VALIDATOR_PATH = CATALOG / "src" / "validate.py"


def _schema_keywords(node, found):
    """Collect keywords only where a schema may appear (not property names)."""
    if isinstance(node, list):
        for item in node:
            _schema_keywords(item, found)
        return
    if not isinstance(node, dict):
        return
    found.update(node)
    for subschema in node.get("properties", {}).values():
        _schema_keywords(subschema, found)
    if "items" in node:
        _schema_keywords(node["items"], found)


class ValidateGoldenTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with SCHEMA_PATH.open(encoding="utf-8") as handle:
            cls.schema = json.load(handle)
        with GOLDEN_PATH.open(encoding="utf-8") as handle:
            cls.golden = json.load(handle)

    def doc(self):
        return copy.deepcopy(self.golden)

    def assert_refusal(self, doc, code):
        got = validate(self.schema, doc)
        self.assertTrue(any(row.startswith(code + " ") for row in got),
                        f"expected {code}, got {got}")
        for row in got:
            self.assertRegex(row, r"^[A-Z0-9_]+ \$")
        return got

    def test_golden_validates(self):
        self.assertEqual(validate(self.schema, self.doc()), [])

    def test_schema_keyword_subset(self):
        found = set()
        _schema_keywords(self.schema, found)
        self.assertLessEqual(found, SUPPORTED_KEYWORDS)

        # The two supported keywords the authority does not need must still work.
        widened = copy.deepcopy(self.schema)
        canon = widened["properties"]["release"]["properties"]["title"]["properties"]["canon"]
        canon["maxLength"] = 1000
        widened["properties"]["songs"]["maxItems"] = 100
        self.assertEqual(validate(widened, self.doc()), [])

        # Anything outside the subset fails loudly, with a JSON path, anywhere.
        nested = copy.deepcopy(self.schema)
        nested["properties"]["release"]["minProperties"] = 1
        with self.assertRaises(UnsupportedKeywordError) as caught:
            validate(nested, self.doc())
        self.assertIn("$.properties.release.minProperties", str(caught.exception))

        array_nested = copy.deepcopy(self.schema)
        array_nested["properties"]["songs"]["items"]["minContains"] = 1
        with self.assertRaises(UnsupportedKeywordError) as caught:
            validate(array_nested, self.doc())
        self.assertIn("$.properties.songs.items.minContains", str(caught.exception))

    def test_missing_schema(self):
        doc = self.doc()
        del doc["schema"]
        self.assert_refusal(doc, "MISSING_SCHEMA")

    def test_extra_property(self):
        doc = self.doc()
        doc["songs"][1]["identifiers"]["mbid"] = "not-in-the-contract"
        self.assert_refusal(doc, "ADDITIONAL_PROPERTY")

    def test_bad_fold(self):
        doc = self.doc()
        doc["release"]["display_artist"]["fold"] = "Ada Étoile"
        got = self.assert_refusal(doc, "BAD_FOLD")
        self.assertTrue(any("$.release.display_artist.fold" in row for row in got), got)

    def test_duplicate_track_key(self):
        doc = self.doc()
        doc["songs"][1]["track_no"] = doc["songs"][0]["track_no"]
        self.assert_refusal(doc, "DUPLICATE_TRACK_KEY")

    def test_asset_id_mismatch(self):
        doc = self.doc()
        doc["songs"][0]["audio"]["asset_id"] += 1
        self.assert_refusal(doc, "AUDIO_ASSET_ID_MISMATCH")

    def test_audio_key_mismatch(self):
        doc = self.doc()
        doc["songs"][0]["audio"]["key"] = "audio/0000000000000000000000000000000000000000000000000000000000000000.mp3"
        self.assert_refusal(doc, "AUDIO_KEY_MISMATCH")

    def test_new_audio_codecs_and_extensions(self):
        # CATALOG.md §7.6 (v3 AUDIO frame): every codec value and its
        # asset-key extension is accepted, with its legal bits_per_sample
        # when the field is present.
        legal = {
            "MP3": ("mp3", 16),
            "WAV": ("wav", 24),
            "FLAC": ("flac", 16),
            "AAC": ("aac", 16),
            "OPUS": ("opus", 16),
            "VORBIS": ("ogg", 16),
            "ALAC": ("m4a", 24),
        }
        for codec, (ext, bits) in legal.items():
            with self.subTest(codec=codec):
                doc = self.doc()
                audio = doc["songs"][0]["audio"]
                sha = audio["sha256"]
                audio["codec"] = codec
                audio["bits_per_sample"] = bits
                audio["key"] = f"audio/{sha}.{ext}"
                self.assertEqual(validate(self.schema, doc), [])

    def test_audio_codec_extension_disagreement(self):
        doc = self.doc()
        audio = doc["songs"][0]["audio"]
        audio["codec"] = "WAV"
        audio["bits_per_sample"] = 16
        self.assert_refusal(doc, "AUDIO_KEY_MISMATCH")  # key still .mp3

    def test_audio_bits_illegal_for_codec(self):
        doc = self.doc()
        doc["songs"][0]["audio"]["bits_per_sample"] = 8  # schema allows 8
        self.assert_refusal(doc, "AUDIO_BITS_ILLEGAL")
        doc = self.doc()
        doc["songs"][0]["audio"].update({
            "codec": "FLAC", "bits_per_sample": 32,
            "key": "audio/" + doc["songs"][0]["audio"]["sha256"] + ".flac",
        })
        self.assert_refusal(doc, "AUDIO_BITS_ILLEGAL")

    def test_audio_bits_required_for_non_mp3(self):
        doc = self.doc()
        audio = doc["songs"][0]["audio"]
        audio["codec"] = "WAV"
        audio["key"] = "audio/" + audio["sha256"] + ".wav"
        del audio["bits_per_sample"]
        self.assert_refusal(doc, "AUDIO_MISSING_PARAMETERS")

    def test_audio_bits_schema_enum(self):
        doc = self.doc()
        doc["songs"][0]["audio"]["bits_per_sample"] = 12
        self.assert_refusal(doc, "ENUM")

    def test_non_mp3_parameters_are_checked(self):
        doc = self.doc()
        audio = doc["songs"][0]["audio"]
        audio.update({"codec": "WAV", "bits_per_sample": 16,
                      "channels": 0,
                      "key": "audio/" + audio["sha256"] + ".wav"})
        self.assert_refusal(doc, "AUDIO_MISSING_PARAMETERS")
        doc = self.doc()
        audio = doc["songs"][0]["audio"]
        audio.update({"codec": "WAV", "bits_per_sample": 16,
                      "sample_rate_hz": 0,
                      "key": "audio/" + audio["sha256"] + ".wav"})
        self.assert_refusal(doc, "AUDIO_MISSING_PARAMETERS")

    def test_audio_key_extension_pattern_and_hex(self):
        doc = self.doc()
        audio = doc["songs"][0]["audio"]
        audio["key"] = "audio/" + audio["sha256"] + ".mp4"
        self.assert_refusal(doc, "PATTERN")
        doc = self.doc()
        doc["songs"][0]["audio"]["sha256"] = "ABCDEF" + "0" * 58
        self.assert_refusal(doc, "PATTERN")

    def test_unknown_audio_codec_refused(self):
        doc = self.doc()
        doc["songs"][0]["audio"]["codec"] = "WMA"
        self.assert_refusal(doc, "ENUM")

    def test_none_with_parameters(self):
        doc = self.doc()
        doc["songs"][1]["audio"]["channels"] = 2
        self.assert_refusal(doc, "NONE_WITH_PARAMETERS")

    def test_mp3_without_parameters(self):
        doc = self.doc()
        doc["songs"][0]["audio"]["sample_rate_hz"] = 0
        self.assert_refusal(doc, "MP3_MISSING_PARAMETERS")

    def test_user_credit_without_role_name(self):
        doc = self.doc()
        for credit in doc["songs"][0]["credits"]:
            if credit["role"] == "USER":
                del credit["role_name"]
                break
        else:
            self.fail("golden has no USER credit")
        self.assert_refusal(doc, "USER_CREDIT_ROLE_NAME_REQUIRED")

    def test_producer_credit_with_role_name(self):
        doc = self.doc()
        doc["songs"][0]["credits"][0]["role_name"] = doc["songs"][0]["credits"][2]["role_name"]
        self.assert_refusal(doc, "CREDIT_ROLE_NAME_FORBIDDEN")

    def test_duplicate_custom_name(self):
        doc = self.doc()
        doc["songs"][0]["custom"][1]["name"] = doc["songs"][0]["custom"][0]["name"]
        self.assert_refusal(doc, "DUPLICATE_CUSTOM_NAME")

    def test_art_byte_mismatch(self):
        doc = self.doc()
        doc["release"]["cover"]["art"][0]["bytes"] += 1
        self.assert_refusal(doc, "ART_BYTES_MISMATCH")

    def test_release_id_mismatch(self):
        doc = self.doc()
        doc["songs"][1]["release_id"] += 1
        self.assert_refusal(doc, "RELEASE_ID_MISMATCH")

    def test_cli_ok_and_refusal(self):
        ok = subprocess.run(
            [sys.executable, str(VALIDATOR_PATH), str(SCHEMA_PATH), str(GOLDEN_PATH)],
            capture_output=True, text=True, check=False)
        self.assertEqual((ok.returncode, ok.stdout), (0, f"OK {GOLDEN_PATH}\n"), ok.stderr)

        doc = self.doc()
        doc["songs"][0]["audio"]["asset_id"] += 1
        with tempfile.TemporaryDirectory() as tmp:
            refused_path = Path(tmp) / "mutated.json"
            refused_path.write_text(json.dumps(doc), encoding="utf-8")
            bad = subprocess.run(
                [sys.executable, str(VALIDATOR_PATH), str(SCHEMA_PATH), str(refused_path)],
                capture_output=True, text=True, check=False)
        self.assertEqual(bad.returncode, 1, bad.stderr)
        self.assertRegex(bad.stdout,
                         r"^REFUSAL " + re.escape(str(refused_path)) +
                         r": AUDIO_ASSET_ID_MISMATCH \$\.songs\[0\]\.audio\.asset_id: ")


class DispatchTableTest(unittest.TestCase):
    """A supported keyword cannot be accepted by the scan and dropped later."""

    def test_keyword_rules_are_complete(self):
        self.assertEqual(set(_KEYWORD_RULES), set(SUPPORTED_KEYWORDS))
        for keyword, (scan, validator) in _KEYWORD_RULES.items():
            self.assertTrue(callable(scan), keyword)
            self.assertTrue(callable(validator), keyword)
        self.assertLessEqual(set(_KEYWORD_ORDER), set(SUPPORTED_KEYWORDS))

    def test_document_checks_include_release_song(self):
        self.assertIn("kin-release-song/1", _DOCUMENT_CHECKS)
        self.assertIn("kin-playlist/1", _DOCUMENT_CHECKS)
        self.assertIn("kin-work-rights/1", _DOCUMENT_CHECKS)


if __name__ == "__main__":
    unittest.main()
