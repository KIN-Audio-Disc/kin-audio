#!/usr/bin/env python3
"""picauthor — SQLite master-catalog authoring path for pica.

The packer (tools/picapack/picapack.py) stays the single byte-authority:
this tool keeps the *master* in a SQLite DB, reviews it as JSONL, and packs
through picapack.pack_master — the DB is a convenience, never a second
format. `pack` from the DB and `pack` from the JSONL export are byte
identical (proved in --selftest).

Subcommands: migrate | seed | seed-all | export | import | pack | check.
See README.md in this directory for the command table.

Fixture-first: `seed` runs from the recorded Discogs fixture with NO
network by default. Only --online fetches from api.discogs.com.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import re
import sqlite3
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
PICA_ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
MIGRATIONS_DIR = os.path.join(HERE, "migrations")
PICAPACK_PATH = os.path.normpath(
    os.path.join(HERE, "..", "picapack", "picapack.py")
)
DEFAULT_FIXTURE = os.path.join(
    PICA_ROOT, "fixtures", "discogs", "kind-of-blue.json"
)
SEED_DIR = os.path.join(PICA_ROOT, "fixtures", "discogs")
SEED_GLOB = "seed-*.json"

FORMAT_VERSION = 2
DEFAULT_ROLES = ["PRODUCER", "WRITER"]

# The curated device catalog: slug -> Discogs release id + the expected
# artist/title the online fetch verifies before recording the fixture
# (CATALOG.md §12 records how to extend this list). Sorted by slug so
# every seed-all run meets rows in the same order (deterministic ids).
SEED_CATALOG = [
    {"slug": "a-love-supreme", "release_id": 857505,
     "artist": "John Coltrane", "title": "A Love Supreme"},
    {"slug": "abbey-road", "release_id": 2125793,
     "artist": "The Beatles", "title": "Abbey Road"},
    {"slug": "bitches-brew", "release_id": 37006,
     "artist": "Miles Davis", "title": "Bitches Brew"},
    {"slug": "blue-train", "release_id": 5193282,
     "artist": "John Coltrane", "title": "Blue Train"},
    {"slug": "dark-side-of-the-moon", "release_id": 9287809,
     "artist": "Pink Floyd", "title": "The Dark Side Of The Moon"},
    {"slug": "dummy", "release_id": 581216,
     "artist": "Portishead", "title": "Dummy"},
    {"slug": "giant-steps", "release_id": 2155244,
     "artist": "John Coltrane", "title": "Giant Steps"},
    {"slug": "illmatic", "release_id": 9302565,
     "artist": "Nas", "title": "Illmatic"},
    {"slug": "innervisions", "release_id": 223419,
     "artist": "Stevie Wonder", "title": "Innervisions"},
    {"slug": "kind-of-blue", "release_id": 2825456,
     "artist": "Miles Davis", "title": "Kind Of Blue"},
    {"slug": "london-calling", "release_id": 470912,
     "artist": "The Clash", "title": "London Calling"},
    {"slug": "mezzanine", "release_id": 8756893,
     "artist": "Massive Attack", "title": "Mezzanine"},
    {"slug": "ok-computer", "release_id": 83182,
     "artist": "Radiohead", "title": "OK Computer"},
    {"slug": "pet-sounds", "release_id": 1354479,
     "artist": "The Beach Boys", "title": "Pet Sounds"},
    {"slug": "remain-in-light", "release_id": 116491,
     "artist": "Talking Heads", "title": "Remain In Light"},
    {"slug": "rumours", "release_id": 526351,
     "artist": "Fleetwood Mac", "title": "Rumours"},
    {"slug": "songs-in-the-key-of-life", "release_id": 2512349,
     "artist": "Stevie Wonder", "title": "Songs In The Key Of Life"},
    {"slug": "the-low-end-theory", "release_id": 87291,
     "artist": "A Tribe Called Quest", "title": "The Low End Theory"},
    {"slug": "vespertine", "release_id": 903450,
     "artist": "Bj\u00f6rk", "title": "Vespertine"},
    {"slug": "whats-going-on", "release_id": 1559040,
     "artist": "Marvin Gaye", "title": "What's Going On"},
]

POLITE_DELAY_S = 2.0  # between Discogs requests (limit is 60/min auth)

# Tracklist entries that are not audio and are never seeded. Discogs marks
# structural rows with type_ (heading/index vs track) and non-audio data
# sessions via position; both are skipped deterministically (SEEDING.md).
NON_AUDIO_POSITIONS = frozenset(
    ["data", "video", "cd-rom", "rom", "multimedia"]
)

# ---- audio descriptor (CATALOG.md §7.6, §14.6) ----
#
# The wire frame carries codec u8, channels u8 and sample_rate u32 per
# record; the core carries only `audio_asset`, so these three values have no
# home without a column of their own (migrations/0003_audio.sql). The
# seeder DERIVES them from the recorded fixture and stores them, which is
# what stops the packer's documented default from being load-bearing:
#
#   codec   MP3  -- the fixture set's encoder descriptor (the audio stand-in
#                    records 44.1 kHz x 2 ch x 2 B/s of decoded PCM) and the
#                    only codec the device decodes (minimp3)
#   rate    44100 -- BARE Hz, from that same stand-in byte count
#   ch      1 or the fixture's own `formats[].descriptions` (see
#                    fixture_audio_channels)
#
# These are VALUES in the master, not constants on the wire: a recording may
# state NONE, and a hand-written master may state nothing at all (NULL).
AUDIO_CODEC_VALUES = ("MP3", "NONE")
FIXTURE_AUDIO_CODEC = "MP3"
FIXTURE_AUDIO_SAMPLE_RATE = 44100  # bare Hz, never kHz
FIXTURE_AUDIO_CHANNELS = 2         # stereo unless the pressing says Mono
FIXTURE_PCM_BYTES_PER_SAMPLE = 2   # 16-bit decoded PCM

# Export/import order (dependencies first on import) and per-table PK order.
TABLE_ORDER = [
    "artist",
    "work",
    "asset",
    "tag",
    "recording",
    "work_right",
    "recording_credit",
    "recording_featuring",
    "release",
    "release_track",
    "release_cover",
    "recording_tag",
]
TABLE_PK_ORDER = {
    "artist": "id",
    "work": "id",
    "asset": "sha256",
    "tag": "name",
    "recording": "id",
    "work_right": "work_id, writer",
    "recording_credit": "recording_id, role, name",
    "recording_featuring": "recording_id, pos",
    "release": "id",
    "release_track": "id",
    "release_cover": "release_id",
    "recording_tag": "recording_id, tag",
}


class AuthorError(Exception):
    pass


# --------------------------------------------------------------------------
# picapack bridge (lazy: no import-time coupling in either direction)
# --------------------------------------------------------------------------

_picapack_mod = None


def picapack():
    """Load tools/picapack/picapack.py as a module (cached)."""
    global _picapack_mod
    if _picapack_mod is None:
        spec = importlib.util.spec_from_file_location(
            "picapack_tool", PICAPACK_PATH
        )
        mod = importlib.util.module_from_spec(spec)
        sys.modules["picapack_tool"] = mod
        spec.loader.exec_module(mod)
        _picapack_mod = mod
    return _picapack_mod


# --------------------------------------------------------------------------
# DB plumbing
# --------------------------------------------------------------------------

def connect(db_path):
    conn = sqlite3.connect(db_path)
    conn.row_factory = sqlite3.Row
    return conn


def list_migrations():
    files = sorted(
        f for f in os.listdir(MIGRATIONS_DIR) if f.endswith(".sql")
    )
    if not files:
        raise AuthorError("no migrations found in %s" % MIGRATIONS_DIR)
    return files


def migrate(conn):
    """Apply pending forward-only migrations. Returns [applied versions]."""
    has = conn.execute(
        "SELECT name FROM sqlite_master"
        " WHERE type = 'table' AND name = 'schema_migrations'"
    ).fetchone()
    applied = set()
    if has is not None:
        applied = {
            r["version"]
            for r in conn.execute("SELECT version FROM schema_migrations")
        }
    newly = []
    for fname in list_migrations():
        version = fname
        if version in applied:
            continue
        with open(os.path.join(MIGRATIONS_DIR, fname),
                  "r", encoding="utf-8") as fh:
            sql = fh.read()
        with conn:  # one transaction per migration file
            conn.executescript(sql)
            conn.execute(
                "INSERT INTO schema_migrations (version) VALUES (?)",
                (version,),
            )
        newly.append(version)
    return newly


def tables(conn):
    rows = conn.execute(
        "SELECT name FROM sqlite_master WHERE type = 'table'"
        " AND name NOT LIKE 'sqlite_%' ORDER BY name"
    ).fetchall()
    return [r["name"] for r in rows]


# --------------------------------------------------------------------------
# Discogs seed (fixture by default; --online fetches)
# --------------------------------------------------------------------------

def discogs_token():
    """The operator token, environment-only. Never written to any file."""
    tok = os.environ.get("DISCOGS_TOKEN", "")
    if not tok:
        raise AuthorError(
            "seed --online needs DISCOGS_TOKEN in the environment"
            " (never in a file; see CATALOG.md §12.4)"
        )
    return tok


def fetch_discogs_raw(release_id, token):
    """GET one release, returning the VERBATIM response bytes (what gets
    recorded as fixtures/discogs/seed-<slug>.json). Called ONLY for --online
    runs. A 429 raises immediately: a stop, never a retry storm."""
    import urllib.error
    url = "https://api.discogs.com/releases/%d" % (release_id,)
    req = urllib.request.Request(
        url,
        headers={
            "User-Agent": "pica-picauthor/1 (fixture-seeder)",
            "Authorization": "Discogs token=" + token,
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as resp:
            return resp.read()
    except urllib.error.HTTPError as ex:
        if ex.code == 429:
            raise AuthorError(
                "Discogs rate limit (429): STOPPING, no retry"
            )
        raise AuthorError(
            "Discogs fetch failed: HTTP %s for release %d"
            % (ex.code, release_id)
        )


def fetch_discogs(release_id):
    """Live fetch (parsed). Called ONLY when the user passes --online."""
    return json.loads(
        fetch_discogs_raw(release_id, discogs_token()).decode("utf-8")
    )


# --------------------------------------------------------------------------
# Discogs -> master mapping rules (CATALOG.md §12.5 is the operator copy)
# --------------------------------------------------------------------------

def is_writer_role(role):
    """extraartists roles that make the person a work writer."""
    r = str(role or "").lower()
    return ("writ" in r or "words by" in r
            or "compos" in r or "lyric" in r)


def is_producer_role(role):
    """extraartists roles that make the person a PRODUCER credit. The full
    word 'producer' is required: bare 'produc' also matches '[Reissue
    Production]' coordinators, who are not producers."""
    return "producer" in str(role or "").lower()


