import Foundation
import CoreAudio

enum AudioDeviceCatalog {
    static func listDevices() throws -> [AudioDeviceInfo] {
        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        var byteCount: UInt32 = 0
        try check(AudioObjectGetPropertyDataSize(
            AudioObjectID(kAudioObjectSystemObject),
            &propertyAddress,
            0,
            nil,
            &byteCount
        ))

        let count = Int(byteCount) / MemoryLayout<AudioDeviceID>.size
        var deviceIDs = Array(repeating: AudioDeviceID(), count: count)

        try check(AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &propertyAddress,
            0,
            nil,
            &byteCount,
            &deviceIDs
        ))

        return try deviceIDs.map { id in
            let name = try stringProperty(deviceID: id, selector: kAudioObjectPropertyName)
            let uid = try stringProperty(deviceID: id, selector: kAudioDevicePropertyDeviceUID)
            let inputChannels = try channelCount(deviceID: id, scope: kAudioObjectPropertyScopeInput)
            let outputChannels = try channelCount(deviceID: id, scope: kAudioObjectPropertyScopeOutput)
            let nominalSampleRate = try doubleProperty(deviceID: id, selector: kAudioDevicePropertyNominalSampleRate)
            return AudioDeviceInfo(
                id: id,
                uid: uid,
                name: name,
                inputChannels: inputChannels,
                outputChannels: outputChannels,
                nominalSampleRate: nominalSampleRate
            )
        }
    }

    private static func stringProperty(deviceID: AudioDeviceID, selector: AudioObjectPropertySelector) throws -> String {
        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        var cfString: CFString = "" as CFString
        var byteCount = UInt32(MemoryLayout<CFString>.size)

        try check(AudioObjectGetPropertyData(
            deviceID,
            &propertyAddress,
            0,
            nil,
            &byteCount,
            &cfString
        ))

        return cfString as String
    }

    private static func channelCount(deviceID: AudioDeviceID, scope: AudioObjectPropertyScope) throws -> Int {
        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreamConfiguration,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )

        var byteCount: UInt32 = 0
        try check(AudioObjectGetPropertyDataSize(
            deviceID,
            &propertyAddress,
            0,
            nil,
            &byteCount
        ))

        let buffer = UnsafeMutableRawPointer.allocate(
            byteCount: Int(byteCount),
            alignment: MemoryLayout<AudioBufferList>.alignment
        )
        defer { buffer.deallocate() }

        try check(AudioObjectGetPropertyData(
            deviceID,
            &propertyAddress,
            0,
            nil,
            &byteCount,
            buffer
        ))

        let audioBufferList = buffer.assumingMemoryBound(to: AudioBufferList.self)
        let ablPointer = UnsafeMutableAudioBufferListPointer(audioBufferList)
        return ablPointer.reduce(0) { $0 + Int($1.mNumberChannels) }
    }

    private static func doubleProperty(deviceID: AudioDeviceID, selector: AudioObjectPropertySelector) throws -> Double {
        var propertyAddress = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var value = Float64.zero
        var byteCount = UInt32(MemoryLayout<Float64>.size)
        try check(AudioObjectGetPropertyData(
            deviceID,
            &propertyAddress,
            0,
            nil,
            &byteCount,
            &value
        ))
        return value
    }
}

@inline(__always)
func check(_ status: OSStatus) throws {
    guard status == noErr else {
        throw NSError(
            domain: NSOSStatusErrorDomain,
            code: Int(status),
            userInfo: [NSLocalizedDescriptionKey: describeOSStatus(status)]
        )
    }
}

private func describeOSStatus(_ status: OSStatus) -> String {
    let n = UInt32(bitPattern: status)
    let chars = [
        Character(UnicodeScalar((n >> 24) & 0xff)!),
        Character(UnicodeScalar((n >> 16) & 0xff)!),
        Character(UnicodeScalar((n >> 8) & 0xff)!),
        Character(UnicodeScalar(n & 0xff)!)
    ]
    let printable = chars.allSatisfy { $0.isASCII && !$0.isWhitespace && $0 != "\0" }
    if printable {
        return "OSStatus \(status) ('\(String(chars))')"
    }
    return "OSStatus \(status)"
}
