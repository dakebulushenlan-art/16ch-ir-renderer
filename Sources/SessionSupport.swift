import Foundation

func interleaveChannels(_ channels: [[Float]]) -> [Float] {
    let frameCount = channels.first?.count ?? 0
    var output = Array(repeating: Float.zero, count: frameCount * channels.count)
    for frame in 0..<frameCount {
        for channel in 0..<channels.count {
            output[frame * channels.count + channel] = channels[channel][frame]
        }
    }
    return output
}

func deinterleaveSamples(_ samples: [Float], channels: Int) -> [[Float]] {
    let frameCount = samples.count / channels
    var output = Array(repeating: Array(repeating: Float.zero, count: frameCount), count: channels)
    for frame in 0..<frameCount {
        for channel in 0..<channels {
            output[channel][frame] = samples[frame * channels + channel]
        }
    }
    return output
}

func padSamples(_ samples: [Float], to length: Int) -> [Float] {
    guard samples.count < length else { return Array(samples.prefix(length)) }
    return samples + Array(repeating: 0, count: length - samples.count)
}

func loadManifestFile(from sessionURL: URL) throws -> MeasurementManifest {
    let data = try Data(contentsOf: sessionURL.appendingPathComponent("manifest.json"))
    return try JSONDecoder().decode(MeasurementManifest.self, from: data)
}

func loadIRBankFiles(from sessionURL: URL, channels: Int) throws -> [StereoIR] {
    let irDir = sessionURL.appendingPathComponent("ir", isDirectory: true)
    return try (0..<channels).map { index in
        let url = irDir.appendingPathComponent(String(format: "ir_ch%02d.wav", index + 1))
        let ir = try WaveIO.read(path: url)
        guard ir.channelCount >= 2 else {
            throw WaveError.invalidFormat("IR 文件不是双声道: \(url.lastPathComponent)")
        }
        return StereoIR(left: ir.channels[0], right: ir.channels[1])
    }
}

func loadIRBankForRendering(from sessionURL: URL, channels: Int) throws -> IRBankForRendering {
    let rawIRs = try loadIRBankFiles(from: sessionURL, channels: channels)
    return prepareIRBankForRendering(rawIRs)
}

func loadBuiltInIRBankForRendering(preset: BuiltInIRPreset, channels: Int = 16) throws -> RenderIRSelection {
    guard let resourceURL = Bundle.main.resourceURL else {
        throw WaveError.invalidFormat("无法定位 app 资源目录。")
    }
    let presetURL = resourceURL
        .appendingPathComponent("BuiltInIR", isDirectory: true)
        .appendingPathComponent(preset.rawValue, isDirectory: true)
    guard FileManager.default.fileExists(atPath: presetURL.path) else {
        throw WaveError.invalidFormat("\(preset.displayName) 尚未安装。请放入 BuiltInIR/\(preset.rawValue)/ir_ch01.wav ... ir_ch16.wav。")
    }

    var rawIRs: [StereoIR] = []
    rawIRs.reserveCapacity(channels)
    var sampleRate: Double?
    for index in 0..<channels {
        let url = presetURL.appendingPathComponent(String(format: "ir_ch%02d.wav", index + 1))
        guard FileManager.default.fileExists(atPath: url.path) else {
            throw WaveError.invalidFormat("\(preset.displayName) 尚未安装完整。缺少 \(url.lastPathComponent)。")
        }
        let ir = try WaveIO.read(path: url)
        guard ir.channelCount >= 2 else {
            throw WaveError.invalidFormat("内置 IR 文件不是双声道: \(url.lastPathComponent)")
        }
        if let existingRate = sampleRate, abs(existingRate - ir.sampleRate) > 1.0 {
            throw WaveError.invalidFormat("内置 IR 采样率不一致: \(url.lastPathComponent)")
        }
        sampleRate = ir.sampleRate
        rawIRs.append(StereoIR(left: ir.channels[0], right: ir.channels[1]))
    }

    return RenderIRSelection(
        name: preset.displayName,
        channels: rawIRs.count,
        sampleRate: sampleRate ?? 48000,
        irBank: prepareIRBankForRendering(rawIRs)
    )
}

private func prepareIRBankForRendering(_ rawIRs: [StereoIR]) -> IRBankForRendering {
    let originalPeak = irBankPeak(rawIRs)
    let safePeak: Float = 0.25
    let scale = originalPeak > safePeak ? safePeak / originalPeak : 1.0
    guard scale < 1.0 else {
        return IRBankForRendering(irs: rawIRs, originalPeak: originalPeak, appliedScale: 1.0)
    }
    let scaled = rawIRs.map { ir in
        StereoIR(
            left: ir.left.map { $0 * scale },
            right: ir.right.map { $0 * scale }
        )
    }
    return IRBankForRendering(irs: scaled, originalPeak: originalPeak, appliedScale: scale)
}

