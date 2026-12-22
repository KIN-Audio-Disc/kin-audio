"""Drift and compile checks for the generated Rust/C bindings.

The schema is the authority. `tools/gen_bindings.py --check` proves the
committed files under `generated/` still match both schemas byte for byte; the
Rust module is compiled standalone with `rustc --crate-type lib` and each C
header with `cc -fsyntax-only`. Self-contained: no KIN-CONNECT checkout needed.
"""

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

# The JSON Schema keyword subset the catalog schemas use (the retired Python
# validator's table; the Rust validator in tools/rust enforces the same set).
SUPPORTED_KEYWORDS = frozenset({
    "$schema", "$id", "title", "description", "type", "required", "properties",
    "additionalProperties", "enum", "const", "pattern", "minimum", "maximum",
    "minLength", "maxLength", "items", "minItems", "maxItems", "uniqueItems",
})

CATALOG = Path(__file__).resolve().parent.parent
GENERATOR = CATALOG / "tools" / "gen_bindings.py"
SCHEMA_DIR = CATALOG / "schema"
GENERATED = CATALOG / "generated"

SCHEMAS = {
    "kin-release-song/1": {
        "schema": SCHEMA_DIR / "kin-release-song-1.json",
        "rust": GENERATED / "rust" / "kin_release_song.rs",
        "c": GENERATED / "c" / "kin_release_song.h",
    },
    "kin-bundle/1": {
        "schema": SCHEMA_DIR / "kin-bundle-1.json",
        "rust": GENERATED / "rust" / "kin_bundle.rs",
        "c": GENERATED / "c" / "kin_bundle.h",
    },
}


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


class GeneratedBindingsTest(unittest.TestCase):
    def test_every_schema_uses_the_supported_keyword_subset(self):
        for schema_id, files in SCHEMAS.items():
            with self.subTest(schema=schema_id):
                schema = json.loads(files["schema"].read_text(encoding="utf-8"))
                self.assertEqual(schema.get("$id"), schema_id)
                found = set()
                _schema_keywords(schema, found)
                self.assertLessEqual(found, SUPPORTED_KEYWORDS)

    def test_generated_files_exist(self):
        for schema_id, files in SCHEMAS.items():
            for kind in ("rust", "c"):
                with self.subTest(schema=schema_id, kind=kind):
                    self.assertTrue(files[kind].is_file(),
                                    f"missing generated file {files[kind]}")

    def test_generated_files_match_schemas(self):
        whole = subprocess.run(
            [sys.executable, str(GENERATOR), "--check"],
            capture_output=True, text=True, check=False)
        self.assertEqual(whole.returncode, 0, whole.stdout + whole.stderr)
        for schema_id in SCHEMAS:
            with self.subTest(schema=schema_id):
                result = subprocess.run(
                    [sys.executable, str(GENERATOR), "--check", "--schema", schema_id],
                    capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_rust_modules_compile_standalone(self):
        rustc = shutil.which("rustc")
        self.assertIsNotNone(rustc, "rustc is required to prove the generated Rust modules")
        for schema_id, files in SCHEMAS.items():
            with self.subTest(schema=schema_id), tempfile.TemporaryDirectory() as tmp:
                out_dir = Path(tmp) / "out"
                out_dir.mkdir()
                result = subprocess.run(
                    [rustc, "--edition", "2021", "--crate-type", "lib",
                     str(files["rust"]), "--out-dir", str(out_dir)],
                    capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_c_headers_compile_standalone(self):
        cc = shutil.which("cc")
        self.assertIsNotNone(cc, "a C compiler is required to prove the generated C headers")
        for schema_id, files in SCHEMAS.items():
            with self.subTest(schema=schema_id), tempfile.TemporaryDirectory() as tmp:
                source = Path(tmp) / "include.c"
                source.write_text(f'#include "{files["c"]}"\nint main(void) {{ return 0; }}\n',
                                  encoding="utf-8")
                result = subprocess.run(
                    [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                     "-fsyntax-only", str(source)],
                    capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
