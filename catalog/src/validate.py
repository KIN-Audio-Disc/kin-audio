"""kin-release-song/1 — dependency-free validator.

Pure Python 3 standard library. No clock, RNG, network, filesystem access or
import-time side effects. The schema is walked completely before an instance is
read: a keyword outside the supported subset is always an
UnsupportedKeywordError, never a silently ignored constraint.

Refusal strings are ``CODE <json-path>: <detail>``. The CLI prefixes them with
the instance file argument so a caller knows which document refused.
"""

from __future__ import annotations

import json
import re
import sys

_ASCII_FOLD = "^[ -~]+$"
_JSON_TYPES = frozenset({"null", "boolean", "object", "array", "number", "integer", "string"})
_IDENTIFIER = re.compile(r"[A-Za-z_$][A-Za-z0-9_$]*\Z")

# ADR 0007 §2 / pica/docs/CATALOG.md §7.7: the extension a codec's asset key
# uses and the legal output bit depths. MP3 is 16-bit output (the legacy
# AUDIO fallback also reads it as 16); WAV PCM 8/16/24/32; FLAC 8/16/24;
# Vorbis is lib-vorbis's i16 profile and ALAC 16/24/32; AAC/Opus are reserved
# wire values pending their crates (16-bit output).
_AUDIO_EXT_BY_CODEC = {
    "MP3": "mp3",
    "WAV": "wav",
    "FLAC": "flac",
    "AAC": "aac",
    "OPUS": "opus",
    "VORBIS": "ogg",
    "ALAC": "m4a",
}
_AUDIO_BITS_BY_CODEC = {
    "MP3": (16,),
    "WAV": (8, 16, 24, 32),
    "FLAC": (8, 16, 24),
    "AAC": (16,),
    "OPUS": (16,),
    "VORBIS": (16,),
    "ALAC": (16, 24, 32),
}


class UnsupportedKeywordError(Exception):
    """A schema contains a keyword (or a form of one) this validator refuses."""

    def __init__(self, keyword: str, path: str, detail: str | None = None):
        self.keyword = keyword
        self.path = path
        self.detail = detail or "keyword is outside the supported JSON Schema subset"
        super().__init__(f"UNSUPPORTED_KEYWORD {path}: {keyword} — {self.detail}")


# One keyword -> rule table. `_scan_schema` refuses a keyword with no row,
# `_validate_schema` dispatches the instance check through the SAME row, and
# the `$schema` row selects the domain check below. Adding a keyword to the
# language therefore requires a validator or the module refuses to import;
# it cannot be accepted by the scanner and silently dropped by a validator.
_KEYWORD_RULES: dict[str, tuple[object, object]] = {}
SUPPORTED_KEYWORDS = frozenset(_KEYWORD_RULES)
_KEYWORD_ORDER: tuple[str, ...] = ()

def _child(path: str, key: str | int) -> str:
    if isinstance(key, int):
        return f"{path}[{key}]"
    if _IDENTIFIER.fullmatch(key):
        return f"{path}.{key}"
    return f"{path}[{json.dumps(key, ensure_ascii=False)}]"


def _fmt(value: object) -> str:
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def _json_type(value: object) -> str:
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, str):
        return "string"
    if isinstance(value, int):
        return "integer"
    if isinstance(value, float):
        return "number"
    if isinstance(value, list):
        return "array"
    if isinstance(value, dict):
        return "object"
    return "unknown"


