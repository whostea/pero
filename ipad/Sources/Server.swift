import Foundation
import Network

/// What the UI shows about the link to the PC.
struct LinkStatus: Equatable {
    var connected = false
    var path: UInt8 = 0      // 1 USB, 2 Wi-Fi UDP, 3 Wi-Fi TCP
    var rttMs: Float = 0
    var peer = ""
    var hoverMode: UInt8 = 0 // 0 ghost, 1 real pen hover (PC setting)
    var eraser = false       // eraser mode, owned by the PC
    var listenerError: String?
}

/// The iPad is the server: the PC host connects over USB (usbmux tunnels to our TCP port) or Wi-Fi (Bonjour).
/// Pen samples go over UDP on Wi-Fi (redundant, no head-of-line blocking) and over TCP on USB.
final class PeroServer {
    static let tcpPort: UInt16 = 47810
    static let udpPort: UInt16 = 47811

    var onStatus: ((LinkStatus) -> Void)?           // main queue
    var onScreenSize: ((Int, Int) -> Void)?          // main queue
    var onSettings: ((RemoteSettings) -> Void)?      // main queue

    private let q = DispatchQueue(label: "pero.net", qos: .userInteractive)
    private var tcpListener: NWListener?
    private var udpListener: NWListener?
    private var buffers: [ObjectIdentifier: [UInt8]] = [:]
    private var active: NWConnection?
    private var udpConn: NWConnection?
    private var session: UInt32 = 0
    private var usb = false
    private var status = LinkStatus()
    private var seq: UInt32 = 0
    private var ring: [Data] = []
    private var lastRx: TimeInterval = 0, lastUdpRx: TimeInterval = 0, lastUdpSend: TimeInterval = 0
    private var timer: DispatchSourceTimer?
    private var viewSize: (Float, Float) = (0, 0)
    private let deviceName: String

    init(deviceName: String) { self.deviceName = deviceName }

    private var now: TimeInterval { ProcessInfo.processInfo.systemUptime }

    func start() {
        q.async { [self] in
            self.startTcp(); self.startUdp()
            let t = DispatchSource.makeTimerSource(queue: self.q)
            t.schedule(deadline: .now() + 0.033, repeating: 0.033, leeway: .milliseconds(2))
            t.setEventHandler { [weak self] in self?.tick() }
            t.resume(); self.timer = t
        }
    }

    func setViewSize(_ w: CGFloat, _ h: CGFloat) { q.async { self.viewSize = (Float(w), Float(h)) } }

    // MARK: listeners

    private func params(tcp: Bool) -> NWParameters {
        let p: NWParameters
        if tcp {
            let o = NWProtocolTCP.Options(); o.noDelay = true
            p = NWParameters(tls: nil, tcp: o)
        } else {
            p = NWParameters.udp
        }
        p.allowLocalEndpointReuse = true
        p.serviceClass = .interactiveVoice // WMM voice queue: lowest air latency on Wi-Fi
        return p
    }

    private func startTcp() {
        do {
            let l = try NWListener(using: params(tcp: true), on: NWEndpoint.Port(rawValue: Self.tcpPort)!)
            l.service = NWListener.Service(type: "_pero._tcp")
            l.newConnectionHandler = { [weak self] c in self?.accept(c) }
            l.stateUpdateHandler = { [weak self] st in
                guard let self else { return }
                switch st {
                case .failed(let e):
                    self.status.listenerError = "TCP: \(e)"; self.publish()
                    l.cancel(); self.q.asyncAfter(deadline: .now() + 1) { self.startTcp() }
                case .ready:
                    if self.status.listenerError != nil { self.status.listenerError = nil; self.publish() }
                default: break
                }
            }
            l.start(queue: q); tcpListener = l
        } catch {
            status.listenerError = "TCP: \(error)"; publish()
            q.asyncAfter(deadline: .now() + 1) { self.startTcp() }
        }
    }

    private func startUdp() {
        do {
            let l = try NWListener(using: params(tcp: false), on: NWEndpoint.Port(rawValue: Self.udpPort)!)
            l.newConnectionHandler = { [weak self] c in self?.acceptUdp(c) }
            l.stateUpdateHandler = { [weak self] st in
                if case .failed = st { l.cancel(); self?.q.asyncAfter(deadline: .now() + 1) { self?.startUdp() } }
            }
            l.start(queue: q); udpListener = l
        } catch {
            q.asyncAfter(deadline: .now() + 1) { self.startUdp() }
        }
    }

