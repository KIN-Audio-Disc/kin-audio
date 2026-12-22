# AUDIO — moved to `docs/CATALOG.md` §14

This document absorbed into **`docs/CATALOG.md` §14, "The AUDIO frame"** — the
problem the frame solves, its four fields and their units (bare Hz, never
kHz), the two-value codec enum and why it is two values wide, the
"refusal is not a default" rule and the playback table, how the asset id is
derived, the reader contract with its refusal table, where the values come
from (the master's three nullable columns and the fixture), the packer's
derived values and retained default, the shipped `(codec, channels, rate)`
census, and the gates.

It is kept as a pointer rather than deleted so a reference to `docs/AUDIO.md`
still resolves. It carries no numbers of its own, on purpose: the live figures
are the measurements block at the top of `docs/CATALOG.md`, and
`tools/rust/tests/test_pack.rs::committed_docs_pin_the_shipped_image` holds the documents that do quote them
to those figures.

The wire layout is `CATALOG.md` §7.6 and the amendment that added the frame is
`CATALOG.md` §11. Where the audio BYTES live — the id rule, the manifest, the
one-key-two-media layout — is `CATALOG.md` §15.

Provenance of the move: `docs/AUDIO.md:1-316` at revision `2ee239e`, absorbed
and condensed into `docs/CATALOG.md` §14.

Nothing was authoritative here that is not authoritative there.