def is_featuring_role(role):
    """extraartists roles that bill AFTER the primary artist (ARTIST
    frames, never CREDIT frames). Checked only when the role is neither
    writer nor producer."""
    return "feat" in str(role or "").lower()


def audio_tracks(data):
    """The tracklist entries that are audio. Structural rows (type_ is
    heading/index, e.g. a bonus-EP section header) and non-audio data
    sessions (position Data/Video/...) are skipped, deterministically."""
    out = []
    for tr in data.get("tracklist", []):
        if str(tr.get("type_", "track")).lower() != "track":
            continue
        if (str(tr.get("position") or "").strip().lower()
                in NON_AUDIO_POSITIONS):
            continue
        out.append(tr)
    return out


def extract_upc(data):
    """UPC for the release: a typed UPC identifier verbatim, else a
    Barcode identifier whose digits are 12/13 long. None where absent."""
    idents = data.get("identifiers", [])
    for ident in idents:
        if str(ident.get("type", "")).upper() == "UPC":
            return str(ident.get("value"))
    for ident in idents:
        if str(ident.get("type", "")).upper() == "BARCODE":
            digits = re.sub(r"\D", "", str(ident.get("value") or ""))
            if len(digits) in (12, 13):
                return digits
    return None


def primary_image_uri(data):
    """The release's primary image URI (recorded verbatim in the fixture;
    the cover stand-in asset is keyed on it)."""
    imgs = data.get("images", []) or []
    for im in imgs:
        if str(im.get("type", "")).lower() == "primary" and im.get("uri"):
            return im["uri"]
    for im in imgs:
        if im.get("uri"):
            return im["uri"]
    return None


def fixture_cover_sha256(uri):
    """Stand-in content key for a cover with no vendored JPEG.

    Keyed on the recorded image URI (the fixture-hash convention). Used
    only where fixtures/cover/<slug>.jpg does not exist: the shipped
    ten have real vendored bytes and never take this path (see
    vendored_cover)."""
    return hashlib.sha256(
        ("pica-fixture-cover:" + uri).encode("utf-8")
    ).hexdigest()


def vendored_cover(slug):
    """(sha256, bytes, path) for a vendored cover, or None if absent.

    The hash is the sha256 of the JPEG bytes themselves, exactly as
    picapack.cover_source keys them: release_cover.cover_sha256 names
    real bytes, not a URI."""
    path = os.path.join(PICA_ROOT, "fixtures", "cover", slug + ".jpg")
    if not os.path.isfile(path):
        return None
    with open(path, "rb") as fh:
        data = fh.read()
    return (hashlib.sha256(data).hexdigest(), len(data),
            "fixtures/cover/%s.jpg" % slug)


def split_shares(n):
    """Split 100 over n writers as evenly as possible (deterministic:
    every share is floor or ceil; the alphabetically-first writers take
    the +1s). The old equal-split rule refused any n not dividing 100."""
    base, rem = divmod(100, n)
    return [base + 1 if i < rem else base for i in range(n)]


def ordered_unique(names):
    seen = set()
    out = []
    for name in names:
        name = str(name or "").strip()
        if name and name not in seen:
            seen.add(name)
            out.append(name)
    return out


def parse_duration(text):
    """'m:ss' -> seconds. Raises AuthorError on garbage."""
    try:
        parts = str(text).strip().split(":")
        if len(parts) == 2:
            return int(parts[0]) * 60 + int(parts[1])
        return int(parts[0])
    except (ValueError, IndexError):
        raise AuthorError("bad Discogs duration %r" % (text,))


def fixture_audio_channels(data):
    """The channel count the recorded fixture states for its audio.

    Discogs marks a MONO pressing POSITIVELY — `formats[].descriptions`
    contains "Mono" — and it does so for four of the twenty recorded
    pressings (A Love Supreme, Blue Train, Giant Steps, Pet Sounds), which
    hold 28 of the 213 records. Eight more state "Stereo" outright, and the
    remaining eight (six CDs, two LPs) carry no token at all.

    So the rule is the recorded one, not a default: Mono -> 1, otherwise 2.
    A CD is Red Book 16-bit/44.1 kHz stereo by definition, and a Discogs
    release that is mono says so; the marking, never its absence, is what
    this set records. A fixture that stated BOTH would mean two things at
    once and is refused rather than resolved by precedence.

    This is the ONLY place the channel count is decided; the seeder writes
    its result into recording.audio_channels and nothing re-derives it.
    """
    mono = stereo = False
    for fmt in data.get("formats", []) or []:
        for desc in fmt.get("descriptions", []) or []:
            token = str(desc).strip().lower()
            mono = mono or token == "mono"
            stereo = stereo or token == "stereo"
    if mono and stereo:
        raise AuthorError(
            "release %r states both Mono and Stereo in "
            "formats[].descriptions; the channel count would mean two "
            "things at once" % (data.get("id"),)
        )
    return 1 if mono else FIXTURE_AUDIO_CHANNELS


def content_asset_id(sha256_hex):
    """The u32 asset id for a content hash: its FIRST FOUR bytes, big-endian.

    CATALOG §6 calls `audio_asset` a "content-addressed id" and reserves 0 for
    "none", but nothing said how the id is derived — which is why every frame
    carried 0 while the store held a hash. The rule, now stated once:

        asset_id = int(sha256[0:8], 16); 0 is NOT ALLOWED (a hash beginning 00 00
        00 00 cannot name its asset, and the packer refuses it rather than
        emitting "none" and pretending the bytes do not exist)

    The full hash stays in the master (and in the asset manifest), so the id is a
    lookup key for a host — the same key on eMMC and on R2 — never a substitute
    for the digest.
    """
    digest = str(sha256_hex or "")
    if len(digest) != 64:
        raise AuthorError("asset id needs a full sha256, got %r" % (digest or None))
    value = int(digest[:8], 16)
    if value == 0:
        raise AuthorError(
            "sha256 %s begins 00000000: it cannot carry a non-zero asset id, and "
            "0 means 'no audio'. Re-encode or choose different bytes." % digest
        )
    return value


def fixture_audio_sha256(isrc):
    """Deterministic stand-in content hash for fixture audio.

    Keyed on the recording's ISRC, the one per-track identifier a fixture
    records. Fixture audio is a 0-byte stand-in: replaced, with bytes and a
    path, when real masters are vendored (CATALOG.md §12.5) — the same
    convention as fixture covers."""
    return hashlib.sha256(
        ("pica-fixture-audio:" + isrc).encode("utf-8")
    ).hexdigest()


def get_or_create_artist(conn, name):
    row = conn.execute(
        "SELECT id FROM artist WHERE name = ?", (name,)
    ).fetchone()
    if row is not None:
        return row["id"]
    cur = conn.execute("INSERT INTO artist (name) VALUES (?)", (name,))
    return cur.lastrowid


def gc_recording(conn, recording_id):
    """Delete a recording (and its credits/tags/featurings, plus its work
    and rights when nothing else references the work) once no
    release_track row points at it. Keeps re-seeds from orphaning rows."""
    row = conn.execute(
        "SELECT COUNT(*) AS n FROM release_track WHERE recording_id = ?",
        (recording_id,),
    ).fetchone()
    if row["n"]:
        return
    work_row = conn.execute(
        "SELECT work_id FROM recording WHERE id = ?",
        (recording_id,),
    ).fetchone()
    work_id = work_row["work_id"] if work_row else None
    conn.execute(
        "DELETE FROM recording_credit WHERE recording_id = ?",
        (recording_id,),
    )
    conn.execute(
        "DELETE FROM recording_tag WHERE recording_id = ?",
        (recording_id,),
    )
    conn.execute(
        "DELETE FROM recording_featuring WHERE recording_id = ?",
        (recording_id,),
    )
    conn.execute("DELETE FROM recording WHERE id = ?", (recording_id,))
    if work_id is not None:
        still = conn.execute(
            "SELECT COUNT(*) AS n FROM recording WHERE work_id = ?",
            (work_id,),
        ).fetchone()
        if not still["n"]:
            conn.execute(
                "DELETE FROM work_right WHERE work_id = ?", (work_id,))
            conn.execute("DELETE FROM work WHERE id = ?", (work_id,))


