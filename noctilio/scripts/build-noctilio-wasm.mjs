#!/usr/bin/env node
/**
 * build-noctilio-wasm.mjs — build the pinned noctilio.wasm (Stage A).
 *
 * Compiles the existing C DSP (scalar backend) plus the web ABI layer
 * (wasm/noctilio_web_abi.c + wasm/noctilio_web_pcm.c) to a standalone
 * wasm32 module with ZERO imports (AudioWorklet-safe: instantiated with
 * no import object) and writes:
 *   build/wasm/noctilio.wasm          the module (web ABI over the C DSP)
 *   build/wasm/noctilio.wasm.sha256   "<hex>  noctilio.wasm"
 *   build/wasm/toolchain.json         pinned provenance (compiler + flags)
 *
 * FREESTANDING, not WASI: the link uses -nostdlib + --no-entry, so no
 * WASI libc, no start files and no emulated clocks are linked — any
 * residual import fails the build (see checkImports below). What the
 * engine still needs is provided explicitly: the musl libc math members
 * from the wasi-sdk sysroot (pure arithmetic, no syscalls), compiler-rt builtins
 * (auto-linked by the driver), and the web runtime in
 * wasm/noctilio_web_pcm.c (heap, clock stub, in-memory codec). The
 * filesystem codec (src/codec/codec.c) is deliberately NOT compiled in:
 * tracks arrive as F32 PCM from JS via nw_track_load_pcm.
 *
 * The toolchain is PINNED: discovery accepts only a wasi-sdk clang (or a
 * wasm32-wasi clang on PATH) plus binaryen's wasm-opt (run here as an
 * explicit post-link step — never the driver's silent skip).
 * Exact versions are recorded in build/wasm/toolchain.json (the pin).
 * Override with WASI_SDK=/path/to/wasi-sdk and WASM_OPT=/path/to/wasm-opt.
 * If no wasm32 clang (or no wasm-opt) is found the script exits non-zero
 * NAMING the missing tool — it never silently skips.
 *
 * DSP semantics are not touched: the source list below mirrors the
 * add_library(noctilio ...) list in CMakeLists.txt (scalar backend) with
 * exactly one documented substitution (file codec out, web PCM TU in),
 * and a drift check fails the build if src/ gains a file this list forgot.
 */

import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

import { ENGINE_SOURCES, WEB_EXCLUDED, WEB_SOURCES } from "./engine-sources.mjs";

const REPO = path.resolve(path.dirname(new URL(import.meta.url).pathname), "..");
const SRC = path.join(REPO, "src");
const OUT_DIR = path.join(REPO, "build", "wasm");
const OBJ_DIR = path.join(OUT_DIR, "obj");

/* Pinned floor: the reactor link (-mexec-model=reactor) and the
 * wasm32-wasip1 target this build relies on need a modern wasi-capable
 * clang. wasi-sdk 33 ships clang 22; floor the LLVM major at 18. The
 * exact compiler version is recorded in toolchain.json (the pin). */
const PINNED_CLANG_MAJOR = 18;

/* The engine source set, scalar backend — MUST match add_library(noctilio)
 * in CMakeLists.txt. dsp_kernels.c is intentionally absent (it is
 * #included by the backend, never compiled alone); the other three
 * backends are alternatives, not omissions. */
/* ENGINE_SOURCES lives in scripts/engine-sources.mjs so the parity test's host
 * reference build uses the SAME list — the two drifted once (arena.c), and the
 * result was a link error in a gate that ctest could not see. */

/* Web exclusions (the ONLY deltas vs CMake):
 *
 *  - src/codec/codec.c — the filesystem codec stays out: no fopen, no file
 *    descriptors, no WASI imports. Its place is taken by the web runtime TU,
 *    which provides the heap, the compiled-out clock, the in-memory codec
 *    behind the same decode symbols, and the nw_track_load_pcm transport.
 *
 *  - src/codec/mp3_embedded.c — the DEVICE MP3 decoder stays out. The web
 *    module has no use for it (tracks arrive as F32 PCM from JS via
 *    nw_track_load_pcm; nothing in wasm/ calls noctilio_mp3_*), and linking
 *    an ~18 KB flash decoder the module cannot drive would be dead weight.
 *    Nothing on the web side references its symbols, so excluding it is
 *    not a substitution: there is no stub to put in its place. */


