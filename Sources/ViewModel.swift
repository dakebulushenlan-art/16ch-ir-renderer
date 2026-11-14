import Foundation
import AppKit
import UniformTypeIdentifiers

@MainActor
final class AppViewModel: ObservableObject {
    private enum DefaultsKey {
        static let sessionLibraryDirectory = "sessionLibraryDirectory"
        static let selectedSessionID = "selectedSessionID"
        static let realtimeOutputUID = "realtimeOutputUID"
        static let selectedIRSource = "selectedIRSource"
        static let headTrackingEnabled = "headTrackingEnabled"
        static let headTrackingOSCEnabled = "headTrackingOSCEnabled"
    }

    @Published var inputDevices: [AudioDeviceInfo] = []
    @Published var outputDevices: [AudioDeviceInfo] = []

    @Published var realtimeInputUID = ""
    @Published var realtimeOutputUID = UserDefaults.standard.string(forKey: DefaultsKey.realtimeOutputUID) ?? "" {
        didSet { UserDefaults.standard.set(realtimeOutputUID, forKey: DefaultsKey.realtimeOutputUID) }
    }
    @Published var measurementInputUID = ""
    @Published var measurementOutputUID = ""

    @Published var sessionLibraryDirectory = UserDefaults.standard.string(forKey: DefaultsKey.sessionLibraryDirectory) ?? defaultSessionLibraryDirectory() {
        didSet { UserDefaults.standard.set(sessionLibraryDirectory, forKey: DefaultsKey.sessionLibraryDirectory) }
    }
    @Published var selectedSessionID = UserDefaults.standard.string(forKey: DefaultsKey.selectedSessionID) ?? "" {
        didSet { UserDefaults.standard.set(selectedSessionID, forKey: DefaultsKey.selectedSessionID) }
    }
    @Published var selectedIRSourceRaw = UserDefaults.standard.string(forKey: DefaultsKey.selectedIRSource) ?? IRRenderSource.currentSession.rawValue {
        didSet {
            UserDefaults.standard.set(selectedIRSourceRaw, forKey: DefaultsKey.selectedIRSource)
            handleIRSourceSelectionChanged(from: oldValue)
        }
    }
    @Published var availableSessions: [SessionInfo] = []
    @Published var newMeasurementSessionName = "session-01"

    @Published var sourceFilePath = ""
    @Published var renderedFilePath = ""
    @Published var logText = ""

    @Published var sampleRate = "48000"
    @Published var channels = "16"
    @Published var sweepSeconds = "1.0"
    @Published var leadSilenceSeconds = "0.10"
    @Published var tailSilenceSeconds = "0.20"
    @Published var startFrequency = "20"
    @Published var endFrequency = "22000"
    @Published var irLength = "4096"
    @Published var prePeakSamples = "128"
    @Published var sweepLevelDB = "-18"

    @Published var realtimeBlockSize = "512"
    @Published var realtimeOutputTrimDB = "0"
    @Published var realtimePrefillBlocks = "4"
    @Published var realtimeStatus = "未启动"
    @Published var realtimeIsRunning = false
    @Published var realtimeDiagnostics = RealtimeDiagnostics()
    @Published var monitorChannelMutes = Array(repeating: false, count: 16)
    @Published var monitorChannelSolos = Array(repeating: false, count: 16)
    @Published var monitorMasterMuted = false
    @Published var monitorDimEnabled = false
    @Published var monitorSoloGroups = AppViewModel.defaultMonitorSoloGroups()
    @Published var headTrackingEnabled = UserDefaults.standard.bool(forKey: DefaultsKey.headTrackingEnabled) {
        didSet {
            UserDefaults.standard.set(headTrackingEnabled, forKey: DefaultsKey.headTrackingEnabled)
            publishHeadTrackingControls()
        }
    }
    @Published var headTrackingOSCEnabled = UserDefaults.standard.bool(forKey: DefaultsKey.headTrackingOSCEnabled) {
        didSet {
            UserDefaults.standard.set(headTrackingOSCEnabled, forKey: DefaultsKey.headTrackingOSCEnabled)
        }
    }
    @Published var headTrackingYaw = "0" {
        didSet { publishHeadTrackingControls() }
    }
    @Published var headTrackingPitch = "0" {
        didSet { publishHeadTrackingControls() }
    }
    @Published var headTrackingRoll = "0" {
        didSet { publishHeadTrackingControls() }
    }
    @Published var headTrackingStatus = "头追未启动"
    @Published var speakerLayout = SpeakerDirection.defaultStudio916

