import UIKit

/// Full-screen tablet surface.
/// - Pencil: contact + hover samples, mapped into the "active area" that has the PC screen's aspect ratio.
/// - Fingers: off / gestures (taps, long press, pinch, two-finger pan) / raw contacts for touchscreen & trackpad modes.
///   Palm rejection is natural: fingers never draw.
/// - Express keys: a column of buttons on one edge, configured on the PC.
final class CanvasView: UIView, UIGestureRecognizerDelegate {
    var onSamples: (([PenSample]) -> Void)?
    var onTrigger: ((String, Bool) -> Void)?
    var onGesture: ((UInt8, UInt8, Float, Float, Float, Float) -> Void)?
    var onTouches: (([FingerContact]) -> Void)?
    /// active area in device pixels, whenever it changes (the PC sizes the screen stream to it)
    var onActivePixels: ((Int, Int) -> Void)?

    /// PC screen stream, shown under the pen feedback inside the active area
    private var videoLayer: CALayer?
    var videoVisible = false {
        didSet {
            guard videoVisible != oldValue else { return }
            CATransaction.begin(); CATransaction.setDisableActions(true)
            videoLayer?.isHidden = !videoVisible
            gridLayer.isHidden = videoVisible
            CATransaction.commit()
        }
    }
    func attachVideo(_ l: CALayer) {
        videoLayer = l
        layer.insertSublayer(l, at: 0)
        setNeedsLayout()
    }

    var screenAspect: CGFloat = 16.0 / 9.0 { didSet { setNeedsLayout() } }
    var settings = RemoteSettings() { didSet { if settings != oldValue { applySettings(old: oldValue) } } }
    var eraser = false { didSet { styleGhost() } }
    var barrel = false

    private(set) var activeRect: CGRect = .zero
    private var penDown = false
    private var hovering = false
    private var lastPoint: CGPoint = .zero
    private var outOfRange: DispatchWorkItem?

    private let dimLayer = CAShapeLayer()
    private let areaLayer = CAShapeLayer()
    private let gridLayer = CAShapeLayer()
    private let trailLayer = CAShapeLayer()
    private let ghostLayer = CAShapeLayer()
    private var trail: [CGPoint] = []
    private var ghostX = OneEuro(), ghostY = OneEuro(), ghostZ = OneEuro()
    private var ghostTime: TimeInterval = 0

    /// Hover and touch events arrive at the display's current refresh rate, and ProMotion drops that rate when
    /// little changes on screen. While the Pencil is near, a display link asks for 120 Hz so samples keep coming fast.
    private var rateLink: CADisplayLink?
    private var rateOff: DispatchWorkItem?
    private func keepFastRate() {
        rateOff?.cancel()
        if rateLink == nil {
            let l = CADisplayLink(target: self, selector: #selector(rateTick))
            l.preferredFrameRateRange = CAFrameRateRange(minimum: 80, maximum: 120, preferred: 120)
            l.add(to: .main, forMode: .common)
            rateLink = l
        }
        let w = DispatchWorkItem { [weak self] in self?.rateLink?.invalidate(); self?.rateLink = nil }
        rateOff = w
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5, execute: w)
    }
    @objc private func rateTick() {}

    private let expressBar = UIStackView()
    private var expressButtons: [ExpressButton] = []
    private static let barWidth: CGFloat = 92

    private var gestureRecognizersForFingers: [UIGestureRecognizer] = []
    private var fingerIds: [ObjectIdentifier: UInt8] = [:]
    private var fingersOnGlass = 0

    override init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = UIColor(white: 0.055, alpha: 1)
        isMultipleTouchEnabled = true

        gridLayer.strokeColor = UIColor(white: 1, alpha: 0.035).cgColor
        gridLayer.lineWidth = 1
        dimLayer.fillRule = .evenOdd
        dimLayer.fillColor = UIColor(white: 0, alpha: 0.55).cgColor
        areaLayer.fillColor = nil
        areaLayer.strokeColor = UIColor(white: 1, alpha: 0.16).cgColor
        areaLayer.lineWidth = 1
        trailLayer.fillColor = nil
        trailLayer.lineWidth = 2
        trailLayer.lineCap = .round
        trailLayer.lineJoin = .round
        ghostLayer.fillColor = nil
        ghostLayer.lineWidth = 1.5
        ghostLayer.shadowColor = UIColor.black.cgColor
        ghostLayer.shadowOpacity = 0.8
        ghostLayer.shadowRadius = 2
        ghostLayer.shadowOffset = .zero
        ghostLayer.isHidden = true
        for l in [gridLayer, dimLayer, areaLayer, trailLayer, ghostLayer] { layer.addSublayer(l) }
        styleGhost()

