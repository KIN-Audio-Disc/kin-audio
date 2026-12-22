"""Sibling contracts: kin-playlist/1, kin-work-rights/1 and the generated TS view.

Every instance is a deep copy of a committed golden fixture with one targeted
mutation. The canonical release/song fixture is the resolution reference; it is
data, not a second authority.
"""

import copy
import json
import subprocess
import sys
import unittest
from pathlib import Path

from src.validate import validate

CATALOG = Path(__file__).resolve().parent.parent
SCHEMA_DIR = CATALOG / "schema"
FIXTURES = CATALOG / "fixtures" / "golden"
def find_workspace(start):
    """Find the workspace by its MARKERS, not by a fixed parent depth.

    The lane adds worktrees/ and kin-engines.worktrees/ below FIRMWARE/, so
    CATALOG.parents[2] now names a worktree instead of the workspace. Walk
    upward until the KIN-CONNECT consumer marker is present. A standalone
    kin-engines CI checkout has no workspace above CATALOG; return None and
    let the cross-repo row name its skip instead of aborting the whole suite.
    """
    for root in (start,) + tuple(start.parents):
        marker = root / "KIN-CONNECT" / "packages" / "interconnect" / "src" / "kin-catalog.ts"
        if marker.is_file():
            return root
    return None


WORKSPACE = find_workspace(CATALOG)
CONNECT_TYPES = (WORKSPACE / "KIN-CONNECT" / "packages" / "interconnect" / "src" / "kin-catalog.ts"
                 if WORKSPACE is not None else None)
GENERATOR = CATALOG / "tools" / "gen_ts_types.py"


def load(path):
    with path.open(encoding="utf-8") as handle:
        return json.load(handle)


class SiblingContractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.canonical = load(FIXTURES / "canonical-1.json")
        cls.playlist_schema = load(SCHEMA_DIR / "kin-playlist-1.json")
        cls.playlist = load(FIXTURES / "playlist-1.json")
        cls.rights_schema = load(SCHEMA_DIR / "kin-work-rights-1.json")
        cls.rights = load(FIXTURES / "work-rights-1.json")

    def assert_refusal(self, refusals, code):
        self.assertTrue(any(row.startswith(code + " ") for row in refusals),
                        f"expected {code}, got {refusals}")

    # ── kin-playlist/1 ──────────────────────────────────────────────────

    def test_playlist_fixture_resolves_against_canonical(self):
        self.assertEqual(validate(self.playlist_schema, self.playlist, self.canonical), [])

    def test_playlist_standalone_has_no_resolution_claim(self):
        self.assertEqual(validate(self.playlist_schema, self.playlist), [])

    def test_playlist_duplicate_entry_is_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"][1] = copy.deepcopy(doc["playlist"]["entries"][0])
        self.assert_refusal(validate(self.playlist_schema, doc, self.canonical),
                            "PLAYLIST_DUPLICATE_ENTRY")

    def test_playlist_unresolved_pair_is_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"][0]["track_no"] = 99
        self.assert_refusal(validate(self.playlist_schema, doc, self.canonical),
                            "PLAYLIST_UNRESOLVED_PAIR")

    def test_playlist_out_of_range_is_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"][0]["track_no"] = 70000
        refusals = validate(self.playlist_schema, doc, self.canonical)
        self.assert_refusal(refusals, "PLAYLIST_OUT_OF_RANGE")
        self.assert_refusal(refusals, "PLAYLIST_UNRESOLVED_PAIR")
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"] = [copy.deepcopy(doc["playlist"]["entries"][0]) for _ in range(65)]
        self.assert_refusal(validate(self.playlist_schema, doc, self.canonical),
                            "PLAYLIST_OUT_OF_RANGE")

    def test_playlist_name_and_time_limits_are_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["name"]["canon"] = "é" * 9  # 18 UTF-8 bytes
        self.assert_refusal(validate(self.playlist_schema, doc), "PLAYLIST_NAME_TOO_LONG")
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["updated_at_tick"] = 1
        self.assert_refusal(validate(self.playlist_schema, doc), "PLAYLIST_TIME_MISMATCH")

    def test_playlist_keeps_order_and_has_no_id_field(self):
        doc = copy.deepcopy(self.playlist)
        self.assertEqual([(row["release_id"], row["track_no"])
                          for row in doc["playlist"]["entries"]], [ (1030, 2), (1030, 1) ])
        self.assertNotIn("id", doc["playlist"])
        self.assert_refusal(validate(self.playlist_schema, {**doc, "playlist": {
            **doc["playlist"], "id": "uuid"}}), "ADDITIONAL_PROPERTY")

    # ── kin-work-rights/1 ───────────────────────────────────────────────

    def test_work_rights_fixture_resolves_against_canonical(self):
        self.assertEqual(validate(self.rights_schema, self.rights, self.canonical), [])

    def test_work_rights_named_refusals(self):
        doc = copy.deepcopy(self.rights)
        del doc["work"]["isrc"]
        del doc["work"]["iswc"]
        self.assert_refusal(validate(self.rights_schema, doc), "WORK_IDENTIFIER_REQUIRED")
        doc = copy.deepcopy(self.rights)
        doc["work"]["writers"][0]["percentage"] = 40
        self.assert_refusal(validate(self.rights_schema, doc), "WORK_SHARE_SUM")
        doc = copy.deepcopy(self.rights)
        doc["work"]["writers"].append(copy.deepcopy(doc["work"]["writers"][0]))
        doc["work"]["writers"][1]["percentage"] = 0
        self.assert_refusal(validate(self.rights_schema, doc), "WORK_DUPLICATE_WRITER")
        doc = copy.deepcopy(self.rights)
        doc["work"]["track_no"] = 7
        self.assert_refusal(validate(self.rights_schema, doc, self.canonical), "WORK_PAIR_UNRESOLVED")
        doc = copy.deepcopy(self.rights)
        doc["work"]["producer_royalty"] = {"kind": "NONE", "percentage": 3,
                                           "payee": doc["work"]["producer_royalty"]["payee"]}
        self.assert_refusal(validate(self.rights_schema, doc), "WORK_ROYALTY_MISMATCH")

    def test_work_rights_carries_date_signature_and_no_global_id(self):
        work = self.rights["work"]
        self.assertEqual(work["as_of"], {"y": 2026, "m": 3, "d": 14})
        self.assertEqual(work["signature"], {
            "reference": "split-sheets/kin-release-1030-track-1.pdf",
            "method": "SPLIT_SHEET"
        })
        self.assertNotIn("id", work)


