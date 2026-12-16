# kin-audio

The KIN audio family repository. It holds five engines:

| engine     | role |
|------------|------|
| `noctilio` | audio decoding and the Albatross transport state machine |
| `luscinia` | audio architecture |
| `weaver`   | queue, persist, load and cursor |
| `pica`     | release catalogue format and fixtures |
| `catalog`  | schema, work rights and playlists |

`luscinia` is specification-only at the migration commit (README and
architecture doc, no CMake root). Its source is preserved, but the build gate
names only engines it can actually configure and test.

Migrated from `kin-engines` at commit `34a44cdd51ae10f39dd3c4fbb1e5a448641e6a25`
(`34a44cdd`). The engine trees were exported from that committed tree, not from
the source repository's working copy.

## Licence

AGPL-3.0 for original code (`LICENSE`). Vendored third-party components keep
their own terms (`NOTICE`); in particular `noctilio/third_party/minimp3` is
CC0 1.0 Universal.

## Build and test

Requires CMake >= 3.24 and Ninja. From the repository root:

```sh
cmake --preset host-debug
cmake --build --preset host-debug
ctest --preset host-tests --output-on-failure --no-tests=error
```

Each engine remains its own CMake root with its own presets and build tree; the
root gate configures and builds each family engine, then runs each engine's own
CTest suite. `noctilio` keeps its `host-tests` test-preset mapping.

Consumer pins (leafOS, branchOS, website, kin-connect) are updated separately
in those repositories; this repository does not rewrite them.
