import Foundation
import AudioUnit
import AudioToolbox
import RealtimeDSP

final class StereoSampleQueue {
    private let lock = NSLock()
    private var samples: [Float] = []
    private var readOffset = 0

    func push(_ block: [Float]) {
        lock.lock()
        samples.append(contentsOf: block)
        let maxSamples = 2 * 48000 * 4
        let available = samples.count - readOffset
        if available > maxSamples {
            readOffset = samples.count - maxSamples
        }
        compactIfNeeded()
        lock.unlock()
    }

    func pop(frameCount: Int, channels: Int) -> ([Float], Bool) {
        let needed = frameCount * channels
        lock.lock()
        defer { lock.unlock() }
        let available = min(samples.count - readOffset, needed)
        var output = Array(repeating: Float.zero, count: needed)
        if available > 0 {
            output.replaceSubrange(0..<available, with: samples[readOffset..<(readOffset + available)])
            readOffset += available
            compactIfNeeded()
        }
        return (output, available < needed)
    }

    func availableFrames(channels: Int) -> Int {
        lock.lock()
        defer { lock.unlock() }
        return channels > 0 ? (samples.count - readOffset) / channels : 0
    }

    func clear() {
        lock.lock()
        samples.removeAll(keepingCapacity: true)
        readOffset = 0
        lock.unlock()
    }

    private func compactIfNeeded() {
        guard readOffset > 0, readOffset > samples.count / 2 || readOffset > 65536 else { return }
        samples.removeFirst(readOffset)
        readOffset = 0
    }
}

final class PartitionedStereoConvolver {
    let inputChannels: Int
    let activeChannels: Int
    let blockSize: Int
    private let handle: OpaquePointer
    private var outputBuffer: [Float]

    init(irBank: [StereoIR], inputChannels: Int, blockSize: Int, outputGain: Float) throws {
        let activeChannels = min(inputChannels, irBank.count)
        self.inputChannels = inputChannels
        self.activeChannels = activeChannels
        self.blockSize = blockSize
        let maxIR = irBank.map { max($0.left.count, $0.right.count) }.max() ?? blockSize
        self.outputBuffer = Array(repeating: 0, count: blockSize * 2)

        var leftIR = Array(repeating: Float.zero, count: activeChannels * maxIR)
        var rightIR = Array(repeating: Float.zero, count: activeChannels * maxIR)
        for channel in 0..<activeChannels {
            leftIR.replaceSubrange(
                (channel * maxIR)..<(channel * maxIR + irBank[channel].left.count),
                with: irBank[channel].left
            )
            rightIR.replaceSubrange(
                (channel * maxIR)..<(channel * maxIR + irBank[channel].right.count),
                with: irBank[channel].right
            )
        }

        var errorBuffer = Array(repeating: CChar(0), count: 512)
        guard let created = leftIR.withUnsafeBufferPointer({ leftBuffer in
            rightIR.withUnsafeBufferPointer { rightBuffer in
                RTConvolverCreate(
                    Int32(inputChannels),
                    Int32(activeChannels),
                    Int32(blockSize),
                    leftBuffer.baseAddress,
                    rightBuffer.baseAddress,
                    Int32(maxIR),
                    outputGain,
                    &errorBuffer,
                    Int32(errorBuffer.count)
                )
            }
        }) else {
            throw WaveError.invalidFormat(cStringMessage(errorBuffer))
        }
        self.handle = created
    }

    deinit {
        RTConvolverDestroy(handle)
    }

    func process(interleavedInput: [Float], frames: Int) throws -> [Float] {
        guard frames == blockSize, interleavedInput.count == frames * inputChannels else {
            throw WaveError.invalidFormat("实时卷积块尺寸与输入不匹配。")
        }
        var errorBuffer = Array(repeating: CChar(0), count: 512)
        let ok = interleavedInput.withUnsafeBufferPointer { inputBuffer in
            outputBuffer.withUnsafeMutableBufferPointer { outputPointer in
                RTConvolverProcess(
                    handle,
                    inputBuffer.baseAddress,
                    Int32(frames),
                    outputPointer.baseAddress,
                    &errorBuffer,
                    Int32(errorBuffer.count)
                )
            }
        }
        guard ok else {
            throw WaveError.invalidFormat(cStringMessage(errorBuffer))
        }
        return outputBuffer
    }
}

