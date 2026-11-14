import Foundation
import AudioToolbox

final class OutputQueuePlayer {
    private let format: AudioStreamBasicDescription
    private let deviceUID: String
    private let framesPerBuffer: Int
    private let samples: [Float]
    private var queue: AudioQueueRef?
    private var frameCursor = 0
    private let channelCount: Int
    private let totalFrames: Int
    private(set) var isFinished = false

    init(samples: [Float], sampleRate: Double, channels: Int, deviceUID: String, framesPerBuffer: Int = 4096) {
        self.samples = samples
        self.channelCount = channels
        self.totalFrames = samples.count / channels
        self.deviceUID = deviceUID
        self.framesPerBuffer = framesPerBuffer
        self.format = AudioStreamBasicDescription(
            mSampleRate: sampleRate,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kLinearPCMFormatFlagIsFloat | kLinearPCMFormatFlagIsPacked,
            mBytesPerPacket: UInt32(channels * MemoryLayout<Float>.size),
            mFramesPerPacket: 1,
            mBytesPerFrame: UInt32(channels * MemoryLayout<Float>.size),
            mChannelsPerFrame: UInt32(channels),
            mBitsPerChannel: 32,
            mReserved: 0
        )
    }

    func start() throws {
        var queueRef: AudioQueueRef?
        var formatCopy = format
        try check(AudioQueueNewOutput(
            &formatCopy,
            outputCallback,
            Unmanaged.passUnretained(self).toOpaque(),
            nil,
            nil,
            0,
            &queueRef
        ))
        guard let queueRef else { throw NSError(domain: "OutputQueuePlayer", code: -1) }
        queue = queueRef

        var uid = deviceUID as CFString
        try withUnsafePointer(to: &uid) { ptr in
            try check(AudioQueueSetProperty(
                queueRef,
                kAudioQueueProperty_CurrentDevice,
                ptr,
                UInt32(MemoryLayout<CFString>.size)
            ))
        }

        let byteSize = UInt32(framesPerBuffer * channelCount * MemoryLayout<Float>.size)
        for _ in 0..<3 {
            var bufferRef: AudioQueueBufferRef?
            try check(AudioQueueAllocateBuffer(queueRef, byteSize, &bufferRef))
            if let bufferRef {
                fill(buffer: bufferRef)
                if bufferRef.pointee.mAudioDataByteSize > 0 {
                    try check(AudioQueueEnqueueBuffer(queueRef, bufferRef, 0, nil))
                }
            }
        }
        try check(AudioQueueStart(queueRef, nil))
    }

    func stop() {
        if let queue {
            AudioQueueStop(queue, true)
            AudioQueueDispose(queue, true)
        }
        queue = nil
        isFinished = true
    }

    private func fill(buffer: AudioQueueBufferRef) {
        let remainingFrames = totalFrames - frameCursor
        guard remainingFrames > 0 else {
            buffer.pointee.mAudioDataByteSize = 0
            isFinished = true
            return
        }

        let frameCount = min(framesPerBuffer, remainingFrames)
        let sampleCount = frameCount * channelCount
        let start = frameCursor * channelCount
        let chunk = samples[start..<(start + sampleCount)]

        let pointer = buffer.pointee.mAudioData.assumingMemoryBound(to: Float.self)
        chunk.withContiguousStorageIfAvailable { storage in
            pointer.update(from: storage.baseAddress!, count: sampleCount)
        }

        buffer.pointee.mAudioDataByteSize = UInt32(sampleCount * MemoryLayout<Float>.size)
        frameCursor += frameCount
    }

    fileprivate func handle(buffer: AudioQueueBufferRef) {
        guard let queue else { return }
        fill(buffer: buffer)
        if buffer.pointee.mAudioDataByteSize > 0 {
            AudioQueueEnqueueBuffer(queue, buffer, 0, nil)
        } else {
            stop()
        }
    }
}

private let outputCallback: AudioQueueOutputCallback = { userData, _, buffer in
    guard let userData else { return }
    let player = Unmanaged<OutputQueuePlayer>.fromOpaque(userData).takeUnretainedValue()
    player.handle(buffer: buffer)
}

final class InputQueueRecorder {
    private let format: AudioStreamBasicDescription
    private let deviceUID: String
    private let framesPerBuffer: Int
    private var queue: AudioQueueRef?
    private let channelCount: Int
    private(set) var capturedSamples: [Float] = []

    init(sampleRate: Double, channels: Int, deviceUID: String, framesPerBuffer: Int = 4096) {
        self.deviceUID = deviceUID
        self.framesPerBuffer = framesPerBuffer
        self.channelCount = channels
        self.format = AudioStreamBasicDescription(
            mSampleRate: sampleRate,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kLinearPCMFormatFlagIsFloat | kLinearPCMFormatFlagIsPacked,
            mBytesPerPacket: UInt32(channels * MemoryLayout<Float>.size),
            mFramesPerPacket: 1,
            mBytesPerFrame: UInt32(channels * MemoryLayout<Float>.size),
            mChannelsPerFrame: UInt32(channels),
            mBitsPerChannel: 32,
            mReserved: 0
        )
    }

    func start() throws {
        var queueRef: AudioQueueRef?
        var formatCopy = format
        try check(AudioQueueNewInput(
            &formatCopy,
            inputCallback,
            Unmanaged.passUnretained(self).toOpaque(),
            nil,
            nil,
            0,
            &queueRef
        ))
        guard let queueRef else { throw NSError(domain: "InputQueueRecorder", code: -1) }
        queue = queueRef

        var uid = deviceUID as CFString
        try withUnsafePointer(to: &uid) { ptr in
            try check(AudioQueueSetProperty(
                queueRef,
                kAudioQueueProperty_CurrentDevice,
                ptr,
                UInt32(MemoryLayout<CFString>.size)
            ))
        }

        let byteSize = UInt32(framesPerBuffer * channelCount * MemoryLayout<Float>.size)
        for _ in 0..<3 {
            var bufferRef: AudioQueueBufferRef?
            try check(AudioQueueAllocateBuffer(queueRef, byteSize, &bufferRef))
            if let bufferRef {
                try check(AudioQueueEnqueueBuffer(queueRef, bufferRef, 0, nil))
            }
        }

        try check(AudioQueueStart(queueRef, nil))
    }

    func stop() {
        if let queue {
            AudioQueueStop(queue, true)
            AudioQueueDispose(queue, true)
        }
        queue = nil
    }

    fileprivate func append(buffer: AudioQueueBufferRef, queue: AudioQueueRef) {
        let sampleCount = Int(buffer.pointee.mAudioDataByteSize) / MemoryLayout<Float>.size
        let pointer = buffer.pointee.mAudioData.assumingMemoryBound(to: Float.self)
        let newSamples = Array(UnsafeBufferPointer(start: pointer, count: sampleCount))
        capturedSamples.append(contentsOf: newSamples)
        AudioQueueEnqueueBuffer(queue, buffer, 0, nil)
    }
}

private let inputCallback: AudioQueueInputCallback = { userData, queue, buffer, _, _, _ in
    guard let userData else { return }
    let recorder = Unmanaged<InputQueueRecorder>.fromOpaque(userData).takeUnretainedValue()
    recorder.append(buffer: buffer, queue: queue)
}
