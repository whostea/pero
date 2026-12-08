import AVFoundation
import CoreMedia
import Network
import UIKit

/// Receives the PC screen as H.264 on its own TCP port (47812) and shows it in an AVSampleBufferDisplayLayer
/// (hardware decode, frames shown as soon as they arrive). A separate connection keeps video bursts from ever
/// delaying pen data. Wire format: PROTOCOL.md "Video".
final class VideoReceiver {
    static let port: UInt16 = 47812
    private enum T: UInt8 { case hello = 1, frame = 3, keyRequest = 4, info = 5 }

    let layer = AVSampleBufferDisplayLayer()
    /// main queue: true while frames are arriving
    var onActive: ((Bool) -> Void)?
    /// main queue: stream size and measured frame rate
    var onStats: ((Int, Int, Double) -> Void)?

    private let q = DispatchQueue(label: "pero.video", qos: .userInteractive)
    private var listener: NWListener?
    private var conn: NWConnection?
    private var rx = Data()
    private var format: CMVideoFormatDescription?
    private var sps: Data?, pps: Data?
    private var pixelSize = (0, 0)
    private var active = false
    private var lastFrame: TimeInterval = 0
    private var frames = 0, statT0: TimeInterval = 0
    private var streamSize = (0, 0)
    private var timer: DispatchSourceTimer?

    init() {
        layer.videoGravity = .resize // the active area already has the PC screen's aspect ratio
        layer.backgroundColor = UIColor.black.cgColor
        layer.isHidden = true
    }

    func start() {
        q.async { [self] in
            listen()
            let t = DispatchSource.makeTimerSource(queue: q)
            t.schedule(deadline: .now() + 0.5, repeating: 0.5)
            t.setEventHandler { [weak self] in self?.watchdog() }
            t.resume(); timer = t
        }
    }

    /// Pixels the stream should fill (the active area in device pixels). Re-sent to the PC when it changes.
    func setPixelSize(_ w: Int, _ h: Int) {
        q.async { [self] in
            guard w > 0, h > 0, (w, h) != pixelSize else { return }
            pixelSize = (w, h)
            if let c = conn { sendHello(c) }
        }
    }

    private var now: TimeInterval { ProcessInfo.processInfo.systemUptime }

    private func listen() {
        let o = NWProtocolTCP.Options(); o.noDelay = true
        let p = NWParameters(tls: nil, tcp: o)
        p.allowLocalEndpointReuse = true
        p.serviceClass = .interactiveVideo
        guard let l = try? NWListener(using: p, on: NWEndpoint.Port(rawValue: Self.port)!) else {
            q.asyncAfter(deadline: .now() + 1) { self.listen() }; return
        }
        l.newConnectionHandler = { [weak self] c in self?.accept(c) }
        l.stateUpdateHandler = { [weak self] st in
            if case .failed = st { l.cancel(); self?.q.asyncAfter(deadline: .now() + 1) { self?.listen() } }
        }
        l.start(queue: q); listener = l
    }

    private func accept(_ c: NWConnection) {
        conn?.cancel()           // newest PC wins
        conn = c; rx.removeAll(); format = nil; sps = nil; pps = nil
        c.stateUpdateHandler = { [weak self, weak c] st in
            guard let self, let c else { return }
            switch st {
            case .ready: self.sendHello(c)
            case .failed, .cancelled: if self.conn === c { self.conn = nil; self.setActive(false) }
            default: break
            }
        }
        c.start(queue: q)
        receive(c)
    }

    private func sendHello(_ c: NWConnection) {
        var p = Data(); p.le(UInt16(clamping: pixelSize.0)); p.le(UInt16(clamping: pixelSize.1))
        p.le(UInt8(clamping: min(120, UIScreen.main.maximumFramesPerSecond)))
        send(c, .hello, p)
    }

    private func requestKey() { if let c = conn { send(c, .keyRequest, Data()) } }

    private func send(_ c: NWConnection, _ t: T, _ payload: Data) {
        var d = Data(); d.le(UInt32(payload.count + 1)); d.le(t.rawValue); d.append(payload)
        c.send(content: d, completion: .idempotent)
    }

    private func receive(_ c: NWConnection) {
        c.receive(minimumIncompleteLength: 1, maximumLength: 1 << 20) { [weak self] data, _, done, err in
            guard let self, self.conn === c else { return }
            if let data, !data.isEmpty { self.rx.append(data); self.parse() }
            if done || err != nil { c.cancel(); return }
            self.receive(c)
        }
    }

    private func parse() {
        while rx.count >= 5 {
            let len = rx.withUnsafeBytes { Int($0.loadUnaligned(fromByteOffset: 0, as: UInt32.self).littleEndian) }
            guard len >= 1, len < 64 << 20 else { rx.removeAll(); conn?.cancel(); return }
            guard rx.count >= 4 + len else { return }
            let type = rx[rx.startIndex + 4]
            let body = rx.subdata(in: rx.startIndex + 5 ..< rx.startIndex + 4 + len)
            rx.removeSubrange(rx.startIndex ..< rx.startIndex + 4 + len)
            if type == T.frame.rawValue, body.count > 9 { decode(body.subdata(in: body.startIndex + 9 ..< body.endIndex)) }
        }
    }

