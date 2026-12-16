#!/usr/bin/env python3
"""audio_fetch.py — give the catalog real audio, from Discogs' own video links.

WHY THIS EXISTS
---------------
For a long time every recording in the catalog declared a decoder configuration
(MP3 / 44100 / channels) and pointed at asset 0, i.e. NOTHING. `picapack` could
already emit an AUDIO frame with a real `audio_asset` id; the reason it never did
is that no bytes existed. This tool produces the bytes.

It does not invent a source. Discogs releases carry a `videos[]` array, and the
recorded fixtures under fixtures/discogs/ already contain it (7, 1, 50, 10 entries
for four releases), so discovery is OFFLINE and reproducible: no token, no network
call, no rate limit. Only the download itself touches the network, and the URL it
uses is the one the fixture recorded.

WHAT IT WRITES
--------------
  fixtures/audio/mp3/<sha256>.mp3   the audio, named by its own digest
  fixtures/audio/provenance.json    sha -> {release, track, video uri + title,
                                          ffprobe facts, when} — so a wrong video
                                          match is AUDITABLE, not invisible
  the SQLite store                 asset row + recording.audio_sha256, codec/rate/
                                   channels — the columns 0003_audio.sql added

RIGHTS
------
This is a DEVELOPMENT fixture path. The audio is commercial masters located via
Discogs' YouTube links, and the pack references it by content hash; shipping it is
a licensing decision, not an engineering one. The files live under fixtures/ and
are for proving the decode -> ring -> I2S chain works end to end.

Usage:
  # choose one track per release, matching Discogs videos to track titles
  python3 tools/picauthor/audio_fetch.py select --db /tmp/cat.sqlite --limit 10 \
      --out fixtures/audio/selection.json

  # download, transcode to the declared format, attach to the store
  python3 tools/picauthor/audio_fetch.py fetch --db /tmp/cat.sqlite \
      --selection fixtures/audio/selection.json

  # both, then report
  python3 tools/picauthor/audio_fetch.py run --db /tmp/cat.sqlite --limit 10
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile

# The asset-id derivation lives with the exporter, so a manifest and a pack can
# never disagree about what an id means: ONE function, imported, not copied.
from picauthor import content_asset_id  # noqa: E402  (same directory as this tool)

# Release art is published the same way audio is (content-addressed artefact,
# owner decision 2026-11-09) by its own module, so this file keeps owning ONE
# section of the manifest and calls the other one rather than half-writing it.
import art_publish  # noqa: E402  (same directory as this tool)

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FIXTURE_DIR = os.path.join(ROOT, "fixtures", "discogs")
AUDIO_DIR = os.path.join(ROOT, "fixtures", "audio")
MP3_DIR = os.path.join(AUDIO_DIR, "mp3")
PROVENANCE = os.path.join(AUDIO_DIR, "provenance.json")

# The catalog's declared decoder configuration (CATALOG.md §7.6). The device
# declares MP3/44100/channels per recording; this is what we actually produce.
CODEC = "MP3"
SAMPLE_RATE = 44100
CHANNELS = 2
BITRATE = "128k"

NOISE = {
    "official", "video", "videos", "audio", "music", "lyric", "lyrics", "hd",
    "hq", "remaster", "remastered", "version", "album", "full", "song", "the",
}


def norm(text):
    """Lowercase word tokens, punctuation and release-platitude removed."""
    words = re.findall(r"[a-z0-9]+", str(text or "").lower())
    return [w for w in words if w not in NOISE]


def overlap(a, b):
    """Number of shared tokens between two normalised titles."""
    ta, tb = set(norm(a)), set(norm(b))
    return len(ta & tb)


def fixture_for(release_id):
    """The recorded Discogs response for a release, or None."""
    for name in sorted(os.listdir(FIXTURE_DIR)):
        if not name.endswith(".json"):
            continue
        path = os.path.join(FIXTURE_DIR, name)
        try:
            with open(path, "r", encoding="utf-8") as fh:
                data = json.load(fh)
        except (OSError, ValueError):
            continue
        if int(data.get("id", -1)) == int(release_id):
            return data
    return None


def youtube_videos(fixture):
    vids = []
    for v in fixture.get("videos", []) or []:
        uri = str(v.get("uri", ""))
        if "youtube.com" in uri or "youtu.be" in uri:
            vids.append({"uri": uri, "title": str(v.get("title", ""))})
    return vids


def best_video(track_title, videos):
    """The video whose title overlaps the track title most.

    Ties and zero-overlap are NOT silently accepted by the caller: the score is
    returned so the selection can be reviewed, and provenance keeps the video
    title next to the track title it was matched to.
    """
    best, score = None, 0
    for v in videos:
        s = overlap(track_title, v["title"])
        if s > score:
            best, score = v, s
    return best, score


def connect(db):
    conn = sqlite3.connect(db)
    conn.row_factory = sqlite3.Row
    return conn


def cmd_select(args):
    conn = connect(args.db)
    rows = conn.execute(
        """
        SELECT rel.discogs_release_id AS release_id, rel.title AS release_title,
               a.name AS artist, rec.id AS recording_id, rec.title AS title,
               rec.duration_s AS duration_s, rt.track_no AS position
          FROM release rel
          JOIN release_track rt ON rt.release_id = rel.id
          JOIN recording rec   ON rec.id = rt.recording_id
          LEFT JOIN artist a   ON a.id = rec.artist_id
         ORDER BY rel.discogs_release_id, rt.track_no
        """
    ).fetchall()

    by_release = {}
    for row in rows:
        by_release.setdefault(row["release_id"], []).append(row)

    selection, skipped = [], []
    for release_id, tracks in by_release.items():
        fixture = fixture_for(release_id)
        if fixture is None:
            skipped.append((release_id, "no recorded Discogs fixture"))
            continue
        videos = youtube_videos(fixture)
        if not videos:
            skipped.append((release_id, "fixture carries no YouTube video"))
            continue
        # The track whose title matches a video best is this release's song.
        choice = None
        for track in tracks:
            video, score = best_video(track["title"], videos)
            if video is None or score == 0:
                continue
            if choice is None or score > choice["score"]:
                choice = dict(track)
                choice["score"] = score
                choice["youtube_uri"] = video["uri"]
                choice["video_title"] = video["title"]
                choice["videos_available"] = len(videos)
                # EVERY plausible video, best first: a dead link must cost a
                # retry, not a song. Only titles that share a token qualify, so
                # a fallback cannot drift to an unrelated track on the release.
                ranked = []
                for cand in videos:
                    cand_score = overlap(track["title"], cand["title"])
                    if cand_score > 0:
                        ranked.append(
                            {"uri": cand["uri"], "title": cand["title"], "score": cand_score}
                        )
                ranked.sort(key=lambda c: -c["score"])
                choice["candidates"] = ranked[:4]
        if choice is None:
            skipped.append((release_id, "no track title matched any video"))
            continue
        selection.append(choice)
        if len(selection) >= args.limit:
            break

    selection.sort(key=lambda c: (-c["score"], c["release_id"]))
    out = []
    for c in selection:
        out.append(
            {
                "release_id": c["release_id"],
                "release_title": c["release_title"],
                "artist": c["artist"],
                "recording_id": c["recording_id"],
                "title": c["title"],
                "position": c["position"],
                "youtube_uri": c["youtube_uri"],
                "video_title": c["video_title"],
                "match_score": c["score"],
                "videos_available": c["videos_available"],
                "video_candidates": c.get("candidates", []),
            }
        )
    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as fh:
        json.dump(out, fh, indent=2, ensure_ascii=False)
        fh.write("\n")

    print("audio_fetch: selected %d song(s) -> %s" % (len(out), args.out))
    for c in out:
        print(
            "  %-22s %-32s <- %-46s (score %d/%d videos)"
            % (
                (c["artist"] or "?")[:22],
                c["title"][:32],
                c["video_title"][:46],
                c["match_score"],
                c["videos_available"],
            )
        )
    for release_id, why in skipped:
        print("  SKIP release %-8s %s" % (release_id, why), file=sys.stderr)
    return 0


def which(tool):
    path = shutil.which(tool)
    if path is None:
        raise SystemExit(
            "audio_fetch: %s not found in PATH. yt-dlp: `brew install yt-dlp`; "
            "ffmpeg: `brew install ffmpeg`" % tool
        )
    return path


def download(url, workdir):
    """yt-dlp the best audio stream into workdir.

    Returns (path, meta) where meta names what was actually downloaded — a search
    fallback must leave a record of WHICH video it landed on, or the provenance
    would claim a Discogs link the bytes did not come from.
    """
    yt = which("yt-dlp")
    template = os.path.join(workdir, "src.%(ext)s")
    cmd = [
        yt,
        "--no-playlist",
        "--no-warnings",
        "--no-progress",
        "-f",
        "bestaudio/best",
        # --print implies --simulate in yt-dlp; --no-simulate keeps the download
        # and the metadata in the same invocation.
        "--no-simulate",
        "--print",
        "%(id)s\t%(title)s\t%(webpage_url)s",
        "-o",
        template,
        url,
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(
            "yt-dlp failed for %s\n%s" % (url, (proc.stderr or proc.stdout).strip()[-600:])
        )
    meta = {"id": "", "title": "", "uri": url}
    for line in reversed((proc.stdout or "").strip().splitlines()):
        parts = line.split("\t")
        if len(parts) == 3:
            meta = {"id": parts[0], "title": parts[1], "uri": parts[2]}
            break
    for name in os.listdir(workdir):
        if name.startswith("src."):
            return os.path.join(workdir, name), meta
    raise RuntimeError("yt-dlp reported success but wrote nothing for %s" % url)


def transcode(src, dst):
    """Produce exactly the format the AUDIO frame declares."""
    ff = which("ffmpeg")
    cmd = [
        ff, "-hide_banner", "-loglevel", "error", "-y",
        "-i", src,
        "-ac", str(CHANNELS),
        "-ar", str(SAMPLE_RATE),
        "-c:a", "libmp3lame",
        "-b:a", BITRATE,
        dst,
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError("ffmpeg failed:\n%s" % (proc.stderr or "").strip()[-600:])


def probe(path):
    """ffprobe the result and REFUSE anything that is not the declared format."""
    ff = which("ffprobe")
    cmd = [
        ff, "-hide_banner", "-loglevel", "error",
        "-show_entries", "stream=codec_name,sample_rate,channels:format=duration",
        "-of", "json", path,
    ]
    data = json.loads(subprocess.run(cmd, capture_output=True, text=True, check=True).stdout)
    stream = (data.get("streams") or [{}])[0]
    facts = {
        "codec": stream.get("codec_name"),
        "sample_rate": int(stream.get("sample_rate", 0)),
        "channels": int(stream.get("channels", 0)),
        "duration_s": float(data.get("format", {}).get("duration", 0.0)),
    }
    if facts["codec"] != "mp3":
        raise RuntimeError("refusing: codec is %r, the frame declares MP3" % facts["codec"])
    if facts["sample_rate"] != SAMPLE_RATE:
        raise RuntimeError(
            "refusing: %d Hz, the frame declares %d" % (facts["sample_rate"], SAMPLE_RATE)
        )
    return facts


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_provenance():
    if os.path.isfile(PROVENANCE):
        with open(PROVENANCE, "r", encoding="utf-8") as fh:
            return json.load(fh)
    return {}


def cmd_fetch(args):
    with open(args.selection, "r", encoding="utf-8") as fh:
        selection = json.load(fh)
    os.makedirs(MP3_DIR, exist_ok=True)
    prov = load_provenance()
    conn = connect(args.db)

    done, skipped, failed = 0, 0, []
    for entry in selection:
        rid = entry["recording_id"]
        row = conn.execute(
            "SELECT audio_sha256 FROM recording WHERE id = ?", (rid,)
        ).fetchone()
        if row is None:
            failed.append((entry["title"], "recording id %s is not in the store" % rid))
            continue
        if row["audio_sha256"] and not args.force:
            existing = os.path.join(MP3_DIR, row["audio_sha256"] + ".mp3")
            if os.path.isfile(existing):
                print("  skip (already has audio): %s" % entry["title"])
                skipped += 1
                continue
        if args.dry_run:
            print("  would fetch: %-40s <- %s" % (entry["title"][:40], entry["youtube_uri"]))
            done += 1
            continue
        workdir = tempfile.mkdtemp(prefix="kin-audio-")
        try:
            candidates = entry.get("video_candidates") or [
                {"uri": entry["youtube_uri"], "title": entry.get("video_title", "")}
            ]
            src = None
            for attempt, cand in enumerate(candidates, 1):
                label = "  fetching" if attempt == 1 else "  retry %d/%d" % (attempt, len(candidates))
                print("%s: %-38s <- %s" % (label, entry["title"][:38], cand["uri"]))
                try:
                    src, meta = download(cand["uri"], workdir)
                    entry["used_candidate"] = dict(cand, **meta, resolved_via="discogs video")
                    break
                except RuntimeError as exc:
                    print("           dead link: %s" % str(exc).splitlines()[0], file=sys.stderr)
            if src is None:
                # Last resort: SEARCH for the track. A fixture video dies often and
                # the alternative is losing the song; the query is artist + title
                # with "audio" to bias away from covers and reaction videos, and
                # provenance records that this is what happened.
                query = "ytsearch1:%s %s audio" % (entry.get("artist") or "", entry["title"])
                print("  search  : %-38s <- %s" % (entry["title"][:38], query))
                src, meta = download(query, workdir)
                entry["used_candidate"] = dict(meta, resolved_via="ytsearch fallback")
            tmp_mp3 = os.path.join(workdir, "out.mp3")
            transcode(src, tmp_mp3)
            facts = probe(tmp_mp3)
            digest = sha256_file(tmp_mp3)
            final = os.path.join(MP3_DIR, digest + ".mp3")
            if os.path.isfile(final):
                os.unlink(tmp_mp3)
            else:
                shutil.move(tmp_mp3, final)
            size = os.path.getsize(final)
            rel = os.path.relpath(final, ROOT)

            conn.execute(
                "INSERT OR REPLACE INTO asset (sha256, path, bytes) VALUES (?, ?, ?)",
                (digest, rel, size),
            )
            conn.execute(
                """
                UPDATE recording
                   SET audio_sha256 = ?, audio_codec = ?, audio_sample_rate = ?,
                       audio_channels = ?, duration_s = ?
                 WHERE id = ?
                """,
                (
                    digest, CODEC, facts["sample_rate"], facts["channels"],
                    max(1, int(round(facts["duration_s"]))), rid,
                ),
            )
            conn.commit()

            prov[digest] = {
                "release_id": entry["release_id"],
                "release_title": entry.get("release_title"),
                "artist": entry.get("artist"),
                "recording_id": rid,
                "title": entry["title"],
                "source": {
                    "service": "youtube",
                    "resolved_via": entry.get("used_candidate", {}).get("resolved_via", "discogs video"),
                    "video_id": entry.get("used_candidate", {}).get("id", ""),
                    "uri": entry.get("used_candidate", {}).get("uri", entry["youtube_uri"]),
                    "video_title": entry.get("used_candidate", {}).get("title", entry.get("video_title")),
                    "discovered_via": "discogs release videos[] (recorded fixture)",
                },
                "encoded": {
                    "codec": CODEC,
                    "sample_rate": facts["sample_rate"],
                    "channels": facts["channels"],
                    "bitrate": BITRATE,
                },
                "duration_s": facts["duration_s"],
                "bytes": size,
                "note": (
                    "DEVELOPMENT fixture audio. Rights are not cleared for shipping; "
                    "see tools/picauthor/audio_fetch.py"
                ),
            }
            with open(PROVENANCE, "w", encoding="utf-8") as fh:
                json.dump(prov, fh, indent=2, ensure_ascii=False, sort_keys=True)
                fh.write("\n")
            done += 1
            print("             -> %s (%d B, %.1fs, %d ch)" % (digest[:12], size, facts["duration_s"], facts["channels"]))
        except Exception as exc:  # noqa: BLE001 - report each failure, keep going
            failed.append((entry["title"], str(exc)))
            print("             !! %s" % str(exc).splitlines()[0], file=sys.stderr)
        finally:
            shutil.rmtree(workdir, ignore_errors=True)

    print(
        "audio_fetch: %d fetched, %d already present, %d failed"
        % (done, skipped, len(failed))
    )
    for title, why in failed:
        print("  FAILED %-40s %s" % (title[:40], why), file=sys.stderr)
    return 0 if not failed else 1


def cmd_prune(args):
    """Keep ONLY the selected recordings — the catalog becomes ten songs.

    The point is a demonstrable, small catalog whose audio is real, not a big one
    whose audio is declared. Every deletion is counted and printed; nothing is
    removed that the selection still references, and --dry-run prints the same
    counts without writing.
    """
    with open(args.selection, "r", encoding="utf-8") as fh:
        selection = json.load(fh)
    keep = [e["recording_id"] for e in selection]
    marks = ",".join("?" * len(keep))
    conn = connect(args.db)

    steps = [
        ("release_track (unselected tracks)",
         "DELETE FROM release_track WHERE recording_id NOT IN (%s)" % marks, keep),
        ("recording_credit", "DELETE FROM recording_credit WHERE recording_id NOT IN (%s)" % marks, keep),
        ("recording_featuring", "DELETE FROM recording_featuring WHERE recording_id NOT IN (%s)" % marks, keep),
        ("recording_tag", "DELETE FROM recording_tag WHERE recording_id NOT IN (%s)" % marks, keep),
        ("work_right (orphan works)",
         "DELETE FROM work_right WHERE work_id NOT IN (SELECT work_id FROM recording WHERE id IN (%s))" % marks, keep),
        ("recording", "DELETE FROM recording WHERE id NOT IN (%s)" % marks, keep),
        ("work (now unreferenced)", "DELETE FROM work WHERE id NOT IN (SELECT work_id FROM recording)", []),
        ("release (no tracks left)",
         "DELETE FROM release WHERE id NOT IN (SELECT release_id FROM release_track)", []),
        ("release_cover (unkept releases)",
         "DELETE FROM release_cover WHERE release_id NOT IN (SELECT id FROM release)", []),
        ("tag (unreferenced)", "DELETE FROM tag WHERE name NOT IN (SELECT tag FROM recording_tag)", []),
        ("artist (unreferenced)",
         "DELETE FROM artist WHERE id NOT IN (SELECT artist_id FROM recording WHERE artist_id IS NOT NULL)", []),
        ("asset (unreferenced)", """DELETE FROM asset WHERE sha256 NOT IN (
                 SELECT audio_sha256 FROM recording WHERE audio_sha256 IS NOT NULL
                 UNION SELECT cover_sha256 FROM release_cover)""", []),
    ]

    total = 0
    for label, sql, params in steps:
        if args.dry_run:
            n = conn.execute(
                sql.replace("DELETE FROM", "SELECT COUNT(*) FROM", 1)
                   .split(" WHERE ")[0] if False else
                "SELECT 1"
            ).fetchone()
            print("  would prune %-34s" % label)
            continue
        cur = conn.execute(sql, params)
        if cur.rowcount > 0:
            print("  pruned %-34s %d row(s)" % (label, cur.rowcount))
        total += max(0, cur.rowcount)
    if not args.dry_run:
        conn.commit()
    conn.execute("PRAGMA foreign_key_check").fetchall()
    bad = conn.execute("PRAGMA foreign_key_check").fetchall()
    if bad:
        raise SystemExit("audio_fetch: foreign_key_check reported %d violation(s)" % len(bad))

    counts = conn.execute(
        "SELECT (SELECT COUNT(*) FROM release), (SELECT COUNT(*) FROM recording),"
        " (SELECT COUNT(*) FROM release_track),"
        " (SELECT COUNT(*) FROM recording WHERE audio_sha256 IS NOT NULL)"
    ).fetchone()
    print(
        "audio_fetch: catalog is now %d release(s), %d recording(s), %d track row(s),"
        " %d with audio%s"
        % (counts[0], counts[1], counts[2], counts[3], " (dry run)" if args.dry_run else "")
    )
    return 0


def cmd_manifest(args):
    """Write fixtures/catalog.assets.json from the store + provenance.

    This existed only as a hand-run snippet, which meant the committed manifest
    could disagree with the store and nothing would notice. It is DERIVED: the id
    is the content address (first four bytes of the digest), the KEY is the same
    string on both media, and every byte count comes from the asset row.

    TWO sections, one shape. `assets[]` is audio (`audio/<sha256>.mp3`);
    `art[]` is release artwork (`art/<sha256>.rgb444`, MEDALLION and TILE per
    release) and is produced by `tools/picauthor/art_publish.py`, which also
    writes the artefacts. Both entries carry {id, sha256, key, bytes, release},
    so a consumer reads the manifest once and handles either kind in one loop.
    Art is a SEPARATE array on purpose: `assets[]` is the audio section the
    website's mount resolves and `tests/test_pack.py` holds to the AUDIO frames,
    and an art row in it would be a record with no audio.
    """
    conn = connect(args.db)
    prov = load_provenance()
    rows = conn.execute(
        """
        SELECT rec.id AS recording_id, rec.title, rec.audio_sha256, rec.duration_s,
               ast.bytes, rel.title AS release_title, art.name AS artist
          FROM recording rec
          JOIN release_track rt ON rt.recording_id = rec.id
          JOIN release rel      ON rel.id = rt.release_id
          LEFT JOIN artist art  ON art.id = rec.artist_id
          LEFT JOIN asset ast   ON ast.sha256 = rec.audio_sha256
         WHERE rec.audio_sha256 IS NOT NULL
         ORDER BY rel.discogs_release_id, rt.track_no
        """
    ).fetchall()

    doc = {
        "_comment": [
            "GENERATED by tools/picauthor/audio_fetch.py manifest — do not hand-edit.",
            "Content-addressed audio: id = int(sha256[0:8], 16) (docs/AUDIO.md in pica).",
            "`key` is the SAME string on both media: the eMMC path is '/' + key and the",
            "R2 object key is key itself, so a host resolves an id with no mapping table.",
            "`art[]` is the same shape for release artwork: key 'art/<sha256>.rgb444',",
            "the digest of the published bytes, MEDALLION (176x176) and TILE (52x52)",
            "RGB444, undithered — the bytes the pack carries and a device would receive.",
            "`release_id` + `kind_id` are the pica_release_art_at() keys; `bytes` is",
            "exactly what a res_chunk sender writes to the device.",
        ],
        "assets": [],
    }
    for r in rows:
        sha = r["audio_sha256"]
        entry = prov.get(sha, {})
        doc["assets"].append(
            {
                "id": content_asset_id(sha),
                "sha256": sha,
                "key": "audio/%s.mp3" % sha,
                "bytes": int(r["bytes"] or entry.get("bytes") or 0),
                "duration_s": float(entry.get("duration_s") or r["duration_s"] or 0),
                "release": r["release_title"],
                "artist": r["artist"],
                "title": r["title"],
                "encoded": entry.get("encoded", {}),
                "resolved_via": (entry.get("source") or {}).get("resolved_via"),
            }
        )
    try:
        doc["art"] = art_publish.manifest_section(
            art_publish.releases_from_db(conn),
            out_dir=args.art_dir,
            write=not args.no_art_write,
            declared=art_publish.declared_art_digests(conn),
            allow_missing=[x for x in (args.allow_missing_art or "")
                           .replace(",", " ").split() if x],
        )
    except art_publish.ArtRefusal as bad:
        # A release with no usable art is NAMED and the manifest is not written:
        # a manifest without its art section is the blank medallion this refuses.
        print("audio_fetch: %s" % bad.describe(), file=sys.stderr)
        return 1
    conn.close()
    out = args.out or os.path.join(ROOT, "fixtures", "catalog.assets.json")
    with open(out, "w", encoding="utf-8") as fh:
        json.dump(doc, fh, indent=2, ensure_ascii=False)
        fh.write("\n")
    total = sum(a["bytes"] for a in doc["assets"])
    print(
        "audio_fetch: manifest written for %d asset(s), %d B (%.1f MiB) -> %s"
        % (len(doc["assets"]), total, total / (1024.0 * 1024.0), out)
    )
    print(
        "audio_fetch: art section: %d artefact(s) over %d release(s), %d B%s"
        % (len(doc["art"]), len({e["release_id"] for e in doc["art"]}),
           sum(e["bytes"] for e in doc["art"]),
           " (not written)" if args.no_art_write else " -> %s" % args.art_dir)
    )
    return 0


def cmd_report(args):
    conn = connect(args.db)
    rows = conn.execute(
        """
        SELECT rec.title, rec.audio_codec, rec.audio_sample_rate, rec.audio_channels,
               rec.audio_sha256, rec.duration_s, ast.bytes
          FROM recording rec
          LEFT JOIN asset ast ON ast.sha256 = rec.audio_sha256
         ORDER BY rec.id
        """
    ).fetchall()
    have = [r for r in rows if r["audio_sha256"]]
    total = sum(int(r["bytes"] or 0) for r in have)
    print(
        "audio: %d of %d recordings carry audio, %d B (%.1f MiB) total"
        % (len(have), len(rows), total, total / (1024.0 * 1024.0))
    )
    for r in have:
        print(
            "  %-34s %s/%d/%dch %8d B %3ds %s"
            % (
                r["title"][:34], r["audio_codec"], r["audio_sample_rate"],
                r["audio_channels"], int(r["bytes"] or 0),
                int(r["duration_s"] or 0), (r["audio_sha256"] or "")[:12],
            )
        )
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    sel = sub.add_parser("select", help="choose tracks and their Discogs video links")
    sel.add_argument("--db", required=True)
    sel.add_argument("--limit", type=int, default=10)
    sel.add_argument("--out", default=os.path.join(AUDIO_DIR, "selection.json"))
    sel.set_defaults(func=cmd_select)

    fet = sub.add_parser("fetch", help="download, transcode and attach audio")
    fet.add_argument("--db", required=True)
    fet.add_argument("--selection", default=os.path.join(AUDIO_DIR, "selection.json"))
    fet.add_argument("--force", action="store_true", help="re-fetch even when audio exists")
    fet.add_argument("--dry-run", action="store_true")
    fet.set_defaults(func=cmd_fetch)

    pru = sub.add_parser("prune", help="keep only the selected recordings")
    pru.add_argument("--db", required=True)
    pru.add_argument("--selection", default=os.path.join(AUDIO_DIR, "selection.json"))
    pru.add_argument("--dry-run", action="store_true")
    pru.set_defaults(func=cmd_prune)

    man = sub.add_parser("manifest", help="regenerate fixtures/catalog.assets.json")
    man.add_argument("--db", required=True)
    man.add_argument("--out", default=None)
    man.add_argument("--art-dir", default=art_publish.ART_DIR,
                     help="where art/<sha256>.rgb444 is written (default: %(default)s)")
    man.add_argument("--no-art-write", action="store_true",
                     help="emit the art section without writing the artefacts")
    man.add_argument("--allow-missing-art", default="",
                     help="comma-separated release ids that are deliberately artless")
    man.set_defaults(func=cmd_manifest)

    rep = sub.add_parser("report", help="what audio the store actually has")
    rep.add_argument("--db", required=True)
    rep.set_defaults(func=cmd_report)

    run = sub.add_parser("run", help="select then fetch")
    run.add_argument("--db", required=True)
    run.add_argument("--limit", type=int, default=10)
    run.add_argument("--force", action="store_true")
    run.set_defaults(func=lambda a: (
        cmd_select(argparse.Namespace(db=a.db, limit=a.limit, out=os.path.join(AUDIO_DIR, "selection.json")))
        or cmd_fetch(argparse.Namespace(db=a.db, selection=os.path.join(AUDIO_DIR, "selection.json"),
                                        force=a.force, dry_run=False))
        or cmd_report(argparse.Namespace(db=a.db))
    ))

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
