# WORK_RIGHTS — the `kin-work-rights/1` sibling contract

Status: **authoritative for rights statements**. `schema/kin-work-rights-1.json`
is the structural form, `src/validate.py` the named refusals, and
`fixtures/golden/work-rights-1.json` a committed test fixture. Identity and the
no-new-id rule come from `docs/AUTHORITY.md`.

## Key and fields

The key is `(release_id, track_no)` — the same pair as the song — **plus** the
registered `isrc`/`iswc` carried on the row. At least one of those identifiers
is required; neither is promoted to identity in place of the pair. PRO and IPI
numbers are facts about a writer's registration, not identifiers for the track.

Each writer row carries `legal_name` (required), optional `stage_name`, `pro`,
`ipi` (11 digits), `percentage` of the writer share, and optional `publisher`
and `designee`. Shares must total 100. `master_owner` names who owns the
master; `producer_royalty` names its `kind` (`POINTS`, `FIXED`, `NONE`),
`percentage` and `payee`. `as_of` is the statement's date and `signature`
carries a `reference` to the signed split sheet/document plus its `method`.
The model stores the reference, never an image, an embedded signature or an
unverified claim that a document was seen.

## Named refusals

| Code | Trigger |
|---|---|
| `WORK_IDENTIFIER_REQUIRED` | neither ISRC nor ISWC is present |
| `WORK_SHARE_SUM` | writer percentages do not total 100 |
| `WORK_DUPLICATE_WRITER` | repeated `(pro, ipi)` registration row |
| `WORK_ROYALTY_MISMATCH` | `NONE` with a non-zero producer percentage |
| `WORK_PAIR_UNRESOLVED` | supplied canonical reference does not contain the pair |

Schema codes (`REQUIRED`, `TYPE`, `PATTERN`, `MINIMUM`, `MAXIMUM`, …) apply as
usual. A refusal never partially imports.

## Gate and wiring

The committed fixture is checked by `catalog/tests/test_work_rights.py` under
the root CTest `catalog` entry. It is a fixture, not a second authority.
`site-fast` (`node tools/gate.mjs` in KIN-AGENTS) has no catalog fixture row:
wiring it is a KIN-AGENTS change and is reported as a gap, not silently assumed.
The website's own `pnpm verify:fast` also reads the fixture in
`tests/work-rights.test.mjs` without writing to any production resource.
