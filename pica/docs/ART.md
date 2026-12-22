# ART — moved to `docs/CATALOG.md` §13

This document absorbed into **`docs/CATALOG.md` §13, "Release art"** — why art
belongs to a release rather than a recording, the two sizes (176x176
`MEDALLION`, 52x52 `TILE`) and why RGB444, dither-at-blit, why neither size is
derived from the other, the box-downscale -> RGB444 packer pipeline, the
reader contract with its refusal table, the measured shipped cost against the
application window, the storage options, and the gates.

It is kept as a pointer rather than deleted so a reference to `docs/ART.md`
still resolves. It carries no numbers of its own, on purpose: the live figures
are the measurements block at the top of `docs/CATALOG.md`, and
`tools/rust/tests/test_pack.rs::committed_docs_pin_the_shipped_image` holds the documents that do quote them
to those figures.

`docs/BUDGET.md` — why the flashing tool's MRAM window is not a design input —
stays its own document and was not absorbed.

Provenance of the move: `docs/ART.md:1-324` at revision `2ee239e`, absorbed and
condensed into `docs/CATALOG.md` §13. The wire layout itself is `CATALOG.md`
§7.5 and the amendment that removed the `THUMB` frame is `CATALOG.md` §10.

Nothing was authoritative here that is not authoritative there.
