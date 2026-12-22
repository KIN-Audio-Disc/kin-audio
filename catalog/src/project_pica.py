"""Pica packer-master projection of a validated ``kin-release-song/1`` document.

Pica is a PoC projection, not an authority: this module never edits the frozen
v3 wire or the pica tree. It reads the canonical document, verifies it with the
canonical validator, and returns a master dict plus named losses. Track ids are
pack-local row ids (1..n), never canonical identity; identity remains
``(release_id, track_no)``, projected as ``(album_id, track_no)``.

Pure Python 3 stdlib plus the canonical ``src`` modules. No clock, RNG,
network, filesystem write or dependency install.
"""

from __future__ import annotations

import json
from pathlib import Path

from .validate import validate

__all__ = ["ProjectionRefusal", "project"]

_SCHEMA_PATH = Path(__file__).resolve().parent.parent / "schema" / "kin-release-song-1.json"
_ROLES = ["PRODUCER", "WRITER"]


class ProjectionRefusal(ValueError):
    """An invalid canonical document or an unsafe projection collision."""

    def __init__(self, refusals: list[str]):
        self.refusals = list(refusals)
        self.codes: list[str] = []
        for row in self.refusals:
            code = row.split(" ", 1)[0].rstrip(":")
            if code not in self.codes:
                self.codes.append(code)
        super().__init__(", ".join(self.refusals))


def _add(losses: list[str], code: str) -> None:
    if code not in losses:
        losses.append(code)


def _schema() -> dict:
    with _SCHEMA_PATH.open(encoding="utf-8") as handle:
        return json.load(handle)


def project(doc: dict) -> tuple[dict, list[str]]:
    """Return ``(pica_packer_master, losses)`` or raise ProjectionRefusal.

    The input is verified first; a single refusal prevents any projection.
    Losses are unique, deterministic names for data that has no lossless
    place in the frozen packer master (a USER credit role, a cover needing
    its RGB444 source). They are reported, never hidden in a guessed field.
    """
    refusals = validate(_schema(), doc)
    if refusals:
        raise ProjectionRefusal(refusals)

    release = doc["release"]
    songs = doc["songs"]
    cover = release.get("cover")
    losses: list[str] = []
    assets: set[str] = set()
    if cover is not None:
        assets.add(cover["sha256"])
        # The packer derives art from a vendored RGB444 source keyed by this
        # hash. The hash is not the source image, so say so explicitly.
        _add(losses, "ART_SOURCE_REQUIRED")

    vocabulary = sorted({tag for song in songs for tag in song["tags"]})
    tracks: list[dict] = []
    ordered = sorted(enumerate(songs),
                     key=lambda pair: (pair[1]["release_id"], pair[1]["track_no"]))
    for pack_id, (song_index, song) in enumerate(ordered, 1):
        audio = song["audio"]
        sha256 = audio.get("sha256")
        if sha256 is not None:
            assets.add(sha256)

        custom = {row["name"]: row["value"] for row in song.get("custom", [])}
        credits: list[dict] = []
        for index, credit in enumerate(song["credits"]):
            role = credit["role"]
            name = credit["name"]["canon"]
            if role in _ROLES:
                credits.append({"role": role, "name": name})
                continue
            key = "credit:" + credit["role_name"]["fold"]
            if key in custom:
                raise ProjectionRefusal([
                    f"DUPLICATE_PROJECTED_CUSTOM_NAME "
                    f"$.songs[{song_index}].credits[{index}].role_name: "
                    f"custom name {key!r} already exists"
                ])
            custom[key] = name
            _add(losses, "UNMAPPED_CREDIT_ROLE")

        identifiers = song["identifiers"]
        track: dict = {
            "id": pack_id,  # pack-local row id, NOT canonical identity
            "title": song["title"]["canon"],
            "line": song["line"]["canon"],
            "track_no": song["track_no"],
            "duration_s": song["duration_s"],
            "album_id": song["release_id"],
            "artist_id": 0,
            "art": 0,
            "audio": audio["asset_id"],
            "artists": [row["name"]["canon"] for row in
                        sorted(song["artists"], key=lambda row: row["order"])],
            "credits": credits,
            "label": release["label"]["canon"] if "label" in release else "",
            "tags": sorted(song["tags"]),
            "audio_codec": audio["codec"],
            "audio_channels": audio["channels"],
            "audio_sample_rate": audio["sample_rate_hz"],
        }
        if "bits_per_sample" in audio:
            track["audio_bits_per_sample"] = audio["bits_per_sample"]
        if "released" in release:
            track["released"] = dict(release["released"])
        if "isrc" in identifiers:
            track["isrc"] = identifiers["isrc"]
        if "iswc" in identifiers:
            track["iswc"] = identifiers["iswc"]
        if custom:
            track["custom"] = custom
        if sha256 is not None:
            track["audio_sha256"] = sha256
        tracks.append(track)

    master: dict = {
        "format_version": 2,
        "vocabulary": vocabulary,
        "roles": list(_ROLES),
        "releases": [dict({"id": release["release_id"], "title": release["title"]["canon"]},
                          **({"cover_sha256": cover["sha256"]} if cover is not None else {}))],
        "tracks": tracks,
        "assets": sorted(assets),
    }
    return master, losses
