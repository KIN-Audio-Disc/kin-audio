#!/usr/bin/env python3
"""Import one ID3-tagged audio file into canonical kin-release-song/1 JSON.

The identity pins are command-line arguments, never TRCK or the path. Output
is deterministic: sorted keys, two-space indent, UTF-8 and a trailing newline.
A refusal writes no output files at all.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

CATALOG = Path(__file__).resolve().parent.parent
if str(CATALOG) not in sys.path:
    sys.path.insert(0, str(CATALOG))

from src.id3 import Id3Refusal  # noqa: E402
from src.ingest import IngestRefusal, ingest  # noqa: E402


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("audio", help="one audio file to import")
    parser.add_argument("--release-id", type=int, required=True, help="explicit release_id pin")
    parser.add_argument("--track-no", type=int, required=True, help="explicit track_no pin")
    parser.add_argument("--duration-s", type=int, required=True,
                        help="explicit duration in whole seconds; ID3 has no authoritative value")
    parser.add_argument("--channels", type=int, required=True, help="1 or 2 for MP3")
    parser.add_argument("--sample-rate", type=int, required=True, help="sample rate in Hz")
    parser.add_argument("--allow-id3v1", action="store_true",
                        help="permit ID3v1 audit text as a fallback for v2 metadata")
    parser.add_argument("--art-json", help="JSON file with RGB444 cover descriptors")
    parser.add_argument("--out", help="write canonical JSON here")
    parser.add_argument("--loss-out", help="write one LOSS <code> per line here")
    return parser


def main(argv: list[str]) -> int:
    args = _parser().parse_args(argv)
    path = Path(args.audio)
    art = None
    if args.art_json is not None:
        try:
            art = json.loads(Path(args.art_json).read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            print(f"REFUSAL {path}: BAD_ART_DESCRIPTOR [{exc}]")
            return 1
    try:
        document, losses = ingest(
            path.read_bytes(),
            release_id=args.release_id,
            track_no=args.track_no,
            duration_s=args.duration_s,
            channels=args.channels,
            sample_rate_hz=args.sample_rate,
            allow_v1=args.allow_id3v1,
            cover_art_json=art,
        )
    except (Id3Refusal, IngestRefusal) as exc:
        code = exc.code if isinstance(exc, Id3Refusal) else ", ".join(exc.codes)
        print(f"REFUSAL {path}: {code}")
        return 1

    if args.out is not None:
        Path(args.out).write_text(
            json.dumps(document, sort_keys=True, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8")
    if args.loss_out is not None:
        Path(args.loss_out).write_text(
            "".join(f"LOSS {code}\n" for code in losses), encoding="utf-8")
    print(f"OK {path}")
    for code in losses:
        print(f"LOSS {code}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
