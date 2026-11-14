import Foundation

enum WaveError: Error {
    case invalidFormat(String)
    case unsupportedFormat(String)
}

extension WaveError: LocalizedError {
    var errorDescription: String? {
        switch self {
        case .invalidFormat(let message), .unsupportedFormat(let message):
            return message
        }
    }
}

private struct WaveFormatInfo {
    let formatCode: UInt16
    let channelCount: UInt16
    let sampleRate: UInt32
    let bitsPerSample: UInt16

    var bytesPerSample: Int {
        max(1, Int((bitsPerSample + 7) / 8))
    }
}

enum WaveIO {
    static func writeFloat32(path: URL, sampleRate: Double, channels: [[Float]]) throws {
        let channelCount = channels.count
        let frameCount = channels.first?.count ?? 0
        guard channels.allSatisfy({ $0.count == frameCount }) else {
            throw WaveError.invalidFormat("Channel lengths do not match.")
        }

        let interleaved = interleave(channels)
        try writeInterleavedFloat32(path: path, sampleRate: sampleRate, channelCount: channelCount, interleavedSamples: interleaved)
    }

    static func writeInterleavedFloat32(path: URL, sampleRate: Double, channelCount: Int, interleavedSamples: [Float]) throws {
        let fmtChunkSize: UInt32 = 16
        let bytesPerSample = 4
        let dataChunkSize = UInt32(interleavedSamples.count * bytesPerSample)
        let riffSize = 4 + (8 + fmtChunkSize) + (8 + dataChunkSize)

        var data = Data()
        data.append(ascii: "RIFF")
        data.appendUInt32LE(riffSize)
        data.append(ascii: "WAVE")
        data.append(ascii: "fmt ")
        data.appendUInt32LE(fmtChunkSize)
        data.appendUInt16LE(3)
        data.appendUInt16LE(UInt16(channelCount))
        data.appendUInt32LE(UInt32(sampleRate))
        data.appendUInt32LE(UInt32(sampleRate) * UInt32(channelCount * bytesPerSample))
        data.appendUInt16LE(UInt16(channelCount * bytesPerSample))
        data.appendUInt16LE(UInt16(bytesPerSample * 8))
        data.append(ascii: "data")
        data.appendUInt32LE(dataChunkSize)

        interleavedSamples.forEach { value in
            data.appendFloat32LE(value)
        }

        try data.write(to: path)
    }

    static func read(path: URL) throws -> AudioFileData {
        let data = try Data(contentsOf: path)
        guard data.count >= 44 else {
            throw WaveError.invalidFormat("File too small for WAV.")
        }

        let riff = data.readASCII(at: 0, count: 4)
        let wave = data.readASCII(at: 8, count: 4)
        guard riff == "RIFF", wave == "WAVE" else {
            throw WaveError.invalidFormat("Not a RIFF/WAVE file.")
        }

        var cursor = 12
        var formatInfo: WaveFormatInfo?
        var sampleData = Data()

        while cursor + 8 <= data.count {
            let chunkID = data.readASCII(at: cursor, count: 4)
            let chunkSize = Int(data.readUInt32LE(at: cursor + 4))
            let chunkStart = cursor + 8
            let chunkEnd = chunkStart + chunkSize

            guard chunkEnd <= data.count else {
                throw WaveError.invalidFormat("Chunk extends beyond file.")
            }

            if chunkID == "fmt " {
                formatInfo = try parseFormatChunk(data: data, offset: chunkStart, size: chunkSize)
            } else if chunkID == "data" {
                sampleData = data.subdata(in: chunkStart..<chunkEnd)
            }

            cursor = chunkEnd + (chunkSize % 2)
        }

        guard let formatInfo, !sampleData.isEmpty else {
            throw WaveError.invalidFormat("Missing fmt or data chunk.")
        }

        let samples: [Float]
        switch (formatInfo.formatCode, formatInfo.bitsPerSample) {
        case (1, 16):
            samples = stride(from: 0, to: sampleData.count, by: 2).map {
                let raw = Int16(bitPattern: sampleData.readUInt16LE(at: $0))
                return max(-1.0, Float(raw) / Float(Int16.max))
            }
        case (1, 24):
            samples = stride(from: 0, to: sampleData.count, by: 3).map { offset in
                let b0 = Int32(sampleData[offset])
                let b1 = Int32(sampleData[offset + 1]) << 8
                let b2 = Int32(sampleData[offset + 2]) << 16
                var value = b0 | b1 | b2
                if value & 0x800000 != 0 {
                    value |= ~0xFFFFFF
                }
                return Float(value) / 8_388_608.0
            }
        case (1, 32):
            samples = stride(from: 0, to: sampleData.count, by: 4).map {
                let raw = Int32(bitPattern: sampleData.readUInt32LE(at: $0))
                return max(-1.0, Float(raw) / 2_147_483_648.0)
            }
        case (3, 32):
            samples = stride(from: 0, to: sampleData.count, by: 4).map {
                sampleData.readFloat32LE(at: $0)
            }
        case (3, 64):
            samples = stride(from: 0, to: sampleData.count, by: 8).map {
                Float(sampleData.readFloat64LE(at: $0))
            }
        default:
            throw WaveError.unsupportedFormat(
                "Unsupported WAV encoding: formatCode=\(formatInfo.formatCode), bitsPerSample=\(formatInfo.bitsPerSample). Supported: PCM16/24/32, Float32/64, including WAVE_FORMAT_EXTENSIBLE."
            )
        }

        let bytesPerFrame = formatInfo.bytesPerSample * Int(formatInfo.channelCount)
        guard bytesPerFrame > 0, sampleData.count % bytesPerFrame == 0 else {
            throw WaveError.invalidFormat("WAV data size is not aligned to the channel/sample format.")
        }

        let frameCount = samples.count / Int(formatInfo.channelCount)
        var planar = Array(repeating: Array(repeating: Float.zero, count: frameCount), count: Int(formatInfo.channelCount))
        for frame in 0..<frameCount {
            for channel in 0..<Int(formatInfo.channelCount) {
                planar[channel][frame] = samples[frame * Int(formatInfo.channelCount) + channel]
            }
        }

        return AudioFileData(sampleRate: Double(formatInfo.sampleRate), channels: planar)
    }