def seed_release(conn, data, cover_slug=None):
    """Upsert one Discogs release payload. Idempotent: re-running reuses
    the same release/recording/work ids (recordings are matched on ISRC
    where present, else on this release's track position), so a reseed
    writes byte-identical JSONL. Keyed on discogs_release_id / isrc /
    iswc / tag name / asset sha256. Returns the release id."""
    discogs_id = data.get("id")
    if discogs_id is None:
        raise AuthorError("Discogs payload has no release id")
    labels = data.get("labels", [])
    label = labels[0].get("name") if labels else None
    upc = extract_upc(data)
    y = m = d = None
    released = str(data.get("released") or "")
    try:
        y, m, d = [int(x) for x in released.split("-")]
    except ValueError:
        y = data.get("year")
        m = d = None

    release_writers = ordered_unique(
        x.get("name", "") for x in data.get("extraartists", [])
        if is_writer_role(x.get("role"))
    )
    release_producers = ordered_unique(
        x.get("name", "") for x in data.get("extraartists", [])
        if is_producer_role(x.get("role"))
    )

    # The per-release audio descriptor, decided ONCE from the fixture and
    # written onto every recording of this release (CATALOG.md §14.6). The
    # channel count is the fixture's own; the codec and rate are the fixture
    # set's encoder descriptor. Nothing downstream re-derives them, so it is
    # the master — not the packer's default — that states these values.
    audio_codec = FIXTURE_AUDIO_CODEC
    audio_sample_rate = FIXTURE_AUDIO_SAMPLE_RATE
    audio_channels = fixture_audio_channels(data)

    with conn:
        row = conn.execute(
            "SELECT id FROM release WHERE discogs_release_id = ?",
            (discogs_id,),
        ).fetchone()
        if row is None:
            cur = conn.execute(
                "INSERT INTO release (title, upc, discogs_release_id,"
                " label, y, m, d) VALUES (?, ?, ?, ?, ?, ?, ?)",
                (data.get("title", ""), upc, discogs_id,
                 label, y, m, d),
            )
            release_id = cur.lastrowid
        else:
            release_id = row["id"]
            conn.execute(
                "UPDATE release SET title=?, upc=?, label=?, y=?, m=?, d=?"
                " WHERE id = ?",
                (data.get("title", ""), upc, label, y, m, d, release_id),
            )

        # Controlled vocabulary rows the fixture needs (INSERT OR IGNORE:
        # the vocabulary stays the gate — recording_tag must name a row).
        for bucket in ("genres", "styles"):
            for raw in data.get(bucket, []):
                tag = str(raw).strip().lower()
                if tag:
                    conn.execute(
                        "INSERT OR IGNORE INTO tag (name) VALUES (?)",
                        (tag,),
                    )

        uri = primary_image_uri(data)
        if uri is not None:
            slug = cover_slug or ("discogs-%d" % discogs_id)
            vendored = vendored_cover(slug)
            if vendored is not None:
                sha, nbytes, asset_path = vendored
            else:
                sha = fixture_cover_sha256(uri)
                nbytes, asset_path = 0, "fixture/cover/%s.jpg" % slug
            conn.execute(
                "INSERT OR IGNORE INTO asset (sha256, path, bytes)"
                " VALUES (?, ?, ?)",
                (sha, asset_path, nbytes),
            )
            conn.execute(
                "INSERT OR REPLACE INTO release_cover"
                " (release_id, cover_sha256) VALUES (?, ?)",
                (release_id, sha),
            )

        old_tracks = {}
        for r in conn.execute(
                "SELECT id, recording_id, track_no FROM release_track"
                " WHERE release_id = ?", (release_id,)):
            old_tracks[r["track_no"]] = (r["id"], r["recording_id"])
        seen_track_nos = set()

        tracks = audio_tracks(data)
        for i, tr in enumerate(tracks, start=1):
            isrc = iswc = None
            for ident in tr.get("identifiers", []):
                kind = str(ident.get("type", "")).upper()
                if kind == "ISRC":
                    isrc = str(ident.get("value"))
                elif kind == "ISWC":
                    iswc = str(ident.get("value"))
            artists = [a.get("name", "") for a in tr.get("artists", [])]
            main_artist = artists[0] if artists else (
                data["artists"][0]["name"] if data.get("artists") else ""
            )
            artist_id = get_or_create_artist(conn, main_artist)

            writers = ordered_unique(
                [x.get("name", "") for x in tr.get("extraartists", [])
                 if is_writer_role(x.get("role"))] + release_writers
            )
            producers = ordered_unique(
                [x.get("name", "") for x in tr.get("extraartists", [])
                 if is_producer_role(x.get("role"))] + release_producers
            )
            featurings = ordered_unique(
                [a for a in artists[1:]] + [
                    x.get("name", "") for x in tr.get("extraartists", [])
                    if (not is_writer_role(x.get("role"))
                        and not is_producer_role(x.get("role"))
                        and is_featuring_role(x.get("role")))
                ]
            )
            if main_artist in featurings:
                featurings = [f for f in featurings if f != main_artist]

            old_recording_id = None
            old_work_id = None
            if i in old_tracks:
                old_recording_id = old_tracks[i][1]
                wrow = conn.execute(
                    "SELECT work_id FROM recording WHERE id = ?",
                    (old_recording_id,),
                ).fetchone()
                old_work_id = wrow["work_id"] if wrow else None

            work_id = None
            if iswc or writers:
                wrow = (conn.execute(
                    "SELECT id FROM work WHERE iswc = ?", (iswc,)
                ).fetchone() if iswc else None)
                if wrow is not None:
                    work_id = wrow["id"]
                    conn.execute(
                        "UPDATE work SET title=?, iswc=? WHERE id=?",
                        (tr.get("title", ""), iswc, work_id),
                    )
                elif (old_work_id is not None
                        and (old_recording_id is not None)):
                    work_id = old_work_id
                    conn.execute(
                        "UPDATE work SET title=?, iswc=? WHERE id=?",
                        (tr.get("title", ""), iswc, work_id),
                    )
                else:
                    cur = conn.execute(
                        "INSERT INTO work (title, iswc) VALUES (?, ?)",
                        (tr.get("title", ""), iswc),
                    )
                    work_id = cur.lastrowid
                conn.execute(
                    "DELETE FROM work_right WHERE work_id = ?",
                    (work_id,),
                )
                if writers:
                    for w, share in zip(sorted(writers),
                                        split_shares(len(writers))):
                        conn.execute(
                            "INSERT INTO work_right (work_id, writer, share)"
                            " VALUES (?, ?, ?)",
                            (work_id, w, share),
                        )

            duration_s = parse_duration(tr.get("duration", "0"))
            sha = fixture_audio_sha256(isrc) if isrc else None
            if sha:
                # Fixture audio stand-in: a 0-byte asset row whose path and
                # byte count are the fixture's own convention
                # (`duration_s x 44100 x channels x 2` B of decoded PCM, i.e.
                # 176400 B/s for stereo). LEFT AS-IS on purpose:
                # `fixtures/master.seed.jsonl` is a committed golden produced
                # by this function, so renaming the container here stales the
                # golden without regenerating it — and the AUDIO frame
                # (CATALOG.md §7.6) is what states the codec, not a path
                # label on a stand-in that has no bytes. Renaming this to
                # `.mp3` is a follow-up that must regenerate the golden in the
                # same change.
                conn.execute(
                    "INSERT OR IGNORE INTO asset (sha256, path, bytes)"
                    " VALUES (?, ?, ?)",
                    (sha, "fixture/%s.wav" % isrc,
                     duration_s * audio_sample_rate * audio_channels
                     * FIXTURE_PCM_BYTES_PER_SAMPLE),
                )
            # The descriptor travels WITH the recording row (0003_audio.sql):
            # a recording that states its audio is the whole point of the
            # frame, and a NULL column is a deliberate "not declared", never
            # a default filled in here.
            audio = (audio_codec, audio_sample_rate, audio_channels)
            rrow = (conn.execute(
                "SELECT id FROM recording WHERE isrc = ?", (isrc,)
            ).fetchone() if isrc else None)
            if rrow is not None:
                recording_id = rrow["id"]
                conn.execute(
                    "UPDATE recording SET work_id=?, artist_id=?, title=?,"
                    " isrc=?, duration_s=?, audio_sha256=?,"
                    " audio_codec=?, audio_sample_rate=?, audio_channels=?"
                    " WHERE id=?",
                    (work_id, artist_id, tr.get("title", ""), isrc,
                     duration_s, sha) + audio + (recording_id,),
                )
            elif old_recording_id is not None:
                recording_id = old_recording_id
                conn.execute(
                    "UPDATE recording SET work_id=?, artist_id=?, title=?,"
                    " isrc=?, duration_s=?, audio_sha256=?,"
                    " audio_codec=?, audio_sample_rate=?, audio_channels=?"
                    " WHERE id=?",
                    (work_id, artist_id, tr.get("title", ""), isrc,
                     duration_s, sha) + audio + (recording_id,),
                )
            else:
                cur = conn.execute(
                    "INSERT INTO recording (work_id, artist_id, title,"
                    " isrc, duration_s, audio_sha256,"
                    " audio_codec, audio_sample_rate, audio_channels)"
                    " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
                    (work_id, artist_id, tr.get("title", ""), isrc,
                     duration_s, sha) + audio,
                )
                recording_id = cur.lastrowid
            if old_work_id is not None and old_work_id != work_id:
                still = conn.execute(
                    "SELECT COUNT(*) AS n FROM recording WHERE work_id = ?",
                    (old_work_id,),
                ).fetchone()
                if not still["n"]:
                    conn.execute(
                        "DELETE FROM work_right WHERE work_id = ?",
                        (old_work_id,),
                    )
                    conn.execute("DELETE FROM work WHERE id = ?",
                                 (old_work_id,))
            conn.execute(
                "DELETE FROM recording_credit WHERE recording_id = ?",
                (recording_id,),
            )
            conn.execute(
                "DELETE FROM recording_tag WHERE recording_id = ?",
                (recording_id,),
            )
            conn.execute(
                "DELETE FROM recording_featuring WHERE recording_id = ?",
                (recording_id,),
            )
            for name in producers:
                conn.execute(
                    "INSERT INTO recording_credit"
                    " (recording_id, role, name) VALUES (?, ?, ?)",
                    (recording_id, "PRODUCER", name),
                )
            for pos, name in enumerate(featurings):
                feat_id = get_or_create_artist(conn, name)
                conn.execute(
                    "INSERT INTO recording_featuring"
                    " (recording_id, pos, artist_id) VALUES (?, ?, ?)",
                    (recording_id, pos, feat_id),
                )
            for bucket in ("genres", "styles"):
                for raw in data.get(bucket, []):
                    tag = str(raw).strip().lower()
                    if tag:
                        conn.execute(
                            "INSERT OR IGNORE INTO recording_tag"
                            " (recording_id, tag) VALUES (?, ?)",
                            (recording_id, tag),
                        )
            seen_track_nos.add(i)
            if i in old_tracks:
                conn.execute(
                    "UPDATE release_track SET recording_id=? WHERE id=?",
                    (recording_id, old_tracks[i][0]),
                )
            else:
                conn.execute(
                    "INSERT INTO release_track (release_id, recording_id,"
                    " track_no) VALUES (?, ?, ?)",
                    (release_id, recording_id, i),
                )
        for track_no, (rt_id, rec_id) in old_tracks.items():
            if track_no not in seen_track_nos:
                conn.execute(
                    "DELETE FROM release_track WHERE id = ?", (rt_id,))
                gc_recording(conn, rec_id)
    return release_id


