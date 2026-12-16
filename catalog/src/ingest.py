"""ID3 → canonical ``kin-release-song/1`` mapper.

Identity comes only from the caller's explicit ``release_id``/``track_no`` pins:
never from TRCK, a path, a digest, an ISRC or an ID3v1 track ordinal. Every
source datum that cannot be projected safely is reported as a named loss; a
document that still fails the authority refuses as a whole with named refusals.
"""

from __future__ import annotations

import hashlib
import json
import re
from pathlib import Path

from .fold import FoldRefusal, fold
from .id3 import decode_text, parse_id3, text_split
from .validate import validate

__all__ = ["IngestRefusal", "ingest"]

_SCHEMA_PATH = Path(__file__).resolve().parent.parent / "schema" / "kin-release-song-1.json"
_V1_IDS = frozenset({"VTI2", "VTP1", "VALB", "VYER", "VCOM", "VTRK", "VGEN"})
_DATE = re.compile(r"(\d{4})-(\d{2})-(\d{2})\Z")


class IngestRefusal(ValueError):
    """Named refusals from pin checks or the canonical validator."""

    def __init__(self, refusals: list[str]):
        self.refusals = list(refusals)
        self.codes: list[str] = []
        for row in self.refusals:
            code = row.split(" ", 1)[0].rstrip(":")
            if code not in self.codes:
                self.codes.append(code)
        super().__init__(", ".join(self.codes))


def _add(losses: list[str], code: str) -> None:
    if code not in losses:
        losses.append(code)


def _schema() -> dict:
    with _SCHEMA_PATH.open(encoding="utf-8") as handle:
        return json.load(handle)


def _text_object(canon: str) -> dict:
    try:
        return {"canon": canon, "fold": fold(canon)}
    except FoldRefusal as exc:
        raise IngestRefusal([f"{exc.code} $.text: {exc.detail}"]) from None


def _values(frame) -> list[str]:
    """Decode a generic text frame, splitting ID3's NUL-separated values."""
    out = []
    for raw in text_split(frame.value, frame.encoding):
        text = decode_text(raw, frame.encoding, frame.id)
        if text:
            out.append(text)
    return out


def _first_value(frames: list, ids: set[str]) -> str | None:
    for frame in frames:
        if frame.id in ids:
            values = _values(frame)
            if values:
                return values[0]
    return None


def _all_values(frames: list, ids: set[str]) -> list[str]:
    out: list[str] = []
    for frame in frames:
        if frame.id in ids:
            out.extend(_values(frame))
    return out


def _date(raw: str | None) -> dict | None:
    """Only a full YYYY-MM-DD date is authoritative; never invent m/d."""
    if not raw:
        return None
    match = _DATE.match(raw.strip())
    if match is None:
        return None
    year, month, day = (int(part) for part in match.groups())
    if not (1 <= month <= 12 and 1 <= day <= 31):
        return None
    return {"y": year, "m": month, "d": day}


def _cover(art_json: dict | None, image: bytes) -> tuple[dict | None, bool]:
    """Build release.cover from caller-supplied RGB444 descriptors."""
    if not isinstance(art_json, dict) or not art_json:
        return None, True
    rows = art_json.get("art")
    descriptors = rows if isinstance(rows, list) and rows else [art_json]
    art = []
    for descriptor in descriptors:
        if not isinstance(descriptor, dict):
            raise IngestRefusal(["BAD_ART_DESCRIPTOR: cover descriptor must be an object"])
        width, height = descriptor.get("w"), descriptor.get("h")
        if not all(isinstance(value, int) and not isinstance(value, bool) and value > 0
                   for value in (width, height)):
            raise IngestRefusal(["BAD_ART_DESCRIPTOR: positive integer w and h are required"])
        expected = 2 * width * height
        if "bytes" in descriptor and descriptor["bytes"] != expected:
            raise IngestRefusal([f"BAD_ART_DESCRIPTOR: bytes must be {expected}"])
        if "fmt" in descriptor and descriptor["fmt"] != 1:
            raise IngestRefusal(["BAD_ART_DESCRIPTOR: fmt must be 1 (RGB444)"])
        art.append({
            "kind": descriptor.get("kind"),
            "sha256": descriptor.get("sha256"),
            "w": width,
            "h": height,
            "fmt": 1,
            "bytes": expected,
        })
    return {"sha256": hashlib.sha256(image).hexdigest(), "art": art}, False