    @Published var measurementProgress = 0.0
    @Published var measurementStatus = "等待开始"
    @Published var isMeasuring = false
    @Published var isGeneratingMeasurement = false

    @Published var renderProgress = 0.0
    @Published var renderStatus = "等待渲染"
    @Published var isRendering = false

    private var activePlayer: OutputQueuePlayer?
    private var realtimeEngine: RealTimeBinauralEngine?
    private var headTrackerReceiver: HeadTrackerOSCReceiver?
    private let monitorControls = AudioMonitorControls(channelCount: 16)
    private let headTrackingControls = HeadTrackingControls()

    var selectedIRSource: IRRenderSource {
        get { IRRenderSource(rawValue: selectedIRSourceRaw) ?? .currentSession }
        set { selectedIRSourceRaw = newValue.rawValue }
    }

    var estimatedMeasurementDurationText: String {
        guard let manifest = try? currentManifest() else { return "-" }
        let seconds = Double(manifest.sectionFrames * manifest.channels) / manifest.sampleRate
        return String(format: "%.1f s", seconds)
    }

    func loadDevices() {
        do {
            let devices = try AudioDeviceCatalog.listDevices()
            inputDevices = devices.filter { $0.inputChannels >= 2 }.sorted { $0.name < $1.name }
            outputDevices = devices.filter { $0.outputChannels >= 2 }.sorted { $0.name < $1.name }

            if realtimeInputUID.isEmpty { realtimeInputUID = inputDevices.first?.uid ?? "" }
            if realtimeOutputUID.isEmpty || !outputDevices.contains(where: { $0.uid == realtimeOutputUID }) {
                realtimeOutputUID = outputDevices.first?.uid ?? ""
            }
            if measurementInputUID.isEmpty { measurementInputUID = inputDevices.first?.uid ?? "" }
            if measurementOutputUID.isEmpty { measurementOutputUID = outputDevices.first?.uid ?? "" }

            log("已刷新音频设备列表。")
        } catch {
            log("设备枚举失败: \(error.localizedDescription)")
        }
    }