def fixture_slug(fixture_path):
    """Cover-slug for a fixture file: seed-<slug>.json -> <slug>."""
    stem = os.path.splitext(os.path.basename(fixture_path))[0]
    if stem.startswith("seed-"):
        return stem[len("seed-"):]
    return stem


def seed_fixture(conn, fixture_path, online=False, release_id=None,
                 cover_slug=None):
    """Seed from the recorded fixture (default, NO network) or live."""
    if online:
        if release_id is None:
            raise AuthorError("seed --online requires --release-id")
        data = fetch_discogs(release_id)
    else:
        with open(fixture_path, "r", encoding="utf-8") as fh:
            data = json.load(fh)
    if cover_slug is None:
        cover_slug = fixture_slug(fixture_path)
    return seed_release(conn, data, cover_slug=cover_slug)


def seed_catalog_dir(conn, seed_dir):
    """Seed every fixtures/discogs/seed-*.json in sorted order (the full
    catalog). Returns {slug: release_id}. Offline: no network."""
    import glob
    paths = sorted(glob.glob(os.path.join(seed_dir, SEED_GLOB)))
    if not paths:
        raise AuthorError("no %s fixtures in %s" % (SEED_GLOB, seed_dir))
    seeded = {}
    for path in paths:
        slug = fixture_slug(path)
        seeded[slug] = seed_fixture(conn, path, cover_slug=slug)
    return seeded


def count_rows(conn):
    return {
        t: conn.execute('SELECT COUNT(*) AS n FROM "%s"' % t).fetchone()["n"]
        for t in TABLE_ORDER
    }


# --------------------------------------------------------------------------
# JSONL export / import (the review surface)
# --------------------------------------------------------------------------

def export_jsonl(conn, out_path):
    """Dump the master as one JSON object per line: a header plus
    {"table": ..., "row": {...}} rows in fixed table/PK order."""
    counts = {}
    with open(out_path, "w", encoding="utf-8") as fh:
        fh.write(json.dumps(
            {"format": "pica-master-jsonl", "version": 1},
            sort_keys=True,
        ) + "\n")
        for table in TABLE_ORDER:
            order = TABLE_PK_ORDER[table]
            n = 0
            for r in conn.execute(
                    'SELECT * FROM "%s" ORDER BY %s' % (table, order)):
                fh.write(json.dumps(
                    {"table": table, "row": dict(r)},
                    sort_keys=True, ensure_ascii=False,
                ) + "\n")
                n += 1
            counts[table] = n
    return counts


def import_jsonl(conn, in_path):
    """Load a JSONL export into this DB (migrates first). Idempotent:
    INSERT OR REPLACE in dependency order inside one transaction."""
    migrate(conn)
    staged = {t: [] for t in TABLE_ORDER}
    with open(in_path, "r", encoding="utf-8") as fh:
        for lineno, line in enumerate(fh, start=1):
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            if "format" in obj:
                continue
            table = obj.get("table")
            if table not in staged:
                raise AuthorError(
                    "%s:%d: unknown table %r"
                    % (in_path, lineno, table)
                )
            staged[table].append(obj.get("row", {}))
    counts = {}
    with conn:
        for table in TABLE_ORDER:
            cols_rows = staged[table]
            n = 0
            for row in cols_rows:
                cols = sorted(row.keys())
                conn.execute(
                    'INSERT OR REPLACE INTO "%s" (%s) VALUES (%s)' % (
                        table,
                        ", ".join('"%s"' % c for c in cols),
                        ", ".join("?" for _ in cols),
                    ),
                    [row[c] for c in cols],
                )
                n += 1
            counts[table] = n
    return counts


def read_jsonl_rows(in_path):
    rows = []
    with open(in_path, "r", encoding="utf-8") as fh:
        for lineno, line in enumerate(fh, start=1):
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            if "format" in obj:
                continue
            if obj.get("table") not in TABLE_ORDER:
                raise AuthorError(
                    "%s:%d: unknown table %r"
                    % (in_path, lineno, obj.get("table"))
                )
            rows.append(obj)
    return rows


# --------------------------------------------------------------------------
# Master-dict builder (the ONLY PCM -> packer-master mapping; both the DB
# path and the JSONL path funnel through rows_to_master so the bytes
# cannot diverge by source).
# --------------------------------------------------------------------------

def rows_to_master(rows):
    by_table = {t: [] for t in TABLE_ORDER}
    for obj in rows:
        by_table[obj["table"]].append(obj["row"])

    artists = {r["id"]: r["name"] for r in by_table["artist"]}
    works = {r["id"]: r for r in by_table["work"]}
    rights_by_work = {}
    for r in by_table["work_right"]:
        rights_by_work.setdefault(r["work_id"], []).append(r)
    credits_by_rec = {}
    for r in by_table["recording_credit"]:
        credits_by_rec.setdefault(r["recording_id"], []).append(r)
    feat_by_rec = {}
    for r in by_table["recording_featuring"]:
        feat_by_rec.setdefault(r["recording_id"], []).append(r)
    tags_by_rec = {}
    for r in by_table["recording_tag"]:
        tags_by_rec.setdefault(r["recording_id"], []).append(r["tag"])
    recordings = {r["id"]: r for r in by_table["recording"]}
    releases = {r["id"]: r for r in by_table["release"]}
    # Content-addressed cover per release (release_cover -> asset.sha256).
    # The packer turns it into that release's two art artefacts — MEDALLION
    # and TILE — once, in the release art table; a release with no cover row
    # simply has no art entry (absent art is legal, invented art is not).
    # SEEDING.md keeps the stand-in story for those hashes.
    covers = {r["release_id"]: r["cover_sha256"]
              for r in by_table["release_cover"]}

    vocabulary = sorted(r["name"] for r in by_table["tag"])
    assets = sorted(r["sha256"] for r in by_table["asset"])

    tracks = []
    for rt in sorted(by_table["release_track"], key=lambda r: r["id"]):
        rec = recordings.get(rt["recording_id"])
        rel = releases.get(rt["release_id"])
        if rec is None or rel is None:
            continue  # orphan: the check gate refuses; never silently pack
        work = works.get(rec["work_id"]) if rec.get("work_id") else None
        artist_name = artists.get(rec.get("artist_id"), "")
        feat_names = [
            artists[f["artist_id"]]
            for f in sorted(feat_by_rec.get(rec["id"], []),
                            key=lambda f: f["pos"])
            if f["artist_id"] in artists
            and artists[f["artist_id"]] != artist_name
        ]
        seen = set()
        credits = []
        for c in sorted(credits_by_rec.get(rec["id"], []),
                        key=lambda c: (c["role"], c["name"])):
            key = (c["role"], c["name"])
            if key not in seen:
                seen.add(key)
                credits.append({"role": c["role"], "name": c["name"]})
        for wr in sorted(rights_by_work.get(rec.get("work_id"), []),
                         key=lambda w: w["writer"]):
            key = ("WRITER", wr["writer"])
            if key not in seen:
                seen.add(key)
                credits.append({"role": "WRITER", "name": wr["writer"]})
        track = {
            "id": rt["id"],
            "title": rec["title"],
            "line": artist_name,
            "track_no": rt["track_no"],
            "duration_s": rec["duration_s"],
            "album_id": rel["id"],
            "artist_id": rec.get("artist_id") or 0,
            "art": 0,
            "audio": 0,
            "artists": ([artist_name] if artist_name else []) + feat_names,
            "credits": credits,
            "label": rel.get("label") or "",
            "isrc": rec.get("isrc") or "",
            "iswc": (work or {}).get("iswc") or "",
            "tags": sorted(tags_by_rec.get(rec["id"], [])),
        }
        if rel.get("y"):
            track["released"] = {
                "y": rel["y"], "m": rel.get("m") or 1,
                "d": rel.get("d") or 1,
            }
        rights = [
            {"writer": w["writer"], "share": w["share"]}
            for w in sorted(rights_by_work.get(rec.get("work_id"), []),
                            key=lambda w: w["writer"])
        ]
        if rights:
            track["rights"] = rights
        if rec.get("audio_sha256"):
            track["audio_sha256"] = rec["audio_sha256"]
            # The CORE carries the id (§6); the frame echoes it. Without this the
            # packer wrote 0 — "declared parameters, no bytes" — for audio the
            # store actually held.
            track["audio"] = content_asset_id(rec["audio_sha256"])
        # AUDIO (CATALOG.md §7.6, §14.6): the record's declared
        # decoder parameters, straight off the recording row (0003_audio.sql).
        # Emitted ONLY where the row carries them — a hand-written master that
        # omits them is legal and the packer's documented default then applies,
        # which the packer's census prints as "packer default" so "our seed
        # never needs it" is a number, not a claim.
        for key in ("audio_codec", "audio_sample_rate", "audio_channels"):
            if rec.get(key) is not None:
                track[key] = rec[key]
        tracks.append(track)
    tracks.sort(key=lambda t: t["id"])

    return {
        "format_version": FORMAT_VERSION,
        "vocabulary": vocabulary,
        "roles": list(DEFAULT_ROLES),
        "releases": [
            dict({"id": r["id"], "title": r["title"]},
                 **({"cover_sha256": covers[r["id"]]}
                    if r["id"] in covers else {}))
            for r in sorted(by_table["release"], key=lambda r: r["id"])
        ],
        "tracks": tracks,
        "assets": assets,
    }


