# AUDIO-ASSETS — moved to `docs/CATALOG.md` §15

This document absorbed into **`docs/CATALOG.md` §15, "The audio bytes and
their manifest"** — the id rule (first four bytes of the sha256, big-endian,
`0` reserved), the `fixtures/catalog.assets.json` manifest and the fact that it
is derived rather than hand-edited, the one-key-two-media layout
(`audio/<sha256>.mp3` on the board's eMMC and as the R2 object key), how a host
resolves an id without re-hashing, the shipped assets, and the gates that hold
the id/sha relation to the wire.

It is kept as a pointer rather than deleted so a reference to
`docs/AUDIO-ASSETS.md` still resolves. It carries no numbers of its own, on
purpose: the live figures are the measurements block at the top of
`docs/CATALOG.md`, and `tools/rust/tests/test_pack.rs::committed_docs_pin_the_shipped_image` holds the
documents that do quote them to those figures.

The frame itself — what a record states about its audio, and why a missing
frame is a playback refusal — is `CATALOG.md` §14. The list of the ten shipped
songs with their digests is `CATALOG.md` §12.2.

Provenance of the move: `docs/AUDIO-ASSETS.md:1-200` at revision `2ee239e`,
absorbed and condensed into `docs/CATALOG.md` §15.

Nothing was authoritative here that is not authoritative there.