/* Hard count pin for THIS source build: 39 nw_* entry points. A released
 * artefact may pin an older, smaller surface; that pin is never moved here
 * to make a check pass — it is a separate, deliberate release decision. */
const EXPECTED_EXPORT_COUNT = 39;

/* Every nw_* entry point the module must export. */
const EXPORTS = [
  "nw_init",
  "nw_shutdown",
  "nw_is_initialised",
  "nw_track_load",
  "nw_track_load_pcm",
  "nw_track_play",
  "nw_process",
  "nw_events",
  "nw_output_ptr",
  "nw_output_capacity",
  "nw_scratch_ptr",
  "nw_scratch_bytes",
  "nw_s16_to_f32",
  "nw_f32_to_s16",
  "nw_bus_set_volume",
  "nw_bus_set_balance",
  "nw_meter_reset",
  "nw_correlation",
  "nw_levels",
  "nw_transport_init",
  "nw_transport_load",
  "nw_transport_play",
  "nw_transport_pause",
  "nw_transport_stop",
  "nw_transport_tick",
  "nw_transport_seek",
  "nw_transport_report_duration",
  "nw_transport_unavailable",
  "nw_transport_status",
  "nw_transport_has_track",
  "nw_transport_release_id",
  "nw_transport_track_no",
  "nw_transport_position_ms",
  "nw_transport_duration_ms",
  "nw_transport_error",
  "nw_pingpong_start",
  "nw_pingpong_stop",
  "nw_pingpong_status",
  "nw_pingpong_tick",
];

const CFLAGS = [
  "-O2",
  "-Wall",
  "-Wextra",
  "-Wpedantic",
  "-Werror",
  "-Wno-unused-parameter",
  "-std=c11",
  /* The web build reads no host clock (spectro timing is compiled out:
   * wasm/noctilio_web_pcm.c stubs clock() to 0 and no emulation library
   * is linked). The define is kept so the wasi-sysroot time.h declaration
   * of clock() does not trip -Werror=deprecated-declarations. */
  "-D_WASI_EMULATED_PROCESS_CLOCKS",
  /* Public headers (noctilio/...) plus the private engine header
   * (src/noctilio_internal.h) — mirrors target_include_directories. */
  "-I",
  path.join(REPO, "include"),
  "-I",
  path.join(REPO, "src"),
];

function fail(msg) {
  console.error(`build-noctilio-wasm: ERROR: ${msg}`);
  process.exit(1);
}

/* The count is a pin, not a log line: a duplicate or a silent addition
 * changes the exported surface the web host can rely on. */
if (EXPORTS.length !== EXPECTED_EXPORT_COUNT || new Set(EXPORTS).size !== EXPORTS.length) {
  fail(
    `export list drift: expected exactly ${EXPECTED_EXPORT_COUNT} unique nw_* exports, ` +
      `got ${EXPORTS.length} (${new Set(EXPORTS).size} unique). Update the pin deliberately.`,
  );
}

function run(cmd, args, opts = {}) {
  return execFileSync(cmd, args, { encoding: "utf8", ...opts }).trim();
}

/* ── Toolchain discovery (pinned) ─────────────────────────────────────── */

function probeWasiClang(cc) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "nw-probe-"));
  try {
    const probe = path.join(dir, "p.c");
    fs.writeFileSync(probe, "int nw_probe(void){return 0;}\n");
    /* Compile AND freestanding-link: -nostdlib/--no-entry are link-time
     * options and a compile-only probe would accept toolchains that
     * cannot produce the import-free module. */
    execFileSync(
      cc,
      [
        "--target=wasm32-wasip1",
        "-O2",
        "-nostdlib",
        "-Wl,--no-entry",
        "-Wl,--export-memory",
        probe,
        "-o",
        path.join(dir, "p.wasm"),
      ],
      { encoding: "utf8", stdio: "pipe" },
    );
    const ver = run(cc, ["--version"]).split("\n")[0];
    fs.rmSync(dir, { recursive: true, force: true });
    return ver;
  } catch {
    fs.rmSync(dir, { recursive: true, force: true });
    return null;
  }
}