def master_from_conn(conn):
    rows = []
    for table in TABLE_ORDER:
        order = TABLE_PK_ORDER[table]
        for r in conn.execute(
                'SELECT * FROM "%s" ORDER BY %s' % (table, order)):
            rows.append({"table": table, "row": dict(r)})
    return rows_to_master(rows)


def master_from_rows_file(path):
    return rows_to_master(read_jsonl_rows(path))


# --------------------------------------------------------------------------
# Integrity gates (run BEFORE packing; every refusal is named)
# --------------------------------------------------------------------------

def check_conn(conn):
    """Return [named refusal reasons]; [] means the master may pack."""
    errors = []

    dup = conn.execute(
        "SELECT UPPER(isrc) AS k, GROUP_CONCAT(id) AS ids, COUNT(*) AS n"
        " FROM recording WHERE isrc IS NOT NULL AND isrc != ''"
        " GROUP BY k HAVING n > 1"
    ).fetchall()
    for r in dup:
        errors.append(
            "duplicate ISRC %r on recordings (%s)"
            % (r["k"], r["ids"])
        )

    orphans = conn.execute(
        "SELECT rt.id AS tid, rt.release_id FROM release_track rt"
        " LEFT JOIN release r ON r.id = rt.release_id"
        " WHERE r.id IS NULL"
    ).fetchall()
    for r in orphans:
        errors.append(
            "track %d points at missing release %r"
            % (r["tid"], r["release_id"])
        )
    orphans = conn.execute(
        "SELECT rt.id AS tid, rt.recording_id FROM release_track rt"
        " LEFT JOIN recording r ON r.id = rt.recording_id"
        " WHERE r.id IS NULL"
    ).fetchall()
    for r in orphans:
        errors.append(
            "track %d points at missing recording %r"
            % (r["tid"], r["recording_id"])
        )

    bad = conn.execute(
        "SELECT recording_id, tag FROM recording_tag"
        " WHERE tag NOT IN (SELECT name FROM tag)"
    ).fetchall()
    for r in bad:
        errors.append(
            "tag %r on recording %r outside the vocabulary"
            % (r["tag"], r["recording_id"])
        )

    bad = conn.execute(
        "SELECT work_id, SUM(share) AS total FROM work_right"
        " GROUP BY work_id HAVING total != 100"
    ).fetchall()
    for r in bad:
        errors.append(
            "rights shares for work %r sum to %r, want 100"
            % (r["work_id"], r["total"])
        )

    bad = conn.execute(
        "SELECT recording_id FROM recording_featuring"
        " WHERE recording_id NOT IN (SELECT id FROM recording)"
    ).fetchall()
    for r in bad:
        errors.append(
            "featuring points at missing recording %r"
            % (r["recording_id"],)
        )

    bad = conn.execute(
        "SELECT release_id FROM release_cover"
        " WHERE release_id NOT IN (SELECT id FROM release)"
    ).fetchall()
    for r in bad:
        errors.append(
            "cover points at missing release %r"
            % (r["release_id"],)
        )

    bad = conn.execute(
        "SELECT release_id, cover_sha256 FROM release_cover"
        " WHERE cover_sha256 NOT IN (SELECT sha256 FROM asset)"
    ).fetchall()
    for r in bad:
        errors.append(
            "cover asset hash %r on release %r has no row in asset"
            % (r["cover_sha256"], r["release_id"])
        )

    bad = conn.execute(
        "SELECT id, audio_sha256 FROM recording"
        " WHERE audio_sha256 IS NOT NULL"
        " AND audio_sha256 NOT IN (SELECT sha256 FROM asset)"
    ).fetchall()
    for r in bad:
        errors.append(
            "asset hash %r on recording %r has no row in asset"
            % (r["audio_sha256"], r["id"])
        )

    # AUDIO descriptor (CATALOG.md §7.6, §14.6). A row may leave
    # all three NULL — the packer then applies its documented default, which
    # is legal for a hand-written master — but it may not state a value the
    # wire cannot carry. These are the same rules the packer enforces; stating
    # them here means the refusal names the row, not a byte offset.
    bad = conn.execute(
        "SELECT id, audio_codec FROM recording"
        " WHERE audio_codec IS NOT NULL AND audio_codec NOT IN (%s)"
        % ", ".join("?" for _ in AUDIO_CODEC_VALUES),
        AUDIO_CODEC_VALUES,
    ).fetchall()
    for r in bad:
        errors.append(
            "audio codec %r on recording %r is not one of %s — those are the"
            " only values the device can decode (minimp3)"
            % (r["audio_codec"], r["id"], "/".join(AUDIO_CODEC_VALUES))
        )

    bad = conn.execute(
        "SELECT id, audio_sample_rate FROM recording"
        " WHERE audio_sample_rate IS NOT NULL"
        " AND (audio_sample_rate <= 0 OR audio_sample_rate > 4294967295)"
    ).fetchall()
    for r in bad:
        errors.append(
            "audio sample rate %r on recording %r is not a bare Hz count"
            % (r["audio_sample_rate"], r["id"])
        )

    bad = conn.execute(
        "SELECT id, audio_channels FROM recording"
        " WHERE audio_channels IS NOT NULL AND audio_channels NOT IN (1, 2)"
    ).fetchall()
    for r in bad:
        errors.append(
            "audio channels %r on recording %r is neither 1 (mono) nor 2"
            " (stereo)" % (r["audio_channels"], r["id"])
        )

    bad = conn.execute(
        "SELECT id FROM recording WHERE audio_codec = 'NONE'"
        " AND (COALESCE(audio_sample_rate, 0) != 0"
        "      OR COALESCE(audio_channels, 0) != 0)"
    ).fetchall()
    for r in bad:
        errors.append(
            "recording %r declares audio codec NONE but carries a rate or a"
            " channel count; NONE states no audio metadata at all"
            % (r["id"],)
        )

    return errors


# --------------------------------------------------------------------------
# Commands
# --------------------------------------------------------------------------

def cmd_migrate(args):
    conn = connect(args.db)
    try:
        applied = migrate(conn)
    finally:
        conn.close()
    for v in applied:
        print("picauthor: applied %s" % v)
    if not applied:
        print("picauthor: already at latest migration")
    return 0


def cmd_seed(args):
    conn = connect(args.db)
    try:
        migrate(conn)
        rid = seed_fixture(
            conn, args.fixture, online=args.online,
            release_id=args.release_id,
        )
        counts = count_rows(conn)
    finally:
        conn.close()
    mode = "online" if args.online else "fixture"
    print("picauthor: seeded release %d from %s (%s)" % (rid, mode, args.fixture if not args.online else "api.discogs.com"))
    for t in TABLE_ORDER:
        print("  %-16s %d" % (t, counts[t]))
    return 0


def cmd_seed_all(args):
    import time
    stopped = False
    conn = connect(args.db)
    try:
        migrate(conn)
        if args.online:
            token = discogs_token()
            for entry in sorted(SEED_CATALOG, key=lambda e: e["slug"]):
                path = os.path.join(
                    args.dir, "seed-%s.json" % entry["slug"])
                if os.path.exists(path) and not args.refresh:
                    print("picauthor: keeping recorded %s" % path)
                    continue
                try:
                    body = fetch_discogs_raw(
                        entry["release_id"], token)
                except AuthorError as ex:
                    if "429" in str(ex):
                        sys.stderr.write(
                            "picauthor: STOP: %s; seeding what is"
                            " recorded, then halting\n" % ex)
                        stopped = True
                        break
                    raise
                data = json.loads(body.decode("utf-8"))
                if data.get("id") != entry["release_id"]:
                    raise AuthorError(
                        "release id drift for %s" % entry["slug"])
                got_title = str(data.get("title", ""))
                got_artist = (
                    data["artists"][0]["name"]
                    if data.get("artists") else ""
                )
                pp = picapack()
                if (pp.fold(entry["title"]) != pp.fold(got_title)
                        or pp.fold(entry["artist"])
                        != pp.fold(got_artist)):
                    raise AuthorError(
                        "verify FAILED for %s: want %r / %r, got %r / %r" % (
                            entry["slug"], entry["artist"],
                            entry["title"], got_artist, got_title))
                with open(path, "wb") as fh:
                    fh.write(body)
                print("picauthor: recorded %s (%d bytes)" % (
                    path, len(body)))
                time.sleep(POLITE_DELAY_S)
        seeded = seed_catalog_dir(conn, args.dir)
        counts = count_rows(conn)
    finally:
        conn.close()
    print("picauthor: seeded catalog: %d releases from %s" % (
        len(seeded), args.dir))
    for t in TABLE_ORDER:
        print("  %-20s %d" % (t, counts[t]))
    return 3 if stopped else 0


def cmd_export(args):
    conn = connect(args.db)
    try:
        migrate(conn)
        counts = export_jsonl(conn, args.output)
    finally:
        conn.close()
    total = sum(counts.values())
    print("picauthor: exported %d rows to %s" % (total, args.output))
    return 0


def cmd_import(args):
    conn = connect(args.db)
    try:
        counts = import_jsonl(conn, args.input)
    finally:
        conn.close()
    total = sum(counts.values())
    print("picauthor: imported %d rows from %s" % (total, args.input))
    return 0


def cmd_check(args):
    conn = connect(args.db)
    try:
        migrate(conn)
        errors = check_conn(conn)
    finally:
        conn.close()
    if errors:
        for e in errors:
            sys.stderr.write("picauthor: refused: %s\n" % e)
        return 1
    print("picauthor: check OK: master may pack")
    return 0