    func chooseSessionLibraryDirectory() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.allowsMultipleSelection = false
        if panel.runModal() == .OK, let url = panel.url {
            sessionLibraryDirectory = url.path
            refreshSessions()
        }
    }

    func refreshSessions() {
        let root = URL(fileURLWithPath: sessionLibraryDirectory, isDirectory: true)
        do {
            try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
            let children = try FileManager.default.contentsOfDirectory(
                at: root,
                includingPropertiesForKeys: [.isDirectoryKey],
                options: [.skipsHiddenFiles]
            )
            var sessions: [SessionInfo] = []
            for child in children.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) {
                let manifestURL = child.appendingPathComponent("manifest.json")
                let irDir = child.appendingPathComponent("ir", isDirectory: true)
                guard FileManager.default.fileExists(atPath: manifestURL.path),
                      FileManager.default.fileExists(atPath: irDir.path) else {
                    continue
                }
                let manifest = try loadManifestFile(from: child)
                sessions.append(SessionInfo(url: child, name: child.lastPathComponent, manifest: manifest))
            }
            availableSessions = sessions
            if let exact = sessions.first(where: { $0.id == selectedSessionID }) {
                selectedSessionID = exact.id
            } else {
                selectedSessionID = sessions.first?.id ?? ""
            }
            log("已刷新会话列表，共 \(sessions.count) 个。")
        } catch {
            log("刷新会话列表失败: \(error.localizedDescription)")
        }
    }

    func chooseSourceFile() {
        let panel = NSOpenPanel()
        if let wavType = UTType(filenameExtension: "wav") {
            panel.allowedContentTypes = [wavType]
        }
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        if panel.runModal() == .OK, let url = panel.url {
            sourceFilePath = url.path
        }
    }

    func generateMeasurementSession() {
        guard !isGeneratingMeasurement else { return }
        isGeneratingMeasurement = true
        measurementProgress = 0.0
        measurementStatus = "生成测量会话..."
        let rootPath = sessionLibraryDirectory
        let sessionName = normalizedSessionName()
        let manifest: MeasurementManifest
        do {
            manifest = try currentManifest()
        } catch {
            isGeneratingMeasurement = false
            measurementStatus = "参数错误"
            log("生成测量会话失败: \(error.localizedDescription)")
            return
        }

        Task.detached { [weak self] in
            guard let self else { return }
            do {
                let sessionURL = URL(fileURLWithPath: rootPath, isDirectory: true).appendingPathComponent(sessionName, isDirectory: true)
                try FileManager.default.createDirectory(at: sessionURL, withIntermediateDirectories: true)

                let rawSweep = DSP.makeLogSweep(
                    sampleRate: manifest.sampleRate,
                    seconds: manifest.sweepSeconds,
                    startFrequency: manifest.startFrequency,
                    endFrequency: manifest.endFrequency
                )
                let sweep = rawSweep.map { $0 * manifest.resolvedSweepLinearGain }
                await MainActor.run {
                    self.measurementProgress = 0.15
                    self.measurementStatus = "正在生成 \(manifest.channels) 通道测试信号..."
                }

                let timelineFrames = manifest.sectionFrames * manifest.channels
                var interleaved = Array(repeating: Float.zero, count: timelineFrames * manifest.channels)
                for channel in 0..<manifest.channels {
                    let startFrame = channel * manifest.sectionFrames + manifest.leadFrames
                    for index in 0..<sweep.count {
                        let frame = startFrame + index
                        interleaved[frame * manifest.channels + channel] = sweep[index]
                    }
                }

                await MainActor.run {
                    self.measurementProgress = 0.75
                    self.measurementStatus = "正在写入会话文件..."
                }

                try WaveIO.writeInterleavedFloat32(
                    path: sessionURL.appendingPathComponent(manifest.stimulusFilename),
                    sampleRate: manifest.sampleRate,
                    channelCount: manifest.channels,
                    interleavedSamples: interleaved
                )
                try WaveIO.writeFloat32(
                    path: sessionURL.appendingPathComponent("reference_sweep.wav"),
                    sampleRate: manifest.sampleRate,
                    channels: [sweep]
                )
                let json = try JSONEncoder.pretty.encode(manifest)
                try json.write(to: sessionURL.appendingPathComponent("manifest.json"))

                await MainActor.run {
                    self.selectedSessionID = sessionURL.path
                    self.measurementProgress = 1.0
                    self.measurementStatus = "测量会话已生成"
                    self.isGeneratingMeasurement = false
                    self.log("已生成测量会话: \(sessionURL.path)，扫频峰值 \(String(format: "%.1f", manifest.resolvedSweepLevelDB)) dBFS")
                    self.refreshSessions()
                }
            } catch {
                await MainActor.run {
                    self.isGeneratingMeasurement = false
                    self.measurementStatus = "生成失败"
                    self.log("生成测量会话失败: \(error.localizedDescription)")
                }
            }
        }
    }

    func startMeasurement() {
        guard !isMeasuring else { return }
        guard let outputDevice = selectedMeasurementOutput(), let inputDevice = selectedMeasurementInput() else {
            log("请先选择测量输入和输出设备。")
            return
        }
        let sessionURL = currentMeasurementSessionURL()
        isMeasuring = true
        measurementProgress = 0.0
        measurementStatus = "准备测量..."

        Task.detached { [weak self] in
            guard let self else { return }
            do {
                let manifest = try loadManifestFile(from: sessionURL)
                let stimulus = try WaveIO.read(path: sessionURL.appendingPathComponent(manifest.stimulusFilename))
                let interleaved = interleaveChannels(stimulus.channels)

                let player = OutputQueuePlayer(
                    samples: interleaved,
                    sampleRate: stimulus.sampleRate,
                    channels: stimulus.channelCount,
                    deviceUID: outputDevice.uid
                )
                let recorder = InputQueueRecorder(
                    sampleRate: stimulus.sampleRate,
                    channels: 2,
                    deviceUID: inputDevice.uid
                )

                try recorder.start()
                try player.start()
                await MainActor.run {
                    self.log("开始测量: 输出 \(outputDevice.name), 输入 \(inputDevice.name)")
                }

                let totalPlaybackSeconds = Double(stimulus.frameCount) / stimulus.sampleRate
                let startTime = Date()
                while !player.isFinished {
                    let elapsed = Date().timeIntervalSince(startTime)
                    let progress = min(0.82, totalPlaybackSeconds > 0 ? (elapsed / totalPlaybackSeconds) * 0.82 : 0.0)
                    await MainActor.run {
                        self.measurementProgress = progress
                        self.measurementStatus = "测量播放中 \(Int(progress / 0.82 * 100))%"
                    }
                    try await Task.sleep(for: .milliseconds(50))
                }

                try await Task.sleep(for: .milliseconds(Int(manifest.tailSilenceSeconds * 1000.0) + 150))
                recorder.stop()

                let recorded = deinterleaveSamples(recorder.capturedSamples, channels: 2)
                let recordedURL = sessionURL.appendingPathComponent(manifest.recordedFilename)
                try WaveIO.writeFloat32(path: recordedURL, sampleRate: stimulus.sampleRate, channels: recorded)
                await MainActor.run {
                    self.measurementProgress = 0.84
                    self.measurementStatus = "录音完成，提取 IR..."
                }

                try extractIRsToDisk(
                    sessionURL: sessionURL,
                    manifest: manifest,
                    recorded: AudioFileData(sampleRate: stimulus.sampleRate, channels: recorded)
                ) { progress in
                    Task { @MainActor in
                        self.measurementProgress = 0.84 + progress * 0.16
                        self.measurementStatus = "提取 IR \(Int(progress * 100))%"
                    }
                }

                await MainActor.run {
                    self.measurementProgress = 1.0
                    self.measurementStatus = "测量完成"
                    self.isMeasuring = false
                    self.log("IR 提取完成，保存在 \(sessionURL.appendingPathComponent("ir", isDirectory: true).path)")
                    self.refreshSessions()
                }
            } catch {
                await MainActor.run {
                    self.isMeasuring = false
                    self.measurementStatus = "测量失败"
                    self.log("测量失败: \(error.localizedDescription)")
                }
            }
        }
    }

    func extractExistingRecording() {
        guard let session = selectedSession() else {
            log("请先选择一个已有会话。")
            return
        }
        Task.detached { [weak self] in
            guard let self else { return }
            do {
                let recorded = try WaveIO.read(path: session.url.appendingPathComponent(session.manifest.recordedFilename))
                try extractIRsToDisk(
                    sessionURL: session.url,
                    manifest: session.manifest,
                    recorded: recorded
                ) { progress in
                    Task { @MainActor in
                        self.measurementProgress = progress
                        self.measurementStatus = "重提取 IR \(Int(progress * 100))%"
                    }
                }
                await MainActor.run {
                    self.measurementStatus = "IR 重提取完成"
                    self.measurementProgress = 1.0
                    self.log("已从现有录音重新提取 IR。")
                    self.refreshSessions()
                }
            } catch {
                await MainActor.run {
                    self.log("IR 提取失败: \(error.localizedDescription)")
                }
            }
        }
    }

    func renderBinaural() {
        guard !sourceFilePath.isEmpty else {
            log("请先选择要渲染的源文件。")
            return
        }
        guard !isRendering else { return }
        let selectedIR: RenderIRSelection
        do {
            selectedIR = try selectedRenderIRSelection()
        } catch {
            log(error.localizedDescription)
            return
        }

        isRendering = true
        renderProgress = 0.0
        renderStatus = "准备渲染..."
        let sourcePath = sourceFilePath
        let requestedOutputPath = renderedFilePath
        let defaultOutputURL = selectedIRSource == .currentSession
            ? (selectedSession()?.url.appendingPathComponent("binaural_render.wav") ?? URL(fileURLWithPath: sourcePath).deletingLastPathComponent().appendingPathComponent("binaural_render.wav"))
            : URL(fileURLWithPath: sourcePath).deletingLastPathComponent().appendingPathComponent("\(selectedIR.name)-binaural_render.wav")

        Task.detached { [weak self] in
            guard let self else { return }
            do {
                await MainActor.run {
                    self.renderProgress = 0.02
                    self.renderStatus = "读取源文件..."
                }
                let source = try WaveIO.read(path: URL(fileURLWithPath: sourcePath))

                await MainActor.run {
                    self.renderProgress = 0.08
                    self.renderStatus = "加载 IR..."
                }
                let irLoad = selectedIR.irBank
                let irs = irLoad.irs
                let usedChannels = min(source.channelCount, irs.count)
                guard usedChannels > 0 else {
                    throw WaveError.invalidFormat("源文件没有可用于渲染的声道，或当前会话没有可用 IR。")
                }

                await MainActor.run {
                    self.renderProgress = 0.12
                    self.renderStatus = "开始卷积..."
                    self.log("准备渲染: 源文件 \(source.channelCount) 声道, 使用 \(usedChannels) 声道, \(source.frameCount) 帧")
                    self.logIRSafetyIfNeeded(irLoad)
                }

                let maxIR = irs.map(\.left.count).max() ?? 0
                let outputFrames = source.frameCount + maxIR - 1
                var left = Array(repeating: Float.zero, count: outputFrames)
                var right = Array(repeating: Float.zero, count: outputFrames)

                for channel in 0..<usedChannels {
                    let convL = try DSP.convolve(source.channels[channel], irs[channel].left)
                    let convR = try DSP.convolve(source.channels[channel], irs[channel].right)
                    for index in 0..<outputFrames {
                        left[index] += convL[index]
                        right[index] += convR[index]
                    }
                    await MainActor.run {
                        self.renderProgress = 0.12 + Double(channel + 1) / Double(max(usedChannels, 1)) * 0.78
                        self.renderStatus = "卷积中 \(channel + 1)/\(usedChannels)"
                    }
                }

                let renderPeak = max(left.map { abs($0) }.max() ?? 0, right.map { abs($0) }.max() ?? 0)
                if renderPeak > 0 {
                    let renderScale: Float = 0.98 / renderPeak
                    left = left.map { $0 * renderScale }
                    right = right.map { $0 * renderScale }
                }

                let outputURL = requestedOutputPath.isEmpty
                    ? defaultOutputURL
                    : URL(fileURLWithPath: requestedOutputPath)

                await MainActor.run {
                    self.renderProgress = 0.95
                    self.renderStatus = "写入文件..."
                }
                try WaveIO.writeFloat32(path: outputURL, sampleRate: source.sampleRate, channels: [left, right])
                await MainActor.run {
                    self.renderedFilePath = outputURL.path
                    self.renderProgress = 1.0
                    self.renderStatus = "渲染完成"
                    self.isRendering = false
                    self.log("已完成双耳渲染: \(outputURL.path)")
                }
            } catch {
                await MainActor.run {
                    self.isRendering = false
                    self.renderStatus = "渲染失败"
                    self.log("双耳渲染失败: \(error.localizedDescription)")
                }
            }
        }
    }

    func playRendered() {
        do {
            guard !renderedFilePath.isEmpty else {
                log("请先渲染双耳输出。")
                return
            }
            guard let outputDevice = selectedRealtimeOutput() else {
                log("请先选择主界面输出设备。")
                return
            }
            let rendered = try WaveIO.read(path: URL(fileURLWithPath: renderedFilePath))
            let interleaved = interleaveChannels(rendered.channels)
            let player = OutputQueuePlayer(
                samples: interleaved,
                sampleRate: rendered.sampleRate,
                channels: rendered.channelCount,
                deviceUID: outputDevice.uid
            )
            activePlayer = player
            try player.start()
            log("开始回放双耳结果。")
        } catch {
            log("回放失败: \(error.localizedDescription)")
        }
    }

    func startRealtimeRender() {
        do {
            guard let inputDevice = selectedRealtimeInput(), let outputDevice = selectedRealtimeOutput() else {
                log("请先选择实时输入和输出设备。")
                return
            }
            let selectedIR = try selectedRenderIRSelection()
            let irLoad = selectedIR.irBank
            let irBank = irLoad.irs
            guard !irBank.isEmpty else {
                log("当前 IR 来源没有可用 IR。")
                return
            }
            let requestedChannels = min(selectedIR.channels, inputDevice.inputChannels)
            guard requestedChannels > 0 else {
                log("所选输入设备没有可用输入通道。")
                return
            }
            guard let blockSize = Int(realtimeBlockSize), blockSize > 0, blockSize.nonzeroBitCount == 1 else {
                log("实时块大小必须是 2 的幂，比如 128/256/512。")
                return
            }
            guard let outputTrimDB = Double(realtimeOutputTrimDB) else {
                log("实时输出增益参数无效。")
                return
            }
            guard let prefillBlocks = Int(realtimePrefillBlocks), prefillBlocks >= 2, prefillBlocks <= 32 else {
                log("预充缓冲块数建议设置在 2 到 32 之间。")
                return
            }
            let targetSampleRate = selectedIR.sampleRate
            guard abs(inputDevice.nominalSampleRate - targetSampleRate) < 1.0 else {
                log("实时输入设备采样率是 \(Int(inputDevice.nominalSampleRate)) Hz，但会话是 \(Int(targetSampleRate)) Hz。请先在 Audio MIDI Setup 里把输入设备调到 \(Int(targetSampleRate)) Hz。")
                realtimeStatus = "输入采样率不匹配"
                return
            }
            guard abs(outputDevice.nominalSampleRate - targetSampleRate) < 1.0 else {
                log("实时输出设备采样率是 \(Int(outputDevice.nominalSampleRate)) Hz，但会话是 \(Int(targetSampleRate)) Hz。请先在 Audio MIDI Setup 里把输出设备调到 \(Int(targetSampleRate)) Hz。")
                realtimeStatus = "输出采样率不匹配"
                return
            }

            realtimeEngine?.stop()
            realtimeDiagnostics = RealtimeDiagnostics()
            realtimeEngine = try RealTimeBinauralEngine(
                sampleRate: selectedIR.sampleRate,
                inputDeviceID: inputDevice.id,
                outputDeviceID: outputDevice.id,
                inputChannels: requestedChannels,
                irBank: irBank,
                blockSize: blockSize,
                outputGain: Float(pow(10.0, outputTrimDB / 20.0)),
                prefillBlocks: prefillBlocks,
                monitorControls: monitorControls,
                headTrackingControls: headTrackingControls
            ) { [weak self] message in
                Task { @MainActor in
                    self?.log(message)
                }
            } diagnostics: { [weak self] stats in
                Task { @MainActor in
                    self?.realtimeDiagnostics = stats
                }
            }
            try realtimeEngine?.start()
            realtimeIsRunning = true
            realtimeStatus = "运行中: \(selectedIR.name), \(requestedChannels)ch -> 输出前2路, block \(blockSize), prefill \(prefillBlocks)"
            log("实时渲染 IR: \(selectedIR.name)")
            publishHeadTrackingControls()
            logIRSafetyIfNeeded(irLoad)
            if requestedChannels < selectedIR.channels {
                log("输入设备通道数不足，仅使用前 \(requestedChannels) 个输入通道。")
            }
        } catch {
            realtimeEngine?.stop()
            realtimeEngine = nil
            realtimeIsRunning = false
            realtimeStatus = "启动失败"
            log("启动实时渲染失败: \(error.localizedDescription)")
        }
    }

    func stopRealtimeRender() {
        realtimeEngine?.stop()
        realtimeEngine = nil
        realtimeIsRunning = false
        realtimeStatus = "已停止"
    }

    private func handleIRSourceSelectionChanged(from oldRawValue: String) {
        guard oldRawValue != selectedIRSourceRaw else { return }
        let newSourceName = selectedIRSource.displayName
        if realtimeIsRunning {
            log("切换 IR 来源: \(newSourceName)")
            realtimeStatus = "正在切换 IR: \(newSourceName)"
            startRealtimeRender()
        } else {
            log("已选择 IR 来源: \(newSourceName)")
        }
    }

    func toggleMonitorMute(channel: Int) {
        guard monitorChannelMutes.indices.contains(channel) else { return }
        monitorChannelMutes[channel].toggle()
        publishMonitorControls()
    }

    func toggleMonitorSolo(channel: Int) {
        guard monitorChannelSolos.indices.contains(channel) else { return }
        monitorChannelSolos[channel].toggle()
        publishMonitorControls()
    }

    func resetMonitorChannels() {
        monitorChannelMutes = Array(repeating: false, count: monitorChannelMutes.count)
        monitorChannelSolos = Array(repeating: false, count: monitorChannelSolos.count)
        monitorMasterMuted = false
        monitorDimEnabled = false
        publishMonitorControls()
    }

    func applyMonitorSoloGroup(_ groupIndex: Int) {
        guard monitorSoloGroups.indices.contains(groupIndex) else { return }
        let group = monitorSoloGroups[groupIndex]
        if monitorChannelSolos == group {
            monitorChannelSolos = Array(repeating: false, count: monitorChannelSolos.count)
        } else {
            monitorChannelSolos = group
        }
        publishMonitorControls()
    }

    func monitorSoloGroupIsActive(_ groupIndex: Int) -> Bool {
        guard monitorSoloGroups.indices.contains(groupIndex) else { return false }
        return monitorChannelSolos == monitorSoloGroups[groupIndex]
    }

    func toggleSoloGroupMembership(group: Int, channel: Int) {
        guard monitorSoloGroups.indices.contains(group),
              monitorSoloGroups[group].indices.contains(channel) else {
            return
        }
        let wasActive = monitorChannelSolos == monitorSoloGroups[group]
        monitorSoloGroups[group][channel].toggle()
        if wasActive {
            monitorChannelSolos = monitorSoloGroups[group]
            publishMonitorControls()
        }
    }

    func resetSoloGroupsToDefaults() {
        monitorSoloGroups = AppViewModel.defaultMonitorSoloGroups()
        publishMonitorControls()
    }

    private static func defaultMonitorSoloGroups() -> [[Bool]] {
        let groupA = boolMask(activeChannels: [0, 1, 2, 3, 4, 5, 6, 7, 8, 9])
        let groupB = boolMask(activeChannels: [10, 11, 12, 13, 14, 15])
        let groupC = boolMask(activeChannels: Array(4..<16))
        return [groupA, groupB, groupC]
    }

    private static func boolMask(activeChannels: [Int], count: Int = 16) -> [Bool] {
        var mask = Array(repeating: false, count: count)
        for channel in activeChannels where mask.indices.contains(channel) {
            mask[channel] = true
        }
        return mask
    }

    private func publishMonitorControls() {
        monitorControls.update(
            AudioMonitorState(
                channelMutes: monitorChannelMutes,
                channelSolos: monitorChannelSolos,
                masterMuted: monitorMasterMuted,
                dimEnabled: monitorDimEnabled
            )
        )
    }

    func setMonitorMasterMuted(_ muted: Bool) {
        monitorMasterMuted = muted
        publishMonitorControls()
    }

    func setMonitorDimEnabled(_ enabled: Bool) {
        monitorDimEnabled = enabled
        publishMonitorControls()
    }

    func startHeadTrackingOSC() {
        do {
            headTrackerReceiver?.stop()
            let receiver = HeadTrackerOSCReceiver(port: 8000) { [weak self] pose in
                Task { @MainActor in
                    self?.applyIncomingHeadTrackerPose(pose)
                }
            }
            try receiver.start()
            headTrackerReceiver = receiver
            headTrackingOSCEnabled = true
            headTrackingStatus = "OSC 监听中: UDP 8000"
            log("头追 OSC 已启动: UDP 8000。")
        } catch {
            headTrackerReceiver = nil
            headTrackingOSCEnabled = false
            headTrackingStatus = "OSC 启动失败"
            log("头追 OSC 启动失败: \(error.localizedDescription)")
        }
    }

    func stopHeadTrackingOSC() {
        headTrackerReceiver?.stop()
        headTrackerReceiver = nil
        headTrackingOSCEnabled = false
        headTrackingStatus = "头追未启动"
        log("头追 OSC 已停止。")
    }

    func zeroHeadTracking() {
        headTrackingYaw = "0"
        headTrackingPitch = "0"
        headTrackingRoll = "0"
        publishHeadTrackingControls()
    }

    private func applyIncomingHeadTrackerPose(_ pose: HeadTrackerPose) {
        if let yaw = pose.yaw {
            headTrackingYaw = String(format: "%.2f", yaw)
        }
        if let pitch = pose.pitch {
            headTrackingPitch = String(format: "%.2f", pitch)
        }
        if let roll = pose.roll {
            headTrackingRoll = String(format: "%.2f", roll)
        }
        headTrackingStatus = "OSC: \(pose.debugSummary)"
        publishHeadTrackingControls()
    }

    private func publishHeadTrackingControls() {
        let state = HeadTrackingState(
            enabled: headTrackingEnabled,
            yaw: Double(headTrackingYaw) ?? 0,
            pitch: Double(headTrackingPitch) ?? 0,
            roll: Double(headTrackingRoll) ?? 0,
            layout: speakerLayout
        )
        headTrackingControls.update(state)
    }

    private func logIRSafetyIfNeeded(_ irLoad: IRBankForRendering) {
        guard irLoad.appliedScale < 0.999 else { return }
        let scaleDB = 20.0 * log10(Double(irLoad.appliedScale))
        log(
            "IR 峰值过高: 原始峰值 \(String(format: "%.2f", irLoad.originalPeak))，已自动缩放 \(String(format: "%.1f", scaleDB)) dB 用于渲染。"
        )
    }

    private func currentManifest() throws -> MeasurementManifest {
        guard let sampleRate = Double(sampleRate),
              let channels = Int(channels),
              let sweepSeconds = Double(sweepSeconds),
              let leadSilenceSeconds = Double(leadSilenceSeconds),
              let tailSilenceSeconds = Double(tailSilenceSeconds),
              let startFrequency = Double(startFrequency),
              let endFrequency = Double(endFrequency),
              let irLength = Int(irLength),
              let prePeakSamples = Int(prePeakSamples),
              let sweepLevelDB = Double(sweepLevelDB) else {
            throw WaveError.invalidFormat("参数格式不正确。")
        }

        return MeasurementManifest(
            channels: channels,
            sampleRate: sampleRate,
            sweepSeconds: sweepSeconds,
            leadSilenceSeconds: leadSilenceSeconds,
            tailSilenceSeconds: tailSilenceSeconds,
            startFrequency: startFrequency,
            endFrequency: endFrequency,
            irLength: irLength,
            prePeakSamples: prePeakSamples,
            sweepLevelDB: sweepLevelDB,
            stimulusFilename: "stimulus_\(channels)ch.wav",
            recordedFilename: "recorded_stereo.wav"
        )
    }

    private func selectedRealtimeInput() -> AudioDeviceInfo? {
        inputDevices.first(where: { $0.uid == realtimeInputUID }) ?? inputDevices.first
    }

    private func selectedRealtimeOutput() -> AudioDeviceInfo? {
        outputDevices.first(where: { $0.uid == realtimeOutputUID }) ?? outputDevices.first
    }

    private func selectedMeasurementInput() -> AudioDeviceInfo? {
        inputDevices.first(where: { $0.uid == measurementInputUID }) ?? inputDevices.first
    }

    private func selectedMeasurementOutput() -> AudioDeviceInfo? {
        outputDevices.first(where: { $0.uid == measurementOutputUID }) ?? outputDevices.first
    }

    private func selectedSession() -> SessionInfo? {
        availableSessions.first(where: { $0.id == selectedSessionID }) ?? availableSessions.first
    }

    private func selectedRenderIRSelection() throws -> RenderIRSelection {
        switch selectedIRSource {
        case .currentSession:
            guard let session = selectedSession() else {
                throw WaveError.invalidFormat("请先选择一个带 IR 的会话。")
            }
            return RenderIRSelection(
                name: session.name,
                channels: session.manifest.channels,
                sampleRate: session.manifest.sampleRate,
                irBank: try loadIRBankForRendering(from: session.url, channels: session.manifest.channels)
            )
        case .appleMusic:
            return try loadBuiltInIRBankForRendering(preset: .appleMusic)
        case .dolbyRenderer:
            return try loadBuiltInIRBankForRendering(preset: .dolbyRenderer)
        }
    }

    private func currentMeasurementSessionURL() -> URL {
        let root = URL(fileURLWithPath: sessionLibraryDirectory, isDirectory: true)
        let name = normalizedSessionName()
        return root.appendingPathComponent(name, isDirectory: true)
    }

    private func normalizedSessionName() -> String {
        let trimmed = newMeasurementSessionName.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? "session-\(timestampForFilename())" : trimmed
    }

    private func timestampForFilename() -> String {
        let formatter = DateFormatter()
        formatter.dateFormat = "yyyyMMdd-HHmmss"
        return formatter.string(from: Date())
    }

    private func log(_ message: String) {
        logText += "[\(timestamp())] \(message)\n"
    }

    private func timestamp() -> String {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss"
        return formatter.string(from: Date())
    }
}

private func defaultSessionLibraryDirectory() -> String {
    let fileManager = FileManager.default
    let base = fileManager.urls(for: .musicDirectory, in: .userDomainMask).first
        ?? fileManager.urls(for: .documentDirectory, in: .userDomainMask).first
        ?? fileManager.homeDirectoryForCurrentUser
    return base
        .appendingPathComponent("16ch IR Renderer", isDirectory: true)
        .appendingPathComponent("Sessions", isDirectory: true)
        .path
}