class GeneratedTypesTest(unittest.TestCase):
    @unittest.skipIf(CONNECT_TYPES is None,
                     "KIN-CONNECT consumer types are absent in a standalone checkout")
    def test_connect_types_match_the_canonical_schema(self):
        self.assertTrue(CONNECT_TYPES.is_file(), f"missing consumer types at {CONNECT_TYPES}")
        result = subprocess.run(
            [sys.executable, str(GENERATOR), "--check", str(CONNECT_TYPES)],
            capture_output=True, text=True, check=False
        )
        if result.returncode == 0:
            return
        # ADR 0007 WP-B splits the kin-audio amendment from the consumer
        # dispatch (branchOS/leafOS/website/KIN-CONNECT are a later lane).
        # Allow ONLY the pre-AUDIO2 CanonAudio block here: codec enum without
        # the six new values and no bits_per_sample property. Any other drift
        # is a real failure.
        source = CONNECT_TYPES.read_text(encoding="utf-8")
        begin = "// BEGIN GENERATED TS TYPES — kin-release-song/1"
        end = "// END GENERATED TS TYPES"
        start = source.index(begin)
        stop = source.index(end, start) + len(end)
        actual = source[start:stop] + "\n"
        generated = subprocess.run(
            [sys.executable, str(GENERATOR)],
            capture_output=True, text=True, check=True
        ).stdout
        legacy = (generated
                  .replace("\tcodec: 'NONE' | 'MP3' | 'WAV' | 'FLAC' | 'AAC' | 'OPUS' | 'VORBIS' | 'ALAC';",
                           "\tcodec: 'NONE' | 'MP3';")
                  .replace("\tbits_per_sample?: 8 | 16 | 24 | 32;\n", ""))
        if actual == legacy:
            self.skipTest(
                "KIN-CONNECT carries the pre-AUDIO2 generated CanonAudio "
                "block; the consumer type sync is the separate WP-B consumer "
                "dispatch")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
