"""Pure-ASCII text fold for kin-release-song/1.

The fold keeps pica's NFKD decomposition, ascii-ignore and whitespace collapse
(``pica/tools/picapack/picapack.py:130-139``) but preserves the canon's case,
as the canonical golden fixture and the pinned pairs require. Pica stays a
projection; this module is the canonical implementation used by the importer.
"""

from __future__ import annotations

import unicodedata

__all__ = ["FoldRefusal", "fold"]


class FoldRefusal(ValueError):
    """A named refusal produced while folding a non-empty canonical string."""

    def __init__(self, code: str, detail: str):
        self.code = code
        self.detail = detail
        super().__init__(f"{code}: {detail}")


def fold(canon: str) -> str:
    """Return the printable-ASCII fold of ``canon``, refusing an empty fold."""
    if not isinstance(canon, str):
        raise FoldRefusal("FOLD_TYPE", f"string expected, got {type(canon).__name__}")
    value = unicodedata.normalize("NFKD", canon).encode("ascii", "ignore")
    folded = " ".join(value.decode("ascii").split())
    if canon != "" and folded == "":
        raise FoldRefusal("EMPTY_FOLD", f"empty fold for non-empty canon {canon!r}")
    for char in folded:
        if ord(char) < 0x20 or ord(char) > 0x7E:
            raise FoldRefusal("BAD_FOLD", f"fold byte out of range in {canon!r}")
    return folded
