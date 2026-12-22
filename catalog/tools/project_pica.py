#!/usr/bin/env python3
"""Project a canonical ``kin-release-song/1`` JSON file to a Pica master (format_version 2; packed on the v3 wire).

Usage: python3 tools/project_pica.py CANONICAL.json [-o master.json]
                                     [--loss-out losses.txt]

Output is deterministic: sorted keys, two-space indent and a trailing newline.
A refusal writes no output file. Status lines go to stdout; ``-o`` and
``--loss-out`` are the only file writes this tool performs.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

CATALOG = Path(__file__).resolve().parent.parent
if str(CATALOG) not in sys.path:
    sys.path.insert(0, str(CATALOG))

from src.project_pica import ProjectionRefusal, project  # noqa: E402


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("canonical", help="validated kin-release-song/1 JSON file")
    parser.add_argument("-o", "--out", help="write the projected master JSON here")
    parser.add_argument("--loss-out", help="write one LOSS <code> per line here")
    return parser


def _dump(master: dict) -> str:
    return json.dumps(master, sort_keys=True, indent=2, ensure_ascii=False) + "\n"


def main(argv: list[str]) -> int:
    args = _parser().parse_args(argv)
    path = Path(args.canonical)
    try:
        doc = json.loads(path.read_text(encoding="utf-8"))
        master, losses = project(doc)
    except ProjectionRefusal as exc:
        print(f"REFUSAL {path}: {', '.join(exc.codes)}")
        return 1
    except (OSError, ValueError) as exc:
        print(f"REFUSAL {path}: BAD_CANONICAL_JSON [{exc}]")
        return 1

    if args.out is not None:
        Path(args.out).write_text(_dump(master), encoding="utf-8")
    if args.loss_out is not None:
        Path(args.loss_out).write_text(
            "".join(f"LOSS {code}\n" for code in losses), encoding="utf-8")
    print(f"OK {path}")
    for code in losses:
        print(f"LOSS {code}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