def _is_integer(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_number(value: object) -> bool:
    return _is_integer(value) or isinstance(value, float)


def _matches_type(value: object, name: str) -> bool:
    actual = _json_type(value)
    if actual == name:
        return True
    return name == "number" and actual == "integer"


def _scan_noop(key: str, value: object, path: str) -> None:
    """Keywords with no schema-form restriction beyond being known."""


def _scan_additional_properties(key: str, value: object, path: str) -> None:
    if isinstance(value, dict):
        raise UnsupportedKeywordError(
            key, path, "schema-valued additionalProperties is not supported")


def _scan_type(key: str, value: object, path: str) -> None:
    names = [value] if isinstance(value, str) else value
    if isinstance(names, list):
        for name in names:
            if name not in _JSON_TYPES:
                raise UnsupportedKeywordError(key, path, f"type '{name}' is not supported")


def _scan_properties(key: str, value: object, path: str) -> None:
    if isinstance(value, dict):
        for name, subschema in value.items():
            # Report the schema's own JSON path, not the instance path.
            _scan_schema(subschema, _child(path, name))


def _scan_items(key: str, value: object, path: str) -> None:
    if isinstance(value, list):
        raise UnsupportedKeywordError(
            key, path, "tuple-form items is not supported")
    _scan_schema(value, path)


_KEYWORD_RULES.update({
    "$schema": (_scan_noop, None),
    "$id": (_scan_noop, None),
    "title": (_scan_noop, None),
    "description": (_scan_noop, None),
    "type": (_scan_type, None),
    "required": (_scan_noop, None),
    "properties": (_scan_properties, None),
    "additionalProperties": (_scan_additional_properties, None),
    "enum": (_scan_noop, None),
    "const": (_scan_noop, None),
    "pattern": (_scan_noop, None),
    "minimum": (_scan_noop, None),
    "maximum": (_scan_noop, None),
    "minLength": (_scan_noop, None),
    "maxLength": (_scan_noop, None),
    "items": (_scan_items, None),
    "minItems": (_scan_noop, None),
    "maxItems": (_scan_noop, None),
    "uniqueItems": (_scan_noop, None),
})
SUPPORTED_KEYWORDS = frozenset(_KEYWORD_RULES)


def _scan_schema(schema: object, path: str) -> None:
    """Walk every subschema before validation; refuse anything unsupported."""
    if isinstance(schema, list):
        for index, item in enumerate(schema):
            _scan_schema(item, _child(path, index))
        return
    if not isinstance(schema, dict):
        return

    for key, value in schema.items():
        rule = _KEYWORD_RULES.get(key)
        if rule is None:
            raise UnsupportedKeywordError(key, _child(path, key))
        rule[0](key, value, _child(path, key))


def _fold_code(schema: dict, default: str) -> str:
    return "BAD_FOLD" if schema.get("pattern") == _ASCII_FOLD else default


def _v_noop(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    return True


def _v_type(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    declared_type = schema.get("type")
    if declared_type is not None:
        names = [declared_type] if isinstance(declared_type, str) else list(declared_type)
        if not any(_matches_type(instance, name) for name in names):
            out.append(
                f"TYPE {path}: expected {'|'.join(names)}, got {_json_type(instance)}")
            return False
    return True


def _v_required(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if "required" in schema and isinstance(instance, dict):
        for key in schema["required"]:
            if key not in instance:
                code = "MISSING_SCHEMA" if path == "$" and key == "schema" else "REQUIRED"
                out.append(f"{code} {path}: missing required property '{key}'")
    return True


def _v_properties(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    properties = schema.get("properties")
    if isinstance(properties, dict) and isinstance(instance, dict):
        for key, subschema in properties.items():
            if key in instance:
                _validate_schema(subschema, instance[key], _child(path, key), out)
    return True


def _v_additional_properties(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if schema.get("additionalProperties") is False and isinstance(instance, dict):
        declared = schema.get("properties")
        declared = declared if isinstance(declared, dict) else {}
        for key in instance:
            if key not in declared:
                out.append(
                    f"ADDITIONAL_PROPERTY {_child(path, key)}: property '{key}' is not declared")
    return True


def _v_const(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if "const" in schema and instance != schema["const"]:
        out.append(f"CONST {path}: expected {_fmt(schema['const'])}, got {_fmt(instance)}")
    return True


def _v_enum(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if "enum" in schema and not any(instance == option for option in schema["enum"]):
        out.append(f"ENUM {path}: {_fmt(instance)} is not in {_fmt(schema['enum'])}")
    return True


def _v_pattern(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if "pattern" in schema and isinstance(instance, str):
        if re.search(schema["pattern"], instance) is None:
            code = _fold_code(schema, "PATTERN")
            out.append(f"{code} {path}: {_fmt(instance)} does not match {_fmt(schema['pattern'])}")
    return True


def _v_minimum(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if _is_number(instance) and "minimum" in schema and instance < schema["minimum"]:
        out.append(f"MINIMUM {path}: {_fmt(instance)} is below {_fmt(schema['minimum'])}")
    return True


def _v_maximum(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if _is_number(instance) and "maximum" in schema and instance > schema["maximum"]:
        out.append(f"MAXIMUM {path}: {_fmt(instance)} is above {_fmt(schema['maximum'])}")
    return True


def _v_min_length(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if isinstance(instance, str) and "minLength" in schema and len(instance) < schema["minLength"]:
        out.append(
            f"{_fold_code(schema, 'MIN_LENGTH')} {path}: length {len(instance)} is below "
            f"{schema['minLength']}")
    return True


def _v_max_length(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if isinstance(instance, str) and "maxLength" in schema and len(instance) > schema["maxLength"]:
        out.append(f"MAX_LENGTH {path}: length {len(instance)} is above {schema['maxLength']}")
    return True


def _v_min_items(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if isinstance(instance, list) and "minItems" in schema and len(instance) < schema["minItems"]:
        out.append(f"MIN_ITEMS {path}: {len(instance)} items is below {schema['minItems']}")
    return True


def _v_max_items(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if isinstance(instance, list) and "maxItems" in schema and len(instance) > schema["maxItems"]:
        out.append(f"MAX_ITEMS {path}: {len(instance)} items is above {schema['maxItems']}")
    return True


def _v_items(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if isinstance(instance, list) and "items" in schema:
        for index, item in enumerate(instance):
            _validate_schema(schema["items"], item, _child(path, index), out)
    return True


def _v_unique_items(schema: dict, instance: object, path: str, out: list[str]) -> bool:
    if isinstance(instance, list) and schema.get("uniqueItems") is True:
        seen: list[str] = []
        for index, item in enumerate(instance):
            encoded = _fmt(item)
            if encoded in seen:
                out.append(f"UNIQUE_ITEMS {_child(path, index)}: duplicate item {encoded}")
            else:
                seen.append(encoded)
    return True


# The dispatch order is the refusal order the golden contract pins; the table
# above is the completeness authority, and every entry must have a validator.
_KEYWORD_ORDER = (
    "type", "required", "properties", "additionalProperties", "const", "enum",
    "pattern", "minimum", "maximum", "minLength", "maxLength", "minItems",
    "maxItems", "items", "uniqueItems",
)
_KEYWORD_VALIDATORS = {
    "$schema": _v_noop, "$id": _v_noop, "title": _v_noop,
    "description": _v_noop, "type": _v_type, "required": _v_required,
    "properties": _v_properties,
    "additionalProperties": _v_additional_properties, "const": _v_const,
    "enum": _v_enum, "pattern": _v_pattern, "minimum": _v_minimum,
    "maximum": _v_maximum, "minLength": _v_min_length,
    "maxLength": _v_max_length, "minItems": _v_min_items,
    "maxItems": _v_max_items, "items": _v_items,
    "uniqueItems": _v_unique_items,
}
_KEYWORD_RULES = {
    keyword: (_KEYWORD_RULES[keyword][0], _KEYWORD_VALIDATORS[keyword])
    for keyword in _KEYWORD_RULES
}
if set(_KEYWORD_RULES) != SUPPORTED_KEYWORDS or \
        set(_KEYWORD_VALIDATORS) != SUPPORTED_KEYWORDS or \
        any(keyword not in _KEYWORD_VALIDATORS for keyword in _KEYWORD_ORDER):
    raise RuntimeError("a supported keyword has no scan or instance validator")


def _validate_schema(schema: object, instance: object, path: str, out: list[str]) -> None:
    if not isinstance(schema, dict):
        return
    for keyword in _KEYWORD_ORDER:
        if keyword in schema and not _KEYWORD_VALIDATORS[keyword](schema, instance, path, out):
            return


def _check_release_song(doc: dict) -> list[str]:
    """Invariants that JSON Schema cannot express, named in docs/RELEASE_SONG.md."""
    out: list[str] = []
    release = doc.get("release")
    songs = doc.get("songs")
    if not isinstance(release, dict) or not isinstance(songs, list):
        return out

    release_id = release.get("release_id")
    seen_keys: set[tuple[object, object]] = set()
    for index, song in enumerate(songs):
        if not isinstance(song, dict):
            continue
        base = _child("$.songs", index)
        key = (song.get("release_id"), song.get("track_no"))
        if key in seen_keys:
            out.append(
                f"DUPLICATE_TRACK_KEY {base}: ({key[0]}, {key[1]}) appears more than once")
        seen_keys.add(key)

        if song.get("release_id") != release_id:
            out.append(
                f"RELEASE_ID_MISMATCH {base}.release_id: {_fmt(song.get('release_id'))} != "
                f"release.release_id {_fmt(release_id)}")

        audio = song.get("audio")
        if not isinstance(audio, dict):
            continue
        codec = audio.get("codec")
        ext = _AUDIO_EXT_BY_CODEC.get(codec)
        sha256 = audio.get("sha256")
        if isinstance(sha256, str):
            expected_asset = int(sha256[:8], 16)
            if audio.get("asset_id") != expected_asset:
                out.append(
                    f"AUDIO_ASSET_ID_MISMATCH {base}.audio.asset_id: {_fmt(audio.get('asset_id'))} "
                    f"!= first four digest bytes {expected_asset}")
            if ext is not None:
                expected_key = "audio/" + sha256 + "." + ext
                if audio.get("key") != expected_key:
                    out.append(
                        f"AUDIO_KEY_MISMATCH {base}.audio.key: {_fmt(audio.get('key'))} != {_fmt(expected_key)}")

        if codec == "NONE":
            bad = [name for name, value in (
                ("channels", audio.get("channels")),
                ("sample_rate_hz", audio.get("sample_rate_hz")),
                ("asset_id", audio.get("asset_id")),
            ) if value != 0]
            for name in ("sha256", "key", "bytes", "bits_per_sample"):
                if name in audio:
                    bad.append(name)
            if bad:
                out.append(
                    f"NONE_WITH_PARAMETERS {base}.audio: codec NONE forbids {', '.join(bad)}")
        elif codec in _AUDIO_BITS_BY_CODEC:
            missing_code = ("MP3_MISSING_PARAMETERS" if codec == "MP3"
                            else "AUDIO_MISSING_PARAMETERS")
            channels = audio.get("channels")
            if not (isinstance(channels, int) and not isinstance(channels, bool) and 1 <= channels <= 2):
                out.append(
                    f"{missing_code} {base}.audio.channels: {codec} requires 1 or 2 channels")
            rate = audio.get("sample_rate_hz")
            if not (_is_number(rate) and rate > 0):
                out.append(
                    f"{missing_code} {base}.audio.sample_rate_hz: {codec} requires a rate above 0")
            legal_bits = _AUDIO_BITS_BY_CODEC[codec]
            bits = audio.get("bits_per_sample")
            if bits is None:
                if codec != "MP3":
                    out.append(
                        f"AUDIO_MISSING_PARAMETERS {base}.audio.bits_per_sample: "
                        f"{codec} requires bits_per_sample")
            elif not (_is_integer(bits) and bits in legal_bits):
                out.append(
                    f"AUDIO_BITS_ILLEGAL {base}.audio.bits_per_sample: "
                    f"{codec} legal bit depths are "
                    f"{'/'.join(str(b) for b in legal_bits)}")

        credits = song.get("credits")
        if isinstance(credits, list):
            for credit_index, credit in enumerate(credits):
                if not isinstance(credit, dict):
                    continue
                credit_path = _child(_child(base, "credits"), credit_index)
                role = credit.get("role")
                if role == "USER" and "role_name" not in credit:
                    out.append(
                        f"USER_CREDIT_ROLE_NAME_REQUIRED {credit_path}.role_name: "
                        "USER credit requires a role_name")
                elif role in ("PRODUCER", "WRITER") and "role_name" in credit:
                    out.append(
                        f"CREDIT_ROLE_NAME_FORBIDDEN {credit_path}.role_name: "
                        f"{role} credit must not carry a role_name")

        custom = song.get("custom")
        if isinstance(custom, list):
            names: set[str] = set()
            for custom_index, row in enumerate(custom):
                if not isinstance(row, dict):
                    continue
                name = row.get("name")
                if name in names:
                    out.append(
                        f"DUPLICATE_CUSTOM_NAME {_child(_child(base, 'custom'), custom_index)}.name: "
                        f"custom name {_fmt(name)} repeats")
                if isinstance(name, str):
                    names.add(name)

    cover = release.get("cover")
    if isinstance(cover, dict) and isinstance(cover.get("art"), list):
        for art_index, art in enumerate(cover["art"]):
            if not isinstance(art, dict):
                continue
            width, height, declared = art.get("w"), art.get("h"), art.get("bytes")
            if _is_integer(width) and _is_integer(height) and _is_integer(declared):
                expected = 2 * width * height
                if declared != expected:
                    out.append(
                        f"ART_BYTES_MISMATCH {_child(_child('$.release.cover.art', art_index), 'bytes')}: "
                        f"{declared} != 2*{width}*{height} = {expected}")
    return out


def _pair_set(reference: object) -> set[tuple[object, object]] | None:
    """Canonical pairs from a kin-release-song/1 reference, or None when absent.

    Resolution is a host/reference operation: a standalone playlist or rights
    document is structurally valid without one, but a caller that supplies a
    reference refuses any pair the release/song authority does not contain.
    """
    if not isinstance(reference, dict) or reference.get("schema") != "kin-release-song/1":
        return None
    songs = reference.get("songs")
    if not isinstance(songs, list):
        return None
    return {(song.get("release_id"), song.get("track_no"))
            for song in songs if isinstance(song, dict)}


def _check_playlist(doc: dict, reference: object = None) -> list[str]:
    """kin-playlist/1 invariants: ordered pairs, bounds, resolution, revision."""
    out: list[str] = []
    playlist = doc.get("playlist")
    if not isinstance(playlist, dict):
        return out

    name = playlist.get("name")
    if isinstance(name, dict) and isinstance(name.get("canon"), str):
        if len(name["canon"].encode("utf-8")) > 16:
            out.append("PLAYLIST_NAME_TOO_LONG $.playlist.name.canon: "
                       "name must fit the LU01 16-byte limit")
    created = playlist.get("created_at_tick")
    updated = playlist.get("updated_at_tick")
    if _is_integer(created) and _is_integer(updated) and updated < created:
        out.append(f"PLAYLIST_TIME_MISMATCH $.playlist.updated_at_tick: {updated} < created {created}")

    entries = playlist.get("entries")
    if not isinstance(entries, list):
        return out
    if len(entries) > 64:
        out.append(f"PLAYLIST_OUT_OF_RANGE $.playlist.entries: {len(entries)} entries exceeds 64")
    known = _pair_set(reference)
    seen: set[tuple[object, object]] = set()
    for index, entry in enumerate(entries):
        if not isinstance(entry, dict):
            continue
        path = _child("$.playlist.entries", index)
        pair = (entry.get("release_id"), entry.get("track_no"))
        if pair in seen:
            out.append(f"PLAYLIST_DUPLICATE_ENTRY {path}: ({pair[0]}, {pair[1]}) repeats")
        seen.add(pair)
        if (_is_integer(pair[0]) and pair[0] > 4294967295) or \
                (_is_integer(pair[1]) and pair[1] > 65535):
            out.append(f"PLAYLIST_OUT_OF_RANGE {path}: pair is outside weaver u32/u16 bounds")
        if known is not None and pair not in known:
            out.append(f"PLAYLIST_UNRESOLVED_PAIR {path}: ({pair[0]}, {pair[1]}) "
                       "is absent from the canonical release/song reference")
    return out


def _check_work_rights(doc: dict, reference: object = None) -> list[str]:
    """kin-work-rights/1 invariants: registered identifier, shares, resolution."""
    out: list[str] = []
    work = doc.get("work")
    if not isinstance(work, dict):
        return out
    if not work.get("isrc") and not work.get("iswc"):
        out.append("WORK_IDENTIFIER_REQUIRED $.work: an ISRC or an ISWC is required")

    writers = work.get("writers")
    if isinstance(writers, list):
        shares = [row.get("percentage") for row in writers if isinstance(row, dict)]
        if all(_is_integer(share) for share in shares):
            if sum(shares) != 100:
                out.append(f"WORK_SHARE_SUM $.work.writers: {sum(shares)} != 100")
        seen: set[tuple[object, object]] = set()
        for index, writer in enumerate(writers):
            if not isinstance(writer, dict):
                continue
            key = (writer.get("pro"), writer.get("ipi"))
            if key in seen:
                out.append(f"WORK_DUPLICATE_WRITER {_child('$.work.writers', index)}: {_fmt(key)} repeats")
            seen.add(key)

    royalty = work.get("producer_royalty")
    if isinstance(royalty, dict) and royalty.get("kind") == "NONE" and royalty.get("percentage") != 0:
        out.append("WORK_ROYALTY_MISMATCH $.work.producer_royalty: NONE forbids a non-zero percentage")

    known = _pair_set(reference)
    if known is not None:
        pair = (work.get("release_id"), work.get("track_no"))
        if pair not in known:
            out.append("WORK_PAIR_UNRESOLVED $.work: "
                       f"({pair[0]}, {pair[1]}) is absent from the canonical release/song reference")
    return out


# The `$schema` keyword's VALUE selects the domain validator. `_check_release_song`
# is one row here rather than a special case in `validate`, so a new document
# kind joins the same dispatch discipline as a new schema keyword.
def _check_release_song_with_reference(doc: dict, reference: object = None) -> list[str]:
    return _check_release_song(doc)


_DOCUMENT_CHECKS = {
    "kin-release-song/1": _check_release_song_with_reference,
    "kin-playlist/1": _check_playlist,
    "kin-work-rights/1": _check_work_rights,
}


def validate(schema: object, instance: object, reference: object = None) -> list[str]:
    """Return every named refusal; an empty list means the document is canonical.

    `reference` is an optional kin-release-song/1 document used only to resolve
    pairs in sibling contracts; it never becomes part of the instance.
    """
    _scan_schema(schema, "$")
    refusals: list[str] = []
    _validate_schema(schema, instance, "$", refusals)
    if refusals or not isinstance(instance, dict):
        return refusals
    check = _DOCUMENT_CHECKS.get(instance.get("schema"),
                                 _check_release_song_with_reference)
    return check(instance, reference)


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print("usage: python3 src/validate.py <schema.json> <instance.json>", file=sys.stderr)
        return 2
    with open(argv[1], "r", encoding="utf-8") as handle:
        schema = json.load(handle)
    with open(argv[2], "r", encoding="utf-8") as handle:
        instance = json.load(handle)
    refusals = validate(schema, instance)
    if not refusals:
        print(f"OK {argv[2]}")
        return 0
    for refusal in refusals:
        print(f"REFUSAL {argv[2]}: {refusal}")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