def ingest(data: bytes, *, release_id: int, track_no: int, duration_s: int,
           channels: int, sample_rate_hz: int, allow_v1: bool = False,
           cover_art_json: dict | None = None) -> tuple[dict, list[str]]:
    """Return ``(canonical_document, loss_report)`` or raise IngestRefusal."""
    for name, value in (("release_id", release_id), ("track_no", track_no),
                        ("duration_s", duration_s)):
        if not isinstance(value, int) or isinstance(value, bool) or value < 1:
            raise IngestRefusal([f"MISSING_PIN: {name} must be a positive integer pin"])
    if (not isinstance(channels, int) or isinstance(channels, bool) or
            not isinstance(sample_rate_hz, int) or isinstance(sample_rate_hz, bool)):
        raise IngestRefusal(["MISSING_PIN: channels and sample_rate_hz must be integers"])

    raw = bytes(data)
    document = parse_id3(raw)
    end = len(raw) - 128 if document.v1 else len(raw)
    audio = raw[document.v2_end:end]
    digest = hashlib.sha256(audio).hexdigest()

    losses: list[str] = []
    v2_frames = [frame for frame in document.frames if frame.id not in _V1_IDS]
    v1_frames = [frame for frame in document.frames if frame.id in _V1_IDS]
    if document.v1 and not allow_v1:
        _add(losses, "UNMAPPED_ID3V1")
    usable = v2_frames + (v1_frames if allow_v1 else [])

    release: dict = {"release_id": release_id}
    song: dict = {
        "release_id": release_id,
        "track_no": track_no,
        "credits": [],
        "duration_s": duration_s,
        "audio": {
            "codec": "MP3",
            "channels": channels,
            "sample_rate_hz": sample_rate_hz,
            "asset_id": int(digest[:8], 16),
            "sha256": digest,
            "key": f"audio/{digest}.mp3",
            "bytes": len(audio),
        },
    }

    title = _first_value(usable, {"TIT2", "TT2", "VTI2"})
    if title is not None:
        song["title"] = _text_object(title)
    album = _first_value(usable, {"TALB", "TAL", "VALB"})
    if album is not None:
        release["title"] = _text_object(album)
    artists = _all_values(usable, {"TPE1", "TP1", "VTP1"})
    if artists:
        song["artists"] = [
            {"name": _text_object(name), "order": index}
            for index, name in enumerate(artists)
        ]
        song["line"] = _text_object(artists[0])
    display_artist = _first_value(v2_frames, {"TPE2", "TP2"})
    if display_artist is None and artists:
        display_artist = artists[0]
        _add(losses, "UNMAPPED_TPE2")
    if display_artist is not None:
        release["display_artist"] = _text_object(display_artist)

    tdrc_raw = _first_value(v2_frames, {"TDRC"})
    year_raw = _first_value(usable, {"TYER", "TYE", "VYER"})
    tdrc, year = _date(tdrc_raw), _date(year_raw)
    if tdrc is not None and year is not None and tdrc["y"] != year["y"]:
        raise IngestRefusal([
            f"AMBIGUOUS_DATE TDRC year {tdrc['y']} disagrees with TYER year {year['y']}"])
    released = tdrc or year
    if released is not None:
        release["released"] = released
    if released is None:
        for raw in (tdrc_raw, year_raw):
            if raw:
                _add(losses, "UNMAPPED_TDRC")

    tags: list[str] = []
    for term in _all_values(usable, {"TCON", "TCO", "VGEN"}):
        try:
            folded = fold(term)
        except FoldRefusal:
            _add(losses, "UNMAPPED_TAG")
            continue
        if folded and folded not in tags:
            tags.append(folded)
    song["tags"] = tags

    identifiers: dict = {}
    isrc = _first_value(v2_frames, {"TSRC", "TRC"})
    if isrc is not None:
        identifiers["isrc"] = isrc.strip()
    song["identifiers"] = identifiers

    song["provenance"] = {
        "source_refs": [
            {"system": "pin", "key": f"release_id={release_id}"},
            {"system": "pin", "key": f"track_no={track_no}"},
        ],
        "id3": [{
            "id": frame.id,
            "encoding": frame.encoding,
            "language": frame.language,
            "description": frame.description,
            "flags": frame.flags,
            "value_base64": frame.base64,
        } for frame in v2_frames],
    }

    custom = []
    for frame in v2_frames:
        if frame.id not in ("TXXX", "TXX"):
            continue
        try:
            name = fold(frame.description)
        except FoldRefusal:
            _add(losses, "UNMAPPED_TXXX")
            continue
        custom.append({
            "name": name,
            "value": decode_text(frame.value, frame.encoding, frame.id),
        })
    if custom:
        song["custom"] = custom

    for frame in usable:
        if frame.id in ("COMM", "COM", "VCOM"):
            _add(losses, "UNMAPPED_COMM")
        elif frame.id in ("POPM", "POP"):
            _add(losses, "UNMAPPED_POPM")
        elif frame.id in ("TRCK", "TRK", "VTRK"):
            _add(losses, "AMBIGUOUS_TRACK_KEY")

    apic_frames = [frame for frame in v2_frames if frame.id in ("APIC", "PIC")]
    if apic_frames:
        cover, unmapped = _cover(cover_art_json, apic_frames[0].value)
        if unmapped or cover is None:
            _add(losses, "UNMAPPED_APIC")
        else:
            release["cover"] = cover
        if len(apic_frames) > 1:
            _add(losses, "UNMAPPED_APIC")

    doc = {"schema": "kin-release-song/1", "release": release, "songs": [song]}
    refusals = validate(_schema(), doc)
    if refusals:
        raise IngestRefusal(refusals)
    return doc, losses