private struct DirectionVector {
    var x: Double
    var y: Double
    var z: Double

    func dot(_ other: DirectionVector) -> Double {
        x * other.x + y * other.y + z * other.z
    }
}

final class HeadTrackedSpeakerRemapper {
    private let inputChannels: Int
    private var smoothedMatrix: [[Float]]

    init(inputChannels: Int) {
        self.inputChannels = inputChannels
        self.smoothedMatrix = Self.identityMatrix(channelCount: inputChannels)
    }

    func process(block: [Float], state: HeadTrackingState) -> [Float] {
        guard state.enabled, inputChannels > 0 else {
            smoothedMatrix = Self.identityMatrix(channelCount: inputChannels)
            return block
        }

        let targetMatrix = makeMatrix(state: state)
        smoothToward(targetMatrix)
        return apply(matrix: smoothedMatrix, to: block)
    }

    private func makeMatrix(state: HeadTrackingState) -> [[Float]] {
        let count = inputChannels
        let layout = normalizedLayout(state.layout, count: count)
        let vectors = layout.map { Self.vector(azimuth: $0.azimuth, elevation: $0.elevation) }
        var matrix = Array(repeating: Array(repeating: Float.zero, count: count), count: count)

        for source in 0..<count {
            guard layout[source].participatesInHeadTracking else {
                matrix[source][source] = 1
                continue
            }
            let rotated = rotateInverseHead(
                vectors[source],
                yawDegrees: state.yaw,
                pitchDegrees: state.pitch,
                rollDegrees: state.roll
            )
            let candidates = nearestTargets(for: rotated, layout: layout, vectors: vectors)
            let energy = sqrt(candidates.reduce(0.0) { $0 + $1.weight * $1.weight })
            if energy <= 0 {
                matrix[source][source] = 1
            } else {
                for candidate in candidates {
                    matrix[source][candidate.channel] = Float(candidate.weight / energy)
                }
            }
        }
        return matrix
    }

    private func normalizedLayout(_ layout: [SpeakerDirection], count: Int) -> [SpeakerDirection] {
        var output = Array(repeating: SpeakerDirection(channel: 0, name: "", azimuth: 0, elevation: 0, participatesInHeadTracking: true), count: count)
        for index in 0..<count {
            if let explicit = layout.first(where: { $0.channel == index }) {
                output[index] = explicit
            } else if SpeakerDirection.defaultStudio916.indices.contains(index) {
                output[index] = SpeakerDirection.defaultStudio916[index]
            } else {
                output[index] = SpeakerDirection(channel: index, name: "Ch\(index + 1)", azimuth: 0, elevation: 0, participatesInHeadTracking: true)
            }
        }
        return output
    }

    private func nearestTargets(
        for direction: DirectionVector,
        layout: [SpeakerDirection],
        vectors: [DirectionVector]
    ) -> [(channel: Int, weight: Double)] {
        let ranked = vectors.indices
            .filter { layout[$0].participatesInHeadTracking }
            .map { index -> (channel: Int, distance: Double) in
                let dot = max(-1.0, min(1.0, direction.dot(vectors[index])))
                return (index, acos(dot))
            }
            .sorted { $0.distance < $1.distance }

        guard let first = ranked.first else { return [] }
        if first.distance < 0.0001 {
            return [(first.channel, 1.0)]
        }

        return ranked.prefix(4).map { candidate in
            let safeDistance = max(candidate.distance, 0.0001)
            return (candidate.channel, 1.0 / (safeDistance * safeDistance))
        }
    }

    private func smoothToward(_ target: [[Float]]) {
        let coefficient: Float = 0.18
        for source in 0..<min(smoothedMatrix.count, target.count) {
            for destination in 0..<min(smoothedMatrix[source].count, target[source].count) {
                smoothedMatrix[source][destination] += (target[source][destination] - smoothedMatrix[source][destination]) * coefficient
            }
        }
    }

