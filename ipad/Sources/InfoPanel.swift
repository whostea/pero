import UIKit

/// Finger-operated info sheet: connection state and how to connect. All settings live in the Pero app on Windows.
final class InfoPanel: UIView {
    var onClose: (() -> Void)?
    private let info = UILabel()
    private let card = UIVisualEffectView(effect: UIBlurEffect(style: .systemThickMaterialDark))

    override init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = UIColor(white: 0, alpha: 0.35)
        let closeTap = UITapGestureRecognizer(target: self, action: #selector(close(_:)))
        addGestureRecognizer(closeTap)

        card.layer.cornerRadius = 22; card.clipsToBounds = true
        card.translatesAutoresizingMaskIntoConstraints = false
        addSubview(card)

        let title = UILabel(); title.text = "Pero"; title.font = .systemFont(ofSize: 28, weight: .bold); title.textColor = .white
        info.numberOfLines = 0; info.font = .systemFont(ofSize: 15); info.textColor = UIColor(white: 1, alpha: 0.8)
        let help = UILabel()
        help.numberOfLines = 0; help.font = .systemFont(ofSize: 13); help.textColor = UIColor(white: 1, alpha: 0.5)
        help.text = """
        Install Pero on Windows and start it — it finds this iPad by itself.
        Wi-Fi: same network (Bonjour). If it isn't found, type this iPad's IP in Pero › Connection.
        USB: install "Apple Devices" from the Microsoft Store, plug in, tap Trust.
        Pressure curve, mapping, hover ghost, finger modes, gestures, express keys and Blender Link are set up in the Pero app on the PC.
        """
        let stack = UIStackView(arrangedSubviews: [title, info, help])
        stack.axis = .vertical; stack.spacing = 16
        stack.translatesAutoresizingMaskIntoConstraints = false
        card.contentView.addSubview(stack)
        NSLayoutConstraint.activate([
            card.centerXAnchor.constraint(equalTo: centerXAnchor),
            card.centerYAnchor.constraint(equalTo: centerYAnchor),
            card.widthAnchor.constraint(equalToConstant: 520),
            stack.topAnchor.constraint(equalTo: card.contentView.topAnchor, constant: 24),
            stack.bottomAnchor.constraint(equalTo: card.contentView.bottomAnchor, constant: -24),
            stack.leadingAnchor.constraint(equalTo: card.contentView.leadingAnchor, constant: 24),
            stack.trailingAnchor.constraint(equalTo: card.contentView.trailingAnchor, constant: -24),
        ])
    }

    required init?(coder: NSCoder) { fatalError() }

    func update(status: LinkStatus) {
        var lines: [String] = []
        if status.connected {
            let path = status.path == 1 ? "USB" : status.path == 2 ? "Wi-Fi (UDP)" : "Wi-Fi (TCP)"
            lines.append("Connected to \(status.peer) via \(path)")
            lines.append(String(format: "Network round trip: %.1f ms", status.rttMs))
            lines.append(status.hoverMode == 0 ? "Hover: ghost (mouse cursor untouched)" : status.hoverMode == 1 ? "Hover: real pen (brush outline in apps)" : "Hover: off")
        } else {
            lines.append("Not connected")
        }
        let ips = NetInfo.ipv4Addresses()
        lines.append("iPad IP: \(ips.isEmpty ? "—" : ips.joined(separator: ", ")) · port \(PeroServer.tcpPort)")
        if let e = status.listenerError { lines.append("Error: \(e)") }
        info.text = lines.joined(separator: "\n")
    }

    @objc private func close(_ g: UITapGestureRecognizer) {
        if card.frame.contains(g.location(in: self)) { return }
        onClose?()
    }
}

enum NetInfo {
    static func ipv4Addresses() -> [String] {
        var out: [String] = []
        var ifap: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&ifap) == 0, let first = ifap else { return out }
        defer { freeifaddrs(ifap) }
        for p in sequence(first: first, next: { $0.pointee.ifa_next }) {
            let ifa = p.pointee
            guard let sa = ifa.ifa_addr, sa.pointee.sa_family == UInt8(AF_INET) else { continue }
            let name = String(cString: ifa.ifa_name)
            guard name.hasPrefix("en") || name.hasPrefix("bridge") else { continue }
            var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
            if getnameinfo(sa, socklen_t(sa.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                out.append(String(cString: host))
            }
        }
        return out
    }
}
