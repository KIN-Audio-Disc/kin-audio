#!/usr/bin/env python3
"""art_publish.py — publish release art as a content-addressed artefact.

WHY THIS EXISTS
---------------
Owner decision, 2026-11-09: **cover art is upload-first.** No runtime Discogs
fetch and no browser quantisation — artwork is authored and published as an
artefact, exactly the way audio already is. What was missing was the ADDRESS:
the pack carries the pixels (§13.2, CATALOG.md §7.5), the audio
manifest names `audio/<sha256>.mp3`, and nothing named an art file at all, so
the website could bind a cover but had nothing to bind it BY.

So this module emits one entry per release per SIZE, keyed by the digest of the
bytes themselves:

    art/<sha256>.rgb444        MEDALLION  176x176  61,952 B
    art/<sha256>.rgb444        TILE        52x52    5,408 B

and writes those bytes to `fixtures/art/<sha256>.rgb444`. The entry's shape is
the audio entry's shape (`audio_fetch.py cmd_manifest`), so a consumer reads the
manifest once and handles both sections with the same loop:
`{id, sha256, key, bytes, release, ...}` plus the fields art needs and a consumer
cannot invent — which release, which SIZE (`kind`/`kind_id`), and the geometry.

THE RULE THAT MAKES IT DEVICE-IDENTICAL
---------------------------------------
The published bytes ARE what a device receives. They are produced by
`picapack.art_payloads()` — imported, never reimplemented (the same "one
function" rule `content_asset_id` already follows) — which is the exact function
that writes the art section of the pack. No re-quantisation, no resize, no
dither: RGB444, undithered, at the pack's own two sizes, because dither is the
blit's single pass (CATALOG.md §13.3) and the TILE is not derived from the
MEDALLION (CATALOG.md §13.4).

A future KDP resource stream therefore sends exactly this entry:

    res_declare(kind=image, id=<release_id>, size=<bytes>)   gyrfalcon op 128
    res_chunk(<sha256>.rgb444 bytes, read from `key`)        gyrfalcon op 129
    res_commit(crc = crc32/device check of those bytes)      gyrfalcon op 130

It opens `key` on whichever medium serves it, sends `bytes` bytes, and a
device-side consumer can verify the result against `sha256`. Nothing on that
path hashes, quantises or decodes a cover: it is a file copy of exactly this
many bytes.

DETERMINISM AND PROVENANCE
--------------------------
The sha256 in an entry is computed from the bytes being published, never copied
from a database column (`release_cover.cover_sha256` is the cover MASTER hash —
a SOURCE, not an address for the pixels). If the master carries a declared art
digest (an optional `release_art(release_id, kind, sha256)` table; the shipped
schema has none), it is treated as an ASSERTION and checked against the bytes:
a mismatch is refused by name (`ART_DIGEST_MISMATCH`) rather than trusted.

The pipeline is integer-only and a pure function of the cover hash with no
clock, no RNG and no network (CATALOG.md §13.4), so the same master produces the
same files and therefore the same manifest bytes.

REFUSALS, BY NAME
-----------------
Art is never silently absent from the manifest. `pica/src/art.c` refuses a
missing entry (`PICA_ERR_MISSING`), a self-inconsistent descriptor
(`PICA_ERR_CRC`) and a cap smaller than the stored geometry
(`PICA_ERR_SMALL`); this module refuses the same three situations while
AUTHORING, with the same names and the release spelled out:

| code | when | what the website renders |
|---|---|---|
| `ART_MISSING` | the release has no `release_cover` row | no cover for that release: its text/monogram placeholder, and the release is named in the generator's refusal — never a blank medallion |
| `ART_MALFORMED` | the cover hash is not 64 lowercase hex | same placeholder; the refusal names the bad row |
| `ART_SIZE` | a payload is not `2*w*h` for its kind | same placeholder; a wrong-sized artefact would be drawn as garbage, so it is not published |
| `ART_DIGEST_MISMATCH` | a declared digest (or an existing file of the same name) disagrees with the bytes | same placeholder; the published file is not trusted |

A release that is legitimately artless must be named in `allow_missing`, so its
absence is a stated decision rather than an oversight.

Usage:
  # emit the section and write fixtures/art/<sha256>.rgb444 (what the manifest does)
  python3 tools/picauthor/art_publish.py --db master.db

  # from the committed review surface, no DB
  python3 tools/picauthor/art_publish.py --jsonl fixtures/catalog.seed.jsonl
"""

import argparse
import hashlib
import json
import os
import sqlite3
import sys

