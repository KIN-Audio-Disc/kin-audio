# COVER-INGEST — the named cover-image admission contract

Status: **live for authoring**; contract id `pica-cover-ingest/1`. This note
owns the admission rules for user-supplied cover files. The implementation is
`tools/rust/src/ingest.rs`; `tools/rust/src/cover.rs` (`decode_cover` /
`cover_source_bytes`) calls it BEFORE the owned `lib-jpeg`, `lib-png` or
`lib-webp` decoder sees any pixel. `tools/rust/tests/test_cover_ingest.rs` is
the gate. **The cover pipeline is unchanged by the v3 wire amendment**:
`docs/CATALOG.md` §7.5/§13 remain the wire authority; this contract decides
which bytes may enter the existing crop → box → RGB444 pipeline. No new frame,
artefact size or cover wire field is introduced.

## Rust implementation status

The contract is implemented in Rust at `tools/rust/src/ingest.rs` (same
contract id, same 13 refusal names, same header parsers, same policy) over the
owned `kin-lib` decoders `lib-jpeg`, `lib-png` and `lib-webp` instead of
Pillow. Its gate is `cargo test --locked` in `tools/rust`
(`tests/test_cover_ingest.rs`), plus the `pica-rust-cli` CTest row.

**Byte parity: all three formats.** All nine committed
`fixtures/cover-ingest/golden/` files (JPEG, PNG and WebP at 104, 176 and the
52-px panel), the ten `PINNED_104` vendored-master digests and the shipped
`fixtures/catalog.seed.pack` reproduce byte for byte from the Rust cover
ingest. `lib-jpeg` 0.3.0 renders libjpeg's pixel path (islow IDCT, fancy
chroma upsampling, fixed-point YCbCr) and decodes the ten 600x600-class
progressive 4:4:4 masters through its caller-owned scratch API
(`decode_scratch_len` + `decode_rgb8_scratch`, no progressive block budget).

The Python implementation (`tools/picapack/cover_ingest.py`, `picapack.py`),
`tools/picapack/requirements.txt` (Pillow 13.0.0) and the Python test modules
were **retired** on 2026-12-21 (owner decision, option C: SQLite dropped from
picauthor, the JSONL master is the one authoring authority). No Python and no
Pillow is required by the pica gate; the committed goldens did not move.

## Why a separate admission step

`Image.open()` will happily decode a file whose name says `.jpg` but whose
bytes are PNG, consume a multi-gigapixel header, flatten an alpha channel,
honour (or ignore) a rotated EXIF orientation, and take frame 0 of an
animated file. Extension and MIME checks alone cannot prevent any of that.
`src/ingest.rs` therefore reads the magic bytes and image headers itself,
refuses by name, and only then hands accepted bytes to the decoder. The
refusal travels through `PackError` to the CLI's `picapack: refused:` line.

## Policy and stable refusal names

| Rule | Refusal |
|---|---|
| zero bytes / unrecognised magic | `COVER_EMPTY`, `COVER_MAGIC_UNSUPPORTED` |
| suffix claims a different format than the magic (polyglot) | `COVER_FORMAT_MISMATCH` |
| truncated header segment / missing EOI / missing IEND | `COVER_TRUNCATED` |
| no readable SOF/IHDR/VP8* dimensions | `COVER_DIMENSION_UNREADABLE` |
| edge > 4096 px | `COVER_DIMENSION_LIMIT` |
| decoded pixels > 4,000,000 | `COVER_PIXEL_BUDGET` |
| centred crop < 352 px (would upscale the 176-px medallion) | `COVER_SOURCE_TOO_SMALL` |
| PNG RGBA/grey-alpha/tRNS or WebP VP8X alpha | `COVER_ALPHA_FORBIDDEN` |
| PNG acTL (APNG) or WebP VP8X animation bit | `COVER_ANIMATED_FORBIDDEN` |
| EXIF orientation other than identity (`1`, or absent) | `COVER_EXIF_ORIENTATION_FORBIDDEN` |
| malformed EXIF/TIFF that claims an orientation | `COVER_EXIF_UNREADABLE` |
| decode exception or size disagreement after admission | `COVER_DECODE_FAILED` |

Explicit policy choices, not decoder side effects: alpha is **refused**, not
composited (the website's browser path composites over black; a packed Pica
cover has no alpha channel); animation is **refused**, not reduced to frame 0;
EXIF orientation is **refused**, not transposed (an identity-oriented source
already reproduces the ten shipped masters byte for byte). Accepted formats
are JPEG, PNG and WebP by magic bytes. Nothing here changes the undithered
RGB444 wire or the `box_downscale`/`quantise444` arithmetic in §13.4.

## Committed corpus (`fixtures/cover-ingest/`)

Generated (before the generator was retired with the Python tools; it stays in
git history) with integer patterns, no RNG/clock/network, deterministic under
the pinned Pillow encoder. `manifest.json` carries every byte count and sha256.
Accepted: `valid-sample.jpg`, `valid-sample.png`, `valid-sample.webp`
(400x400). Invalid, one per named rule: `truncated.jpg`,
`polyglot-png-as-jpg.jpg`, `huge-dimensions.png` (100000x100000),
`pixel-budget.png` (2300x2300), `animated.webp`, `alpha.png`,
`exif-oriented.jpg` (orientation 6).