func extractIRsToDisk(
    sessionURL: URL,
    manifest: MeasurementManifest,
    recorded: AudioFileData,
    progress: @escaping (Double) -> Void
) throws {
    guard recorded.channelCount >= 2 else {
        throw WaveError.invalidFormat("录音必须至少为双声道。")
    }

    let rawSweep = DSP.makeLogSweep(
        sampleRate: manifest.sampleRate,
        seconds: manifest.sweepSeconds,
        startFrequency: manifest.startFrequency,
        endFrequency: manifest.endFrequency
    )
    let sweep = rawSweep.map { $0 * manifest.resolvedSweepLinearGain }
    let inverseSweep = DSP.makeInverseSweep(
        from: sweep,
        sampleRate: manifest.sampleRate,
        startFrequency: manifest.startFrequency,
        endFrequency: manifest.endFrequency
    )

    let irDir = sessionURL.appendingPathComponent("ir", isDirectory: true)
    try FileManager.default.createDirectory(at: irDir, withIntermediateDirectories: true)

    var extractedFullIRs: [(left: [Float], right: [Float], peakIndex: Int)] = []
    extractedFullIRs.reserveCapacity(manifest.channels)
    var globalPeak: Float = 0

    for channel in 0..<manifest.channels {
        let expectedStart = channel * manifest.sectionFrames + manifest.leadFrames
        let captureStart = max(0, expectedStart - manifest.prePeakSamples)
        let captureEnd = min(recorded.frameCount, expectedStart + manifest.sweepFrames + manifest.tailFrames + manifest.prePeakSamples)

        let leftSegment = Array(recorded.channels[0][captureStart..<captureEnd])
        let rightSegment = Array(recorded.channels[1][captureStart..<captureEnd])
        let irLeftFull = try DSP.convolve(leftSegment, inverseSweep)
        let irRightFull = try DSP.convolve(rightSegment, inverseSweep)

        let searchStart = max(0, sweep.count - 1)
        let searchEnd = min(irLeftFull.count, searchStart + manifest.prePeakSamples + manifest.tailFrames + 2048)
        let peakIndex = DSP.argMaxMagnitude(left: irLeftFull, right: irRightFull, search: searchStart..<searchEnd)

        extractedFullIRs.append((left: irLeftFull, right: irRightFull, peakIndex: peakIndex))
        progress(Double(channel + 1) / Double(max(manifest.channels, 1)) * 0.75)
    }

    let earliestPeakIndex = extractedFullIRs.map(\.peakIndex).min() ?? 0
    let commonIRStart = max(0, earliestPeakIndex - manifest.prePeakSamples)
    var extractedIRs: [(left: [Float], right: [Float])] = []
    extractedIRs.reserveCapacity(extractedFullIRs.count)

    for fullIR in extractedFullIRs {
        let irEnd = min(fullIR.left.count, commonIRStart + manifest.irLength)
        let leftIR = padSamples(Array(fullIR.left[commonIRStart..<irEnd]), to: manifest.irLength)
        let rightIR = padSamples(Array(fullIR.right[commonIRStart..<irEnd]), to: manifest.irLength)
        globalPeak = max(globalPeak, peakMagnitude(leftIR), peakMagnitude(rightIR))
        extractedIRs.append((left: leftIR, right: rightIR))
    }

    let irWritePeak: Float = 0.25
    let irScale: Float = globalPeak > irWritePeak ? irWritePeak / globalPeak : 1.0
    for channel in 0..<extractedIRs.count {
        let leftIR = extractedIRs[channel].left.map { $0 * irScale }
        let rightIR = extractedIRs[channel].right.map { $0 * irScale }
        let outputURL = irDir.appendingPathComponent(String(format: "ir_ch%02d.wav", channel + 1))
        try WaveIO.writeFloat32(path: outputURL, sampleRate: recorded.sampleRate, channels: [leftIR, rightIR])
        progress(0.75 + Double(channel + 1) / Double(max(extractedIRs.count, 1)) * 0.25)
    }
}

private func peakMagnitude(_ samples: [Float]) -> Float {
    samples.reduce(Float.zero) { max($0, abs($1)) }
}

private func irBankPeak(_ irs: [StereoIR]) -> Float {
    irs.reduce(Float.zero) { current, ir in
        max(current, peakMagnitude(ir.left), peakMagnitude(ir.right))
    }
}

extension JSONEncoder {
    static var pretty: JSONEncoder {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        return encoder
    }
}
