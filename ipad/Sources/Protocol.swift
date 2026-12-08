import Foundation

// Wire protocol shared with the Windows host (see PROTOCOL.md).
enum Msg: UInt8 { case hello = 1, helloAck, pen, ping, pong, action, status, config, bye, settings, trigger, gesture, touch }

enum PenFlag {
    static let contact: UInt8 = 1, range: UInt8 = 2, eraser: UInt8 = 4, barrel: UInt8 = 8, tilt: UInt8 = 16, roll: UInt8 = 32
    /// iPadOS could not measure the tilt and guessed it (Pencil near a screen edge, a finger close to the tip)
    static let tiltEstimated: UInt8 = 64
    /// a finger or palm is on the glass right now (diagnostics: does it disturb the Pencil?)
    static let finger: UInt8 = 128
}

enum PenAction: UInt8 { case undo = 1, redo = 2, rightClick = 3 }

let peroMagic: UInt32 = 0x4F52_4550 // "PERO" little-endian
let peroVersion: UInt16 = 1

struct PenSample {
    var t: UInt32 = 0
    var x: Float = 0, y: Float = 0
    var pressure: Float = 0
    var altitude: Float = 0, azimuth: Float = 0
    var z: Float = 0
    var roll: Float = 0
    var flags: UInt8 = 0
}

extension Data {
    mutating func le<T: FixedWidthInteger>(_ v: T) {
        var x = v.littleEndian
        Swift.withUnsafeBytes(of: &x) { append(contentsOf: $0) }
    }
    mutating func f32(_ v: Float) { le(v.bitPattern) }
    mutating func str(_ s: String) {
        let b = Array(s.utf8.prefix(255))
        le(UInt8(b.count)); append(contentsOf: b)
    }
}

struct ByteReader {
    private let d: [UInt8]
    private var i = 0
    private(set) var ok = true
    init(_ bytes: [UInt8]) { d = bytes }
    mutating func u8() -> UInt8 {
        guard i < d.count else { ok = false; return 0 }
        defer { i += 1 }
        return d[i]
    }
    mutating func u16() -> UInt16 { let a = UInt16(u8()); let b = UInt16(u8()); return a | b << 8 }
    mutating func u32() -> UInt32 { let a = UInt32(u16()); let b = UInt32(u16()); return a | b << 16 }
    mutating func u64() -> UInt64 { let a = UInt64(u32()); let b = UInt64(u32()); return a | b << 32 }
    mutating func f32() -> Float { Float(bitPattern: u32()) }
    mutating func str() -> String {
        let n = Int(u8())
        guard i + n <= d.count else { ok = false; return "" }
        defer { i += n }
        return String(decoding: d[i..<i + n], as: UTF8.self)
    }
}

func frame(_ type: Msg, _ payload: Data = Data()) -> Data {
    var f = Data(capacity: payload.count + 3)
    f.le(UInt16(payload.count + 1)); f.le(type.rawValue); f.append(payload)
    return f
}

/// 37 bytes: seq, t, x, y, pressure, altitude, azimuth, z, roll, flags
func encode(_ s: PenSample, seq: UInt32) -> Data {
    var d = Data(capacity: 37)
    d.le(seq); d.le(s.t)
    d.f32(s.x); d.f32(s.y); d.f32(s.pressure); d.f32(s.altitude); d.f32(s.azimuth); d.f32(s.z); d.f32(s.roll)
    d.le(s.flags)
    return d
}

/// Finger contact for the touchscreen / trackpad modes. Phase: 0 began, 1 moved/stationary, 2 ended, 3 cancelled.
struct FingerContact { var id: UInt8; var phase: UInt8; var x: Float; var y: Float }

/// Settings pushed from the PC (it owns all configuration).
struct RemoteSettings: Equatable {
    var fingerMode = 1          // 0 off, 1 gestures, 2 touchscreen, 3 trackpad
    var trail = true, aspect = true, ghost = true
    var hoverSmoothing: Float = 0.5   // 0 off .. 1 very steady (ghost only)
    var ghostContact = false          // keep the ghost visible while the Pencil touches
    var expressSide = 0         // 0 left, 1 right
    var expressOn = true
    var expressLabels: [String] = []

    init() {}
    init(text: String) {
        var kv: [String: String] = [:]
        for line in text.split(separator: "\n") {
            guard let eq = line.firstIndex(of: "=") else { continue }
            kv[String(line[..<eq])] = String(line[line.index(after: eq)...])
        }
        func b(_ k: String, _ d: Bool) -> Bool { kv[k].map { $0 != "0" } ?? d }
        fingerMode = Int(kv["fingerMode"] ?? "") ?? 1
        trail = b("trail", true); aspect = b("aspect", true); ghost = b("ghost", true)
        hoverSmoothing = min(1, max(0, Float(kv["hoverSmoothing"] ?? "") ?? 0.5)); ghostContact = b("ghostContact", false)
        expressSide = Int(kv["expressSide"] ?? "") ?? 0
        expressOn = b("expressKeys", true)
        let n = min(32, Int(kv["express.count"] ?? "") ?? 0)
        expressLabels = (0..<n).map { kv["express.\($0).label"] ?? "Key" }
    }
}

/// One Euro filter (Casiez, Roussel, Vogel 2012): a low-pass whose cutoff rises with speed, so a resting Pencil is
/// steady and a moving one has almost no lag. Same maths as the Windows engine's hover filter.
struct OneEuro {
    private var x: Double = 0, dx: Double = 0, primed = false
    private static func alpha(_ cutoff: Double, _ dt: Double) -> Double { 1 / (1 + (1 / (2 * .pi * cutoff)) / dt) }
    mutating func reset() { primed = false }
    mutating func step(_ v: Double, dt: Double, minCutoff: Double, beta: Double) -> Double {
        guard primed else { x = v; dx = 0; primed = true; return v }
        dx += Self.alpha(1, dt) * ((v - x) / dt - dx)
        x += Self.alpha(minCutoff + beta * abs(dx), dt) * (v - x)
        return x
    }
}