    // MARK: TCP

    private func accept(_ c: NWConnection) {
        buffers[ObjectIdentifier(c)] = []
        c.stateUpdateHandler = { [weak self, weak c] st in
            guard let self, let c else { return }
            switch st {
            case .failed, .cancelled: self.drop(c)
            default: break
            }
        }
        c.start(queue: q)
        receive(c)
    }

    private func receive(_ c: NWConnection) {
        c.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] data, _, done, err in
            guard let self else { return }
            if let data, !data.isEmpty { self.ingest(c, data) }
            if done || err != nil { self.drop(c); return }
            self.receive(c)
        }
    }

    private func ingest(_ c: NWConnection, _ data: Data) {
        let id = ObjectIdentifier(c)
        guard var buf = buffers[id] else { return }
        buf.append(contentsOf: data)
        var off = 0
        while buf.count - off >= 3 {
            let len = Int(buf[off]) | Int(buf[off + 1]) << 8
            if len < 1 { drop(c); return }
            if buf.count - off < 2 + len { break }
            let type = buf[off + 2]
            let payload = Array(buf[(off + 3)..<(off + 2 + len)])
            off += 2 + len
            if c === active { lastRx = now }
            handle(type, payload, from: c, viaUdp: false)
            if buffers[id] == nil { return } // dropped while handling
        }
        buffers[id] = Array(buf[off...])
    }

    private func drop(_ c: NWConnection) {
        let id = ObjectIdentifier(c)
        guard buffers.removeValue(forKey: id) != nil else { return }
        c.cancel()
        if c === active {
            active = nil; session = 0
            udpConn?.cancel(); udpConn = nil
            ring.removeAll()
            status = LinkStatus(listenerError: status.listenerError)
            publish()
        }
    }

    // MARK: UDP

    private func acceptUdp(_ c: NWConnection) {
        c.start(queue: q)
        receiveUdp(c)
    }

    private func receiveUdp(_ c: NWConnection) {
        c.receiveMessage { [weak self] data, _, _, err in
            guard let self else { return }
            if let data, data.count >= 4 {
                let b = [UInt8](data)
                let sid = UInt32(b[0]) | UInt32(b[1]) << 8 | UInt32(b[2]) << 16 | UInt32(b[3]) << 24
                if sid != 0, sid == self.session {
                    if self.udpConn !== c { self.udpConn?.cancel(); self.udpConn = c }
                    self.lastUdpRx = self.now; self.lastRx = self.now
                    var off = 4
                    while b.count - off >= 3 {
                        let len = Int(b[off]) | Int(b[off + 1]) << 8
                        if len < 1 || b.count - off < 2 + len { break }
                        self.handle(b[off + 2], Array(b[(off + 3)..<(off + 2 + len)]), from: c, viaUdp: true)
                        off += 2 + len
                    }
                } else {
                    c.cancel(); return // stale session or stranger
                }
            }
            if err == nil { self.receiveUdp(c) } else { c.cancel() }
        }
    }

    // MARK: messages

    private func handle(_ type: UInt8, _ payload: [UInt8], from c: NWConnection, viaUdp: Bool) {
        var r = ByteReader(payload)
        switch Msg(rawValue: type) {
        case .hello:
            let magic = r.u32(), ver = r.u16(), sid = r.u32(); _ = r.u16()
            let w = Int(r.u16()), h = Int(r.u16()), transport = r.u8(), name = r.str()
            guard r.ok, magic == peroMagic, ver == peroVersion else { drop(c); return }
            if let old = active, old !== c { // newest PC wins (e.g. USB replacing Wi-Fi)
                old.send(content: frame(.bye), completion: .idempotent)
                drop(old)
            }
            active = c; session = sid; usb = transport == 1
            lastRx = now; ring.removeAll()
            udpConn?.cancel(); udpConn = nil
            var ack = Data()
            ack.le(peroMagic); ack.le(peroVersion); ack.le(Self.udpPort)
            ack.le(UInt8(1 | 2)); ack.f32(viewSize.0); ack.f32(viewSize.1); ack.str(deviceName)
            c.send(content: frame(.helloAck, ack), completion: .idempotent)
            status = LinkStatus(connected: true, path: usb ? 1 : 3, rttMs: 0, peer: name, hoverMode: 0, listenerError: status.listenerError)
            publish()
            DispatchQueue.main.async { self.onScreenSize?(w, h) }
        case .ping:
            let reply = frame(.pong, Data(payload))
            if viaUdp { sendUdp(reply) } else { c.send(content: reply, completion: .idempotent) }
        case .status:
            let rtt = r.f32(), path = r.u8(), hm = r.u8()
            guard r.ok else { return }
            let er = r.u8() // added later: older hosts don't send it
            status.rttMs = rtt; status.path = path; status.hoverMode = hm
            if r.ok { status.eraser = er != 0 }
            publish()
        case .settings:
            let rs = RemoteSettings(text: String(decoding: payload, as: UTF8.self))
            DispatchQueue.main.async { self.onSettings?(rs) }
        case .config:
            let w = Int(r.u16()), h = Int(r.u16())
            if r.ok { DispatchQueue.main.async { self.onScreenSize?(w, h) } }
        case .bye:
            if c === active { drop(c) }
        default:
            break
        }
    }

    private func publish() {
        let s = status
        DispatchQueue.main.async { self.onStatus?(s) }
    }

    // MARK: sending (called from the main thread)

    func send(_ samples: [PenSample]) {
        guard !samples.isEmpty else { return }
        q.async { self.sendNow(samples) }
    }

    func send(action: PenAction) {
        q.async { self.active?.send(content: frame(.action, Data([action.rawValue])), completion: .idempotent) }
    }

    /// Named button event: "pencil.doubleTap", "gesture.tap2", "express.3", ... The PC maps it to an action.
    func trigger(_ name: String, down: Bool) {
        var p = Data(); p.str(name); p.le(UInt8(down ? 1 : 0))
        q.async { self.active?.send(content: frame(.trigger, p), completion: .idempotent) }
    }
    func tap(_ name: String) { trigger(name, down: true); trigger(name, down: false) }

    /// kind 1 pinch (a = scale since last event), 2 two-finger pan (a, b = delta in active-area units)
    func gesture(kind: UInt8, phase: UInt8, a: Float, b: Float, cx: Float, cy: Float) {
        var p = Data(); p.le(kind); p.le(phase); p.f32(a); p.f32(b); p.f32(cx); p.f32(cy)
        q.async { self.active?.send(content: frame(.gesture, p), completion: .idempotent) }
    }

    func touches(_ cs: [FingerContact]) {
        guard !cs.isEmpty else { return }
        var p = Data(); p.le(UInt8(min(cs.count, 20)))
        for c in cs.prefix(20) { p.le(c.id); p.le(c.phase); p.f32(c.x); p.f32(c.y) }
        q.async { self.active?.send(content: frame(.touch, p), completion: .idempotent) }
    }

    private var udpUsable: Bool { udpConn != nil && !usb && now - lastUdpRx < 1.0 }

    private func sendNow(_ samples: [PenSample]) {
        guard let a = active else { return }
        var encoded: [Data] = []
        encoded.reserveCapacity(samples.count)
        for s in samples { seq &+= 1; encoded.append(encode(s, seq: seq)) }
        ring.append(contentsOf: encoded)
        if ring.count > 8 { ring.removeFirst(ring.count - 8) }
        if udpUsable {
            sendRing()
        } else {
            var start = 0
            while start < encoded.count {
                let chunk = encoded[start..<min(start + 200, encoded.count)]
                var p = Data(); p.le(UInt8(chunk.count)); chunk.forEach { p.append($0) }
                a.send(content: frame(.pen, p), completion: .idempotent)
                start += chunk.count
            }
        }
    }

    private func sendRing() {
        guard !ring.isEmpty else { return }
        var p = Data(); p.le(UInt8(ring.count)); ring.forEach { p.append($0) }
        sendUdp(frame(.pen, p))
    }

    private func sendUdp(_ f: Data) {
        guard let u = udpConn else { return }
        var d = Data(capacity: f.count + 4); d.le(session); d.append(f)
        u.send(content: d, completion: .idempotent)
        lastUdpSend = now
    }

    private func tick() {
        guard let a = active else { return }
        // keep repeating the last samples: recovers a lost pen-up and keeps the Wi-Fi radio out of power save
        if udpUsable, now - lastUdpSend > 0.03 { sendRing() }
        if now - lastRx > 4 { drop(a) }
    }
}