    private static func interleave(_ channels: [[Float]]) -> [Float] {
        let frameCount = channels.first?.count ?? 0
        var result = Array(repeating: Float.zero, count: frameCount * channels.count)
        for frame in 0..<frameCount {
            for channel in 0..<channels.count {
                result[frame * channels.count + channel] = channels[channel][frame]
            }
        }
        return result
    }
}

private extension WaveIO {
    static func parseFormatChunk(data: Data, offset: Int, size: Int) throws -> WaveFormatInfo {
        guard size >= 16 else {
            throw WaveError.invalidFormat("fmt chunk is too small.")
        }

        let rawFormatCode = data.readUInt16LE(at: offset)
        let channelCount = data.readUInt16LE(at: offset + 2)
        let sampleRate = data.readUInt32LE(at: offset + 4)
        let bitsPerSample = data.readUInt16LE(at: offset + 14)

        guard channelCount > 0, sampleRate > 0, bitsPerSample > 0 else {
            throw WaveError.invalidFormat("fmt chunk contains invalid channel count, sample rate, or bit depth.")
        }

        if rawFormatCode == 0xFFFE {
            guard size >= 40 else {
                throw WaveError.invalidFormat("WAVE_FORMAT_EXTENSIBLE fmt chunk is too small.")
            }
            let extensionSize = data.readUInt16LE(at: offset + 16)
            guard extensionSize >= 22 else {
                throw WaveError.invalidFormat("WAVE_FORMAT_EXTENSIBLE extension is incomplete.")
            }
            let subFormatCode = data.readUInt16LE(at: offset + 24)
            return WaveFormatInfo(
                formatCode: subFormatCode,
                channelCount: channelCount,
                sampleRate: sampleRate,
                bitsPerSample: bitsPerSample
            )
        }

        return WaveFormatInfo(
            formatCode: rawFormatCode,
            channelCount: channelCount,
            sampleRate: sampleRate,
            bitsPerSample: bitsPerSample
        )
    }
}

private extension Data {
    mutating func append(ascii string: String) {
        append(contentsOf: string.utf8)
    }

    mutating func appendUInt16LE(_ value: UInt16) {
        var little = value.littleEndian
        withUnsafePointer(to: &little) { pointer in
            append(UnsafeBufferPointer(start: pointer, count: 1))
        }
    }

    mutating func appendUInt32LE(_ value: UInt32) {
        var little = value.littleEndian
        withUnsafePointer(to: &little) { pointer in
            append(UnsafeBufferPointer(start: pointer, count: 1))
        }
    }

    mutating func appendFloat32LE(_ value: Float) {
        var bits = value.bitPattern.littleEndian
        withUnsafePointer(to: &bits) { pointer in
            append(UnsafeBufferPointer(start: pointer, count: 1))
        }
    }

    func readASCII(at offset: Int, count: Int) -> String {
        String(decoding: self[offset..<(offset + count)], as: UTF8.self)
    }

    func readUInt16LE(at offset: Int) -> UInt16 {
        subdata(in: offset..<(offset + 2)).withUnsafeBytes { $0.load(as: UInt16.self) }.littleEndian
    }

    func readUInt32LE(at offset: Int) -> UInt32 {
        subdata(in: offset..<(offset + 4)).withUnsafeBytes { $0.load(as: UInt32.self) }.littleEndian
    }

    func readFloat32LE(at offset: Int) -> Float {
        let bits = subdata(in: offset..<(offset + 4)).withUnsafeBytes { $0.load(as: UInt32.self) }.littleEndian
        return Float(bitPattern: bits)
    }

    func readFloat64LE(at offset: Int) -> Double {
        let bits = subdata(in: offset..<(offset + 8)).withUnsafeBytes { $0.load(as: UInt64.self) }.littleEndian
        return Double(bitPattern: bits)
    }
}