/* Resolve the sysroot musl libc (only its pure-math members are pulled —
 * archive linking takes sinf/powf/etc. and leaves the fd/process calls
 * behind. Whatever it contributes must be import-free; checkImports
 * below enforces that). NOTE: the sysroot libm.a is an empty stub — the
 * math lives in libc.a. */
function findLibm(cc) {
  /* The pinned clang predates -print-sysroot, so the sysroot is located
   * by layout: <sdk>/share/wasi-sysroot next to the <sdk>/bin/clang. */
  const roots = [];
  if (process.env.WASI_SDK) roots.push(process.env.WASI_SDK);
  if (cc.includes(path.sep)) roots.push(path.join(path.dirname(cc), ".."));
  roots.push(path.join(os.homedir(), "wasi-sdk"));
  const candidates = [];
  for (const r of roots) {
    for (const t of ["wasm32-wasip1", "wasm32-wasi"]) {
      candidates.push(path.join(r, "share", "wasi-sysroot", "lib", t, "libc.a"));
    }
  }
  for (const p of candidates) {
    if (fs.existsSync(p))
      return p;
  }
  fail(
    `sysroot libm not found (looked in: ${candidates.join(", ")}). ` +
      `Missing tool: musl libc archive for the wasm32 sysroot.`,
  );
}

function findToolchain() {
  const candidates = [];
  if (process.env.WASI_SDK) candidates.push(path.join(process.env.WASI_SDK, "bin", "clang"));
  candidates.push(path.join(os.homedir(), "wasi-sdk", "bin", "clang"));
  candidates.push("wasm32-wasip1-clang");
  candidates.push("wasm32-wasi-clang");
  candidates.push("clang");

  const tried = [];
  let found = null;
  for (const cc of candidates) {
    const ver = probeWasiClang(cc);
    tried.push(cc);
    if (ver !== null) {
      if (!/wasi/i.test(ver) && cc === "clang") {
        /* A host clang that happens to accept the target flag is NOT a
         * pinned toolchain: it has no wasi sysroot and would fail at
         * link time with a confusing message. Keep looking. */
        continue;
      }
      found = { cc, ver };
      break;
    }
  }
  if (!found) {
    fail(
      `no wasm32 clang available (tried: ${tried.join(", ")}). ` +
        `Install wasi-sdk (https://github.com/WebAssembly/wasi-sdk) ` +
        `at ~/wasi-sdk or set WASI_SDK=/path/to/wasi-sdk. ` +
        `Missing tool: wasm32-wasip1-capable clang (-mexec-model=reactor).`,
    );
  }

  /* wasm-opt (binaryen) is the driver's post-link optimizer: required so
   * the artifact does not depend on whatever happens to be on PATH. */
  const optCandidates = [];
  if (process.env.WASM_OPT) optCandidates.push(process.env.WASM_OPT);
  optCandidates.push("wasm-opt");
  let wasmOpt = null;
  let wasmOptVer = null;
  for (const o of optCandidates) {
    try {
      wasmOptVer = run(o, ["--version"]).split("\n")[0];
      wasmOpt = o;
      break;
    } catch {
      /* keep looking */
    }
  }
  if (!wasmOpt) {
    fail(
      `no wasm-opt available (tried: ${optCandidates.join(", ")}). ` +
        `Install binaryen (https://github.com/WebAssembly/binaryen) ` +
        `or set WASM_OPT=/path/to/wasm-opt. ` +
        `Missing tool: wasm-opt (post-link optimizer).`,
    );
  }
  return { ...found, wasmOpt, wasmOptVer };
}

/* ── Drift check: the wasm build must see the same tree as CMake ──────── */

