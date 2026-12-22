"""Generate Rust and C bindings from the catalog schema authority.

The schema is the authority; this emitter reads only the supported keyword
subset (the same subset `gen_ts_types.py` and `src/validate.py` use) and writes
deterministic, dependency-free bindings:

  generated/rust/<module>.rs   no_std-compatible data structs + closed-set enums
  generated/c/<module>.h       schema id, constants/enums and plain structs

Both schemas in `schema/` are generated from their JSON, never hand-edited.
`catalog/tests/test_generated_bindings.py` refuses drift and compiles every
generated Rust module and C header standalone.

Usage:
  python3 tools/gen_bindings.py                          # write every file
  python3 tools/gen_bindings.py --check                  # byte-compare committed files
  python3 tools/gen_bindings.py --check --schema kin-bundle/1
  python3 tools/gen_bindings.py --stdout --schema kin-bundle/1 --lang rust
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

CATALOG = Path(__file__).resolve().parent.parent
SCHEMA_DIR = CATALOG / "schema"
GENERATED_DIR = CATALOG / "generated"

# Per-schema naming and emission policy. The JSON schema owns structure and
# constraints; names are generator policy, kept explicit so a schema change that
# adds an unnamed object or enum fails loudly instead of inventing a name.
SCHEMAS = [
    {
        "schema_file": "kin-release-song-1.json",
        "id": "kin-release-song/1",
        "module": "kin_release_song",
        "names": {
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
        },
        "emit_order": [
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
        ],
        "enums": {
            "/properties/songs/items/properties/audio/properties/codec": {
                "name": "AudioCodec",
            },
            "/properties/songs/items/properties/audio/properties/bits_per_sample": {
                "name": "BitsPerSample",
                "variant_prefix": "Bits",
            },
            "/properties/songs/items/properties/credits/items/properties/role": {
                "name": "CreditRole",
            },
            "/properties/release/properties/cover/properties/art/items/properties/kind": {
                "name": "CoverArtKind",
            },
        },
    },
    {
        "schema_file": "kin-bundle-1.json",
        "id": "kin-bundle/1",
        "module": "kin_bundle",
        "names": {
            "": "KinBundle",
            "/properties/entries/items": "KinBundleEntry",
        },
        "emit_order": [
            "/properties/entries/items",
            "",
        ],
        "enums": {},
    },
]


def node_at(schema: dict, path: str) -> dict:
    node = schema
    for token in path.split("/")[1:]:
        if token:
            node = node[token]
    return node


def child(path: str, key: str) -> str:
    return f"{path}/properties/{key}"


def node_name(config: dict, path: str) -> str:
    name = config["names"].get(path)
    if name is None:
        raise ValueError(f"{config['id']}: no generated name for object at {path or '$'}")
    return name


def enum_spec(config: dict, path: str) -> dict:
    spec = config["enums"].get(path)
    if spec is None:
        raise ValueError(f"{config['id']}: no generated name for enum at {path or '$'}")
    return spec


def snake(name: str) -> str:
    """CamelCase / PascalCase -> lower_snake_case, digits kept with the word."""
    out = re.sub(r"(.)([A-Z][a-z]+)", r"\1_\2", name)
    out = re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", out)
    return out.lower()


def upper_snake(name: str) -> str:
    return snake(name).upper()


def pascal_from_literal(value: str) -> str:
    parts = [part for part in value.replace("-", "_").split("_") if part]
    return "".join(part[:1].upper() + part[1:].lower() for part in parts)


def c_type_name(name: str) -> str:
    value = snake(name)
    return value if value.startswith("kin_") else "kin_" + value


def c_enum_name(name: str) -> str:
    return "kin_" + snake(name)


def c_const_name(name: str) -> str:
    return "KIN_" + upper_snake(name)


def int_type(node: dict) -> str:
    """Smallest Rust unsigned/signed integer that covers the schema bounds."""
    minimum = node.get("minimum")
    maximum = node.get("maximum")
    if "const" in node and isinstance(node["const"], int) and not isinstance(node["const"], bool):
        minimum = node["const"]
        maximum = node["const"]
    if "enum" in node and all(
            isinstance(value, int) and not isinstance(value, bool) for value in node["enum"]):
        minimum = min(node["enum"])
        maximum = max(node["enum"])
    if minimum is None or minimum < 0:
        # A missing minimum admits negative integers; only a proven non-negative
        # lower bound selects an unsigned type.
        low = minimum
        for name, lo, hi in (
            ("i8", -128, 127),
            ("i16", -32768, 32767),
            ("i32", -2147483648, 2147483647),
        ):
            if low is not None and low >= lo and maximum is not None and maximum <= hi:
                return name
        return "i64"
    for name, hi in (("u8", 255), ("u16", 65535), ("u32", 4294967295)):
        if maximum is not None and maximum <= hi:
            return name
    return "u64"


def c_int_type(node: dict) -> str:
    return {
        "u8": "uint8_t",
        "u16": "uint16_t",
        "u32": "uint32_t",
        "u64": "uint64_t",
        "i8": "int8_t",
        "i16": "int16_t",
        "i32": "int32_t",
        "i64": "int64_t",
    }[int_type(node)]


def uses_borrow(node: dict) -> bool:
    """True when a Rust representation of this node contains a borrow/lifetime."""
    if "enum" in node:
        return False
    if "const" in node:
        return isinstance(node["const"], str)
    declared = node.get("type")
    if declared == "string":
        return True
    if declared == "array":
        return True
    if declared == "object":
        properties = node.get("properties")
        if not properties:
            return True  # OpenObject<'a>
        return any(uses_borrow(sub) for sub in properties.values())
    return False


def uses_open_object(node: dict) -> bool:
    if node.get("type") == "object":
        if not node.get("properties"):
            return True
        return any(uses_open_object(sub) for sub in node.get("properties", {}).values())
    if node.get("type") == "array" and isinstance(node.get("items"), dict):
        return uses_open_object(node["items"])
    return False


def rust_type(node: dict, path: str, config: dict) -> str:
    if "const" in node:
        value = node["const"]
        if isinstance(value, str):
            return "&'a str"
        if isinstance(value, bool):
            return "bool"
        if isinstance(value, int):
            return int_type(node)
        raise ValueError(f"{config['id']}: unsupported const at {path}")
    if "enum" in node:
        return enum_spec(config, path)["name"]
    declared = node.get("type")
    if declared == "string":
        return "&'a str"
    if declared == "integer":
        return int_type(node)
    if declared == "number":
        return "f64"
    if declared == "boolean":
        return "bool"
    if declared == "array":
        item = node["items"]
        if item.get("type") == "array":
            raise ValueError(f"{config['id']}: nested arrays are not supported at {path}")
        return f"&'a [{rust_type(item, path + '/items', config)}]"
    if declared == "object":
        if not node.get("properties"):
            return "OpenObject<'a>"
        name = node_name(config, path)
        return f"{name}<'a>" if uses_borrow(node) else name
    raise ValueError(f"{config['id']}: unsupported schema node at {path or '$'}")


def rust_enum_block(config: dict, path: str, node: dict) -> str:
    spec = enum_spec(config, path)
    name = spec["name"]
    values = node["enum"]
    lines: list[str] = []
    if all(isinstance(value, str) for value in values):
        variants = [(pascal_from_literal(value), value) for value in values]
        lines.append("#[derive(Clone, Copy, Debug, PartialEq, Eq)]")
        lines.append(f"pub enum {name} {{")
        for variant, _ in variants:
            lines.append(f"    {variant},")
        lines.append("}")
        lines.append("")
        lines.append(f"impl {name} {{")
        lines.append("    pub const fn as_str(self) -> &'static str {")
        lines.append("        match self {")
        for variant, value in variants:
            lines.append(f"            {name}::{variant} => {json.dumps(value)},")
        lines.append("        }")
        lines.append("    }")
        lines.append("")
        lines.append("    pub fn from_str(value: &str) -> Option<Self> {")
        lines.append("        match value {")
        for variant, value in variants:
            lines.append(f"            {json.dumps(value)} => Some({name}::{variant}),")
        lines.append("            _ => None,")
        lines.append("        }")
        lines.append("    }")
        lines.append("}")
        return "\n".join(lines)

    if all(isinstance(value, int) and not isinstance(value, bool) for value in values):
        repr_type = int_type(node)
        prefix = spec.get("variant_prefix", "V")
        variants = [(f"{prefix}{value}", value) for value in values]
        lines.append(f"#[repr({repr_type})]")
        lines.append("#[derive(Clone, Copy, Debug, PartialEq, Eq)]")
        lines.append(f"pub enum {name} {{")
        for variant, value in variants:
            lines.append(f"    {variant} = {value},")
        lines.append("}")
        lines.append("")
        lines.append(f"impl {name} {{")
        lines.append(f"    pub const fn as_value(self) -> {repr_type} {{")
        lines.append("        self as " + repr_type)
        lines.append("    }")
        lines.append("")
        lines.append(f"    pub const fn from_value(value: {repr_type}) -> Option<Self> {{")
        lines.append("        match value {")
        for variant, value in variants:
            lines.append(f"            {value} => Some({name}::{variant}),")
        lines.append("            _ => None,")
        lines.append("        }")
        lines.append("    }")
        lines.append("}")
        return "\n".join(lines)
    raise ValueError(f"{config['id']}: mixed enum values at {path}")


def const_name_for(object_name: str, field_name: str) -> str:
    return f"{upper_snake(object_name)}_{field_name.upper()}"


def collect_consts(config: dict, schema: dict) -> list[tuple[str, str, object, str]]:
    """Return (rust_const_name, field_path, value, rust_type) for const fields."""
    found: list[tuple[str, str, object, str]] = []
    for path in config["emit_order"]:
        node = node_at(schema, path)
        object_name = node_name(config, path)
        for key, sub in node.get("properties", {}).items():
            if "const" not in sub:
                continue
            if path == "" and key == "schema":
                continue  # SCHEMA_ID names this one
            found.append((
                const_name_for(object_name, key),
                child(path, key),
                sub["const"],
                rust_type(sub, child(path, key), config),
            ))
    return found


def rust_scalar_literal(value: object) -> str:
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, str):
        return json.dumps(value)
    return str(value)


def generate_rust(config: dict, schema: dict) -> str:
    schema_file = config["schema_file"]
    lines: list[str] = [
        f"// Generated from catalog/schema/{schema_file}; do not edit.",
        f"// Authority: catalog/schema/{schema_file} ($id {config['id']}).",
        "// no_std-compatible: no allocator, no std imports, borrowed data only.",
        "#![allow(dead_code)]",
        "",
        f'pub const SCHEMA_ID: &str = {json.dumps(config["id"])};',
        "",
    ]

    for path in config["enums"]:
        node = node_at(schema, path)
        lines.append(rust_enum_block(config, path, node))
        lines.append("")

    consts = collect_consts(config, schema)
    if consts:
        for name, _field_path, value, rust_type_name in consts:
            lines.append(
                f"pub const {name}: {rust_type_name} = {rust_scalar_literal(value)};")
        lines.append("")

    if uses_open_object(schema):
        lines.extend([
            "/// An open object whose members are defined by the owning schema.",
            "#[derive(Clone, Copy, Debug, PartialEq, Eq)]",
            "pub struct OpenObject<'a> {",
            "    /// Canonical JSON text of the object.",
            "    pub json: &'a str,",
            "}",
            "",
        ])

    for path in config["emit_order"]:
        node = node_at(schema, path)
        name = node_name(config, path)
        lifetime = "<'a>" if uses_borrow(node) else ""
        required = set(node.get("required", []))
        lines.append("#[derive(Clone, Copy, Debug, PartialEq, Eq)]")
        lines.append(f"pub struct {name}{lifetime} {{")
        for key, sub in node.get("properties", {}).items():
            rust_type_name = rust_type(sub, child(path, key), config)
            if key in required:
                lines.append(f"    pub {key}: {rust_type_name},")
            else:
                lines.append(f"    pub {key}: Option<{rust_type_name}>,")
        lines.append("}")
        lines.append("")

    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines) + "\n"


def c_scalar_type(node: dict, path: str, config: dict) -> str:
    if "const" in node:
        value = node["const"]
        if isinstance(value, str):
            return "const char *"
        if isinstance(value, bool):
            return "uint8_t"
        if isinstance(value, int):
            return c_int_type(node)
        raise ValueError(f"{config['id']}: unsupported const at {path}")
    if "enum" in node:
        return c_enum_name(enum_spec(config, path)["name"])
    declared = node.get("type")
    if declared == "string":
        return "const char *"
    if declared == "integer":
        return c_int_type(node)
    if declared == "number":
        return "double"
    if declared == "boolean":
        return "uint8_t"
    if declared == "object":
        if not node.get("properties"):
            return "kin_open_object"
        return c_type_name(node_name(config, path))
    raise ValueError(f"{config['id']}: unsupported schema node at {path or '$'}")


def c_array_pointer_type(item: dict, path: str, config: dict) -> str:
    if item.get("type") == "array":
        raise ValueError(f"{config['id']}: nested arrays are not supported at {path}")
    if "enum" in item:
        return f"const {c_enum_name(enum_spec(config, path)['name'])} *"
    declared = item.get("type")
    if declared == "string" or ("const" in item and isinstance(item["const"], str)):
        return "const char **"
    if declared == "object":
        if not item.get("properties"):
            return "const kin_open_object *"
        return f"const {c_type_name(node_name(config, path))} *"
    return f"const {c_scalar_type(item, path, config)} *"


def c_enum_block(config: dict, path: str, node: dict) -> str:
    spec = enum_spec(config, path)
    name = spec["name"]
    c_name = c_enum_name(name)
    prefix = c_const_name(name)
    values = node["enum"]
    lines = [f"typedef enum {c_name} {{"]
    if all(isinstance(value, str) for value in values):
        for index, value in enumerate(values):
            suffix = value.upper().replace("-", "_")
            lines.append(f"    {prefix}_{suffix} = {index},")
    elif all(isinstance(value, int) and not isinstance(value, bool) for value in values):
        for value in values:
            lines.append(f"    {prefix}_{value} = {value},")
    else:
        raise ValueError(f"{config['id']}: mixed enum values at {path}")
    lines[-1] = lines[-1].rstrip(",")
    lines.append(f"}} {c_name};")
    return "\n".join(lines)


def generate_c(config: dict, schema: dict) -> str:
    schema_file = config["schema_file"]
    module_upper = config["module"].upper()
    if not module_upper.startswith("KIN_"):
        module_upper = "KIN_" + module_upper
    guard = f"{module_upper}_H"
    schema_macro = f"{module_upper}_SCHEMA_ID"
    lines: list[str] = [
        f"/* Generated from catalog/schema/{schema_file}; do not edit. */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        f'#define {schema_macro} {json.dumps(config["id"])}',
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
    ]

    if config["enums"]:
        for path in config["enums"]:
            node = node_at(schema, path)
            lines.append(c_enum_block(config, path, node))
            lines.append("")

    consts = collect_consts(config, schema)
    if consts:
        for name, _field_path, value, _rust_type_name in consts:
            c_name = name if name.startswith("KIN_") else "KIN_" + name
            if isinstance(value, bool):
                literal = "1" if value else "0"
            elif isinstance(value, str):
                literal = json.dumps(value)
            elif isinstance(value, int):
                literal = f"{value}U" if value >= 0 else str(value)
            else:
                raise ValueError(f"{config['id']}: unsupported const value {value!r}")
            lines.append(f"#define {c_name} {literal}")
        lines.append("")

    if uses_open_object(schema):
        lines.extend([
            "/* An open object whose members are defined by the owning schema. */",
            "typedef struct kin_open_object {",
            "    const char *json; /* canonical JSON text of the object */",
            "} kin_open_object;",
            "",
        ])

    for path in config["emit_order"]:
        node = node_at(schema, path)
        name = node_name(config, path)
        c_name = c_type_name(name)
        required = set(node.get("required", []))
        lines.append(f"typedef struct {c_name} {{")
        for key, sub in node.get("properties", {}).items():
            field_path = child(path, key)
            is_required = key in required
            declared = sub.get("type")
            if declared == "array":
                item = sub["items"]
                pointer = c_array_pointer_type(item, field_path + "/items", config)
                lines.append(f"    {pointer}{key};")
                if is_required:
                    lines.append(f"    size_t {key}_len;")
                else:
                    lines.append(f"    size_t {key}_len; /* optional: NULL {key} means absent */")
                continue
            c_type = c_scalar_type(sub, field_path, config)
            if declared == "object":
                if is_required:
                    lines.append(f"    {c_type} {key};")
                else:
                    lines.append(f"    const {c_type} *{key}; /* optional: NULL when absent */")
            elif "enum" in sub:
                if is_required:
                    lines.append(f"    {c_type} {key};")
                else:
                    lines.append(f"    uint8_t has_{key};")
                    lines.append(f"    {c_type} {key};")
            elif declared == "string" or ("const" in sub and isinstance(sub["const"], str)):
                if is_required:
                    lines.append(f"    const char *{key};")
                else:
                    lines.append(f"    const char *{key}; /* optional: NULL when absent */")
            elif is_required:
                lines.append(f"    {c_type} {key};")
            else:
                lines.append(f"    uint8_t has_{key};")
                lines.append(f"    {c_type} {key};")
        lines.append(f"}} {c_name};")
        lines.append("")

    lines.extend([
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
        f"#endif /* {guard} */",
    ])
    return "\n".join(lines) + "\n"


def output_paths(config: dict) -> dict[str, Path]:
    return {
        "rust": GENERATED_DIR / "rust" / f"{config['module']}.rs",
        "c": GENERATED_DIR / "c" / f"{config['module']}.h",
    }


def render(config: dict, schema: dict) -> dict[str, str]:
    return {
        "rust": generate_rust(config, schema),
        "c": generate_c(config, schema),
    }


def select_schemas(selector: str | None) -> list[dict]:
    if selector is None:
        return list(SCHEMAS)
    chosen = [config for config in SCHEMAS if config["id"] == selector or
              config["schema_file"] == selector or config["module"] == selector]
    if not chosen:
        known = ", ".join(config["id"] for config in SCHEMAS)
        raise ValueError(f"unknown schema {selector!r}; known schemas: {known}")
    return chosen


def load_schema(config: dict) -> dict:
    path = SCHEMA_DIR / config["schema_file"]
    schema = json.loads(path.read_text(encoding="utf-8"))
    if schema.get("$id") != config["id"]:
        raise ValueError(
            f"{path}: $id is {schema.get('$id')!r}, expected {config['id']!r}")
    return schema


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true",
                        help="byte-compare the committed generated files against the schemas")
    parser.add_argument("--schema", metavar="SCHEMA",
                        help="schema id, file name or module (default: every schema)")
    parser.add_argument("--lang", choices=("rust", "c"),
                        help="restrict --stdout or --check to one language")
    parser.add_argument("--stdout", action="store_true",
                        help="print the generated content instead of writing files")
    args = parser.parse_args(argv[1:])

    try:
        configs = select_schemas(args.schema)
    except ValueError as error:
        print(f"REFUSAL {error}", file=sys.stderr)
        return 1

    langs = [args.lang] if args.lang else ["rust", "c"]
    failed = False
    for config in configs:
        schema = load_schema(config)
        rendered = render(config, schema)
        paths = output_paths(config)
        for lang in langs:
            content = rendered[lang]
            target = paths[lang]
            if args.stdout:
                sys.stdout.write(content)
                continue
            if args.check:
                if not target.is_file():
                    print(f"REFUSAL {target}: generated file is missing", file=sys.stderr)
                    failed = True
                    continue
                actual = target.read_text(encoding="utf-8")
                if actual != content:
                    print(
                        f"REFUSAL {target}: generated {lang} drifted from "
                        f"{config['schema_file']}",
                        file=sys.stderr)
                    failed = True
                else:
                    print(f"OK {target}: generated {lang} matches {config['id']}")
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(content, encoding="utf-8")
            print(f"WROTE {target}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
