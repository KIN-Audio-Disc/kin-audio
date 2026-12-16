// swift-tools-version: 6.0
//
// CassettePlayer — a cassette-style WAV player with a zoomable Metal
// spectrogram, built as a SwiftPM executable so it builds with plain
// `swift build`. No .xcodeproj, no third-party dependencies, no .metallib
// build step (the Metal shader is compiled from a source string at runtime).
//
// The spectrogram is fed through the TileProvider seam. The DEFAULT provider
// is NoctilioTileProvider, an adapter over the REAL Noctilio C tile engine:
//
//   • CNoctilio        — a system-library (Clang) target whose module map
//                        imports the engine's OWN public headers from
//                        noctilio/include/noctilio/ (read-only, not copied).
//   • libnoctilio.a    — the engine compiled Release-optimised (-O3) by
//                        build-c-engine.sh into .build/noctilio/ and linked
//                        below. Run ./build-c-engine.sh before swift build;
//                        if the archive is missing the link fails loudly
//                        ("library 'noctilio' not found").
//   • NoctilioTileProvider — implements the whole TileProvider protocol with
//                        C calls — no stubs. It is the only provider.

import PackageDescription

let package = Package(
    name: "CassettePlayer",
    platforms: [
        .macOS(.v13)
    ],
    targets: [
        // The Clang module for the engine headers. The header paths in
        // Sources/CNoctilio/module.modulemap climb out to
        // include/noctilio/ relative to this package; the -Xcc -I below makes
        // the headers' internal `#include "noctilio/..."` lines resolve while
        // the Swift compiler builds the module, and the archive is found via
        // -L at link time. Both paths are relative to the package root, so
        // the build is path-portable.
        .systemLibrary(
            name: "CNoctilio",
            path: "Sources/CNoctilio"
        ),
        .executableTarget(
            name: "CassettePlayer",
            dependencies: ["CNoctilio"],
            path: "Sources/CassettePlayer",
            swiftSettings: [
                // AppKit/AVFAudio/MetalKit are heavily MainActor-annotated in
                // the macOS 15+ SDKs while the AVAudioEngine callback surface
                // is not. Swift 5 language mode keeps this AppKit app
                // buildable and warning-light without a concurrency retrofit.
                .swiftLanguageMode(.v5),
                // Clang include path for the CNoctilio module build (must be
                // a COMPILER flag — in linkerSettings the -I would never
                // reach the module build).
                .unsafeFlags(["-Xcc", "-I../../include"], .when(platforms: [.macOS])),
            ],
            linkerSettings: [
                .linkedLibrary("noctilio", .when(platforms: [.macOS])),
                .unsafeFlags(["-L.build/noctilio"], .when(platforms: [.macOS])),
            ]
        )
    ]
)