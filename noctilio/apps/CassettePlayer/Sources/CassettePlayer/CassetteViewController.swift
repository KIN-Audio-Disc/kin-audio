//
// CassetteViewController.swift
// CassettePlayer
//
// Assembles the deck: a single thin control strip on top, the analysis
// canvas (waveform lane above the Metal spectrogram) in the middle, the
// Noctilio ENGINE INSPECTOR on the right, and the thin zoom/scroll bar at
// the bottom.
//
// Everything time-axis related — the visible range, the playhead, the loop
// region, the active tool — lives in ONE shared TimelineModel, and the
// waveform lane, the spectrogram, the playhead and the zoom/scroll bar all
// read and mutate that one model, so they can never disagree about what is
// on screen.
//
// The inspector is the showcase surface: every control in it is wired to a
// real Noctilio C API call (EQ, limiter, bus speed/pitch, deck A/B, the
// crossfade, the live meters). Nothing in it is decorative.

import AppKit
import AVFoundation
import UniformTypeIdentifiers

final class CassetteViewController: NSViewController {

    let transport = TapeTransport()
    let timeline = TimelineModel()
    private(set) var provider: TileProvider?
    private var loadedAudio: WAVLoader.LoadedAudio?
    private var envelope: WaveformEnvelope?

    private let strip = ControlStripView(frame: .zero)
    private let waveformView: WaveformView
    private let spectrogramView: SpectrogramView
    private let zoomBar: ZoomScrollBar
    private let inspector = EngineInspectorView(engine: NoctilioPlaybackEngine.shared)
    private let messageLabel = NSTextField(labelWithString: "")
    private var waveformHeightConstraint: NSLayoutConstraint!
    private var inspectorWidthConstraint: NSLayoutConstraint!
    private var statusTimer: Timer?

    /// The frequency axis is auto-fitted to the signal once the engine has
    /// finished pushing the tape — without it a 440 Hz tone sits in the
    /// bottom 2% of a 0…22 kHz panel and the spectrogram reads as EMPTY.
    private var didAutoFit = false

    private var renderer: SpectrogramRenderer { spectrogramView.renderer }

    // MARK: - Init

    init(initialFile: URL?) {
        self.waveformView = WaveformView(frame: .zero, timeline: timeline)
        self.spectrogramView = SpectrogramView(frame: .zero, timeline: timeline)
        self.zoomBar = ZoomScrollBar(timeline: timeline)
        super.init(nibName: nil, bundle: nil)
        buildUI()
        wireTransport()
        wireInspector()
        strip.setTransportEnabled(false)
        updateBadge()

        if let initialFile {
            load(url: initialFile)
        } else {
            loadDemoTone()
        }
    }

    @available(*, unavailable)
    required init(coder: NSCoder) { fatalError("init(coder:) is not available") }

    deinit {
        statusTimer?.invalidate()
    }

    // MARK: - UI construction