# The id derivation and the pixel pipeline live in ONE place each, so a
# manifest entry and a pack cannot disagree about what an address means.
from picauthor import content_asset_id, picapack  # noqa: E402  (same dir)

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ART_DIR = os.path.join(ROOT, "fixtures", "art")

# The key shape of the artefact. One key, two media (CATALOG.md §15.3):
# the eMMC path is "/" + key, the R2 object key is key itself.
KEY_PREFIX = "art/"
KEY_EXT = ".rgb444"
KEY_SHAPE = KEY_PREFIX + "<sha256>" + KEY_EXT

# The names in CATALOG.md §13.2's table. The wire IDS and the edges come from the
# packer (`picapack.ART_KINDS`) because those are the bytes; the names are the
# doc's, and a kind with no name here is a refusal rather than a blank string.
KIND_NAMES = {0: "MEDALLION", 1: "TILE"}

# Refusal codes. Deliberately the same situations `src/art.c` refuses at read
# time, because a manifest that hides one of them turns a device refusal into a
# blank square with no explanation.
ART_MISSING = "ART_MISSING"
ART_MALFORMED = "ART_MALFORMED"
ART_SIZE = "ART_SIZE"
ART_DIGEST_MISMATCH = "ART_DIGEST_MISMATCH"

HEX = set("0123456789abcdef")


class ArtRefusal(Exception):
    """A named refusal about a named release. Never raised bare."""

    def __init__(self, code, release_id, release, reason):
        self.code = code
        self.release_id = release_id
        self.release = release
        self.reason = reason
        super().__init__(self.describe())

    def describe(self):
        who = ("release %s" % (self.release_id,)
               if self.release_id is not None else "the master")
        if self.release:
            who += " %r" % (self.release,)
        return "%s on %s: %s" % (self.code, who, self.reason)


def kind_name(kind):
    """MEDALLION / TILE for a wire kind id; a refusal for anything else.

    A new kind in `picapack.ART_KINDS` with no name here must fail loudly: an
    entry whose `kind` is blank cannot be consumed, and inventing a name for a
    size the docs do not describe would be worse.
    """
    try:
        return KIND_NAMES[int(kind)]
    except (KeyError, TypeError, ValueError):
        raise ArtRefusal(
            ART_MALFORMED, None, None,
            "art kind %r has no name (CATALOG.md §13.2 names %r)"
            % (kind, sorted(KIND_NAMES)),
        )


def check_cover_hash(sha, release_id, release):
    """A cover master hash must be 64 lowercase hex, like every other address.

    `picapack.cover_palette` already refuses a non-hex hash, but it cannot say
    WHICH release carried it — this does, and it refuses the case the packer
    tolerates (uppercase hex would produce a correct picture under a different
    spelling of the same source, i.e. two manifests for one master).
    """
    text = sha if isinstance(sha, str) else None
    if text is None or len(text) != 64 or any(c not in HEX for c in text):
        raise ArtRefusal(
            ART_MALFORMED, release_id, release,
            "cover hash %r is not 64 lowercase hex digits" % (sha,),
        )
    return text


def entry_for(release_id, release, kind, edge, payload, cover_sha256):
    """One manifest entry, addressed by the digest OF THE BYTES.

    Shape-first: `id`, `sha256`, `key`, `bytes`, `release` are the fields the
    audio entries carry, so one loop reads both sections. `kind`/`kind_id`,
    `w`/`h`, `fmt`/`fmt_name` are the wire descriptor's own values
    (CATALOG.md §7.5) — a consumer that stores art or streams it to a device
    needs them and can invent none of them. `release_id` is the key
    `pica_release_art_at()` takes; `source_sha256` is the cover MASTER the
    pixels were derived from, which is provenance and NOT the address.
    """
    if len(payload) != 2 * edge * edge:
        raise ArtRefusal(
            ART_SIZE, release_id, release,
            "%s payload is %d B, want 2*%d*%d = %d B (CATALOG.md §7.5)"
            % (kind_name(kind), len(payload), edge, edge, 2 * edge * edge),
        )
    pk = picapack()
    sha = hashlib.sha256(payload).hexdigest()
    return {
        "id": content_asset_id(sha),
        "sha256": sha,
        "key": KEY_PREFIX + sha + KEY_EXT,
        "bytes": len(payload),
        "release": release,
        "release_id": release_id,
        "kind": kind_name(kind),
        "kind_id": int(kind),
        "w": edge,
        "h": edge,
        "fmt": pk.ART_FMT_RGB444,
        "fmt_name": "RGB444",
        "source_sha256": cover_sha256,
        "resolved_via": "picapack cover_source: vendored JPEG decoded to RGB rows",
    }


