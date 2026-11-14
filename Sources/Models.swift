import Foundation
import CoreAudio

struct AudioDeviceInfo: Identifiable, Hashable {
    let id: AudioDeviceID
    let uid: String
    let name: String
    let inputChannels: Int
    let outputChannels: Int
    let nominalSampleRate: Double

    var ident: String { uid }
    var displayName: String {
        "\(name) [in \(inputChannels) / out \(outputChannels) @ \(Int(nominalSampleRate)) Hz]"
    }
}

struct SessionInfo: Identifiable {
    let url: URL
    let name: String
    let manifest: MeasurementManifest

    var id: String { url.path }
    var displayName: String {
        "\(name) (\(manifest.channels)ch, \(Int(manifest.sampleRate)) Hz)"
    }
}

enum IRRenderSource: String, CaseIterable, Identifiable, Sendable {
    case currentSession
    case appleMusic
    case dolbyRenderer

    var id: String { rawValue }

    var displayName: String {
        switch self {
        case .currentSession:
            return "当前IR会话"
        case .appleMusic:
            return "Apple Music参考IR"
        case .dolbyRenderer:
            return "Dolby Renderer参考IR"
        }
    }
}

enum BuiltInIRPreset: String, Sendable {
    case appleMusic = "AppleMusic"
    case dolbyRenderer = "DolbyRenderer"

    var displayName: String {
        switch self {
        case .appleMusic:
            return "Apple Music参考IR"
        case .dolbyRenderer:
            return "Dolby Renderer参考IR"
        }
    }
}

struct RenderIRSelection: Sendable {
    let name: String
    let channels: Int
    let sampleRate: Double
    let irBank: IRBankForRendering
}

struct MeasurementManifest: Codable {
    let channels: Int
    let sampleRate: Double
    let sweepSeconds: Double
    let leadSilenceSeconds: Double
    let tailSilenceSeconds: Double
    let startFrequency: Double
    let endFrequency: Double
    let irLength: Int
    let prePeakSamples: Int
    let sweepLevelDB: Double?
    let stimulusFilename: String
    let recordedFilename: String

    var sectionFrames: Int {
        Int((leadSilenceSeconds + sweepSeconds + tailSilenceSeconds) * sampleRate)
    }

    var leadFrames: Int {
        Int(leadSilenceSeconds * sampleRate)
    }

    var sweepFrames: Int {
        Int(sweepSeconds * sampleRate)
    }

    var tailFrames: Int {
        Int(tailSilenceSeconds * sampleRate)
    }

    var resolvedSweepLevelDB: Double {
        sweepLevelDB ?? 0.0
    }

    var resolvedSweepLinearGain: Float {
        Float(pow(10.0, resolvedSweepLevelDB / 20.0))
    }

    var convolutionCompensationGain: Float {
        Float(pow(10.0, -resolvedSweepLevelDB / 20.0))
    }
}

struct AudioFileData {
    let sampleRate: Double
    let channels: [[Float]]

    var channelCount: Int { channels.count }
    var frameCount: Int { channels.first?.count ?? 0 }
}

struct StereoIR: Sendable {
    let left: [Float]
    let right: [Float]
}

struct SpeakerDirection: Codable, Identifiable {
    let channel: Int
    let name: String
    let azimuth: Double
    let elevation: Double
    let participatesInHeadTracking: Bool

    var id: Int { channel }

    static let defaultStudio916: [SpeakerDirection] = [
        SpeakerDirection(channel: 0, name: "L", azimuth: -30, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 1, name: "R", azimuth: 30, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 2, name: "C", azimuth: 0, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 3, name: "LFE", azimuth: 0, elevation: 0, participatesInHeadTracking: false),
        SpeakerDirection(channel: 4, name: "Ls", azimuth: -110, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 5, name: "Rs", azimuth: 110, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 6, name: "Lrs", azimuth: -150, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 7, name: "Rrs", azimuth: 150, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 8, name: "Lw", azimuth: -60, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 9, name: "Rw", azimuth: 60, elevation: 0, participatesInHeadTracking: true),
        SpeakerDirection(channel: 10, name: "Ltf", azimuth: -45, elevation: 45, participatesInHeadTracking: true),
        SpeakerDirection(channel: 11, name: "Rtf", azimuth: 45, elevation: 45, participatesInHeadTracking: true),
        SpeakerDirection(channel: 12, name: "Ltm", azimuth: -90, elevation: 45, participatesInHeadTracking: true),
        SpeakerDirection(channel: 13, name: "Rtm", azimuth: 90, elevation: 45, participatesInHeadTracking: true),
        SpeakerDirection(channel: 14, name: "Ltr", azimuth: -135, elevation: 45, participatesInHeadTracking: true),
        SpeakerDirection(channel: 15, name: "Rtr", azimuth: 135, elevation: 45, participatesInHeadTracking: true)
    ]
}

struct HeadTrackingState {
    var enabled: Bool = false
    var yaw: Double = 0
    var pitch: Double = 0
    var roll: Double = 0
    var layout: [SpeakerDirection] = SpeakerDirection.defaultStudio916
}

final class HeadTrackingControls: @unchecked Sendable {
    private let lock = NSLock()
    private var state = HeadTrackingState()

    func update(_ newState: HeadTrackingState) {
        lock.lock()
        state = newState
        lock.unlock()
    }

    func snapshot() -> HeadTrackingState {
        lock.lock()
        defer { lock.unlock() }
        return state
    }
}

struct IRBankForRendering: Sendable {
    let irs: [StereoIR]
    let originalPeak: Float
    let appliedScale: Float
}

struct ComplexSpectrum {
    var real: [Float]
    var imag: [Float]
}

struct AudioMonitorState {
    var channelMutes: [Bool]
    var channelSolos: [Bool]
    var masterMuted: Bool
    var dimEnabled: Bool

    static func defaults(channelCount: Int = 16) -> AudioMonitorState {
        AudioMonitorState(
            channelMutes: Array(repeating: false, count: channelCount),
            channelSolos: Array(repeating: false, count: channelCount),
            masterMuted: false,
            dimEnabled: false
        )
    }
}

final class AudioMonitorControls: @unchecked Sendable {
    private let lock = NSLock()
    private var state: AudioMonitorState

    init(channelCount: Int = 16) {
        self.state = .defaults(channelCount: channelCount)
    }

    func update(_ newState: AudioMonitorState) {
        lock.lock()
        state = newState
        lock.unlock()
    }

    func snapshot() -> AudioMonitorState {
        lock.lock()
        defer { lock.unlock() }
        return state
    }
}

struct RealtimeDiagnostics {
    var inputCallbackCount: UInt64 = 0
    var outputCallbackCount: UInt64 = 0
    var renderedBlockCount: UInt64 = 0
    var outputUnderrunCount: UInt64 = 0
    var queueFramesAvailable: Int = 0
    var isOutputPrimed: Bool = false
    var pendingInputFrames: Int = 0
    var lastInputFrames: Int = 0
    var lastOutputFrames: Int = 0
    var inputPeak: Float = 0
    var outputPeak: Float = 0
    var inputChannelPeaks: [Float] = Array(repeating: 0, count: 16)
    var outputChannelPeaks: [Float] = Array(repeating: 0, count: 2)
}