    private func buildUI() {
        view.wantsLayer = true
        view.layer?.backgroundColor = DeckTheme.Color.background.cgColor

        strip.onOpen = { [weak self] in self?.promptOpen(nil) }
        strip.onTogglePlay = { [weak self] in self?.togglePlay() }
        strip.onStop = { [weak self] in self?.pressStop(nil) }
        strip.onToggleLoop = { [weak self] in self?.toggleLoop(nil) }
        strip.onToolChange = { [weak self] tool in self?.timeline.activeTool = tool }
        strip.onSpeedChange = { [weak self] v in self?.transport.speed = v }
        strip.onShowInspector = { [weak self] in self?.toggleInspector(nil) }
        // Stepped zoom: each step lands on one rung of the engine's
        // spectrogram ladder (hop 4096 → 128 frames per column), so the
        // picture changes by a REAL amount of detail, not by a factor of
        // 1.07.
        strip.onZoomStep = { [weak self] direction in
            self?.timeline.zoomStep(direction, atXFraction: 0.5)
        }

        waveformView.onScrub = { [weak self] frame in self?.scrub(toFrame: frame) }
        waveformView.onScrubEnded = { [weak self] in self?.endScrub() }
        waveformView.onLoopRegion = { [weak self] s, e in self?.setLoopRegion(s, e) }
        waveformView.onLoopRegionCleared = { [weak self] in self?.clearLoopRegion() }
        waveformView.onHover = { [weak self] frame in self?.showHover(frame) }

        spectrogramView.onScrub = { [weak self] frame in self?.scrub(toFrame: frame) }
        spectrogramView.onScrubEnded = { [weak self] in self?.endScrub() }
        spectrogramView.onLoopRegion = { [weak self] s, e in self?.setLoopRegion(s, e) }
        spectrogramView.onLoopRegionCleared = { [weak self] in self?.clearLoopRegion() }
        spectrogramView.onTogglePlay = { [weak self] in self?.togglePlay() }
        spectrogramView.onResetView = { [weak self] in self?.resetView() }
        spectrogramView.onHover = { [weak self] frame in self?.showHover(frame) }

        timeline.onDidChange = { [weak self] in self?.timelineDidChange() }

        messageLabel.font = DeckTheme.Font.ui(14, weight: .medium)
        messageLabel.textColor = DeckTheme.Color.textPrimary
        messageLabel.alignment = .center
        messageLabel.lineBreakMode = .byWordWrapping
        messageLabel.isSelectable = false
        messageLabel.translatesAutoresizingMaskIntoConstraints = false

        for v in [strip, inspector, waveformView, spectrogramView, zoomBar, messageLabel] as [NSView] {
            v.translatesAutoresizingMaskIntoConstraints = false
            view.addSubview(v)
        }

        waveformHeightConstraint = waveformView.heightAnchor.constraint(equalToConstant: 120)
        inspectorWidthConstraint = inspector.widthAnchor.constraint(equalToConstant: DeckTheme.Metric.inspectorWidth)

        NSLayoutConstraint.activate([
            // Thin control strip, flush with the top edge.
            strip.topAnchor.constraint(equalTo: view.topAnchor),
            strip.leadingAnchor.constraint(equalTo: view.leadingAnchor),
            strip.trailingAnchor.constraint(equalTo: view.trailingAnchor),
            strip.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.stripHeight),

            // The engine inspector: a full-height column on the right.
            inspector.topAnchor.constraint(equalTo: strip.bottomAnchor),
            inspector.trailingAnchor.constraint(equalTo: view.trailingAnchor),
            inspector.bottomAnchor.constraint(equalTo: view.bottomAnchor),
            inspectorWidthConstraint,

            // Waveform lane (flexible height; updated in viewDidLayout).
            waveformView.topAnchor.constraint(equalTo: strip.bottomAnchor, constant: DeckTheme.Metric.gap),
            waveformView.leadingAnchor.constraint(equalTo: view.leadingAnchor),
            waveformView.trailingAnchor.constraint(equalTo: inspector.leadingAnchor, constant: -DeckTheme.Metric.gap),
            waveformHeightConstraint,

            // Spectrogram gets the majority of the canvas.
            spectrogramView.topAnchor.constraint(equalTo: waveformView.bottomAnchor, constant: DeckTheme.Metric.gap),
            spectrogramView.leadingAnchor.constraint(equalTo: view.leadingAnchor),
            spectrogramView.trailingAnchor.constraint(equalTo: inspector.leadingAnchor, constant: -DeckTheme.Metric.gap),
            spectrogramView.bottomAnchor.constraint(equalTo: zoomBar.topAnchor, constant: -DeckTheme.Metric.gap),

            // Thin zoom/scroll bar, flush with the bottom edge.
            zoomBar.leadingAnchor.constraint(equalTo: view.leadingAnchor),
            zoomBar.trailingAnchor.constraint(equalTo: inspector.leadingAnchor),
            zoomBar.bottomAnchor.constraint(equalTo: view.bottomAnchor),
            zoomBar.heightAnchor.constraint(equalToConstant: DeckTheme.Metric.zoomBarHeight),

            // Overlay message (loading progress, errors).
            messageLabel.centerXAnchor.constraint(equalTo: spectrogramView.centerXAnchor),
            messageLabel.centerYAnchor.constraint(equalTo: spectrogramView.centerYAnchor),
            messageLabel.leadingAnchor.constraint(greaterThanOrEqualTo: spectrogramView.leadingAnchor, constant: 20),
            messageLabel.trailingAnchor.constraint(lessThanOrEqualTo: spectrogramView.trailingAnchor, constant: -20),
        ])
    }

    override func viewDidLayout() {
        super.viewDidLayout()
        // The waveform lane flexes with the window (25% of the height, capped
        // at 176pt) so the spectrogram always keeps the majority.
        let target = min(176.0, max(56.0, view.bounds.height * 0.25))
        if abs(target - waveformHeightConstraint.constant) > 1 {
            waveformHeightConstraint.constant = target
        }
    }

    private func timelineDidChange() {
        // All readers of the shared model repaint from the same source.
        waveformView.needsDisplay = true
        zoomBar.needsDisplay = true
        // The spectrogram MTKView is demand-driven (enableSetNeedsDisplay):
        // every timeline mutation — zoom, scroll, loop region, playhead —
        // must explicitly mark it dirty or it stays frozen.
        spectrogramView.needsDisplay = true
        // The strip shows which rung of the engine's ladder the current
        // zoom sits on.
        strip.setZoomRung(hop: timeline.zoomRungHop)
        updateStripTime()
    }

    // MARK: - Hover readout

    /// The frame under the pointer, shown in the strip's readout. nil when
    /// the pointer is not over a lane.
    private func showHover(_ frame: Double?) {
        guard let frame else {
            strip.setHover(timecode: nil)
            return
        }
        strip.setHover(timecode: timeline.timecode(forFrame: frame))
    }

    private func wireTransport() {
        transport.onStateChange = { [weak self] state in
            DispatchQueue.main.async {
                guard let self else { return }
                self.strip.setPlaying(state == .playing)
            }
        }
        transport.onError = { [weak self] message in
            DispatchQueue.main.async {
                self?.showError(NSError(domain: "CassettePlayer", code: 1,
                                        userInfo: [NSLocalizedDescriptionKey: message]))
            }
        }
    }

    private func wireInspector() {
        // The spectral half of the engine is owned by the tile provider, so
        // the inspector reads its stats through this closure.
        inspector.tileStats = { [weak self] in
            guard let provider = self?.provider as? NoctilioTileProvider,
                  provider.isAvailable else { return nil }
            let s = provider.stats()
            var stats = EngineTileStats()
            stats.tilesProduced = s.tilesProduced
            stats.tilesEvicted = s.tilesEvicted
            stats.cacheUsed = s.cacheUsed
            stats.cacheCapacity = s.cacheCapacity
            stats.realtimeLoad = s.realtimeLoad
            // The engine's own footprint query for the live configuration —
            // the real number, not an estimate.
            stats.footprintBytes = provider.footprint()?.total_bytes ?? 0
            stats.pyramid = (0..<provider.numLevels).map { level in
                let info = provider.levelInfo(level)
                return (fftSize: info.fftSize, hop: info.hop, bins: info.bins)
            }
            return stats
        }

        inspector.onDeckLoadRequested = { [weak self] deck in self?.loadIntoDeck(deck) }
        inspector.onDeckPlayRequested = { [weak self] deck in self?.playDeck(deck) }
        inspector.onDeckStopRequested = { [weak self] deck in self?.stopDeck(deck) }
        inspector.onCrossfadeRequested = { [weak self] in self?.crossfadeDecks(nil) }
    }

    // MARK: - Loading

    private func loadDemoTone() {
        // A short synthesized cassette demo so `swift run CassettePlayer` with
        // no arguments still demos the deck. Written to a temp WAV so the
        // transport has a real file for the engine to decode.
        let (pcm, sr) = WAVLoader.makeDemoTonePCM()
        let url = FileManager.default.temporaryDirectory
            .appendingPathComponent("CassettePlayerDemoTone.wav")
        do {
            try WAVWriter.write(url: url, channels: 2, sampleRate: sr, interleavedSamples: pcm)
            load(url: url)
        } catch {
            showError(error)
        }
    }

    func load(url: URL) {
        messageLabel.stringValue = "Decoding \(url.lastPathComponent)…"
        messageLabel.isHidden = false
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            do {
                let audio = try WAVLoader.load(url: url)
                DispatchQueue.main.async {
                    self?.didLoad(audio: audio, url: url)
                }
            } catch {
                DispatchQueue.main.async {
                    self?.showError(error)
                }
            }
        }
    }

    private func didLoad(audio: WAVLoader.LoadedAudio, url: URL) {
        loadedAudio = audio

        // Report the stream facts (the contract asks for these).
        print(String(format: "Loaded %@ — sample rate %d Hz, channels %d, frames %d, duration %.3f s",
                     audio.url.lastPathComponent, audio.sampleRate, audio.sourceChannels,
                     audio.frameCount, audio.duration))

        // The transport runs the audio through the NOCTILIO ENGINE's own
        // render path (mix → deck gain → bus EQ → limiter → master bus).
        do {
            try transport.configure(url: url)
        } catch {
            showError(error)
            messageLabel.stringValue = "The Noctilio engine could not open this tape: \(error.localizedDescription)"
            messageLabel.isHidden = false
        }
        transport.speed = strip.speedValue

        // The one model everything on screen draws from: visible range,
        // playhead, loop region.
        timeline.configure(totalFrames: audio.frameCount)

        // The provider FIRST: the waveform envelope is a thin adapter paging
        // the engine's peak tiles (same tile_x math as the spectrogram),
        // so it needs the live engine, not the raw PCM.
        let engine = NoctilioTileProvider(sampleRate: audio.sampleRate, pcm: audio.pcm)
        provider = engine
        envelope = WaveformEnvelope(provider: engine, pcm: audio.pcm,
                                      totalFrames: audio.frameCount)
        waveformView.envelope = envelope

        renderer.provider = provider
        renderer.resetFrequency()
        didAutoFit = false

        strip.setLoopOn(false)
        strip.setTape(name: audio.url.lastPathComponent,
                      detail: String(format: "%@ — %d Hz · %d ch · %.1f s",
                                     audio.url.lastPathComponent, audio.sampleRate,
                                     audio.sourceChannels, audio.duration))
        strip.setTransportEnabled(true)
        messageLabel.isHidden = provider?.isAvailable != false
        if provider?.isAvailable == false {
            messageLabel.stringValue = "The Noctilio tile engine could not start (no tiles will be drawn). See README."
        }

        updateBadge()
        updateStripTime()
        startTicker()
    }

    // MARK: - The ticker

    /// The fast tick rate. The playhead has to move SMOOTHLY: at 10 Hz it
    /// jumped six pixels at a time across a wide view, which is what the
    /// "the cursor does not update smoothly" complaint was.
    private static let tickInterval: CFTimeInterval = 1.0 / 60.0

    private var fastTickCount = 0

    /// The main timer. It runs in the COMMON run-loop modes, so it keeps
    /// ticking while a mouse drag holds the run loop in event-tracking mode
    /// (a plain `scheduledTimer` is suspended for the whole drag).
    private func startTicker() {
        statusTimer?.invalidate()
        let t = Timer(timeInterval: Self.tickInterval, repeats: true) { [weak self] _ in
            self?.tick()
        }
        RunLoop.main.add(t, forMode: .common)
        statusTimer = t
    }

    private func showError(_ error: Error) {
        messageLabel.stringValue = error.localizedDescription
        messageLabel.isHidden = false
        print("Error: \(error.localizedDescription)")
        if view.window != nil {
            let alert = NSAlert(error: error)
            alert.alertStyle = .warning
            alert.beginSheetModal(for: view.window!, completionHandler: nil)
        }
    }

    // MARK: - Timeline / transport glue

    private func scrub(toFrame frame: Double) {
        // A scrub OWNS the playhead while the mouse is held down: the
        // pointer is the truth, and the engine is brought up to it behind
        // the scenes (the seek is throttled).
        //
        // The 60 Hz tick normally drives the playhead from the engine's own
        // cursor. During a drag that would drag the playhead BACK to the
        // engine's old position on every tick — the "the cursor snaps back
        // to 0 and it is glitchy" bug.
        timeline.noteScrub(atFrame: frame, time: CACurrentMediaTime())
        timeline.setPlayhead(frame)
        pendingSeekFrame = frame
        flushPendingSeek()
    }

    /// The scrub drag ended (the mouse was released): the playhead STAYS
    /// where it was released, and the engine is seeked there for good.
    private func endScrub() {
        flushPendingSeek(force: true)
        timeline.endScrub()
        timeline.setPlayhead(transport.pollFrame())
    }

    /// The frame a drag is pointing at, waiting for the engine.
    private var pendingSeekFrame: Double?
    /// When the engine was last asked to seek.
    private var lastSeekAt: CFTimeInterval = 0
    /// The minimum interval between two engine seeks during a drag.
    private static let seekThrottle: CFTimeInterval = 0.04

    /// Ask the engine to move to the pending frame. Throttled: at most one
    /// seek every 40 ms, so a drag does not reset the deck on every mouse
    /// event. `force` ignores the throttle (used when the drag ends, so the
    /// final position is always seeked).
    private func flushPendingSeek(force: Bool = false) {
        guard let frame = pendingSeekFrame else { return }
        let now = CACurrentMediaTime()
        guard force || now - lastSeekAt >= Self.seekThrottle else { return }
        pendingSeekFrame = nil
        lastSeekAt = now
        transport.seek(toFrame: frame)
    }

    private func setLoopRegion(_ start: Double, _ end: Double) {
        guard loadedAudio != nil else { return }
        timeline.setLoopRegion(start: start, end: end)
        if strip.isLoopOn {
            transport.setLoop(enabled: true, range: (start, end))
        }
    }

    private func clearLoopRegion() {
        timeline.clearLoopRegion()
        if strip.isLoopOn {
            transport.setLoop(enabled: true)   // whole-tape loop
        } else {
            transport.clearLoop()
        }
    }

    private func togglePlay() {
        switch transport.state {
        case .playing: transport.pause()
        case .paused: transport.play()
        case .stopped: transport.play()
        }
    }

    private func resetView() {
        timeline.resetView()
        renderer.resetFrequency()
        fitFrequency(nil)
    }

    private func tick() {
        // The playhead: the engine's cursor — UNLESS a scrub drag owns it
        // (the pointer is the truth until the mouse is released).
        let engineFrame = transport.pollFrame()
        timeline.setPlayhead(timeline.resolvedPlayhead(engineFrame: engineFrame,
                                                       now: CACurrentMediaTime()))
        // A drag that is waiting for its throttled engine seek: flush it as
        // soon as the throttle allows, so the engine never lags behind the
        // playhead.
        flushPendingSeek()
        updateStripTime()

        fastTickCount += 1

        // While the paging pipeline still has chunks in flight, keep the
        // spectrogram repainting so newly computed tiles appear
        // progressively even when the playhead is parked — the
        // demand-driven MTKView would otherwise freeze mid-upload. A frame
        // is now a handful of draw calls, so this is cheap.
        let providerIsStreaming = (provider?.positionFrames ?? 0) < timeline.totalFrames
        let worldHasBeenPainted = renderer.publishedBandCount > 0
        if renderer.pendingEnsureCount > 0 || providerIsStreaming || !worldHasBeenPainted {
            spectrogramView.needsDisplay = true
        }

        // The inspector's meters and readouts at half rate: 30 Hz is smooth
        // for a meter with peak hold, and it halves the readout formatting.
        if fastTickCount % 2 == 0 {
            inspector.refresh()
        }

        // The slow work (auto-fit, the probe) at ~5 Hz.
        if fastTickCount % 12 == 0 {
            slowTick()
        }
    }

    /// The slow half of the tick: the frequency auto-fit and the diagnostic
    /// probe. Neither needs to run at frame rate.
    private func slowTick() {
        // Once the engine has consumed the whole tape, the frequency axis is
        // framed around the signal that is actually there — a linear 0…22 kHz
        // axis buries a 440 Hz tone at 2% of the panel height.
        if !didAutoFit, let provider, provider.positionFrames >= loadedAudio?.frameCount ?? 0 {
            didAutoFit = true
            fitFrequency(nil)
        }

        // Diagnostic hook for headless verification: with CASSETTE_PROBE set,
        // surface live tile stats on stdout so a launch test can confirm the
        // renderer really produces and pages tiles. Not part of the UI.
        if ProcessInfo.processInfo.environment["CASSETTE_PROBE"] != nil {
            guard let provider else { return }
            let s = provider.stats()
            print(String(format: "PROBE frames=%.1f tiles=%d cache=%d/%d load=%.3f level=%d detailLimited=%@ draws=%d legacyDraws=%d refineHop=%d view=%.0f..%.0f",
                         transport.pollFrame(), s.tilesProduced, s.cacheUsed, s.cacheCapacity,
                         s.realtimeLoad, renderer.pickedLevel, renderer.detailLimited ? "yes" : "no",
                         renderer.lastFrameDrawCallCount, renderer.lastFrameLegacyDrawCallCount,
                         renderer.refineHop,
                         timeline.startFrame, timeline.endFrame))
        }
    }

    private func updateStripTime() {
        guard let audio = loadedAudio else {
            strip.setTime(current: 0, total: 0)
            return
        }
        strip.setTime(current: timeline.playheadFrame / Double(audio.sampleRate),
                      total: audio.duration)
    }

    // MARK: - Transport actions (internal so the menu can target them).

    @objc func togglePlay(_ sender: Any?) { togglePlay() }

    @objc func pressStop(_ sender: Any?) {
        transport.stop()
    }

    @objc func rewind(_ sender: Any?) {
        transport.seek(toFrame: 0)
        timeline.setPlayhead(0)
    }

    @objc func toggleLoop(_ sender: Any?) {
        if strip.isLoopOn {
            transport.setLoop(enabled: true, range: timeline.loopRegion)
        } else {
            transport.setLoop(enabled: false, range: nil)
        }
    }

    @objc func promptOpen(_ sender: Any?) {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.wav, .audio]
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.message = "Choose a WAV file for the deck"
        guard let window = view.window else { return }
        panel.beginSheetModal(for: window) { [weak self] response in
            guard response == .OK, let url = panel.url else { return }
            self?.load(url: url)
        }
    }

    // MARK: - Tools

    @objc func selectTool(_ sender: Any?) {
        guard let item = sender as? NSMenuItem,
              let tool = TimelineTool(rawValue: item.tag) else { return }
        timeline.activeTool = tool
        strip.setTool(tool)
    }

    @objc func resetZoom(_ sender: Any?) {
        resetView()
    }

    /// One rung IN on the engine's spectrogram ladder (finer). The zoom is
    /// anchored at the centre of the view, because a menu command has no
    /// pointer to anchor to.
    @objc func zoomIn(_ sender: Any?) {
        timeline.zoomStep(1, atXFraction: 0.5)
    }

    /// One rung OUT on the engine's spectrogram ladder (coarser).
    @objc func zoomOut(_ sender: Any?) {
        timeline.zoomStep(-1, atXFraction: 0.5)
    }

    // MARK: - View actions

    /// Frame the frequency axis around the band that actually carries the
    /// signal (measured from the engine's own tiles).
    @objc func fitFrequency(_ sender: Any?) {
        guard let provider else { return }
        renderer.autoFitFrequency(provider: provider)
        spectrogramView.needsDisplay = true
    }
    @objc func setLogFrequencyScale(_ sender: Any?) {
        renderer.setScale(.logarithmic)
        spectrogramView.needsDisplay = true
    }

    @objc func setLinearFrequencyScale(_ sender: Any?) {
        renderer.setScale(.linear)
        spectrogramView.needsDisplay = true
    }

    @objc func toggleInspector(_ sender: Any?) {
        let showing = !inspector.isHidden
        if showing {
            inspector.isHidden = true
            inspectorWidthConstraint.constant = 0
        } else {
            inspector.isHidden = false
            inspectorWidthConstraint.constant = DeckTheme.Metric.inspectorWidth
            view.needsLayout = true
            // The reveal RESIZES the clip view, and a scroll view re-derives
            // its resting offset on every resize — so the scroll to the top
            // has to happen AFTER the new layout, or the inspector opens on
            // the middle of its content again.
            view.layoutSubtreeIfNeeded()
            inspector.scrollToTop()
        }
        view.needsLayout = true
    }

    // MARK: - Engine actions (the showcase)

    @objc func applyEQPreset(_ sender: Any?) {
        guard let item = sender as? NSMenuItem else { return }
        NoctilioPlaybackEngine.shared.setEQPreset(item.tag)
        inspector.refresh()
    }

    @objc func crossfadeDecks(_ sender: Any?) {
        let engine = NoctilioPlaybackEngine.shared
        guard engine.deckLoaded[0], engine.deckLoaded[1] else {
            showError(NSError(domain: "CassettePlayer", code: 2,
                              userInfo: [NSLocalizedDescriptionKey:
                                "Both decks need a tape before a crossfade can run."]))
            return
        }
        engine.crossfade(from: 0, to: 1, durationMs: 2000, curve: 1)
        inspector.refresh()
    }

    @objc func resetBusSpeedPitch(_ sender: Any?) {
        let engine = NoctilioPlaybackEngine.shared
        engine.setBusSpeed(1.0)
        engine.setBusPitch(0.0)
        inspector.refresh()
    }

    // MARK: - Decks (A/B)

    /// Load a tape into deck 0 (the main tape) or deck 1 (the crossfade deck).
    private func loadIntoDeck(_ deck: Int) {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.wav, .audio]
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.message = deck == 0 ? "Choose a WAV for deck A" : "Choose a WAV for deck B"
        guard let window = view.window else { return }
        panel.beginSheetModal(for: window) { [weak self] response in
            guard response == .OK, let url = panel.url else { return }
            guard let self else { return }
            if deck == 0 {
                self.load(url: url)
            } else {
                let engine = NoctilioPlaybackEngine.shared
                if engine.load(deck: 1, url: url) {
                    self.inspector.refresh()
                } else {
                    self.showError(NSError(domain: "CassettePlayer", code: 3,
                                           userInfo: [NSLocalizedDescriptionKey:
                                            "The Noctilio engine could not load \(url.lastPathComponent) into deck B: "
                                            + (engine.lastError ?? "unknown error")]))
                }
            }
        }
    }

    private func playDeck(_ deck: Int) {
        NoctilioPlaybackEngine.shared.play(deck: deck)
        inspector.refresh()
    }

    private func stopDeck(_ deck: Int) {
        NoctilioPlaybackEngine.shared.stop(deck: deck)
        inspector.refresh()
    }

    // MARK: - Provider badge (a small quiet indicator; detail in the tip)

    private func updateBadge() {
        // The badge names the ACTIVE spectral engine. A provider that failed
        // to start (e.g. engine init failure) is called out in red so nobody
        // mistakes an empty spectrogram for "working".
        if provider?.isAvailable == true {
            strip.setProviderBadge(text: "NOCTILIO ENGINE",
                                   color: DeckTheme.Color.good,
                                   tooltip: "Spectral engine: the real Noctilio C tile engine, linked statically "
                                           + "(Release -O3, see build-c-engine.sh). Every tier of the pyramid is a "
                                           + "genuine STFT pushed by the engine.")
        } else {
            strip.setProviderBadge(text: "NOCTILIO OFF",
                                   color: DeckTheme.Color.bad,
                                   tooltip: "Provider: Noctilio C engine — initialisation failed, so the "
                                           + "spectrogram draws nothing. Re-run ./build-c-engine.sh and reload.")
        }
    }
}
