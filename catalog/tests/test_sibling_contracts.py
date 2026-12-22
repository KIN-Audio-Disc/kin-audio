"""Sibling contracts: kin-playlist/1, kin-work-rights/1 and the generated TS view.

Every instance is a deep copy of a committed golden fixture with one targeted
mutation. The canonical release/song fixture is the resolution reference; it is
data, not a second authority.

Validation runs through the Rust `kin-catalog validate` binary (the single
validator authority; the Python runtime tools are retired).
"""

import copy
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

CATALOG = Path(__file__).resolve().parent.parent
SCHEMA_DIR = CATALOG / "schema"
FIXTURES = CATALOG / "fixtures" / "golden"
CANONICAL_PATH = FIXTURES / "canonical-1.json"
PLAYLIST_SCHEMA = SCHEMA_DIR / "kin-playlist-1.json"
RIGHTS_SCHEMA = SCHEMA_DIR / "kin-work-rights-1.json"
VALIDATOR_BIN = Path(
    os.environ.get(
        "KIN_CATALOG_BIN",
        CATALOG / "build" / "rust" / "debug" / "kin-catalog",
    )
)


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


def validate_with_rust(schema_path, instance, reference_path=None):
    """Return the validator's refusal rows for (schema, instance[, reference])."""
    if not VALIDATOR_BIN.is_file():
        raise AssertionError(
            f"missing Rust validator binary at {VALIDATOR_BIN}; build it with "
            f"`cargo test --locked` in {CATALOG / 'tools' / 'rust'}"
        )
    with tempfile.TemporaryDirectory() as tmp:
        instance_path = Path(tmp) / "instance.json"
        instance_path.write_text(json.dumps(instance), encoding="utf-8")
        argv = [str(VALIDATOR_BIN), "validate", str(schema_path), str(instance_path)]
        if reference_path is not None:
            argv += ["--reference", str(reference_path)]
        result = subprocess.run(argv, capture_output=True, text=True, check=False)
    ok_line = f"OK {instance_path}\n"
    refusal_prefix = f"REFUSAL {instance_path}: "
    if result.returncode == 0:
        if result.stdout != ok_line:
            raise AssertionError(f"unexpected validator output: {result.stdout!r} {result.stderr!r}")
        return []
    if result.returncode == 1:
        rows = []
        for line in result.stdout.splitlines():
            if not line.startswith(refusal_prefix):
                raise AssertionError(f"unexpected validator refusal line: {line!r}")
            rows.append(line[len(refusal_prefix):])
        return rows
    raise AssertionError(
        f"validator exited {result.returncode}: {result.stdout!r} {result.stderr!r}"
    )


class SiblingContractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.canonical = load(CANONICAL_PATH)
        cls.playlist = load(FIXTURES / "playlist-1.json")
        cls.rights = load(FIXTURES / "work-rights-1.json")

    def assert_refusal(self, refusals, code):
        self.assertTrue(any(row.startswith(code + " ") for row in refusals),
                        f"expected {code}, got {refusals}")

    # ── kin-playlist/1 ──────────────────────────────────────────────────

    def test_playlist_fixture_resolves_against_canonical(self):
        self.assertEqual(
            validate_with_rust(PLAYLIST_SCHEMA, self.playlist, CANONICAL_PATH), [])

    def test_playlist_standalone_has_no_resolution_claim(self):
        self.assertEqual(validate_with_rust(PLAYLIST_SCHEMA, self.playlist), [])

    def test_playlist_duplicate_entry_is_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"][1] = copy.deepcopy(doc["playlist"]["entries"][0])
        self.assert_refusal(
            validate_with_rust(PLAYLIST_SCHEMA, doc, CANONICAL_PATH),
            "PLAYLIST_DUPLICATE_ENTRY")

    def test_playlist_unresolved_pair_is_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"][0]["track_no"] = 99
        self.assert_refusal(
            validate_with_rust(PLAYLIST_SCHEMA, doc, CANONICAL_PATH),
            "PLAYLIST_UNRESOLVED_PAIR")

    def test_playlist_out_of_range_is_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"][0]["track_no"] = 70000
        refusals = validate_with_rust(PLAYLIST_SCHEMA, doc, CANONICAL_PATH)
        self.assert_refusal(refusals, "PLAYLIST_OUT_OF_RANGE")
        self.assert_refusal(refusals, "PLAYLIST_UNRESOLVED_PAIR")
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["entries"] = [copy.deepcopy(doc["playlist"]["entries"][0]) for _ in range(65)]
        self.assert_refusal(
            validate_with_rust(PLAYLIST_SCHEMA, doc, CANONICAL_PATH),
            "PLAYLIST_OUT_OF_RANGE")

    def test_playlist_name_and_time_limits_are_named(self):
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["name"]["canon"] = "é" * 9  # 18 UTF-8 bytes
        self.assert_refusal(validate_with_rust(PLAYLIST_SCHEMA, doc), "PLAYLIST_NAME_TOO_LONG")
        doc = copy.deepcopy(self.playlist)
        doc["playlist"]["updated_at_tick"] = 1
        self.assert_refusal(validate_with_rust(PLAYLIST_SCHEMA, doc), "PLAYLIST_TIME_MISMATCH")

    def test_playlist_keeps_order_and_has_no_id_field(self):
        doc = copy.deepcopy(self.playlist)
        self.assertEqual([(row["release_id"], row["track_no"])
                          for row in doc["playlist"]["entries"]], [ (1030, 2), (1030, 1) ])
        self.assertNotIn("id", doc["playlist"])
        self.assert_refusal(validate_with_rust(
            PLAYLIST_SCHEMA,
            {**doc, "playlist": {**doc["playlist"], "id": "uuid"}}), "ADDITIONAL_PROPERTY")

    # ── kin-work-rights/1 ───────────────────────────────────────────────

    def test_work_rights_fixture_resolves_against_canonical(self):
        self.assertEqual(
            validate_with_rust(RIGHTS_SCHEMA, self.rights, CANONICAL_PATH), [])

    def test_work_rights_named_refusals(self):
        doc = copy.deepcopy(self.rights)
        del doc["work"]["isrc"]
        del doc["work"]["iswc"]
        self.assert_refusal(validate_with_rust(RIGHTS_SCHEMA, doc), "WORK_IDENTIFIER_REQUIRED")
        doc = copy.deepcopy(self.rights)
        doc["work"]["writers"][0]["percentage"] = 40
        self.assert_refusal(validate_with_rust(RIGHTS_SCHEMA, doc), "WORK_SHARE_SUM")
        doc = copy.deepcopy(self.rights)
        doc["work"]["writers"].append(copy.deepcopy(doc["work"]["writers"][0]))
        doc["work"]["writers"][1]["percentage"] = 0
        self.assert_refusal(validate_with_rust(RIGHTS_SCHEMA, doc), "WORK_DUPLICATE_WRITER")
        doc = copy.deepcopy(self.rights)
        doc["work"]["track_no"] = 7
        self.assert_refusal(
            validate_with_rust(RIGHTS_SCHEMA, doc, CANONICAL_PATH), "WORK_PAIR_UNRESOLVED")
        doc = copy.deepcopy(self.rights)
        doc["work"]["producer_royalty"] = {"kind": "NONE", "percentage": 3,
                                           "payee": doc["work"]["producer_royalty"]["payee"]}
        self.assert_refusal(validate_with_rust(RIGHTS_SCHEMA, doc), "WORK_ROYALTY_MISMATCH")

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
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
