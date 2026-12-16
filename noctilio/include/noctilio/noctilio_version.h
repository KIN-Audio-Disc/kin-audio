/* noctilio_version.h — the single source of truth for the library version.
 *
 * CMakeLists.txt reads these three numbers and passes them to
 * project(... VERSION ...), so the build system cannot disagree with this
 * header. See docs/VERSIONING.md for the bump rules: a changed tile format,
 * latency contract or resampler phase semantics is a major bump.
 *
 * Deliberately header-only and dependency-free: a version macro must be
 * readable from any translation unit, including the freestanding ones.
 */
#ifndef NOCTILIO_VERSION_H
#define NOCTILIO_VERSION_H

#define NOCTILIO_VERSION_MAJOR 0
#define NOCTILIO_VERSION_MINOR 3
#define NOCTILIO_VERSION_PATCH 0

/* String form, for logs and debug records. Keep in sync with the numbers
 * above; the Arachnid debug engine reports it verbatim. */
#define NOCTILIO_VERSION_STRING "0.3.0"

#endif /* NOCTILIO_VERSION_H */