    private func apply(matrix: [[Float]], to block: [Float]) -> [Float] {
        let frames = block.count / max(inputChannels, 1)
        var output = Array(repeating: Float.zero, count: block.count)
        for frame in 0..<frames {
            let frameOffset = frame * inputChannels
            for source in 0..<inputChannels {
                let sample = block[frameOffset + source]
                guard sample != 0 else { continue }
                for destination in 0..<inputChannels {
                    output[frameOffset + destination] += sample * matrix[source][destination]
                }
            }
        }
        return output
    }

    private func rotateInverseHead(
        _ vector: DirectionVector,
        yawDegrees: Double,
        pitchDegrees: Double,
        rollDegrees: Double
    ) -> DirectionVector {
        var v = vector
        v = Self.rotateY(v, degrees: -yawDegrees)
        v = Self.rotateX(v, degrees: -pitchDegrees)
        v = Self.rotateZ(v, degrees: -rollDegrees)
        return v
    }

    private static func vector(azimuth: Double, elevation: Double) -> DirectionVector {
        let azimuthRadians = azimuth * .pi / 180.0
        let elevationRadians = elevation * .pi / 180.0
        let horizontal = cos(elevationRadians)
        return DirectionVector(
            x: sin(azimuthRadians) * horizontal,
            y: sin(elevationRadians),
            z: cos(azimuthRadians) * horizontal
        )
    }

    private static func rotateX(_ vector: DirectionVector, degrees: Double) -> DirectionVector {
        let radians = degrees * .pi / 180.0
        let c = cos(radians)
        let s = sin(radians)
        return DirectionVector(x: vector.x, y: vector.y * c - vector.z * s, z: vector.y * s + vector.z * c)
    }

    private static func rotateY(_ vector: DirectionVector, degrees: Double) -> DirectionVector {
        let radians = degrees * .pi / 180.0
        let c = cos(radians)
        let s = sin(radians)
        return DirectionVector(x: vector.x * c + vector.z * s, y: vector.y, z: -vector.x * s + vector.z * c)
    }

    private static func rotateZ(_ vector: DirectionVector, degrees: Double) -> DirectionVector {
        let radians = degrees * .pi / 180.0
        let c = cos(radians)
        let s = sin(radians)
        return DirectionVector(x: vector.x * c - vector.y * s, y: vector.x * s + vector.y * c, z: vector.z)
    }

    private static func identityMatrix(channelCount: Int) -> [[Float]] {
        var matrix = Array(repeating: Array(repeating: Float.zero, count: channelCount), count: channelCount)
        for index in 0..<channelCount {
            matrix[index][index] = 1
        }
        return matrix
    }
}

private func cStringMessage(_ buffer: [CChar]) -> String {
    let bytes = buffer.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }
    let message = String(decoding: bytes, as: UTF8.self)
    return message.isEmpty ? "未知实时卷积错误。" : message
}

final class HALInputCapture {
    typealias Handler = (_ samples: [Float], _ frames: Int) -> Void

    private let deviceID: AudioDeviceID
    private let sampleRate: Double
    private let channels: Int
    private let handler: Handler
    private var unit: AudioUnit?
    private(set) var isRunning = false

    init(deviceID: AudioDeviceID, sampleRate: Double, channels: Int, handler: @escaping Handler) {
        self.deviceID = deviceID
        self.sampleRate = sampleRate
        self.channels = channels
        self.handler = handler
    }

