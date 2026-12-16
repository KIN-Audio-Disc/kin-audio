//
// AppDelegate.swift
// CassettePlayer
//
// Builds the menu bar and the deck window. SwiftPM executables have no
// MainMenu.nib, so the menu is constructed programmatically.
//
// The menu bar is the app's NAVIGATION surface, and it was stale: the Window
// menu had only "Minimize", the app menu had no Hide/Show, there was no Edit
// menu (so ⌘V did not work in the inspector's text fields) and there was no
// menu at all for the Noctilio engine — the half of the engine this app
// exists to showcase.
//
// Menus here:
//   CassettePlayer  About (the engine's feature list + real version) ·
//                   Hide / Hide Others / Show All · Quit
//   File            Open… · Close Window
//   Edit            the standard edit commands (the inspector has fields)
//   Playback        Play/Pause · Stop · Loop
//   View            Reset Zoom · Fit Frequency to Signal · Log/Linear axis ·
//                   Show Inspector · the three tools
//   Engine          EQ presets · Crossfade A→B · Bus speed/pitch reset
//   Window          Minimize · Zoom · Bring All to Front
//   Help            the keyboard map

import AppKit

final class AppDelegate: NSObject, NSApplicationDelegate {
    var window: NSWindow?
    var controller: CassetteViewController?