function checkDrift() {
  const tree = [];
  const walk = (dir) => {
    for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
      const p = path.join(dir, e.name);
      if (e.isDirectory()) walk(p);
      else if (e.name.endsWith(".c")) tree.push(path.relative(REPO, p));
    }
  };
  walk(SRC);
  const skip = new Set([
    "src/platform/dsp_kernels.c", // #included by the backend, never compiled
    "src/platform/sse/dsp_backend.c",
    "src/platform/neon/dsp_backend.c",
    "src/platform/mve/dsp_backend.c",
  ]);
  /* Web substitution: everything in ENGINE_SOURCES except the excluded
   * TUs, plus the web runtime TUs. */
  const expected = new Set([
    ...ENGINE_SOURCES.filter((f) => !WEB_EXCLUDED.has(f)),
    ...WEB_SOURCES,
  ]);
  /* WEB_EXCLUDED is the documented web exclusion set (file codec out, in-memory
   * PCM TU in; device MP3 decoder out) — never a drift. */
  const missing = tree.filter((f) => !skip.has(f) && !WEB_EXCLUDED.has(f) && !expected.has(f));
  if (missing.length > 0) {
    fail(`source drift: files in src/ absent from the wasm build list:\n  ${missing.join("\n  ")}\nUpdate ENGINE_SOURCES in scripts/build-noctilio-wasm.mjs (and CMakeLists.txt).`);
  }
  for (const f of expected) {
    if (!fs.existsSync(path.join(REPO, f))) fail(`listed source vanished: ${f}`);
  }
  for (const f of WEB_EXCLUDED) {
    if (expected.has(f))
      fail(`web build must not compile an excluded TU: ${f}`);
  }
}

/* ── Import check: the web module must import NOTHING ───────────────────
 *
 * Parses the linked wasm binary (import section, id 2) and fails LOUDLY
 * — naming the offending module/name — if any import survived. This is a
 * wasm-level gate, not a skip: an AudioWorklet-safe artifact has zero
 * imports, and any regression (a new libc call, a file/clock reference)
 * breaks the build here instead of the browser. */

function readU32LEB(bytes, pos) {
  let result = 0;
  let shift = 0;
  for (;;) {
    if (pos >= bytes.length) fail("import check: truncated LEB128 in wasm binary");
    const b = bytes[pos++];
    result |= (b & 0x7f) << shift;
    if ((b & 0x80) === 0) break;
    shift += 7;
  }
  return [result, pos];
}

function checkImports(wasmPath) {
  const bytes = fs.readFileSync(wasmPath);
  if (bytes[0] !== 0x00 || bytes[1] !== 0x61 || bytes[2] !== 0x73 || bytes[3] !== 0x6d)
    fail(`import check: ${wasmPath} is not a wasm binary`);
  let pos = 8;
  const imports = [];
  while (pos < bytes.length) {
    const id = bytes[pos++];
    let size;
    [size, pos] = readU32LEB(bytes, pos);
    const end = pos + size;
    if (id === 2) {
      let count;
      [count, pos] = readU32LEB(bytes, pos);
      for (let i = 0; i < count; i++) {
        let len;
        [len, pos] = readU32LEB(bytes, pos);
        const mod = bytes.slice(pos, pos + len).toString("utf8");
        pos += len;
        [len, pos] = readU32LEB(bytes, pos);
        const name = bytes.slice(pos, pos + len).toString("utf8");
        pos += len;
        const kind = bytes[pos++];
        if (kind === 0) {
          let type;
          [type, pos] = readU32LEB(bytes, pos);
        }
        imports.push(`${mod}.${name}`);
      }
    } else {
      pos = end;
    }
  }
  if (imports.length > 0) {
    fail(
      `import check: ${wasmPath} has ${imports.length} import(s) — the web module must be import-free:\n` +
        `  ${imports.join("\n  ")}\n` +
        `A new libc/file/clock reference slipped into the web build. ` +
        `Provide it in wasm/noctilio_web_pcm.c or remove the dependency.`,
    );
  }
  console.log(`build-noctilio-wasm: import check: 0 imports (AudioWorklet-safe)`);
}

/* ── Export check: the exact surface, not just its size ────────────────
 *
 * The linker is given every name in EXPORTS plus --export-memory. wasm-opt
 * may reorder the export section, so compare as a SET; a missing name, a
 * stale name from an older pin, a duplicate or an absent memory is a hard
 * build failure. The same check is exposed as --check-exports <file.wasm>
 * so a stale artefact can be refused from outside the build. */

