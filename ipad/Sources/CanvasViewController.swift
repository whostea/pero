import UIKit

/// Everything is configured on the PC (Pero app); the iPad only renders the surface and reports input.
final class CanvasViewController: UIViewController, UIPencilInteractionDelegate {
    private let canvas = CanvasView()
    private let server = PeroServer(deviceName: UIDevice.current.name)
    private let video = VideoReceiver()
    private var videoInfo = ""
    private let hud = UILabel()
    private let gear = UIImageView(image: UIImage(systemName: "info.circle"))
    private var panel: InfoPanel?
    private var status = LinkStatus()

    override func loadView() { view = canvas }

    override func viewDidLoad() {
        super.viewDidLoad()
        canvas.onSamples = { [server] in server.send($0) }
        canvas.onTrigger = { [weak self] name, down in
            self?.server.trigger(name, down: down)
            if down, name.hasPrefix("gesture.tap") { self?.flash(name == "gesture.tap2" ? "two-finger tap" : name == "gesture.tap3" ? "three-finger tap" : "four-finger tap") }
        }
        canvas.onGesture = { [server] k, ph, a, b, cx, cy in server.gesture(kind: k, phase: ph, a: a, b: b, cx: cx, cy: cy) }
        canvas.onTouches = { [server] in server.touches($0) }

        hud.font = .monospacedDigitSystemFont(ofSize: 13, weight: .medium)
        hud.numberOfLines = 2
        hud.isUserInteractionEnabled = false
        view.addSubview(hud)

        gear.tintColor = UIColor(white: 1, alpha: 0.4)
        gear.contentMode = .center
        gear.isUserInteractionEnabled = true
        let tap = UITapGestureRecognizer(target: self, action: #selector(openInfo))
        tap.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.direct.rawValue)] // finger only: the pen never opens it by accident
        gear.addGestureRecognizer(tap)
        view.addSubview(gear)

        let pencil = UIPencilInteraction()
        pencil.delegate = self
        view.addInteraction(pencil)

        server.onStatus = { [weak self] s in
            guard let self else { return }
            self.status = s
            self.canvas.eraser = s.eraser
            self.refreshHud()
        }
        server.onScreenSize = { [weak self] w, h in
            guard let self, w > 0, h > 0 else { return }
            self.canvas.screenAspect = CGFloat(w) / CGFloat(h)
        }
        server.onSettings = { [weak self] s in self?.canvas.settings = s }
        server.start()

        canvas.attachVideo(video.layer)
        canvas.onActivePixels = { [video] w, h in video.setPixelSize(w, h) }
        video.onActive = { [weak self] on in
            guard let self else { return }
            self.canvas.videoVisible = on
            if !on { self.videoInfo = "" }
            self.refreshHud()
        }
        video.onStats = { [weak self] w, h, fps in
            guard let self, w > 0 else { return }
            self.videoInfo = "screen \(w)×\(h) · \(Int(fps.rounded())) fps"
            self.refreshHud()
        }
        video.start()
        refreshHud()
    }

    override func viewDidLayoutSubviews() {
        super.viewDidLayoutSubviews()
        let safe = view.safeAreaInsets
        hud.frame = CGRect(x: safe.left + 14, y: safe.top + 8, width: 560, height: 36)
        gear.frame = CGRect(x: view.bounds.width - safe.right - 52, y: safe.top + 4, width: 44, height: 44)
        server.setViewSize(view.bounds.width, view.bounds.height)
        panel?.frame = view.bounds
    }

    override var prefersStatusBarHidden: Bool { true }
    override var prefersHomeIndicatorAutoHidden: Bool { true }
    override var preferredScreenEdgesDeferringSystemGestures: UIRectEdge { .all }

    // MARK: HUD

    private var flashText: String?
    private func flash(_ text: String) {
        flashText = text; refreshHud()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.8) { [weak self] in self?.flashText = nil; self?.refreshHud() }
    }

    private func refreshHud() {
        var line: String
        if status.connected {
            let path = status.path == 1 ? "USB" : status.path == 2 ? "Wi-Fi" : "Wi-Fi (TCP)"
            line = "● \(status.peer) · \(path) · \(String(format: "%.1f", status.rttMs)) ms"
        } else {
            let ips = NetInfo.ipv4Addresses().joined(separator: ", ")
            line = "○ Waiting for PC — run Pero on Windows · \(ips.isEmpty ? "no network" : ips)"
        }
        if status.eraser { line += "  · ERASER" }
        if status.connected, !videoInfo.isEmpty { line += "  · " + videoInfo }
        if let e = status.listenerError { line += "\n⚠︎ \(e)" } else if let f = flashText { line += "\n\(f)" }
        hud.text = line
        hud.textColor = status.connected ? UIColor(white: 1, alpha: 0.45) : UIColor(red: 1, green: 0.8, blue: 0.4, alpha: 0.8)
        panel?.update(status: status)
    }

    // MARK: Pencil double-tap / squeeze -> triggers (mapped to actions on the PC)

    func pencilInteractionDidTap(_ interaction: UIPencilInteraction) { server.tap("pencil.doubleTap") }

    @available(iOS 17.5, *)
    func pencilInteraction(_ interaction: UIPencilInteraction, didReceiveTap tap: UIPencilInteraction.Tap) { server.tap("pencil.doubleTap") }

    @available(iOS 17.5, *)
    func pencilInteraction(_ interaction: UIPencilInteraction, didReceiveSqueeze squeeze: UIPencilInteraction.Squeeze) {
        switch squeeze.phase {
        case .began: server.trigger("pencil.squeeze", down: true)
        case .ended, .cancelled: server.trigger("pencil.squeeze", down: false)
        default: break
        }
    }

    // MARK: info sheet

    @objc private func openInfo() {
        guard panel == nil else { return }
        let p = InfoPanel()
        p.frame = view.bounds
        p.onClose = { [weak self] in self?.panel?.removeFromSuperview(); self?.panel = nil }
        p.update(status: status)
        view.addSubview(p)
        panel = p
    }
}