    /// First non-flag command-line argument (a .wav path), if any.
    private var requestedFile: URL? {
        for arg in CommandLine.arguments.dropFirst() {
            if arg.hasPrefix("-") { continue }
            return URL(fileURLWithPath: arg)
        }
        return nil
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        let fileURL = requestedFile
        let controller = CassetteViewController(initialFile: fileURL)
        self.controller = controller

        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1360, height: 860),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false)
        window.title = "CassettePlayer"
        window.contentViewController = controller
        window.minSize = NSSize(width: 1000, height: 620)
        window.setFrameAutosaveName("CassettePlayerWindow")
        window.center()
        window.makeKeyAndOrderFront(nil)
        self.window = window

        NSApp.activate(ignoringOtherApps: true)
        buildMenu(controller: controller)

        // The launch probe: this line lets `swift run` + a timeout verify the
        // app reached its window without needing to inspect the GUI.
        // stdout is block-buffered when it is redirected to a file, so the
        // marker is flushed explicitly — otherwise the probe would wait for
        // a buffer that never arrives.
        print("__APP_READY__ window shown")
        fflush(stdout)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }

    // MARK: - Menu

    private func buildMenu(controller: CassetteViewController) {
        let mainMenu = NSMenu()

        // ── App menu ─────────────────────────────────────────────────────
        let appItem = NSMenuItem()
        mainMenu.addItem(appItem)
        let appMenu = NSMenu()
        appItem.submenu = appMenu
        appMenu.addItem(withTitle: "About CassettePlayer",
                        action: #selector(showAbout(_:)),
                        keyEquivalent: "").target = self
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Hide CassettePlayer",
                        action: #selector(NSApplication.hide(_:)),
                        keyEquivalent: "h")
        let hideOthers = appMenu.addItem(withTitle: "Hide Others",
                                         action: #selector(NSApplication.hideOtherApplications(_:)),
                                         keyEquivalent: "h")
        hideOthers.keyEquivalentModifierMask = [.command, .option]
        appMenu.addItem(withTitle: "Show All",
                        action: #selector(NSApplication.unhideAllApplications(_:)),
                        keyEquivalent: "")
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Quit CassettePlayer",
                        action: #selector(NSApplication.terminate(_:)),
                        keyEquivalent: "q")

        // ── File ────────────────────────────────────────────────────────
        let fileItem = NSMenuItem()
        mainMenu.addItem(fileItem)
        let fileMenu = NSMenu(title: "File")
        fileItem.submenu = fileMenu
        fileMenu.addItem(withTitle: "Open…",
                         action: #selector(CassetteViewController.promptOpen(_:)),
                         keyEquivalent: "o").target = controller
        fileMenu.addItem(.separator())
        fileMenu.addItem(withTitle: "Close Window",
                         action: #selector(NSWindow.performClose(_:)),
                         keyEquivalent: "w")

        // ── Edit (the inspector has editable fields) ────────────────────
        let editItem = NSMenuItem()
        mainMenu.addItem(editItem)
        let editMenu = NSMenu(title: "Edit")
        editItem.submenu = editMenu
        editMenu.addItem(withTitle: "Undo", action: Selector(("undo:")), keyEquivalent: "z")
        editMenu.addItem(withTitle: "Redo", action: Selector(("redo:")), keyEquivalent: "Z")
        editMenu.addItem(.separator())
        editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")

        // ── Playback ────────────────────────────────────────────────────
        let playbackItem = NSMenuItem()
        mainMenu.addItem(playbackItem)
        let playbackMenu = NSMenu(title: "Playback")
        playbackItem.submenu = playbackMenu
        playbackMenu.addItem(withTitle: "Play / Pause",
                             action: #selector(CassetteViewController.togglePlay(_:)),
                             keyEquivalent: " ").target = controller
        playbackMenu.addItem(withTitle: "Stop",
                             action: #selector(CassetteViewController.pressStop(_:)),
                             keyEquivalent: ".").target = controller
        playbackMenu.addItem(withTitle: "Loop",
                             action: #selector(CassetteViewController.toggleLoop(_:)),
                             keyEquivalent: "l").target = controller
        playbackMenu.addItem(.separator())
        playbackMenu.addItem(withTitle: "Return to Start",
                             action: #selector(CassetteViewController.rewind(_:)),
                             keyEquivalent: "\u{21E7}")   // shift + left arrow

        // ── View ────────────────────────────────────────────────────────
        let viewItem = NSMenuItem()
        mainMenu.addItem(viewItem)
        let viewMenu = NSMenu(title: "View")
        viewItem.submenu = viewMenu
        viewMenu.addItem(withTitle: "Reset Zoom",
                         action: #selector(CassetteViewController.resetZoom(_:)),
                         keyEquivalent: "0").target = controller
        // Stepped zoom: each step lands on one rung of the engine's
        // spectrogram ladder (hop 4096 → 128 frames per column), so the
        // picture gains a REAL level of detail instead of a 7 % nudge.
        let zoomInItem = viewMenu.addItem(withTitle: "Zoom In",
                                          action: #selector(CassetteViewController.zoomIn(_:)),
                                          keyEquivalent: "+")
        zoomInItem.keyEquivalentModifierMask = [.command]
        zoomInItem.target = controller
        let zoomOutItem = viewMenu.addItem(withTitle: "Zoom Out",
                                           action: #selector(CassetteViewController.zoomOut(_:)),
                                           keyEquivalent: "-")
        zoomOutItem.keyEquivalentModifierMask = [.command]
        zoomOutItem.target = controller
        viewMenu.addItem(withTitle: "Fit Frequency to Signal",
                         action: #selector(CassetteViewController.fitFrequency(_:)),
                         keyEquivalent: "f").target = controller
        viewMenu.addItem(.separator())

        let logItem = viewMenu.addItem(withTitle: "Logarithmic Frequency Axis",
                                       action: #selector(CassetteViewController.setLogFrequencyScale(_:)),
                                       keyEquivalent: "")
        logItem.target = controller
        let linItem = viewMenu.addItem(withTitle: "Linear Frequency Axis",
                                       action: #selector(CassetteViewController.setLinearFrequencyScale(_:)),
                                       keyEquivalent: "")
        linItem.target = controller
        viewMenu.addItem(.separator())

        let inspectorItem = viewMenu.addItem(withTitle: "Show Engine Inspector",
                                             action: #selector(CassetteViewController.toggleInspector(_:)),
                                             keyEquivalent: "i")
        inspectorItem.target = controller
        viewMenu.addItem(.separator())

        let scrubItem = viewMenu.addItem(withTitle: "Scrub Tool",
                                         action: #selector(CassetteViewController.selectTool(_:)),
                                         keyEquivalent: "1")
        scrubItem.target = controller
        scrubItem.tag = TimelineTool.scrub.rawValue
        let loopItem = viewMenu.addItem(withTitle: "Loop-Select Tool",
                                        action: #selector(CassetteViewController.selectTool(_:)),
                                        keyEquivalent: "2")
        loopItem.target = controller
        loopItem.tag = TimelineTool.loopSelect.rawValue
        let panItem = viewMenu.addItem(withTitle: "Pan Tool",
                                       action: #selector(CassetteViewController.selectTool(_:)),
                                       keyEquivalent: "3")
        panItem.target = controller
        panItem.tag = TimelineTool.pan.rawValue

        // ── Engine (the showcase) ───────────────────────────────────────
        let engineItem = NSMenuItem()
        mainMenu.addItem(engineItem)
        let engineMenu = NSMenu(title: "Engine")
        engineItem.submenu = engineMenu
        let flat = engineMenu.addItem(withTitle: "EQ Preset: Flat",
                                      action: #selector(CassetteViewController.applyEQPreset(_:)),
                                      keyEquivalent: "")
        flat.target = controller
        flat.tag = 0
        let warm = engineMenu.addItem(withTitle: "EQ Preset: Warm",
                                      action: #selector(CassetteViewController.applyEQPreset(_:)),
                                      keyEquivalent: "")
        warm.target = controller
        warm.tag = 1
        let bright = engineMenu.addItem(withTitle: "EQ Preset: Bright",
                                        action: #selector(CassetteViewController.applyEQPreset(_:)),
                                        keyEquivalent: "")
        bright.target = controller
        bright.tag = 2
        let vcurve = engineMenu.addItem(withTitle: "EQ Preset: V-Curve",
                                        action: #selector(CassetteViewController.applyEQPreset(_:)),
                                        keyEquivalent: "")
        vcurve.target = controller
        vcurve.tag = 3
        engineMenu.addItem(.separator())
        let xfade = engineMenu.addItem(withTitle: "Crossfade Deck A → Deck B",
                                       action: #selector(CassetteViewController.crossfadeDecks(_:)),
                                       keyEquivalent: "x")
        xfade.target = controller
        engineMenu.addItem(.separator())
        let resetBus = engineMenu.addItem(withTitle: "Reset Bus Speed & Pitch",
                                          action: #selector(CassetteViewController.resetBusSpeedPitch(_:)),
                                          keyEquivalent: "")
        resetBus.target = controller

        // ── Window ──────────────────────────────────────────────────────
        let windowItem = NSMenuItem()
        mainMenu.addItem(windowItem)
        let windowMenu = NSMenu(title: "Window")
        windowItem.submenu = windowMenu
        windowMenu.addItem(withTitle: "Minimize",
                           action: #selector(NSWindow.performMiniaturize(_:)),
                           keyEquivalent: "m")
        windowMenu.addItem(withTitle: "Zoom",
                           action: #selector(NSWindow.performZoom(_:)),
                           keyEquivalent: "")
        windowMenu.addItem(.separator())
        windowMenu.addItem(withTitle: "Bring All to Front",
                           action: #selector(NSApplication.arrangeInFront(_:)),
                           keyEquivalent: "")

        // ── Help ────────────────────────────────────────────────────────
        let helpItem = NSMenuItem()
        mainMenu.addItem(helpItem)
        let helpMenu = NSMenu(title: "Help")
        helpItem.submenu = helpMenu
        helpMenu.addItem(withTitle: "CassettePlayer Help",
                         action: #selector(showHelp(_:)),
                         keyEquivalent: "?").target = self

        NSApp.mainMenu = mainMenu
        NSApp.windowsMenu = windowMenu
    }

    // MARK: - About / Help panels

    @objc private func showAbout(_ sender: Any?) {
        let engine = NoctilioPlaybackEngine.shared
        let version = engine.versionString
        let alert = NSAlert()
        alert.messageText = "CassettePlayer"
        alert.informativeText = """
        The desktop showcase for the Noctilio audio DSP engine (v\(version)).

        Engine features on show here:
        • Spectral tile engine — multi-level STFT pyramid, u8 dB tiles, \
        demand paging, on-demand re-FFT past the finest tier.
        • Playback engine — 2 decks, real tape speed, independent pitch \
        (streaming phase vocoder), equal-power crossfade.
        • Master bus — 6-band biquad EQ, brick-wall limiter, gain, balance, \
        linked/unlinked speed & pitch.
        • Live metering — stereo correlation, RMS dBFS and sample peak.

        Everything on screen is driven by the C engine — no stubs.
        """
        alert.alertStyle = .informational
        alert.addButton(withTitle: "OK")
        if let window { alert.beginSheetModal(for: window, completionHandler: nil) }
        else { alert.runModal() }
    }

    @objc private func showHelp(_ sender: Any?) {
        let alert = NSAlert()
        alert.messageText = "CassettePlayer — keyboard & gestures"
        alert.informativeText = """
        Transport
          ⌘Space  play / pause        ⌘.  stop        ⌘L  loop
          ⌘⇧←    return to start       ⌘O  open a WAV

        View
          ⌘0  reset zoom              ⌘I  show/hide the engine inspector
          ⌘F  fit frequency to signal
          ⌘+ / ⌘−  zoom one step in / out (the engine's resolution ladder)
          ⌘1 / ⌘2 / ⌘3  scrub · loop-select · pan tool

        Spectrogram & waveform gestures
          drag            scrub (seek)      ⌘-drag   drag out a loop region
          ⌥-drag          pan (time+frequency)   ⌥-scroll  frequency zoom
          scroll          time zoom         right-drag  pan
          double-click    play / pause      ⌘-double-click  reset the view

        The active tool is shown on the canvas (SCRUB / LOOP / PAN), and a
        modifier override is shown with it (⌘ LOOP, ⌥ PAN).
        """
        alert.alertStyle = .informational
        alert.addButton(withTitle: "OK")
        if let window { alert.beginSheetModal(for: window, completionHandler: nil) }
        else { alert.runModal() }
    }
}