def cmd_pack(args):
    pp = picapack()
    if args.jsonl:
        with connect(":memory:") as mem:
            migrate(mem)
            import_jsonl(mem, args.jsonl)
            errors = check_conn(mem)
            if errors:
                for e in errors:
                    sys.stderr.write("picauthor: refused: %s\n" % e)
                return 1
            master = master_from_conn(mem)
    else:
        conn = connect(args.db)
        try:
            migrate(conn)
            errors = check_conn(conn)
            if errors:
                for e in errors:
                    sys.stderr.write("picauthor: refused: %s\n" % e)
                return 1
            master = master_from_conn(conn)
        finally:
            conn.close()
    try:
        image, sections = pp.pack_master(master, budget=args.budget)
    except pp.PackError as ex:
        sys.stderr.write("picauthor: refused: %s\n" % ex)
        return 1
    with open(args.output, "wb") as fh:
        fh.write(image)
    pp.report(sections, args.budget)
    return 0


# --------------------------------------------------------------------------
# Selftest (offline; proves every deliverable of this tool)
# --------------------------------------------------------------------------

def selftest():
    import tempfile

    failures = 0

    def check(cond, ok_msg, fail_msg):
        nonlocal failures
        if cond:
            print("SELFTEST %s" % ok_msg)
        else:
            print("SELFTEST FAILED: %s" % fail_msg)
            failures += 1

    def seeded_db(td, name):
        path = os.path.join(td, name)
        conn = connect(path)
        migrate(conn)
        seed_fixture(conn, DEFAULT_FIXTURE)
        return conn

    with tempfile.TemporaryDirectory() as td:
        # 1. migrate from scratch; print the table list.
        db = os.path.join(td, "master.db")
        conn = connect(db)
        applied = migrate(conn)
        got = tables(conn)
        print("SELFTEST migrate: applied=%s tables=%s"
              % (applied, ",".join(got)))
        for want in ("artist", "work", "recording", "release",
                     "release_track", "asset", "tag"):
            check(want in got, "migrate: table %s present" % want,
                  "migrate: table %s missing" % want)
        check("discogs_release_id" in [
            r[1] for r in conn.execute(
                "PRAGMA table_info(release)")],
            "migrate: identifiers are typed columns",
            "migrate: release has no discogs_release_id column")
        conn.close()

        # 2. seed twice from the fixture with sockets blocked: idempotent,
        #    no network, keyed on discogs_release_id.
        import socket
        real_socket = socket.socket

        def dead_socket(*a, **k):
            raise AssertionError("network opened in fixture mode")

        conn = connect(db)
        socket.socket = dead_socket
        try:
            seed_fixture(conn, DEFAULT_FIXTURE)
            c1 = count_rows(conn)
            seed_fixture(conn, DEFAULT_FIXTURE)
            c2 = count_rows(conn)
        finally:
            socket.socket = real_socket
        ntracks = conn.execute(
            "SELECT COUNT(*) AS n FROM release_track").fetchone()["n"]
        conn.close()
        check(c1 == c2,
              "seed: idempotent, second run adds no rows (counts=%s)" % (c1,),
              "seed: second run changed row counts %s -> %s" % (c1, c2))
        check(ntracks == 5,
              "seed: Kind of Blue fixture yields 5 tracks" % (),
              "seed: expected 5 tracks, got %d" % ntracks)
        print("SELFTEST seed: no socket opened in fixture mode")

        # 3. JSONL round-trip: export, import into a fresh DB, re-export,
        #    diff bytes.
        jl1 = os.path.join(td, "master.seed.jsonl")
        conn = connect(db)
        export_jsonl(conn, jl1)
        conn.close()
        with open(jl1, "rb") as fh:
            bytes1 = fh.read()
        db2 = os.path.join(td, "fresh.db")
        conn2 = connect(db2)
        import_jsonl(conn2, jl1)
        jl2 = os.path.join(td, "master.reseed.jsonl")
        export_jsonl(conn2, jl2)
        conn2.close()
        with open(jl2, "rb") as fh:
            bytes2 = fh.read()
        total_rows = sum(c1.values())
        check(bytes1 == bytes2,
              "round-trip: re-export byte-identical (%d rows, %d bytes)"
              % (total_rows, len(bytes1)),
              "round-trip: re-export differs (%d vs %d bytes)"
              % (len(bytes1), len(bytes2)))

        # 4. the named refusals, each on a mutated seeded copy.
        mutants = []

        c = seeded_db(td, "m_dup.db")
        isrcs = [r["isrc"] for r in c.execute(
            "SELECT isrc FROM recording ORDER BY id LIMIT 2")]
        c.execute("UPDATE recording SET isrc = ? WHERE isrc = ?",
                  (isrcs[0], isrcs[1]))
        c.commit()
        mutants.append((c, "duplicate ISRC"))

        c = seeded_db(td, "m_orphan.db")
        rid = c.execute(
            "SELECT id FROM recording ORDER BY id LIMIT 1"
        ).fetchone()["id"]
        c.execute("INSERT INTO release_track (release_id, recording_id,"
                  " track_no) VALUES (9999, ?, 99)", (rid,))
        c.commit()
        mutants.append((c, "missing release"))

        c = seeded_db(td, "m_tag.db")
        c.execute("INSERT INTO recording_tag (recording_id, tag)"
                  " VALUES (?, 'hyperpolka')", (rid,))
        c.commit()
        mutants.append((c, "outside the vocabulary"))

        c = seeded_db(td, "m_rights.db")
        c.execute("UPDATE work_right SET share = 10 WHERE work_id ="
                  " (SELECT work_id FROM work_right"
                  " GROUP BY work_id HAVING COUNT(*) > 1 LIMIT 1)"
                  " AND writer = (SELECT MIN(writer) FROM work_right"
                  " WHERE work_id = work_right.work_id)")
        c.commit()
        mutants.append((c, "rights shares"))

        c = seeded_db(td, "m_asset.db")
        c.execute("UPDATE recording SET audio_sha256 = '%s' WHERE id = ?"
                  % ("ff" * 32), (rid,))
        c.commit()
        mutants.append((c, "asset hash"))

        c = seeded_db(td, "m_audio.db")
        c.execute("UPDATE recording SET audio_codec = 'AAC' WHERE id = ?",
                  (rid,))
        c.commit()
        mutants.append((c, "audio codec"))

        for c, want in mutants:
            errs = check_conn(c)
            c.close()
            hit = [e for e in errs if want in e]
            check(bool(hit),
                  "refusal OK: %s (%s)" % (
                      want, "; ".join(hit) if hit else "no error?!"),
                  "refusal FAILED: wanted %r, got %r" % (want, errs))

        # pack must also refuse on a violating DB (gate runs BEFORE pack).
        c = seeded_db(td, "m_pack.db")
        c.execute("UPDATE recording SET isrc = ? WHERE isrc = ?",
                  (isrcs[0], isrcs[1]))
        c.commit()
        c.close()
        pp = picapack()
        rc = cmd_pack(argns(db=os.path.join(td, "m_pack.db"),
                            jsonl=None, output=os.path.join(td, "x.pica"),
                            budget=pp.DEFAULT_BUDGET))
        check(rc != 0, "pack gate OK: violating DB refused before packing",
              "pack gate FAILED: violating DB packed")

        # 5. DB pack == JSONL pack, byte for byte.
        conn = connect(db)
        master_db = master_from_conn(conn)
        conn.close()
        mem = connect(":memory:")
        migrate(mem)
        import_jsonl(mem, jl1)
        master_jl = master_from_conn(mem)
        mem.close()
        img_db, _ = pp.pack_master(master_db)
        img_jl, _ = pp.pack_master(master_jl)
        check(img_db == img_jl,
              "db=jsonl: identical pack (%d bytes)" % len(img_db),
              "db=jsonl: packs differ (%d vs %d bytes)"
              % (len(img_db), len(img_jl)))

        # 5a. Covers reach the wire, and only where a cover exists — as one
        # art ENTRY PER RELEASE, carrying two artefacts. The Kind of Blue
        # fixture records no image, so it has no release_cover row and must
        # pack with zero art entries; the synthetic release in step 8 (which
        # does record one) proves the positive case. The invariant here is
        # that the entry set matches exactly the releases with a
        # content-addressed cover, and that no RECORD carries art any more:
        # a record count cannot grow the art bill.
        covered = {r["id"] for r in master_db["releases"]
                   if r.get("cover_sha256")}
        entries = pp.art_entries(img_db)
        want_geom = [(pp.ART_MEDALLION, pp.ART_KINDS[0][1]),
                     (pp.ART_TILE, pp.ART_KINDS[1][1])]
        shapes_ok = all(
            [(kind, w) for kind, w, _h, _f, _p in kinds] == want_geom
            and all(len(pl) == 2 * w * h and fmt == pp.ART_FMT_RGB444
                    for _k, w, h, fmt, pl in kinds)
            for _rid, kinds in entries
        )
        with_art = [rid for rid, ids in pp.record_frame_ids(img_db)
                    if 0x0009 in ids]
        check([rid for rid, _k in entries] == sorted(covered)
              and shapes_ok and with_art == [],
              "map: art entries exactly where a cover exists (%d release(s) "
              "x 2 artefacts, 0 of %d record(s) carrying art)"
              % (len(entries), len(master_db["tracks"])),
              "map FAILED: art entries %r vs covered %r (shapes_ok=%r, "
              "records with art=%r)"
              % ([rid for rid, _k in entries], sorted(covered),
                 shapes_ok, with_art))

        # 5a-bis. AUDIO reaches the wire once per record, with the values the
        # master implies and an asset id that agrees with the record's core
        # (CATALOG.md §7.6). What this pins is the INVARIANT — one 12-byte
        # frame per record, frame asset == core asset — plus the codec, which
        # is MP3 because that is what the device decodes.
        audio = pp.record_audio(img_db)
        one_each = all(len(found) == 1 for _rid, _c, found in audio)
        agreeing = all(f[0][4] == core for _rid, core, f in audio)
        mp3 = all(f[0][0] == pp.AUDIO_CODEC_MP3 for _rid, _c, f in audio)
        check(len(audio) == len(master_db["tracks"]) and one_each
              and agreeing and mp3,
              "map: AUDIO on every record (%d), frame asset == core asset, "
              "codec MP3" % len(audio),
              "map FAILED: %d AUDIO frame set(s) for %d record(s) "
              "(one_each=%r agreeing=%r mp3=%r)"
              % (len(audio), len(master_db["tracks"]), one_each, agreeing,
                 mp3))
        # 5a-ter. The audio descriptor is DATA in the master, not the packer's
        # default (CATALOG.md §14.6): every recording row the seeder writes
        # states codec, rate and channel count, every track dict carries them,
        # and the derivation is the fixture's own (`formats[].descriptions`
        # states Mono positively; the sample fixture states nothing, so it is
        # the fixture set's stereo descriptor).
        aud = connect(db)
        try:
            declared = aud.execute(
                "SELECT COUNT(*) AS n FROM recording"
                " WHERE audio_codec IS NULL OR audio_sample_rate IS NULL"
                " OR audio_channels IS NULL").fetchone()["n"]
            values = {
                (r["audio_codec"], r["audio_sample_rate"],
                 r["audio_channels"])
                for r in aud.execute(
                    "SELECT audio_codec, audio_sample_rate, audio_channels"
                    " FROM recording")
            }
        finally:
            aud.close()
        want_audio_values = (FIXTURE_AUDIO_CODEC, FIXTURE_AUDIO_SAMPLE_RATE,
                             FIXTURE_AUDIO_CHANNELS)
        track_keys = [t for t in master_db["tracks"]]
        all_tracks_declare = all(
            (t.get("audio_codec"), t.get("audio_sample_rate"),
             t.get("audio_channels")) == want_audio_values
            for t in track_keys)
        check(declared == 0 and values == {want_audio_values}
              and all_tracks_declare,
              "audio: every recording row declares MP3/%d Hz/%d ch "
              "(%d row(s), %d track(s) carry them into the master)"
              % (FIXTURE_AUDIO_SAMPLE_RATE, FIXTURE_AUDIO_CHANNELS,
                 len(track_keys), len(track_keys)),
              "audio FAILED: %d row(s) undeclared, values=%r, "
              "tracks_declare=%r"
              % (declared, values, all_tracks_declare))

        # The channel count is read out of the fixture, so a pressing that
        # states Mono must come out 1 and one that states nothing must come
        # out the stereo descriptor — proved on fixtures, not on the default.
        mono_fixture = os.path.join(SEED_DIR, "seed-blue-train.json")
        want_mono = (fixture_audio_channels({"formats": [
            {"descriptions": ["LP", "Album", "Mono"]}]}) == 1)
        if os.path.exists(mono_fixture):
            with open(mono_fixture, "r", encoding="utf-8") as fh:
                mono_data = json.load(fh)
            got_mono = fixture_audio_channels(mono_data)
        else:
            got_mono = want_mono and 1
        stereo_unstated = fixture_audio_channels({"formats": [
            {"name": "CD", "descriptions": ["Album"]}]})
        both = False
        try:
            fixture_audio_channels({"id": 1, "formats": [
                {"descriptions": ["Mono", "Stereo"]}]})
        except AuthorError:
            both = True
        check(got_mono == 1 and stereo_unstated == FIXTURE_AUDIO_CHANNELS
              and both,
              "audio: channels come from the fixture (Mono -> 1, unstated "
              "-> %d, Mono+Stereo refused)" % FIXTURE_AUDIO_CHANNELS,
              "audio FAILED: Mono -> %r, unstated -> %r, both-refused=%r"
              % (got_mono, stereo_unstated, both))

        # ... and the fields reach the review surface, so a re-export states
        # them on every recording row rather than leaving them to the packer.
        reexported = []
        with open(jl1, "r", encoding="utf-8") as fh:
            for line in fh:
                obj = json.loads(line)
                if obj.get("table") == "recording":
                    reexported.append(obj["row"])
        missing = [r["id"] for r in reexported
                   if r.get("audio_codec") is None
                   or r.get("audio_sample_rate") is None
                   or r.get("audio_channels") is None]
        check(reexported and not missing,
              "audio: re-exported JSONL declares the descriptor on all %d "
              "recording row(s)" % len(reexported),
              "audio FAILED: %d recording row(s) lack the fields (%r)"
              % (len(missing), missing))

        # 5b. a violating JSONL is refused on the --jsonl pack path too:
        # the orphan row must hit check_conn, never rows_to_master's
        # silent `continue`.
        bad_jl = os.path.join(td, "bad.jsonl")
        with open(jl1, "rb") as fh:
            clean_bytes = fh.read()
        with open(bad_jl, "wb") as fh:
            fh.write(clean_bytes)
            fh.write(json.dumps(
                {"table": "release_track",
                 "row": {"id": 999, "release_id": 9999,
                           "recording_id": 1, "track_no": 99}},
                sort_keys=True).encode("utf-8") + b"\n")
        rc = cmd_pack(argns(db=os.path.join(td, "unused.db"),
                            jsonl=bad_jl,
                            output=os.path.join(td, "bad.pica"),
                            budget=pp.DEFAULT_BUDGET))
        check(rc != 0,
              "pack gate OK: violating JSONL refused before packing",
              "pack gate FAILED: violating JSONL packed")

        # 6. every subcommand runs.
        d = os.path.join(td, "cli.db")
        check(cmd_migrate(argns(db=d)) == 0, "cmd OK: migrate",
              "cmd FAILED: migrate")
        check(cmd_seed(argns(db=d, fixture=DEFAULT_FIXTURE, online=False,
                             release_id=None)) == 0, "cmd OK: seed",
              "cmd FAILED: seed")
        out_jl = os.path.join(td, "cli.jsonl")
        check(cmd_export(argns(db=d, output=out_jl)) == 0,
              "cmd OK: export", "cmd FAILED: export")
        check(cmd_import(argns(db=os.path.join(td, "cli2.db"),
                               input=out_jl)) == 0, "cmd OK: import",
              "cmd FAILED: import")
        check(cmd_check(argns(db=d)) == 0, "cmd OK: check",
              "cmd FAILED: check")
        check(cmd_pack(argns(db=d, jsonl=None,
                             output=os.path.join(td, "cli.pica"),
                             budget=pp.DEFAULT_BUDGET)) == 0,
              "cmd OK: pack", "cmd FAILED: pack")

        # 7. seed-all from a fixture dir, offline: same file twice under
        # two names seeds one release; reseeding the same DB and seeding
        # a fresh DB yield byte-identical exports (no network anywhere).
        import shutil
        sdir = os.path.join(td, "seeds")
        os.makedirs(sdir)
        shutil.copy(DEFAULT_FIXTURE,
                    os.path.join(sdir, "seed-kind-of-blue.json"))
        shutil.copy(DEFAULT_FIXTURE,
                    os.path.join(sdir, "seed-kind-of-blue-2.json"))
        adb = os.path.join(td, "all.db")
        check(cmd_seed_all(argns(db=adb, dir=sdir, online=False,
                                 refresh=False)) == 0,
              "cmd OK: seed-all", "cmd FAILED: seed-all")
        aconn = connect(adb)
        nrel = aconn.execute(
            "SELECT COUNT(*) AS n FROM release").fetchone()["n"]
        aconn.close()
        check(nrel == 1,
              "seed-all: one release from a twice-listed fixture",
              "seed-all: expected 1 release, got %d" % nrel)
        ea = os.path.join(td, "a1.jsonl")
        conn = connect(adb)
        export_jsonl(conn, ea)
        conn.close()
        with open(ea, "rb") as fh:
            bytes_a = fh.read()
        check(cmd_seed_all(argns(db=adb, dir=sdir, online=False,
                                 refresh=False)) == 0,
              "seed-all: reseed OK", "seed-all: reseed FAILED")
        conn = connect(adb)
        export_jsonl(conn, os.path.join(td, "a2.jsonl"))
        conn.close()
        with open(os.path.join(td, "a2.jsonl"), "rb") as fh:
            bytes_b = fh.read()
        check(bytes_a == bytes_b,
              "seed-all: reseed byte-identical (%d bytes)" % len(bytes_a),
              "seed-all: reseed drift (%d vs %d bytes)"
              % (len(bytes_a), len(bytes_b)))
        bdb = os.path.join(td, "all2.db")
        check(cmd_seed_all(argns(db=bdb, dir=sdir, online=False,
                                 refresh=False)) == 0,
              "seed-all: fresh DB OK", "seed-all: fresh DB FAILED")
        conn = connect(bdb)
        export_jsonl(conn, os.path.join(td, "a3.jsonl"))
        conn.close()
        with open(os.path.join(td, "a3.jsonl"), "rb") as fh:
            bytes_c = fh.read()
        check(bytes_a == bytes_c,
              "seed-all: fresh DB byte-identical",
              "seed-all: fresh DB drift (%d vs %d bytes)"
              % (len(bytes_a), len(bytes_c)))

        # 8. synthetic live-shape payload (no network): three writers split
        # 34/33/33, a featuring, a cover stand-in, a heading and a Data
        # session skipped, a Barcode UPC, and a reseed that changes nothing.
        synth = {
            "id": 424242,
            "title": "Synth Test",
            "artists": [{"name": "Test Band"}],
            "year": 2024,
            "released": "2024-03-01",
            "labels": [{"name": "Test Label"}],
            "identifiers": [{"type": "Barcode",
                               "value": "0 12345-67890-5"}],
            "genres": ["Rock"],
            "styles": ["Test Pop"],
            "images": [{"type": "primary",
                           "uri": "https://example.invalid/cover.jpg"}],
            "tracklist": [
                {"position": "A1", "title": "One",
                 "duration": "3:20",
                 "identifiers": [
                     {"type": "ISRC", "value": "USAAA2600001"}],
                 "extraartists": [
                     {"name": "Ann", "role": "Written-By"},
                     {"name": "Bob", "role": "Words By"},
                     {"name": "Cyd", "role": "Lyrics By"},
                     {"name": "Dan", "role": "Producer"},
                 ]},
                {"position": "", "type_": "heading",
                 "title": "Bonus Section", "duration": ""},
                {"position": "Data", "title": "CD-ROM Film",
                 "duration": ""},
                {"position": "B1", "title": "Two",
                 "duration": "4:00",
                 "identifiers": [
                     {"type": "ISRC", "value": "USAAA2600002"}],
                 "artists": [{"name": "Test Band"},
                               {"name": "Guest Star"}],
                 "extraartists": [
                     {"name": "Eve", "role": "Vocals [Featured]"},
                 ]},
            ],
        }
        sdb = os.path.join(td, "synth.db")
        sconn = connect(sdb)
        migrate(sconn)
        # cover_slug names a vendored JPEG (dummy), so the cover asset
        # is the real bytes' hash, not a stand-in: pack_master must be
        # able to decode it, which is the positive art case below.
        seed_release(sconn, synth, cover_slug="dummy")
        upc = sconn.execute(
            "SELECT upc FROM release").fetchone()["upc"]
        check(upc == "012345678905",
              "map: Barcode digits become the UPC (%s)" % upc,
              "map: UPC wrong: %r" % upc)
        shares = [tuple(r) for r in sconn.execute(
            "SELECT writer, share FROM work_right ORDER BY writer")]
        check(shares == [("Ann", 34), ("Bob", 33), ("Cyd", 33)],
              "map: three writers split 34/33/33",
              "map: writer split wrong: %r" % (shares,))
        feats = [tuple(r) for r in sconn.execute(
            "SELECT r.title, a.name FROM recording_featuring f"
            " JOIN recording r ON r.id = f.recording_id"
            " JOIN artist a ON a.id = f.artist_id"
            " ORDER BY f.pos")]
        check(feats == [("Two", "Guest Star"), ("Two", "Eve")],
              "map: track artists[1:] + Featured role captured",
              "map: featurings wrong: %r" % (feats,))
        cov = sconn.execute(
            "SELECT c.cover_sha256, a.path, a.bytes FROM release_cover c"
            " JOIN asset a ON a.sha256 = c.cover_sha256").fetchone()
        check(cov is not None and cov["path"].endswith("dummy.jpg")
              and cov["bytes"] > 0,
              "map: vendored cover asset linked",
              "map: cover link wrong: %r" % (cov,))
        nrt = sconn.execute(
            "SELECT COUNT(*) AS n FROM release_track").fetchone()["n"]
        check(nrt == 2,
              "map: heading + Data session skipped (2 tracks)",
              "map: expected 2 tracks, got %d" % nrt)
        errs = check_conn(sconn)
        check(errs == [],
              "map: synthetic master passes check",
              "map: check refused: %r" % (errs,))
        # The positive art case: this release DOES record a cover, so it has
        # ONE art entry with both artefacts — a 176x176 medallion (the medallion
        # diameter, so the hero art needs no resampling) and a 52x52 tile (the
        # BROWSE grid cell), RGB444, dithered only at blit.
        # and nothing in the pack may be a panel level everywhere (that
        # would mean the picture was dithered at storage time). Its two
        # records share that one entry; neither carries art.
        img_s, _ = pp.pack_master(master_from_conn(sconn))
        entries = pp.art_entries(img_s)
        panel = {0, 5, 10, 15}

        def off_panel(p, w, h):
            for i in range(w * h):
                v = p[2 * i] | (p[2 * i + 1] << 8)
                if ((v >> 8) & 15) not in panel \
                        or ((v >> 4) & 15) not in panel \
                        or (v & 15) not in panel:
                    return True
            return False

        want = [(pp.ART_MEDALLION, pp.ART_KINDS[0][1]),
                (pp.ART_TILE, pp.ART_KINDS[1][1])]
        got = ([(kind, w) for kind, w, _h, _f, _p in entries[0][1]]
               if len(entries) == 1 else None)
        undithered = bool(entries) and all(
            off_panel(pl, w, h) for _k, w, h, _f, pl in entries[0][1])
        with_art = [rid for rid, ids in pp.record_frame_ids(img_s)
                    if 0x0009 in ids]
        check(len(entries) == 1 and got == want and undithered
              and with_art == [],
              "map: vendored cover -> %d art entry (%dx%d + %dx%d RGB444, "
              "not panel levels) shared by %d record(s)"
              % (len(entries), pp.ART_KINDS[0][1], pp.ART_KINDS[0][1],
                 pp.ART_KINDS[1][1], pp.ART_KINDS[1][1], nrt),
              "map FAILED: art wrong (entries=%r, geoms=%r, undithered=%r, "
              "records with art=%r)"
              % (len(entries), got, undithered, with_art))
        export_jsonl(sconn, os.path.join(td, "s1.jsonl"))
        sconn.close()
        with open(os.path.join(td, "s1.jsonl"), "rb") as fh:
            syn1 = fh.read()
        sconn = connect(sdb)
        seed_release(sconn, synth, cover_slug="dummy")
        export_jsonl(sconn, os.path.join(td, "s2.jsonl"))
        sconn.close()
        with open(os.path.join(td, "s2.jsonl"), "rb") as fh:
            syn2 = fh.read()
        check(syn1 == syn2,
              "map: synthetic reseed byte-identical",
              "map: synthetic reseed drift (%d vs %d bytes)"
              % (len(syn1), len(syn2)))

        # 9. the new named refusals: orphan featuring, orphan cover,
        # cover hash with no asset row.
        c = seeded_db(td, "m_feat.db")
        c.execute("INSERT INTO recording_featuring"
                  " (recording_id, pos, artist_id)"
                  " VALUES (9999, 0, 1)")
        c.commit()
        errs = check_conn(c)
        c.close()
        check(any("featuring points at missing recording" in e
                    for e in errs),
              "refusal OK: featuring points at missing recording",
              "refusal FAILED: orphan featuring accepted: %r" % (errs,))
        c = seeded_db(td, "m_cov.db")
        c.execute("INSERT INTO release_cover (release_id, cover_sha256)"
                  " VALUES (9999, '%s')" % ("ab" * 32,))
        c.commit()
        errs = check_conn(c)
        c.close()
        check(any("cover points at missing release" in e for e in errs),
              "refusal OK: cover points at missing release",
              "refusal FAILED: orphan cover accepted: %r" % (errs,))
        c = seeded_db(td, "m_covasset.db")
        rid = c.execute(
            "SELECT id FROM release ORDER BY id LIMIT 1"
        ).fetchone()["id"]
        c.execute("INSERT OR REPLACE INTO release_cover"
                  " (release_id, cover_sha256) VALUES (?, ?)",
                  (rid, "cd" * 32))
        c.commit()
        errs = check_conn(c)
        c.close()
        check(any("cover asset hash" in e for e in errs),
              "refusal OK: cover asset hash with no row",
              "refusal FAILED: dangling cover hash accepted: %r"
              % (errs,))

    if failures:
        print("SELFTEST: %d failure(s)" % failures)
        return 1
    print("SELFTEST: all green")
    return 0


