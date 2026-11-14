import Foundation
import Network

struct HeadTrackerPose {
    let yaw: Double?
    let pitch: Double?
    let roll: Double?
    let address: String
    let debugSummary: String
}

final class HeadTrackerOSCReceiver: @unchecked Sendable {
    private let port: UInt16
    private let queue = DispatchQueue(label: "local.codex.irrenderer16ch.osc-headtracker")
    private let handler: @Sendable (HeadTrackerPose) -> Void
    private var listener: NWListener?

    init(port: UInt16 = 8000, handler: @escaping @Sendable (HeadTrackerPose) -> Void) {
        self.port = port
        self.handler = handler
    }

    func start() throws {
        stop()
        let listener = try NWListener(using: .udp, on: NWEndpoint.Port(rawValue: port)!)
        listener.newConnectionHandler = { [weak self] connection in
            self?.receive(on: connection)
            connection.start(queue: self?.queue ?? .global())
        }
        listener.start(queue: queue)
        self.listener = listener
    }

    func stop() {
        listener?.cancel()
        listener = nil
    }

    private func receive(on connection: NWConnection) {
        connection.receiveMessage { [weak self] data, _, _, _ in
            guard let self else { return }
            if let data, let pose = Self.parsePose(from: data) {
                handler(pose)
            }
            if self.listener != nil {
                self.receive(on: connection)
            }
        }
    }

    private static func parsePose(from data: Data) -> HeadTrackerPose? {
        guard let packet = parseOSCPacket(data) else { return nil }
        let address = packet.address.lowercased()
        let values = packet.values
        guard !values.isEmpty else { return nil }
        let debugSummary = "\(packet.address) \(packet.typeTags) \(values.map { String(format: "%.3f", $0) }.joined(separator: ", "))"

        if values.count >= 3 {
            return HeadTrackerPose(
                yaw: Double(values[0]),
                pitch: Double(values[1]),
                roll: Double(values[2]),
                address: packet.address,
                debugSummary: debugSummary
            )
        }
        if address.contains("yaw") {
            return HeadTrackerPose(yaw: Double(values[0]), pitch: nil, roll: nil, address: packet.address, debugSummary: debugSummary)
        }
        if address.contains("roll") {
            return HeadTrackerPose(yaw: nil, pitch: nil, roll: Double(values[0]), address: packet.address, debugSummary: debugSummary)
        }
        return HeadTrackerPose(yaw: nil, pitch: Double(values[0]), roll: nil, address: packet.address, debugSummary: debugSummary)
    }

    private static func parseOSCPacket(_ data: Data) -> (address: String, typeTags: String, values: [Float])? {
        var offset = 0
        guard let address = readPaddedString(data, offset: &offset),
              let typeTags = readPaddedString(data, offset: &offset),
              typeTags.first == "," else {
            return nil
        }

        var values: [Float] = []
        for tag in typeTags.dropFirst() {
            switch tag {
            case "f":
                guard offset + 4 <= data.count else { return nil }
                let bits = readUInt32BE(data, offset: offset)
                values.append(Float(bitPattern: bits))
                offset += 4
            case "i":
                guard offset + 4 <= data.count else { return nil }
                let bits = readUInt32BE(data, offset: offset)
                values.append(Float(Int32(bitPattern: bits)))
                offset += 4
            case "d":
                guard offset + 8 <= data.count else { return nil }
                let bits = readUInt64BE(data, offset: offset)
                values.append(Float(Double(bitPattern: bits)))
                offset += 8
            default:
                return nil
            }
        }
        return (address, typeTags, values)
    }

    private static func readUInt32BE(_ data: Data, offset: Int) -> UInt32 {
        var value: UInt32 = 0
        for index in 0..<4 {
            value = (value << 8) | UInt32(data[offset + index])
        }
        return value
    }

    private static func readUInt64BE(_ data: Data, offset: Int) -> UInt64 {
        var value: UInt64 = 0
        for index in 0..<8 {
            value = (value << 8) | UInt64(data[offset + index])
        }
        return value
    }

    private static func readPaddedString(_ data: Data, offset: inout Int) -> String? {
        guard offset < data.count else { return nil }
        let start = offset
        while offset < data.count, data[offset] != 0 {
            offset += 1
        }
        guard offset < data.count else { return nil }
        let string = String(decoding: data[start..<offset], as: UTF8.self)
        offset += 1
        while offset % 4 != 0 {
            offset += 1
        }
        return string
    }
}