Golden derivation (stated in the test, implemented independently there):
centre-crop the native decode to `side = min(w,h)` at `x0=(w-side)//2`,
`y0=(h-side)//2`; box-average the floor-divided integer source window for
`S = 2*edge` with round-half-up; nibble = `(v*15+127)//255`; medallion is a
second exact 2x2 box of the 352x352 source; panel level = `(3n+7)//15` packed
`rrggbb` with no dither and no round aperture. Committed goldens (sha256):

| File | bytes | sha256 |
|---|---|---|
| golden/valid-sample-jpg.rgb444-104.bin | 21632 | `ed5d57c25c9f05edacb04d69b4691d2f8115ac526b830435d06003804c448edc` |
| golden/valid-sample-jpg.rgb444-176.bin | 61952 | `2c9322ab67fb7cc18cca7aeb63dec93f6d70249711bb41f9760ee93098049656` |
| golden/valid-sample-jpg.rgb222-52.bin | 2704 | `eadce4c26c43b305f109abd51f4b2986bde05253d012191e205d14dff94adb19` |
| golden/valid-sample-png.rgb444-104.bin | 21632 | `f88331dcb2d3a9f394bad7ea1b967d52d782480cc38d2c004963c826405fe676` |
| golden/valid-sample-png.rgb444-176.bin | 61952 | `efaa2b9b544da05169c68705bd69d527880db1ffea8e5cc0dd0b6abd074ae6c3` |
| golden/valid-sample-png.rgb222-52.bin | 2704 | `3450f75b07de0b3a50f89e0cb46aa8eb4f0f7b0da5e5bac67eb7624931ccf908` |
| golden/valid-sample-webp.rgb444-104.bin | 21632 | `e40f48c90288efeca70eb7bd987a9ed636ac7f81d50aa82fa8909206d9060238` |
| golden/valid-sample-webp.rgb444-176.bin | 61952 | `d69cdf425432e43b712e90584c57935a1554838575b6360d9973cf347ecf930f` |
| golden/valid-sample-webp.rgb222-52.bin | 2704 | `3026984ea784980265dea10d6f2b1a5158c8dd74e9124b30e525062351318340` |

The shipped `fixtures/catalog.seed.pack` is
`a3b960ea810391a3520a70cfe535839f783cab0448122f60eb827ded7f62d70b` (676,908 B);
`test_catalog_seed_golden_did_not_move` asserts it. The cover-ingest goldens
and the authoring pixel pipeline did not move; the pack digest changed only
because the breaking v3 wire amendment replaces the v2 pair of audio frames
with one 12-byte `AUDIO` frame per record, so no re-baseline of the ten
vendored masters was needed.

## Pillow 13.0.0: role, footprint, decision (retired 2026-12-21)

`tools/picapack/requirements.txt` (`Pillow==13.0.0`) is **deleted**. Its only
role was the authoring decode oracle: libjpeg/libpng/libwebp decoded accepted
bytes to 8-bit RGB; the admission rules above and every pixel arithmetic step
were always ours. Measured on this host at the time
(`/Users/andreasabbaszadeh/Library/Python/3.15/lib/python/site-packages`):

```
python3 -c 'import PIL; print(PIL.__version__)'            -> 13.0.0
du -sk PIL                                                -> 13644 KB
bytes of files under PIL/                                 -> 13,514,957
du -sk pillow-13.0.0.dist-info                            -> 136 KB
bytes of files under pillow-13.0.0.dist-info/             -> 117,355
```

The footprint was a host-authoring cost; none of it shipped in a v3 pack or in
the freestanding C reader. The Rust workspace now decodes through the owned
`lib-jpeg`/`lib-png`/`lib-webp` rlibs and re-derives every golden byte for
byte, so Pillow is no longer installed in CI (`gates.yml` has no Python step)
and the ten committed cover hashes and the catalog golden did not move. The
committed `fixtures/cover-ingest/manifest.json` still records
`"pillow_oracle": "Pillow==13.0.0"` as provenance of how the corpus was
generated; that fixture is untouched.

## Cross-target follow-up (not edited by this lane)

* Website (`/Volumes/SanDisk/KIN/WEBSITE`): `apps/store/src/lib/leafos/coverIngest.ts`
  decodes with `createImageBitmap`, crops, uses an area-weighted box and
  produces a 240x240 RGB222 plane with a round aperture through
  `services/tepal/src/kin.ts::packRgb222`. It has no `pica-cover-ingest/1`
  sniff, cap, alpha/EXIF/animated policy or named refusals; its box and
  quantiser are a second implementation. Port the admission contract there
  and decide whether the 240-tier stays a browser-only artefact.
* leafos (`/Volumes/SanDisk/KIN/FIRMWARE/leafos`): `src/pack.c:385-386`
  refuses a non-176 medallion because there is no scaler; it consumes RGB444
  from this packer and has no ingest step. Keep it out of decoder work until
  the shared-decoder decision is made.
* Template (`/Volumes/SanDisk/KIN/FIRMWARE/AP510DL_TEMPLATE`): firmware has no
  image decoder; the catalog is block storage. No change is implied here.