function readExports(wasmPath) {
  const bytes = fs.readFileSync(wasmPath);
  if (bytes[0] !== 0x00 || bytes[1] !== 0x61 || bytes[2] !== 0x73 || bytes[3] !== 0x6d)
    fail(`export check: ${wasmPath} is not a wasm binary`);
  let pos = 8;
  const entries = [];
  while (pos < bytes.length) {
    const id = bytes[pos++];
    let size;
    [size, pos] = readU32LEB(bytes, pos);
    const end = pos + size;
    if (id === 7) {
      let count;
      [count, pos] = readU32LEB(bytes, pos);
      for (let i = 0; i < count; i++) {
        let len;
        [len, pos] = readU32LEB(bytes, pos);
        const name = bytes.slice(pos, pos + len).toString("utf8");
        pos += len;
        const kind = bytes[pos++]; /* 0 func, 1 table, 2 memory, 3 global */
        [, pos] = readU32LEB(bytes, pos); /* export index */
        entries.push({ name, kind });
      }
    } else {
      pos = end;
    }
  }
  return entries;
}

function checkExports(wasmPath) {
  const found = readExports(wasmPath);
  const expected = new Set(["memory", ...EXPORTS]);
  const actual = new Set(found.map((e) => e.name));
  const missing = [...expected].filter((name) => !actual.has(name));
  const stale = [...actual].filter((name) => !expected.has(name));
  if (missing.length > 0 || stale.length > 0 || found.length !== expected.size) {
    fail(
      `export check: ${wasmPath} does not match this source build's surface ` +
        `(${EXPORTS.length} nw_* + memory = ${expected.size}); found ${found.length}.\n` +
        `  missing: ${missing.length > 0 ? missing.join(", ") : "none"}\n` +
        `  unexpected: ${stale.length > 0 ? stale.join(", ") : "none"}\n` +
        `A stale or missing export refuses here; rebuild from source, never patch a pin.`,
    );
  }
  const mem = found.filter((e) => e.name === "memory");
  if (mem.length !== 1 || mem[0].kind !== 2)
    fail(`export check: memory must be exported once as a memory, got ${JSON.stringify(mem)}`);
  console.log(`build-noctilio-wasm: export check: ${EXPORTS.length} nw_* exports + memory, exact set match`);
}

/* ── Build ────────────────────────────────────────────────────────────── */