    func start() throws {
        let unit = try makeHALUnit()
        self.unit = unit

        var enableIO: UInt32 = 1
        var disableIO: UInt32 = 0
        try check(AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_EnableIO,
            kAudioUnitScope_Input,
            1,
            &enableIO,
            UInt32(MemoryLayout<UInt32>.size)
        ))
        try check(AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_EnableIO,
            kAudioUnitScope_Output,
            0,
            &disableIO,
            UInt32(MemoryLayout<UInt32>.size)
        ))

        var deviceID = self.deviceID
        try check(AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global,
            0,
            &deviceID,
            UInt32(MemoryLayout<AudioDeviceID>.size)
        ))

        var format = makeASBD(sampleRate: sampleRate, channels: channels)
        try check(AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_StreamFormat,
            kAudioUnitScope_Output,
            1,
            &format,
            UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        ))

        var callback = AURenderCallbackStruct(
            inputProc: halInputCallback,
            inputProcRefCon: Unmanaged.passUnretained(self).toOpaque()
        )
        try check(AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_SetInputCallback,
            kAudioUnitScope_Global,
            0,
            &callback,
            UInt32(MemoryLayout<AURenderCallbackStruct>.size)
        ))

        try check(AudioUnitInitialize(unit))
        try check(AudioOutputUnitStart(unit))
        isRunning = true
    }

    func stop() {
        guard let unit else { return }
        AudioOutputUnitStop(unit)
        AudioUnitUninitialize(unit)
        AudioComponentInstanceDispose(unit)
        self.unit = nil
        isRunning = false
    }

    fileprivate func handleInput(
        flags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
        timeStamp: UnsafePointer<AudioTimeStamp>,
        frameCount: UInt32
    ) -> OSStatus {
        guard let unit else { return noErr }
        let sampleCount = Int(frameCount) * channels
        var samples = Array(repeating: Float.zero, count: sampleCount)

        let status = samples.withUnsafeMutableBufferPointer { buffer in
            let audioBuffer = AudioBuffer(
                mNumberChannels: UInt32(channels),
                mDataByteSize: UInt32(sampleCount * MemoryLayout<Float>.size),
                mData: buffer.baseAddress
            )
            var audioBufferList = AudioBufferList(mNumberBuffers: 1, mBuffers: audioBuffer)
            return AudioUnitRender(unit, flags, timeStamp, 1, frameCount, &audioBufferList)
        }
        if status == noErr {
            handler(samples, Int(frameCount))
        }
        return status
    }
}

private let halInputCallback: AURenderCallback = { refCon, flags, timeStamp, _, frameCount, _ in
    let capture = Unmanaged<HALInputCapture>.fromOpaque(refCon).takeUnretainedValue()
    return capture.handleInput(flags: flags, timeStamp: timeStamp, frameCount: frameCount)
}

final class HALOutputPlayback {
    typealias Provider = (_ frames: Int) -> [Float]

    private let deviceID: AudioDeviceID
    private let sampleRate: Double
    private let channels: Int
    private let provider: Provider
    private var unit: AudioUnit?
    private(set) var isRunning = false

    init(deviceID: AudioDeviceID, sampleRate: Double, channels: Int, provider: @escaping Provider) {
        self.deviceID = deviceID
        self.sampleRate = sampleRate
        self.channels = channels
        self.provider = provider
    }

    func start() throws {
        let unit = try makeHALUnit()
        self.unit = unit

        var enableIO: UInt32 = 1
        var disableIO: UInt32 = 0
        try check(AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_EnableIO,
            kAudioUnitScope_Output,
            0,
            &enableIO,
            UInt32(MemoryLayout<UInt32>.size)
        ))
        try check(AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_EnableIO,
            kAudioUnitScope_Input,
            1,
            &disableIO,
            UInt32(MemoryLayout<UInt32>.size)
        ))

        var deviceID = self.deviceID
        try check(AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global,
            0,
            &deviceID,
            UInt32(MemoryLayout<AudioDeviceID>.size)
        ))

        var format = makeASBD(sampleRate: sampleRate, channels: channels)
        try check(AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_StreamFormat,
            kAudioUnitScope_Input,
            0,
            &format,
            UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        ))

        var callback = AURenderCallbackStruct(
            inputProc: halOutputCallback,
            inputProcRefCon: Unmanaged.passUnretained(self).toOpaque()
        )
        try check(AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_SetRenderCallback,
            kAudioUnitScope_Input,
            0,
            &callback,
            UInt32(MemoryLayout<AURenderCallbackStruct>.size)
        ))

        try check(AudioUnitInitialize(unit))
        try check(AudioOutputUnitStart(unit))
        isRunning = true
    }

    func stop() {
        guard let unit else { return }
        AudioOutputUnitStop(unit)
        AudioUnitUninitialize(unit)
        AudioComponentInstanceDispose(unit)
        self.unit = nil
        isRunning = false
    }

    fileprivate func render(ioData: UnsafeMutablePointer<AudioBufferList>?, frameCount: UInt32) -> OSStatus {
        guard let ioData else { return noErr }
        let expectedSamples = Int(frameCount) * channels
        let chunk = provider(Int(frameCount))
        let samples = chunk.count == expectedSamples ? chunk : Array(repeating: Float.zero, count: expectedSamples)
        let buffers = UnsafeMutableAudioBufferListPointer(ioData)
        if buffers.count == 1 {
            if let destination = buffers[0].mData?.assumingMemoryBound(to: Float.self) {
                samples.withContiguousStorageIfAvailable { storage in
                    destination.update(from: storage.baseAddress!, count: expectedSamples)
                }
                buffers[0].mDataByteSize = UInt32(expectedSamples * MemoryLayout<Float>.size)
            }
        } else {
            let frames = Int(frameCount)
            for bufferIndex in 0..<min(buffers.count, channels) {
                guard let destination = buffers[bufferIndex].mData?.assumingMemoryBound(to: Float.self) else { continue }
                for frame in 0..<frames {
                    destination[frame] = samples[frame * channels + bufferIndex]
                }
                buffers[bufferIndex].mDataByteSize = UInt32(frames * MemoryLayout<Float>.size)
            }
        }
        return noErr
    }
}