    // MARK: H.264

    /// Annex-B (start codes) -> parameter sets + AVCC (4-byte big-endian lengths) for CoreMedia.
    private func decode(_ annexB: Data) {
        var avcc = Data()
        var newSps: Data?, newPps: Data?
        annexB.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            let b = raw.bindMemory(to: UInt8.self)
            let n = b.count
            var i = 0, start = -1
            func emit(_ s: Int, _ e: Int) {
                var end = e
                while end > s, b[end - 1] == 0 { end -= 1 } // trailing zero bytes belong to the next start code
                guard end > s else { return }
                let nal = Data(UnsafeBufferPointer(rebasing: b[s..<end]))
                switch b[s] & 0x1F {
                case 7: newSps = nal
                case 8: newPps = nal
                case 9: break                                  // access unit delimiter
                default:
                    var l = UInt32(nal.count).bigEndian
                    withUnsafeBytes(of: &l) { avcc.append(contentsOf: $0) }
                    avcc.append(nal)
                }
            }
            while i + 2 < n {
                if b[i] == 0, b[i + 1] == 0, b[i + 2] == 1 {
                    if start >= 0 { emit(start, i) }
                    i += 3; start = i
                } else { i += 1 }
            }
            if start >= 0 { emit(start, n) }
        }
        if let s = newSps, let p = newPps, s != sps || p != pps || format == nil {
            sps = s; pps = p
            format = makeFormat(sps: s, pps: p)
        }
        guard let format, !avcc.isEmpty else { if format == nil { requestKey() }; return }
        guard let sample = makeSample(avcc, format) else { return }
        let r = layer.sampleBufferRenderer
        if r.status == .failed { r.flush(removingDisplayedImage: false, completionHandler: nil); requestKey(); return }
        r.enqueue(sample)
        lastFrame = now; frames += 1
        if !active { setActive(true) }
        let dims = CMVideoFormatDescriptionGetDimensions(format)
        if (Int(dims.width), Int(dims.height)) != streamSize { streamSize = (Int(dims.width), Int(dims.height)) }
    }

    private func makeFormat(sps: Data, pps: Data) -> CMVideoFormatDescription? {
        var fmt: CMVideoFormatDescription?
        let st = sps.withUnsafeBytes { s in
            pps.withUnsafeBytes { p in
                let ptrs = [s.bindMemory(to: UInt8.self).baseAddress!, p.bindMemory(to: UInt8.self).baseAddress!]
                let sizes = [sps.count, pps.count]
                return CMVideoFormatDescriptionCreateFromH264ParameterSets(allocator: kCFAllocatorDefault, parameterSetCount: 2,
                    parameterSetPointers: ptrs, parameterSetSizes: sizes, nalUnitHeaderLength: 4, formatDescriptionOut: &fmt)
            }
        }
        return st == noErr ? fmt : nil
    }

    private func makeSample(_ avcc: Data, _ fmt: CMVideoFormatDescription) -> CMSampleBuffer? {
        var block: CMBlockBuffer?
        guard CMBlockBufferCreateWithMemoryBlock(allocator: kCFAllocatorDefault, memoryBlock: nil, blockLength: avcc.count,
                                                 blockAllocator: kCFAllocatorDefault, customBlockSource: nil, offsetToData: 0,
                                                 dataLength: avcc.count, flags: kCMBlockBufferAssureMemoryNowFlag, blockBufferOut: &block) == noErr,
              let block else { return nil }
        let ok = avcc.withUnsafeBytes { CMBlockBufferReplaceDataBytes(with: $0.baseAddress!, blockBuffer: block, offsetIntoDestination: 0, dataLength: avcc.count) }
        guard ok == noErr else { return nil }
        var sample: CMSampleBuffer?
        var size = avcc.count
        guard CMSampleBufferCreateReady(allocator: kCFAllocatorDefault, dataBuffer: block, formatDescription: fmt, sampleCount: 1,
                                        sampleTimingEntryCount: 0, sampleTimingArray: nil, sampleSizeEntryCount: 1,
                                        sampleSizeArray: &size, sampleBufferOut: &sample) == noErr, let sample else { return nil }
        if let atts = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: true), CFArrayGetCount(atts) > 0 {
            let d = unsafeBitCast(CFArrayGetValueAtIndex(atts, 0), to: CFMutableDictionary.self)
            CFDictionarySetValue(d, Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(),
                                 Unmanaged.passUnretained(kCFBooleanTrue).toOpaque())
        }
        return sample
    }

    // MARK: state

    private func watchdog() {
        let t = now // a static PC screen sends no frames at all, so only a closed connection hides the video
        if t - statT0 >= 1 {
            let fps = Double(frames) / max(0.001, t - statT0); frames = 0; statT0 = t
            let size = streamSize
            DispatchQueue.main.async { self.onStats?(size.0, size.1, fps) }
        }
    }

    private func setActive(_ a: Bool) {
        active = a
        if !a { layer.sampleBufferRenderer.flush(removingDisplayedImage: true, completionHandler: nil) }
        DispatchQueue.main.async { self.onActive?(a) }
    }
}
