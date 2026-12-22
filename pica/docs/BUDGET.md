# BUDGET — the catalog lives on block storage, not in the firmware image

## 1. The constraint, correctly ordered

The catalog is stored on **block storage**: eMMC on the AP510DL EVK (gigabytes),
ultra-low-power NAND in the product. It does **not** share the MRAM application
window with the firmware unless someone deliberately inlines it.

- `APP_MAX_SIZE = 1,179,648 B` (`AP510DL_TEMPLATE/tools/ap510l_flash.py:21-23`) is a
  **transport** bound on the firmware image. It is a last-order consideration, never
  a reason to shrink artwork.
- `DEFAULT_BUDGET` in the packer is a **storage** policy cap (8 MiB), far below either
  medium's capacity, so a runaway pack fails loudly instead of silently.
- To deliberately inline the pack into the firmware image, pass
  `--budget 1179648`; that is the only case where the app window applies.

This ordering was corrected on 2026-11-06: an earlier revision of this file argued
the artwork down to 144x144 to fit the flashing tool's staging buffer, which let a
tooling detail rule a design decision. See
`KIN-AGENTS/docs/GROUNDWORK.md` §"Storage topology".

## 2. What the catalog costs today

10 releases, 10 records — one image, every row from the same `pack` run
(`tools/picapack/picapack.py`, printed section table):

| Section | Bytes |
|---|---|
| header | 48 |
| vocabulary | 209 |
| roles | 18 |
| strings | 1,519 |
| records + frames | 1,290 |
| **art** | **673,964** (table 364 + 10 x (176x176 + 52x52) at RGB444 = 673,600 of pixels) |
| **total** | **677,048** |

**Audio is not in that table and never will be.** The ten audio assets are
referenced by content address — `audio/<sha256>.mp3`, the same key on the
board's eMMC and in R2 — **56.7 MB in total**, and the image pays 30 bytes per
MP3 record for the `AUDIO` (14 B) + `AUDIO2` (16 B) frames that name the id
(`docs/CATALOG.md` §7.6–§7.7). A
format that inlined the audio would be paying block-storage prices for the
MRAM application window; this one cannot.

Against gigabytes of block storage 677,048 B is a rounding error: 0.07% of a
1 GB eMMC. The image also **fits** the optional inline-into-firmware window,
which it did not before the catalog became ten songs:

```
  677,048 B pack
1,179,648 B APP_MAX_SIZE
  502,600 B free (42.6% of the window) -> `--budget 1179648 pack` exits 0
```

Inlining stays **opt-in even though it now fits**: the window is the LAST of
the four constraints (panel -> legibility -> capacity -> transport), and the
catalog's home is block storage. The arithmetic is a gate, not a comment, and
it is checked from both sides:
`tests/test_pack.py::test_the_inline_path_now_fits_and_the_refusal_still_bites`
runs the fitting pack (exit 0, byte-identical to the shipped image, so
`--budget` is a transport choice and never a repack) and then a budget one
byte short, which must still exit 1 and print the pack's size;
`::test_shipped_image_size_and_storage_budget` pins 677,048 and 1,179,648, so
neither the pack nor the window can move without a test saying which did.

## 3. Destination

Art stays content-addressed and per release. When the pack is provisioned to block
storage, the descriptors point at pixel payloads in the same image; a later
optimisation can move the pixels to separate content-addressed objects and keep the
descriptors only, which would shrink the pack to a few KB without touching the
reader's contract — exactly what audio already does today (the image carries the
id, `audio/<sha256>.mp3` carries the bytes, and the two media share the key).