private let halOutputCallback: AURenderCallback = { refCon, _, _, _, frameCount, ioData in
    let playback = Unmanaged<HALOutputPlayback>.fromOpaque(refCon).takeUnretainedValue()
    return playback.render(ioData: ioData, frameCount: frameCount)
}

final class RealTimeBinauralEngine: @unchecked Sendable {
    private let sampleQueue = StereoSampleQueue()
    private let convolver: PartitionedStereoConvolver
    private let inputChannels: Int
    private let blockSize: Int
    private let prefillBlocks: Int
    private let monitorControls: AudioMonitorControls
    private let headTrackingControls: HeadTrackingControls
    private let speakerRemapper: HeadTrackedSpeakerRemapper
    private let processingQueue = DispatchQueue(label: "local.codex.irrenderer16ch.realtime-convolution", qos: .userInitiated)
    private var inputPending: [Float] = []
    private var inputPendingReadOffset = 0
    private var inputCapture: HALInputCapture!
    private var outputPlayback: HALOutputPlayback!
    private let log: @Sendable (String) -> Void
    private let diagnosticsHandler: @Sendable (RealtimeDiagnostics) -> Void
    private let lock = NSLock()
    private var diagnostics = RealtimeDiagnostics()
    private var lastDiagnosticsUpdate = CFAbsoluteTimeGetCurrent()
    private var isOutputPrimed = false

    init(
        sampleRate: Double,
        inputDeviceID: AudioDeviceID,
        outputDeviceID: AudioDeviceID,
        inputChannels: Int,
        irBank: [StereoIR],
        blockSize: Int,
        outputGain: Float,
        prefillBlocks: Int = 4,
        monitorControls: AudioMonitorControls,
        headTrackingControls: HeadTrackingControls,
        log: @escaping @Sendable (String) -> Void,
        diagnostics: @escaping @Sendable (RealtimeDiagnostics) -> Void
    ) throws {
        self.inputChannels = inputChannels
        self.blockSize = blockSize
        self.prefillBlocks = max(2, prefillBlocks)
        self.monitorControls = monitorControls
        self.headTrackingControls = headTrackingControls
        self.speakerRemapper = HeadTrackedSpeakerRemapper(inputChannels: inputChannels)
        self.log = log
        self.diagnosticsHandler = diagnostics
        self.convolver = try PartitionedStereoConvolver(
            irBank: irBank,
            inputChannels: inputChannels,
            blockSize: blockSize,
            outputGain: outputGain
        )

        outputPlayback = HALOutputPlayback(
            deviceID: outputDeviceID,
            sampleRate: sampleRate,
            channels: 2
        ) { [weak self] frames in
            self?.provideOutput(frames: frames) ?? Array(repeating: Float.zero, count: frames * 2)
        }

        inputCapture = HALInputCapture(
            deviceID: inputDeviceID,
            sampleRate: sampleRate,
            channels: inputChannels
        ) { [weak self] samples, frames in
            self?.consume(samples: samples, frames: frames)
        }
    }