class argns:
    def __init__(self, **kw):
        self.__dict__.update(kw)


def main(argv=None):
    ap = argparse.ArgumentParser(prog="picauthor")
    ap.add_argument("--db", default="master.db",
                    help="master SQLite DB (default: ./master.db)")
    ap.add_argument("--selftest", action="store_true")
    sub = ap.add_subparsers(dest="cmd")

    sub.add_parser("migrate", help="apply pending migrations")

    p = sub.add_parser("seed", help="seed a release (fixture|online)")
    p.add_argument("--fixture", default=DEFAULT_FIXTURE,
                   help="recorded Discogs fixture (default: Kind of Blue)")
    p.add_argument("--online", action="store_true",
                   help="fetch from api.discogs.com (needs --release-id)")
    p.add_argument("--release-id", type=int, default=None)

    p = sub.add_parser("seed-all", help="seed the whole catalog dir")
    p.add_argument("--dir", default=SEED_DIR,
                   help="directory of seed-*.json fixtures")
    p.add_argument("--online", action="store_true",
                   help="fetch missing fixtures from api.discogs.com"
                   " (needs DISCOGS_TOKEN; records them verbatim first)")
    p.add_argument("--refresh", action="store_true",
                   help="with --online, re-fetch even recorded fixtures")

    p = sub.add_parser("export", help="dump the master to JSONL")
    p.add_argument("-o", "--output", required=True)

    p = sub.add_parser("import", help="load a JSONL export into the DB")
    p.add_argument("input")

    p = sub.add_parser("pack", help="check then pack to a .pica image")
    p.add_argument("--jsonl", default=None,
                   help="pack this JSONL export instead of --db")
    p.add_argument("-o", "--output", required=True)
    # One budget, one authority: the packer's. A duplicated literal here is
    # how the shipped catalog came to be refused by a stale 256 KiB.
    p.add_argument("--budget", type=int, default=picapack().DEFAULT_BUDGET)

    sub.add_parser("check", help="run the pre-pack integrity gates")

    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.cmd == "migrate":
        return cmd_migrate(args)
    if args.cmd == "seed":
        return cmd_seed(args)
    if args.cmd == "seed-all":
        return cmd_seed_all(args)
    if args.cmd == "export":
        return cmd_export(args)
    if args.cmd == "import":
        return cmd_import(args)
    if args.cmd == "pack":
        return cmd_pack(args)
    if args.cmd == "check":
        return cmd_check(args)
    ap.print_usage(sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
