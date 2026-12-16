# SEEDING — moved to `docs/CATALOG.md` §12

This document absorbed into **`docs/CATALOG.md` §12, "The master, seeding, and
the authoring path"** — the catalog table, the ten shipped songs and their
audio, the prune, the fixture-first network rule, the rate limit, the token
discipline, the mapping rules, reseed idempotency, the determinism proof, the
pack section sizes, what is recorded but not shipped, and how to add a song.

It is kept as a pointer rather than deleted so a reference to `docs/SEEDING.md`
still resolves. It carries no numbers of its own, on purpose: the live figures
are the measurements block at the top of `docs/CATALOG.md`, and
`tests/test_pack.py::CommittedDocsTest` holds the documents that do quote them
to those figures.

Provenance of the move: `docs/SEEDING.md:1-382` at revision `2ee239e`, absorbed
and condensed into `docs/CATALOG.md` §12.

Nothing was authoritative here that is not authoritative there.