def _declared_for(declared, release_id, kind):
    """The master's own claim about one artefact's digest, or None."""
    if not declared:
        return None
    return declared.get((int(release_id), int(kind)))


def _kind_id(value):
    """A `kind` column as a wire id: an int, or the doc's name."""
    if isinstance(value, str):
        rev = {name: k for k, name in KIND_NAMES.items()}
        if value not in rev:
            raise ArtRefusal(
                ART_MALFORMED, None, None,
                "release_art.kind %r is not one of %r"
                % (value, sorted(rev)),
            )
        return rev[value]
    return int(value)


def declared_art_digests(conn):
    """{(release_id, kind_id): sha256} from an OPTIONAL `release_art` table.

    The shipped schema has no art digest: `release_cover.cover_sha256` names the
    cover MASTER, which is a source and not the address of the pixels. A future
    migration that adds one must land in this shape, and then this function
    holds it to the bytes — the entry's `sha256` is always computed from the
    artefact, and a column is only ever an ASSERTION to check. A table that
    exists with the wrong columns is refused rather than ignored: a declaration
    this tool cannot read is not the same as no declaration.
    """
    has = conn.execute(
        "SELECT name FROM sqlite_master WHERE type = 'table'"
        " AND name = 'release_art'"
    ).fetchone()
    if has is None:
        return {}
    cols = {r[1] for r in conn.execute("PRAGMA table_info(release_art)")}
    if not {"release_id", "kind", "sha256"} <= cols:
        raise ArtRefusal(
            ART_MALFORMED, None, None,
            "table release_art exists but lacks release_id/kind/sha256"
            " (found %r); a declared art digest this tool cannot read is"
            " refused, not ignored" % (sorted(cols),),
        )
    out = {}
    for row in conn.execute(
        "SELECT release_id, kind, sha256 FROM release_art"
        " WHERE sha256 IS NOT NULL"
    ):
        out[(int(row[0]), _kind_id(row[1]))] = str(row[2])
    return out


def build_pairs(releases, declared=None, allow_missing=(), payload_source=None):
    """[(entry, payload)] for every release, ordered release_id then kind.

    `releases` yields {release_id, release, cover_sha256} — a release with no
    cover row is REFUSED by name (or skipped when it is listed in
    `allow_missing`, so an artless release is a stated decision). The order is
    the wire's own (CATALOG.md §7.5: release_id ascending, MEDALLION then
    TILE), so the section reads like the pack and two runs agree byte for byte.
    """
    pk = picapack()
    src = payload_source or (lambda sha: pk.art_payloads(sha))
    allow = {int(x) for x in allow_missing}
    pairs = []
    for rel in sorted(releases, key=lambda r: int(r["release_id"])):
        rid = int(rel["release_id"])
        title = rel.get("release") or rel.get("title") or ""
        sha = rel.get("cover_sha256")
        if not sha:
            if rid in allow:
                continue
            raise ArtRefusal(
                ART_MISSING, rid, title,
                "no release_cover row, so there is no art to address; add one,"
                " or name this release in allow_missing if it is deliberately"
                " artless (the website then renders its text placeholder, not a"
                " blank medallion)",
            )
        check_cover_hash(sha, rid, title)
        payloads = src(sha)
        kinds = [int(k) for k, _edge in pk.ART_KINDS]
        got = [int(k) for k, _edge, _p in payloads]
        if got != kinds:
            raise ArtRefusal(
                ART_MALFORMED, rid, title,
                "artefact kinds %r, want %r (one entry per size, CATALOG.md §13.2)"
                % (got, kinds),
            )
        for kind, edge, payload in payloads:
            entry = entry_for(rid, title, kind, edge, payload, sha)
            claim = _declared_for(declared, rid, kind)
            if claim is not None and claim != entry["sha256"]:
                raise ArtRefusal(
                    ART_DIGEST_MISMATCH, rid, title,
                    "the master declares %s sha256 %s but the %s bytes hash to %s;"
                    " the digest is taken from the bytes, and the declared value"
                    " is refused rather than copied"
                    % (kind_name(kind), claim, kind_name(kind), entry["sha256"]),
                )
            pairs.append((entry, payload))
    return pairs