function main() {
  checkDrift();
  for (const src of [...ENGINE_SOURCES.filter((f) => !WEB_EXCLUDED.has(f)), ...WEB_SOURCES]) {
    if (!fs.existsSync(path.join(REPO, src))) fail(`missing ${src}`);
  }

  const { cc, ver, wasmOpt, wasmOptVer } = findToolchain();
  const m = /version (\d+)\.(\d+)/i.exec(ver);
  const major = m ? parseInt(m[1], 10) : 0;
  console.log(`build-noctilio-wasm: toolchain: ${cc}`);
  console.log(`build-noctilio-wasm: version:   ${ver}`);
  console.log(`build-noctilio-wasm: wasm-opt:  ${wasmOpt} (${wasmOptVer})`);
  /* Guarantee the driver resolves the SAME optimizer it was pinned
   * against, even if PATH later changes: its directory goes first. */
  if (wasmOpt.includes(path.sep)) {
    process.env.PATH = `${path.dirname(wasmOpt)}${path.delimiter}${process.env.PATH}`;
  }
  if (major < PINNED_CLANG_MAJOR) {
    fail(`clang major ${major} is below the pinned floor ${PINNED_CLANG_MAJOR} (got: ${ver}).`);
  }

  const libm = findLibm(cc);
  console.log(`build-noctilio-wasm: libc(math): ${libm}`);

  fs.mkdirSync(OBJ_DIR, { recursive: true });
  const objs = [];
  const SOURCES = [...ENGINE_SOURCES.filter((f) => !WEB_EXCLUDED.has(f)), ...WEB_SOURCES];
  for (const src of SOURCES) {
    const obj = path.join(OBJ_DIR, `${src.replaceAll("/", "_")}.o`);
    console.log(`build-noctilio-wasm: cc ${src}`);
    try {
      execFileSync(cc, ["--target=wasm32-wasip1", ...CFLAGS, "-c", path.join(REPO, src), "-o", obj], {
        encoding: "utf8",
        stdio: "pipe",
      });
    } catch (e) {
      const detail = [e.stdout, e.stderr].filter(Boolean).join("\n");
      fail(`compile failed for ${src}:\n${detail}`);
    }
    objs.push(obj);
  }

  const wasmOut = path.join(OUT_DIR, "noctilio.wasm");
  const wasmLinked = path.join(OBJ_DIR, "noctilio.linked.wasm");
  /* Freestanding link: no libc, no start files, no entry point — the
   * module exports its linear memory and the nw_* surface, nothing else.
   * libc.a contributes only pure-math members (no syscalls);
   * compiler-rt builtins come from the driver automatically.
   * The emulated-clocks library is gone:
   * clock() is stubbed in wasm/noctilio_web_pcm.c (timing compiled out).
   * A 1 MiB stack headroom covers the decode staging on the C stack. */
  const linkArgs = [
    "--target=wasm32-wasip1",
    "-nostdlib",
    "-Wl,--no-entry",
    "-Wl,--export-memory",
    "-Wl,-z,stack-size=1048576",
    "-O2",
    ...objs,
    libm,
    "-o",
    wasmLinked,
    ...EXPORTS.map((s) => `-Wl,--export=${s}`),
  ];
  console.log(`build-noctilio-wasm: link noctilio.wasm (${EXPORTS.length} exports, freestanding)`);
  try {
    execFileSync(cc, linkArgs, { encoding: "utf8", stdio: "pipe" });
  } catch (e) {
    const detail = [e.stdout, e.stderr].filter(Boolean).join("\n");
    fail(`link failed:\n${detail}`);
  }

  /* Explicit post-link optimise (never the driver's silent skip). */
  console.log(`build-noctilio-wasm: wasm-opt`);
  try {
    execFileSync(wasmOpt, ["-O2", wasmLinked, "-o", wasmOut], { encoding: "utf8", stdio: "pipe" });
  } catch (e) {
    const detail = [e.stdout, e.stderr].filter(Boolean).join("\n");
    fail(`wasm-opt failed:\n${detail}`);
  }

  /* Hard gates: ANY import breaks the build, citing the import name;
   * ANY export drift breaks it too, citing the offending names. */
  checkImports(wasmOut);
  checkExports(wasmOut);

  const bytes = fs.readFileSync(wasmOut);
  const hex = createHash("sha256").update(bytes).digest("hex");
  fs.writeFileSync(`${wasmOut}.sha256`, `${hex}  noctilio.wasm\n`);
  fs.writeFileSync(
    path.join(OUT_DIR, "toolchain.json"),
    `${JSON.stringify({ compiler: cc, version: ver, wasmOpt, wasmOptVersion: wasmOptVer, cflags: CFLAGS, link: "freestanding (-nostdlib --no-entry --export-memory)", libm, stdlib: "none (wasm/noctilio_web_pcm.c provides heap/clock/codec)", excluded: [...WEB_EXCLUDED], exports: EXPORTS, sources: SOURCES }, null, 2)}\n`,
  );

  console.log(`build-noctilio-wasm: wrote ${wasmOut} (${bytes.length} bytes)`);
  console.log(`SHA256 ${hex}  noctilio.wasm`);
}

/* Lets CI (or a sceptic) run either gate against any module:
 *   node scripts/build-noctilio-wasm.mjs --check-imports <file.wasm>
 *   node scripts/build-noctilio-wasm.mjs --check-exports <file.wasm>
 * Each exits 0 only when the module matches, non-zero citing the drift. */
if (process.argv[2] === "--check-imports") {
  if (!process.argv[3]) {
    console.error("usage: build-noctilio-wasm.mjs --check-imports <file.wasm>");
    process.exit(2);
  }
  checkImports(path.resolve(process.argv[3]));
} else if (process.argv[2] === "--check-exports") {
  if (!process.argv[3]) {
    console.error("usage: build-noctilio-wasm.mjs --check-exports <file.wasm>");
    process.exit(2);
  }
  checkExports(path.resolve(process.argv[3]));
} else {
  main();
}