    func start() throws {
        try inputCapture.start()
        try outputPlayback.start()
        log("实时渲染已启动。")
    }

    func stop() {
        inputCapture.stop()
        outputPlayback.stop()
        sampleQueue.clear()
        lock.lock()
        inputPending.removeAll(keepingCapacity: true)
        inputPendingReadOffset = 0
        isOutputPrimed = false
        diagnostics.isOutputPrimed = false
        lock.unlock()
        log("实时渲染已停止。")
    }

    private func consume(samples: [Float], frames: Int) {
        var blocksToProcess: [[Float]] = []
        lock.lock()
        diagnostics.inputCallbackCount += 1
        diagnostics.lastInputFrames = frames
        diagnostics.inputPeak = max(diagnostics.inputPeak * 0.92, samples.map { abs($0) }.max() ?? 0)
        updateInputChannelPeaks(samples: samples, frames: frames)
        inputPending.append(contentsOf: samples)
        let needed = blockSize * inputChannels
        while inputPending.count - inputPendingReadOffset >= needed {
            let start = inputPendingReadOffset
            let end = start + needed
            let block = Array(inputPending[start..<end])
            inputPendingReadOffset = end
            blocksToProcess.append(block)
        }
        compactInputPendingIfNeeded()
        diagnostics.pendingInputFrames = (inputPending.count - inputPendingReadOffset) / max(inputChannels, 1)
        emitDiagnosticsIfNeeded()
        lock.unlock()

        guard !blocksToProcess.isEmpty else { return }
        let scheduledBlocks = blocksToProcess
        processingQueue.async { [weak self] in
            self?.processBlocks(scheduledBlocks)
        }
    }

    private func provideOutput(frames: Int) -> [Float] {
        lock.lock()
        diagnostics.outputCallbackCount += 1
        diagnostics.lastOutputFrames = frames
        diagnostics.queueFramesAvailable = sampleQueue.availableFrames(channels: 2)
        diagnostics.isOutputPrimed = isOutputPrimed
        guard isOutputPrimed else {
            emitDiagnosticsIfNeeded()
            lock.unlock()
            return Array(repeating: Float.zero, count: frames * 2)
        }
        let (chunk, underrun) = sampleQueue.pop(frameCount: frames, channels: 2)
        if underrun {
            diagnostics.outputUnderrunCount += 1
        }
        diagnostics.queueFramesAvailable = sampleQueue.availableFrames(channels: 2)
        emitDiagnosticsIfNeeded()
        lock.unlock()
        return chunk
    }

    private func processBlocks(_ blocks: [[Float]]) {
        for block in blocks {
            do {
                let controls = monitorControls.snapshot()
                let headTracking = headTrackingControls.snapshot()
                let processedBlock = applyInputMonitorControls(to: block, controls: controls)
                let rotatedBlock = speakerRemapper.process(block: processedBlock, state: headTracking)
                var rendered = try convolver.process(interleavedInput: rotatedBlock, frames: blockSize)
                applyMasterControls(to: &rendered, controls: controls)
                lock.lock()
                diagnostics.renderedBlockCount += 1
                diagnostics.outputPeak = max(diagnostics.outputPeak * 0.92, rendered.map { abs($0) }.max() ?? 0)
                updateOutputChannelPeaks(rendered)
                sampleQueue.push(rendered)
                diagnostics.queueFramesAvailable = sampleQueue.availableFrames(channels: 2)
                if !isOutputPrimed && diagnostics.renderedBlockCount >= UInt64(prefillBlocks) {
                    isOutputPrimed = true
                    diagnostics.isOutputPrimed = true
                }
                emitDiagnosticsIfNeeded()
                lock.unlock()
            } catch {
                log("实时卷积失败: \(error.localizedDescription)")
                return
            }
        }
    }

    private func emitDiagnosticsIfNeeded(force: Bool = false) {
        let now = CFAbsoluteTimeGetCurrent()
        guard force || now - lastDiagnosticsUpdate > 0.12 else { return }
        lastDiagnosticsUpdate = now
        diagnosticsHandler(diagnostics)
    }