def publish(pairs, out_dir=ART_DIR):
    """Write `<out_dir>/<sha256>.rgb444` for every pair; return the paths.

    Content-addressed, so the name IS the check: what is written is re-read and
    re-hashed, and an existing file under the same name must already hold these
    bytes — a file whose content changed under a fixed name would make every
    consumer's cached address a lie.
    """
    os.makedirs(out_dir, exist_ok=True)
    written = []
    for entry, payload in pairs:
        path = os.path.join(out_dir, entry["sha256"] + KEY_EXT)
        if os.path.exists(path):
            with open(path, "rb") as fh:
                have = fh.read()
            if have != payload:
                raise ArtRefusal(
                    ART_DIGEST_MISMATCH, entry["release_id"], entry["release"],
                    "%s already holds %d B that do NOT hash to its own name"
                    % (path, len(have)),
                )
            written.append(path)
            continue
        tmp = path + ".part"
        with open(tmp, "wb") as fh:
            fh.write(payload)
        os.replace(tmp, path)
        with open(path, "rb") as fh:
            got = hashlib.sha256(fh.read()).hexdigest()
        if got != entry["sha256"]:
            raise ArtRefusal(
                ART_DIGEST_MISMATCH, entry["release_id"], entry["release"],
                "%s hashes to %s after writing, want %s"
                % (path, got, entry["sha256"]),
            )
        written.append(path)
    return written


def manifest_section(releases, out_dir=ART_DIR, write=True, declared=None,
                     allow_missing=(), payload_source=None):
    """The manifest's `art` array; writes the artefacts when `write` is true."""
    pairs = build_pairs(releases, declared=declared,
                        allow_missing=allow_missing,
                        payload_source=payload_source)
    if write:
        publish(pairs, out_dir)
    return [entry for entry, _payload in pairs]


def releases_from_db(conn):
    """[{release_id, release, cover_sha256}] for EVERY release, cover or not.

    A LEFT JOIN, deliberately: an inner join would make an uncovered release
    invisible here, and "invisible" is exactly how it becomes a blank medallion
    at the other end.
    """
    rows = conn.execute(
        """
        SELECT rel.id            AS release_id,
               rel.title         AS release,
               rc.cover_sha256   AS cover_sha256
          FROM release rel
          LEFT JOIN release_cover rc ON rc.release_id = rel.id
         ORDER BY rel.id
        """
    ).fetchall()
    return [{"release_id": int(r["release_id"]),
             "release": r["release"],
             "cover_sha256": r["cover_sha256"]} for r in rows]


def releases_from_jsonl(path):
    """The same view from the committed review surface (no DB required)."""
    titles, covers = {}, {}
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            table = obj.get("table")
            if table == "release":
                titles[int(obj["row"]["id"])] = obj["row"].get("title") or ""
            elif table == "release_cover":
                covers[int(obj["row"]["release_id"])] = obj["row"]["cover_sha256"]
    return [{"release_id": rid, "release": titles[rid],
             "cover_sha256": covers.get(rid)} for rid in sorted(titles)]


def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--db", help="master SQLite store")
    src.add_argument("--jsonl", help="a picauthor JSONL export")
    ap.add_argument("--out-dir", default=ART_DIR,
                    help="where the artefacts are written (default: %(default)s)")
    ap.add_argument("--no-write", action="store_true",
                    help="emit the section without writing artefacts")
    ap.add_argument("--allow-missing-art", default="",
                    help="comma-separated release ids that are deliberately artless")
    ap.add_argument("--json", action="store_true", help="print the section as JSON")
    args = ap.parse_args(argv)

    allow = [x for x in args.allow_missing_art.replace(",", " ").split() if x]
    try:
        if args.db:
            conn = sqlite3.connect(args.db)
            conn.row_factory = sqlite3.Row
            try:
                releases = releases_from_db(conn)
                declared = declared_art_digests(conn)
            finally:
                conn.close()
        else:
            releases, declared = releases_from_jsonl(args.jsonl), {}
        section = manifest_section(releases, out_dir=args.out_dir,
                                   write=not args.no_write,
                                   declared=declared, allow_missing=allow)
    except ArtRefusal as bad:
        print("art_publish: %s" % bad.describe(), file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(section, indent=2, ensure_ascii=False))
        return 0
    total = sum(e["bytes"] for e in section)
    per_kind = {}
    for e in section:
        per_kind[e["kind"]] = per_kind.get(e["kind"], 0) + e["bytes"]
    for e in section:
        print("  %-9s release %-3d %-28s %s %6d B  %s"
              % (e["kind"], e["release_id"], e["release"][:28],
                 e["sha256"][:12], e["bytes"], e["key"]))
    print("art_publish: %d artefact(s) over %d release(s), %d B (%s) -> %s"
          % (len(section), len({e["release_id"] for e in section}), total,
             ", ".join("%s %d" % (k, v) for k, v in sorted(per_kind.items())),
             "(not written)" if args.no_write else args.out_dir))
    return 0


if __name__ == "__main__":
    sys.exit(main())