        addGestureRecognizer(UIHoverGestureRecognizer(target: self, action: #selector(hover(_:))))

        expressBar.axis = .vertical
        expressBar.spacing = 8
        expressBar.distribution = .fillEqually
        addSubview(expressBar)

        setupFingerGestures()
        applySettings(old: nil)
    }

    required init?(coder: NSCoder) { fatalError() }

    // MARK: settings from the PC

    private func applySettings(old: RemoteSettings?) {
        if old?.expressLabels != settings.expressLabels || old?.expressOn != settings.expressOn {
            expressButtons.forEach { $0.removeFromSuperview() }
            expressButtons = settings.expressLabels.enumerated().map { i, label in
                let b = ExpressButton(title: label)
                b.onChange = { [weak self] down in self?.onTrigger?("express.\(i)", down) }
                expressBar.addArrangedSubview(b)
                return b
            }
        }
        expressBar.isHidden = !settings.expressOn || settings.expressLabels.isEmpty
        let gestures = settings.fingerMode == 1
        gestureRecognizersForFingers.forEach { $0.isEnabled = gestures }
        if !settings.trail { trail.removeAll(); trailLayer.path = nil }
        if !settings.ghost { ghostLayer.isHidden = true }
        setNeedsLayout()
    }

    // MARK: layout

    override func layoutSubviews() {
        super.layoutSubviews()
        let safe = safeAreaInsets
        var b = bounds
        if !expressBar.isHidden {
            let w = Self.barWidth
            let n = CGFloat(max(1, expressButtons.count))
            let h = min(bounds.height - safe.top - safe.bottom - 80, n * 62)
            let x = settings.expressSide == 0 ? safe.left + 10 : bounds.width - safe.right - 10 - w
            expressBar.frame = CGRect(x: x, y: bounds.midY - h / 2, width: w, height: h)
            if settings.expressSide == 0 { b = b.inset(by: UIEdgeInsets(top: 0, left: safe.left + w + 20, bottom: 0, right: 0)) }
            else { b = b.inset(by: UIEdgeInsets(top: 0, left: 0, bottom: 0, right: safe.right + w + 20)) }
        }
        var r = b
        if settings.aspect, screenAspect > 0 {
            if b.width / b.height > screenAspect {
                let w = b.height * screenAspect; r = CGRect(x: b.midX - w / 2, y: b.minY, width: w, height: b.height)
            } else {
                let h = b.width / screenAspect; r = CGRect(x: b.minX, y: b.midY - h / 2, width: b.width, height: h)
            }
        }
        activeRect = r.integral
        CATransaction.begin(); CATransaction.setDisableActions(true)
        for l in [gridLayer, dimLayer, areaLayer, trailLayer, ghostLayer] { l.frame = bounds }
        videoLayer?.frame = activeRect
        let scale = window?.screen.scale ?? traitCollection.displayScale
        onActivePixels?(Int(activeRect.width * scale), Int(activeRect.height * scale))
        let dim = UIBezierPath(rect: bounds); dim.append(UIBezierPath(rect: activeRect))
        dimLayer.path = dim.cgPath
        areaLayer.path = UIBezierPath(rect: activeRect.insetBy(dx: 0.5, dy: 0.5)).cgPath
        let grid = UIBezierPath()
        for i in 1..<8 {
            let x = activeRect.minX + activeRect.width * CGFloat(i) / 8
            grid.move(to: CGPoint(x: x, y: activeRect.minY)); grid.addLine(to: CGPoint(x: x, y: activeRect.maxY))
            let y = activeRect.minY + activeRect.height * CGFloat(i) / 8
            grid.move(to: CGPoint(x: activeRect.minX, y: y)); grid.addLine(to: CGPoint(x: activeRect.maxX, y: y))
        }
        gridLayer.path = grid.cgPath
        CATransaction.commit()
    }

    private func norm(_ p: CGPoint) -> (Float, Float) {
        guard activeRect.width > 0, activeRect.height > 0 else { return (0, 0) }
        return (Float((p.x - activeRect.minX) / activeRect.width), Float((p.y - activeRect.minY) / activeRect.height))
    }

    private var stateFlags: UInt8 { (barrel ? PenFlag.barrel : 0) } // eraser is applied on the PC

    // MARK: pencil contact

    private func sample(_ t: UITouch, contact: Bool) -> PenSample {
        let p = t.preciseLocation(in: self)
        var s = PenSample()
        (s.x, s.y) = norm(p)
        s.t = UInt32(truncatingIfNeeded: UInt64(t.timestamp * 1_000_000))
        if contact {
            let maxF = t.maximumPossibleForce
            s.pressure = maxF > 0 ? Float(t.force / maxF) : 0.5
        }
        s.altitude = Float(t.altitudeAngle)
        s.azimuth = Float(t.azimuthAngle(in: self))
        s.flags = (contact ? PenFlag.contact | PenFlag.range : PenFlag.range) | PenFlag.tilt | stateFlags
        // tell the PC when the tilt is a guess, and when a hand is on the glass: it trusts such samples less
        // "estimated and no update coming" = iPadOS really could not measure it. Estimated with an update
        // pending is the normal case on some Pencils (tilt arrives a moment after position) and is not flagged.
        let stuck = t.estimatedProperties.subtracting(t.estimatedPropertiesExpectingUpdates)
        if stuck.contains(.azimuth) || stuck.contains(.altitude) { s.flags |= PenFlag.tiltEstimated }
        if fingersOnGlass > 0 { s.flags |= PenFlag.finger }
        if #available(iOS 17.5, *), t.rollAngle != 0 { s.roll = Float(t.rollAngle); s.flags |= PenFlag.roll }
        if !s.x.isFinite || !s.y.isFinite { s.x = 0; s.y = 0 }
        if !s.pressure.isFinite { s.pressure = 0 }
        if !s.altitude.isFinite || !s.azimuth.isFinite { s.altitude = .pi / 2; s.azimuth = 0; s.flags &= ~PenFlag.tilt }
        return s
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        fingers(event)
        guard let t = touches.first(where: { $0.type == .pencil }) else { return }
        penDown = true
        outOfRange?.cancel()
        ghostLayer.isHidden = true
        trail.removeAll(); trailLayer.removeAllAnimations(); trailLayer.opacity = 1
        let s = sample(t, contact: true)
        lastPoint = t.preciseLocation(in: self)
        onSamples?([s])
        addTrail([lastPoint])
        if settings.ghost, settings.ghostContact { showGhost(at: lastPoint, z: 0, smooth: false) }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        fingers(event)
        guard penDown, let t = touches.first(where: { $0.type == .pencil }) else { return }
        keepFastRate()
        let all = event?.coalescedTouches(for: t) ?? [t]
        onSamples?(all.map { sample($0, contact: true) })
        lastPoint = t.preciseLocation(in: self)
        addTrail(all.map { $0.preciseLocation(in: self) })
        if settings.ghost, settings.ghostContact { showGhost(at: lastPoint, z: 0, smooth: false) }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { fingers(event); lift(touches) }
    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { fingers(event); lift(touches) }

    private func lift(_ touches: Set<UITouch>) {
        guard penDown, let t = touches.first(where: { $0.type == .pencil }) else { return }
        penDown = false
        lastPoint = t.preciseLocation(in: self)
        onSamples?([sample(t, contact: false)]) // pen up, still in range
        fadeTrail()
        // no hover hardware (or pencil pulled away fast): declare out of range shortly after lifting
        let w = DispatchWorkItem { [weak self] in
            guard let self, !self.penDown, !self.hovering else { return }
            self.ghostLayer.isHidden = true
            self.sendOutOfRange()
        }
        outOfRange = w
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: w)
    }

    private func sendOutOfRange() {
        var s = PenSample()
        (s.x, s.y) = norm(lastPoint)
        s.t = UInt32(truncatingIfNeeded: UInt64(ProcessInfo.processInfo.systemUptime * 1_000_000))
        s.flags = stateFlags
        onSamples?([s])
    }

    // MARK: hover (iPad Pro M2+ with Pencil 2 / Pro)

    @objc private func hover(_ g: UIHoverGestureRecognizer) {
        switch g.state {
        case .began, .changed:
            if penDown { return }
            keepFastRate()
            hovering = true
            outOfRange?.cancel()
            let p = g.location(in: self)
            lastPoint = p
            var s = PenSample()
            (s.x, s.y) = norm(p)
            s.t = UInt32(truncatingIfNeeded: UInt64(ProcessInfo.processInfo.systemUptime * 1_000_000))
            s.z = Float(g.zOffset)
            s.altitude = Float(g.altitudeAngle)
            s.azimuth = Float(g.azimuthAngle(in: self))
            s.flags = PenFlag.range | PenFlag.tilt | stateFlags
            if fingersOnGlass > 0 { s.flags |= PenFlag.finger }
            if #available(iOS 17.5, *), g.rollAngle != 0 { s.roll = Float(g.rollAngle); s.flags |= PenFlag.roll }
            if !s.altitude.isFinite || !s.azimuth.isFinite { s.altitude = .pi / 2; s.azimuth = 0; s.flags &= ~PenFlag.tilt }
            onSamples?([s])
            if settings.ghost { showGhost(at: p, z: g.zOffset) }
        default:
            hovering = false
            ghostLayer.isHidden = true
            if !penDown { sendOutOfRange() }
        }
    }

    /// Hovering, the displayed ghost is smoothed (what is sent to the PC stays raw; the PC filters on its side).
    private func showGhost(at raw: CGPoint, z rawZ: CGFloat, smooth: Bool = true) {
        var p = raw, z = rawZ
        let now = ProcessInfo.processInfo.systemUptime
        var dt = now - ghostTime; ghostTime = now
        if !smooth || settings.hoverSmoothing <= 0.001 || dt > 0.15 { ghostX.reset(); ghostY.reset(); ghostZ.reset() }
        if smooth, settings.hoverSmoothing > 0.001 {
            dt = min(max(dt, 1.0 / 1000), 0.15)
            let cut = 9 * pow(0.04, Double(settings.hoverSmoothing))
            // points, not pixels: the speed term is scaled up to match the PC's pixel-based filter
            p.x = ghostX.step(Double(raw.x), dt: dt, minCutoff: cut, beta: 0.06)
            p.y = ghostY.step(Double(raw.y), dt: dt, minCutoff: cut, beta: 0.06)
            z = ghostZ.step(Double(rawZ), dt: dt, minCutoff: cut * 1.5, beta: 2)
        }
        let r = 4 + 16 * min(1, max(0, z))
        CATransaction.begin(); CATransaction.setDisableActions(true)
        ghostLayer.path = UIBezierPath(ovalIn: CGRect(x: p.x - r, y: p.y - r, width: 2 * r, height: 2 * r)).cgPath
        ghostLayer.opacity = Float(1 - 0.5 * min(1, z))
        ghostLayer.isHidden = false
        CATransaction.commit()
    }

    private func styleGhost() {
        let tint = eraser ? UIColor(red: 1, green: 0.45, blue: 0.4, alpha: 1) : UIColor.white
        ghostLayer.strokeColor = tint.cgColor
        trailLayer.strokeColor = tint.withAlphaComponent(0.55).cgColor
    }

    // MARK: local trail (instant feedback on the iPad itself)

    private func addTrail(_ pts: [CGPoint]) {
        guard settings.trail else { return }
        trail.append(contentsOf: pts)
        if trail.count > 240 { trail.removeFirst(trail.count - 240) }
        let path = UIBezierPath()
        if let f = trail.first {
            path.move(to: f)
            for p in trail.dropFirst() { path.addLine(to: p) }
            if trail.count == 1 { path.addLine(to: CGPoint(x: f.x + 0.1, y: f.y)) }
        }
        CATransaction.begin(); CATransaction.setDisableActions(true)
        trailLayer.path = path.cgPath
        CATransaction.commit()
    }

    private func fadeTrail() {
        let a = CABasicAnimation(keyPath: "opacity")
        a.fromValue = 1; a.toValue = 0; a.duration = 0.35
        trailLayer.opacity = 0
        trailLayer.add(a, forKey: "fade")
    }

    // MARK: fingers — raw contacts (touchscreen / trackpad modes)

    private func fingers(_ event: UIEvent?) {
        fingersOnGlass = event?.allTouches?.filter { $0.type == .direct && $0.phase != .ended && $0.phase != .cancelled && !($0.view is ExpressButton) }.count ?? 0
        guard settings.fingerMode >= 2, let all = event?.allTouches else { return }
        var cs: [FingerContact] = []
        for t in all where t.type == .direct && !(t.view is ExpressButton) {
            let key = ObjectIdentifier(t)
            let id: UInt8
            if let known = fingerIds[key] { id = known }
            else {
                let used = Set(fingerIds.values)
                guard let free = (0..<10).map(UInt8.init).first(where: { !used.contains($0) }) else { continue }
                fingerIds[key] = free; id = free
            }
            let phase: UInt8
            switch t.phase {
            case .began: phase = 0
            case .ended: phase = 2
            case .cancelled: phase = 3
            default: phase = 1
            }
            let (x, y) = norm(t.location(in: self))
            cs.append(FingerContact(id: id, phase: phase, x: x, y: y))
            if phase >= 2 { fingerIds[key] = nil }
        }
        onTouches?(cs)
    }

    // MARK: fingers — gestures

    private var lastPinchCenter: CGPoint = .zero

    private func setupFingerGestures() {
        let finger = [NSNumber(value: UITouch.TouchType.direct.rawValue)]
        var taps: [UITapGestureRecognizer] = []
        for n in 2...4 {
            let g = UITapGestureRecognizer(target: self, action: #selector(tapN(_:)))
            g.numberOfTouchesRequired = n
            taps.append(g)
        }
        taps[0].require(toFail: taps[1]); taps[1].require(toFail: taps[2])
        let long = UILongPressGestureRecognizer(target: self, action: #selector(longPress(_:)))
        long.minimumPressDuration = 0.5
        let pinch = UIPinchGestureRecognizer(target: self, action: #selector(pinch(_:)))
        let pan = UIPanGestureRecognizer(target: self, action: #selector(pan2(_:)))
        pan.minimumNumberOfTouches = 2; pan.maximumNumberOfTouches = 2
        for g in taps + [long, pinch, pan] as [UIGestureRecognizer] {
            g.allowedTouchTypes = finger
            g.cancelsTouchesInView = false
            g.delaysTouchesEnded = false
            g.delegate = self
            addGestureRecognizer(g)
            gestureRecognizersForFingers.append(g)
        }
    }

    func gestureRecognizer(_ g: UIGestureRecognizer, shouldRecognizeSimultaneouslyWith o: UIGestureRecognizer) -> Bool {
        (g is UIPinchGestureRecognizer && o is UIPanGestureRecognizer) || (g is UIPanGestureRecognizer && o is UIPinchGestureRecognizer)
    }

    func gestureRecognizer(_ g: UIGestureRecognizer, shouldReceive touch: UITouch) -> Bool {
        !(touch.view is ExpressButton)
    }

    @objc private func tapN(_ g: UITapGestureRecognizer) {
        guard g.state == .ended else { return }
        let name = "gesture.tap\(g.numberOfTouchesRequired)"
        onTrigger?(name, true); onTrigger?(name, false)
    }

    @objc private func longPress(_ g: UILongPressGestureRecognizer) {
        switch g.state {
        case .began: onTrigger?("gesture.longPress", true)
        case .ended, .cancelled, .failed: onTrigger?("gesture.longPress", false)
        default: break
        }
    }

    private func phase(_ s: UIGestureRecognizer.State) -> UInt8? {
        switch s { case .began: return 0; case .changed: return 1; case .ended, .cancelled, .failed: return 2; default: return nil }
    }

    @objc private func pinch(_ g: UIPinchGestureRecognizer) {
        guard let ph = phase(g.state) else { return }
        let c = g.numberOfTouches >= 2 ? g.location(in: self) : lastPinchCenter
        lastPinchCenter = c
        let (cx, cy) = norm(c)
        onGesture?(1, ph, Float(g.scale), 0, cx, cy)
        g.scale = 1
    }

    @objc private func pan2(_ g: UIPanGestureRecognizer) {
        guard let ph = phase(g.state), activeRect.width > 0 else { return }
        let t = g.translation(in: self)
        let (cx, cy) = norm(g.location(in: self))
        onGesture?(2, ph, Float(t.x / activeRect.width), Float(t.y / activeRect.height), cx, cy)
        g.setTranslation(.zero, in: self)
    }
}

/// Express key: press-and-hold button (down/up both go to the PC, so modifier keys can be held).
final class ExpressButton: UIControl {
    var onChange: ((Bool) -> Void)?
    private let label = UILabel()
    private var held = false

    init(title: String) {
        super.init(frame: .zero)
        layer.cornerRadius = 14
        layer.cornerCurve = .continuous
        layer.borderWidth = 1
        label.text = title
        label.textAlignment = .center
        label.adjustsFontSizeToFitWidth = true
        label.minimumScaleFactor = 0.6
        label.font = .systemFont(ofSize: 15, weight: .semibold)
        label.isUserInteractionEnabled = false
        addSubview(label)
        isMultipleTouchEnabled = false
        style()
    }

    required init?(coder: NSCoder) { fatalError() }

    override func layoutSubviews() { super.layoutSubviews(); label.frame = bounds.insetBy(dx: 6, dy: 4) }

    private func style() {
        backgroundColor = held ? UIColor(red: 0.35, green: 0.62, blue: 1, alpha: 0.9) : UIColor(white: 1, alpha: 0.07)
        layer.borderColor = UIColor(white: 1, alpha: held ? 0.5 : 0.12).cgColor
        label.textColor = held ? .white : UIColor(white: 1, alpha: 0.8)
    }

    private func set(_ down: Bool) {
        guard down != held else { return }
        held = down; style(); onChange?(down)
        if down { UIImpactFeedbackGenerator(style: .light).impactOccurred() }
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) { set(true) }
    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) { set(false) }
    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) { set(false) }
}