    private func updateInputChannelPeaks(samples: [Float], frames: Int) {
        let meteredChannels = min(inputChannels, diagnostics.inputChannelPeaks.count)
        guard meteredChannels > 0 else { return }
        for channel in 0..<meteredChannels {
            var peak = Float.zero
            for frame in 0..<frames {
                peak = max(peak, abs(samples[frame * inputChannels + channel]))
            }
            diagnostics.inputChannelPeaks[channel] = max(diagnostics.inputChannelPeaks[channel] * 0.88, peak)
        }
        if meteredChannels < diagnostics.inputChannelPeaks.count {
            for channel in meteredChannels..<diagnostics.inputChannelPeaks.count {
                diagnostics.inputChannelPeaks[channel] *= 0.88
            }
        }
    }

    private func updateOutputChannelPeaks(_ samples: [Float]) {
        guard diagnostics.outputChannelPeaks.count >= 2 else { return }
        var left = Float.zero
        var right = Float.zero
        let frames = samples.count / 2
        for frame in 0..<frames {
            left = max(left, abs(samples[frame * 2]))
            right = max(right, abs(samples[frame * 2 + 1]))
        }
        diagnostics.outputChannelPeaks[0] = max(diagnostics.outputChannelPeaks[0] * 0.88, left)
        diagnostics.outputChannelPeaks[1] = max(diagnostics.outputChannelPeaks[1] * 0.88, right)
    }

    private func applyInputMonitorControls(to block: [Float], controls: AudioMonitorState) -> [Float] {
        let hasSolo = controls.channelSolos.contains(true)
        guard hasSolo || controls.channelMutes.contains(true) else { return block }
        var output = block
        let frames = block.count / inputChannels
        for channel in 0..<inputChannels {
            let soloed = controls.channelSolos.indices.contains(channel) && controls.channelSolos[channel]
            let muted = controls.channelMutes.indices.contains(channel) && controls.channelMutes[channel]
            let active = hasSolo ? soloed : !muted
            guard !active else { continue }
            for frame in 0..<frames {
                output[frame * inputChannels + channel] = 0
            }
        }
        return output
    }

    private func applyMasterControls(to samples: inout [Float], controls: AudioMonitorState) {
        if controls.masterMuted {
            samples = Array(repeating: 0, count: samples.count)
            return
        }
        guard controls.dimEnabled else { return }
        let dimGain: Float = 0.1
        for index in samples.indices {
            samples[index] *= dimGain
        }
    }

    private func compactInputPendingIfNeeded() {
        guard inputPendingReadOffset > 0,
              inputPendingReadOffset > inputPending.count / 2 || inputPendingReadOffset > blockSize * inputChannels * 16 else {
            return
        }
        inputPending.removeFirst(inputPendingReadOffset)
        inputPendingReadOffset = 0
    }
}

private func makeHALUnit() throws -> AudioUnit {
    var description = AudioComponentDescription(
        componentType: kAudioUnitType_Output,
        componentSubType: kAudioUnitSubType_HALOutput,
        componentManufacturer: kAudioUnitManufacturer_Apple,
        componentFlags: 0,
        componentFlagsMask: 0
    )
    guard let component = AudioComponentFindNext(nil, &description) else {
        throw NSError(domain: "HALAudio", code: -1, userInfo: [NSLocalizedDescriptionKey: "无法创建 HAL AudioUnit"])
    }
    var unit: AudioUnit?
    try check(AudioComponentInstanceNew(component, &unit))
    guard let unit else {
        throw NSError(domain: "HALAudio", code: -2, userInfo: [NSLocalizedDescriptionKey: "HAL AudioUnit 实例化失败"])
    }
    return unit
}

private func makeASBD(sampleRate: Double, channels: Int) -> AudioStreamBasicDescription {
    AudioStreamBasicDescription(
        mSampleRate: sampleRate,
        mFormatID: kAudioFormatLinearPCM,
        mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
        mBytesPerPacket: UInt32(channels * MemoryLayout<Float>.size),
        mFramesPerPacket: 1,
        mBytesPerFrame: UInt32(channels * MemoryLayout<Float>.size),
        mChannelsPerFrame: UInt32(channels),
        mBitsPerChannel: 32,
        mReserved: 0
    )
}
