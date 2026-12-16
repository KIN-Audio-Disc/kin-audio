"""Generate the TypeScript type view of kin-release-song/1 from its schema.

The schema is the authority; this emitter reads only the supported keyword
subset and writes deterministic declarations. KIN Connect's `kin-catalog.ts`
carries the generated block verbatim between the two markers below, and
`catalog/tests/test_generated_ts.py` refuses drift.

Usage:
  python3 tools/gen_ts_types.py                       # print the block
  python3 tools/gen_ts_types.py --check <file.ts>     # byte-compare the block
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

SCHEMA = Path(__file__).resolve().parent.parent / "schema" / "kin-release-song-1.json"
BEGIN = "// BEGIN GENERATED TS TYPES — kin-release-song/1"
END = "// END GENERATED TS TYPES"

# Named paths are the schema's own JSON pointers. No host noun is named here:
# names describe canonical structures, never an id or a projection.
NAMES = {
    "": "KinReleaseSong",
    "/properties/release": "KinRelease",
    "/properties/release/properties/cover": "CanonCover",
    "/properties/release/properties/released": "CanonReleased",
    "/properties/release/properties/cover/properties/art/items": "CanonCoverArt",
    "/properties/songs/items": "KinSong",
    "/properties/songs/items/properties/title": "CanonText",
    "/properties/songs/items/properties/line": "CanonText",
    "/properties/release/properties/title": "CanonText",
    "/properties/release/properties/display_artist": "CanonText",
    "/properties/release/properties/label": "CanonText",
    "/properties/songs/items/properties/artists/items/properties/name": "CanonText",
    "/properties/songs/items/properties/credits/items/properties/name": "CanonText",
    "/properties/songs/items/properties/credits/items/properties/role_name": "CanonText",
    "/properties/songs/items/properties/artists/items": "CanonArtist",
    "/properties/songs/items/properties/credits/items": "CanonCredit",
    "/properties/songs/items/properties/identifiers": "CanonIdentifiers",
    "/properties/songs/items/properties/audio": "CanonAudio",
    "/properties/songs/items/properties/provenance": "CanonProvenance",
    "/properties/songs/items/properties/provenance/properties/source_refs/items": "CanonSourceRef",
    "/properties/songs/items/properties/provenance/properties/id3/items": "CanonId3",
    "/properties/songs/items/properties/custom/items": "CanonCustom",
}

# Text objects share one shape but occur at several paths; emit each name once.
EMIT_ORDER = [
    "/properties/songs/items/properties/title",
    "/properties/release/properties/cover/properties/art/items",
    "/properties/release/properties/released",
    "/properties/release/properties/cover",
    "/properties/songs/items/properties/artists/items",
    "/properties/songs/items/properties/credits/items",
    "/properties/songs/items/properties/identifiers",
    "/properties/songs/items/properties/audio",
    "/properties/songs/items/properties/provenance/properties/source_refs/items",
    "/properties/songs/items/properties/provenance/properties/id3/items",
    "/properties/songs/items/properties/provenance",
    "/properties/songs/items/properties/custom/items",
    "/properties/songs/items",
    "/properties/release",
    "",
]


def literal(value: object) -> str:
    if isinstance(value, str):
        return "'" + value.replace("\\", "\\\\").replace("'", "\\'") + "'"
    return json.dumps(value)


def node_at(schema: dict, path: str) -> dict:
    node = schema
    for token in path.split("/")[1:]:
        if token:
            node = node[token]
    return node


def child(path: str, key: str) -> str:
    return f"{path}/properties/{key}"


def ts_type(schema: dict, path: str) -> str:
    if "const" in schema:
        return literal(schema["const"])
    if "enum" in schema:
        return " | ".join(literal(value) for value in schema["enum"])
    declared = schema.get("type")
    if declared == "string":
        return "string"
    if declared in ("integer", "number"):
        return "number"
    if declared == "boolean":
        return "boolean"
    if declared == "array":
        return f"Array<{ts_type(schema['items'], path + '/items')}>"
    if declared == "object":
        return NAMES.get(path, "Record<string, unknown>")
    raise ValueError(f"unsupported schema node at {path or '$'}")


def declaration(name: str, schema: dict, path: str) -> str:
    required = set(schema.get("required", []))
    lines = [f"export type {name} = {{"]
    for key, subschema in schema.get("properties", {}).items():
        optional = "?" if key not in required else ""
        lines.append(f"\t{key}{optional}: {ts_type(subschema, child(path, key))};")
    lines.append("};")
    return "\n".join(lines)


def generate() -> str:
    schema = json.loads(SCHEMA.read_text(encoding="utf-8"))
    if schema.get("$id") != "kin-release-song/1":
        raise ValueError("schema $id is not kin-release-song/1")
    parts = [
        BEGIN,
        "// Generated from catalog/schema/kin-release-song-1.json; do not edit.",
        "// Structural declarations only: validation and identity live in the schema.",
    ]
    for path in EMIT_ORDER:
        parts.append(declaration(NAMES[path], node_at(schema, path), path))
    parts.append(END)
    return "\n".join(parts) + "\n"


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", metavar="FILE.ts", help="byte-compare the generated block in FILE")
    args = parser.parse_args(argv[1:])
    block = generate()
    if args.check is None:
        sys.stdout.write(block)
        return 0
    source = Path(args.check).read_text(encoding="utf-8")
    if BEGIN not in source or END not in source:
        print(f"REFUSAL {args.check}: generated type markers are missing", file=sys.stderr)
        return 1
    start = source.index(BEGIN)
    stop = source.index(END, start) + len(END)
    actual = source[start:stop] + "\n"
    if actual != block:
        print(f"REFUSAL {args.check}: generated types drifted from {SCHEMA.name}", file=sys.stderr)
        return 1
    print(f"OK {args.check}: generated types match kin-release-song/1")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
