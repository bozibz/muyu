// MuyuIsland - a macOS "Dynamic Island" style floating pill for the muyu tablet.
// Pure AppKit, no storyboard, no external dependencies.
// Collapsed: small black pill at the top centre of the screen (clock + activity dot + battery).
// Hover / click: morphs into a live status card (clock, date, battery, memory, CPU, uptime).

import Cocoa
import IOKit.ps

// MARK: - Metrics

struct IslandMetrics {
    var batteryPercent: Int? = nil
    var charging: Bool = false
    var memoryFraction: Double = 0.0
    var cpuFraction: Double = 0.0
    var uptime: TimeInterval = 0.0
}

final class MetricsSampler {
    private var prevTotals: [UInt64] = []
    private var prevIdles: [UInt64] = []

    func sample() -> IslandMetrics {
        var m = IslandMetrics()
        let bat = sampleBattery()
        m.batteryPercent = bat.0
        m.charging = bat.1
        m.memoryFraction = sampleMemory()
        m.cpuFraction = sampleCPU()
        m.uptime = ProcessInfo.processInfo.systemUptime
        return m
    }

    private func sampleBattery() -> (Int?, Bool) {
        guard let blob = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
              let list = IOPSCopyPowerSourcesList(blob)?.takeRetainedValue() as? [CFTypeRef] else {
            return (nil, false)
        }
        for src in list {
            guard let raw = IOPSGetPowerSourceDescription(blob, src) else { continue }
            guard let d = raw.takeUnretainedValue() as? [String: Any] else { continue }
            let cur = d[kIOPSCurrentCapacityKey as String] as? Int
            let maxCap = d[kIOPSMaxCapacityKey as String] as? Int
            if let c = cur, let mx = maxCap, mx > 0 {
                let charging = (d[kIOPSIsChargingKey as String] as? Bool) ?? false
                let pct = Int((Double(c) / Double(mx) * 100.0).rounded())
                return (min(100, max(0, pct)), charging)
            }
        }
        return (nil, false)
    }

    private func sampleMemory() -> Double {
        var stats = vm_statistics64()
        var count = mach_msg_type_number_t(MemoryLayout<vm_statistics64_data_t>.size / MemoryLayout<integer_t>.size)
        let kr = withUnsafeMutablePointer(to: &stats) { ptr -> kern_return_t in
            ptr.withMemoryRebound(to: integer_t.self, capacity: Int(count)) { intPtr in
                host_statistics64(mach_host_self(), HOST_VM_INFO64, intPtr, &count)
            }
        }
        guard kr == KERN_SUCCESS else { return 0.0 }
        let page = Double(vm_kernel_page_size)
        let total = Double(ProcessInfo.processInfo.physicalMemory)
        guard total > 0 else { return 0.0 }
        let free = Double(stats.free_count) * page
        let speculative = Double(stats.speculative_count) * page
        let used = max(0.0, total - free - speculative)
        return min(1.0, max(0.0, used / total))
    }

    private func sampleCPU() -> Double {
        var cpuCount: natural_t = 0
        var info: processor_info_array_t?
        var infoCount: mach_msg_type_number_t = 0
        let kr = host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &cpuCount, &info, &infoCount)
        guard kr == KERN_SUCCESS, let infoPtr = info else { return 0.0 }
        let n = Int(cpuCount)
        let stride = Int(CPU_STATE_MAX)
        defer {
            let size = vm_size_t(Int(infoCount) * MemoryLayout<integer_t>.stride)
            vm_deallocate(mach_task_self_, vm_address_t(UInt(bitPattern: UnsafeRawPointer(infoPtr))), size)
        }
        var totals = [UInt64](repeating: 0, count: n)
        var idles = [UInt64](repeating: 0, count: n)
        for i in 0..<n {
            let base = i * stride
            let user = UInt64(infoPtr[base + Int(CPU_STATE_USER)])
            let sys = UInt64(infoPtr[base + Int(CPU_STATE_SYSTEM)])
            let nice = UInt64(infoPtr[base + Int(CPU_STATE_NICE)])
            let idle = UInt64(infoPtr[base + Int(CPU_STATE_IDLE)])
            totals[i] = user + sys + nice + idle
            idles[i] = idle
        }
        defer {
            prevTotals = totals
            prevIdles = idles
        }
        guard prevTotals.count == n else { return 0.0 }
        var dTotal: UInt64 = 0
        var dIdle: UInt64 = 0
        for i in 0..<n {
            if totals[i] > prevTotals[i] { dTotal &+= totals[i] - prevTotals[i] }
            if idles[i] > prevIdles[i] { dIdle &+= idles[i] - prevIdles[i] }
        }
        guard dTotal > 0 else { return 0.0 }
        let busy = Double(dTotal - min(dTotal, dIdle)) / Double(dTotal)
        return min(1.0, max(0.0, busy))
    }
}

// MARK: - Palette

private let kPillFill = NSColor(calibratedRed: 0.035, green: 0.035, blue: 0.045, alpha: 0.985)
private let kPillStroke = NSColor(calibratedWhite: 1.0, alpha: 0.09)
private let kTrack = NSColor(calibratedWhite: 1.0, alpha: 0.13)
private let kTextPrimary = NSColor(calibratedWhite: 1.0, alpha: 0.95)
private let kTextSecondary = NSColor(calibratedWhite: 1.0, alpha: 0.60)
private let kTextTertiary = NSColor(calibratedWhite: 1.0, alpha: 0.40)
private let kAccentBlue = NSColor(calibratedRed: 0.15, green: 0.55, blue: 1.0, alpha: 1.0)
private let kAccentGreen = NSColor(calibratedRed: 0.20, green: 0.85, blue: 0.45, alpha: 1.0)
private let kAccentOrange = NSColor(calibratedRed: 1.0, green: 0.62, blue: 0.22, alpha: 1.0)
private let kAccentPurple = NSColor(calibratedRed: 0.62, green: 0.45, blue: 1.0, alpha: 1.0)
private let kAccentRed = NSColor(calibratedRed: 1.0, green: 0.32, blue: 0.30, alpha: 1.0)

// MARK: - View

final class IslandView: NSView {
    var metrics = IslandMetrics()
    var progress: CGFloat = 0.0            // 0 = collapsed, 1 = expanded
    var pinned = false
    var hovered = false
    var fastPulse = false

    var onClick: (() -> Void)?
    var onRightClick: ((NSEvent) -> Void)?

    override var isFlipped: Bool { true }
    override var acceptsFirstResponder: Bool { false }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        for area in trackingAreas { removeTrackingArea(area) }
        let opts: NSTrackingArea.Options = [.mouseEnteredAndExited, .activeAlways, .inVisibleRect]
        addTrackingArea(NSTrackingArea(rect: bounds, options: opts, owner: self, userInfo: nil))
    }

    override func mouseEntered(with event: NSEvent) {
        hovered = true
        needsDisplay = true
    }

    override func mouseExited(with event: NSEvent) {
        hovered = false
        needsDisplay = true
    }

    override func mouseDown(with event: NSEvent) {
        onClick?()
    }

    override func rightMouseDown(with event: NSEvent) {
        onRightClick?(event)
    }

    // MARK: text helpers

    private func draw(_ text: String, at point: CGPoint, font: NSFont, color: NSColor, alignRight: Bool = false) {
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color]
        let ns = text as NSString
        let size = ns.size(withAttributes: attrs)
        var p = point
        if alignRight { p.x -= size.width }
        ns.draw(at: p, withAttributes: attrs)
    }

    private func drawCentered(_ text: String, centerX: CGFloat, top: CGFloat, font: NSFont, color: NSColor) {
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color]
        let ns = text as NSString
        let size = ns.size(withAttributes: attrs)
        ns.draw(at: CGPoint(x: centerX - size.width / 2.0, y: top), withAttributes: attrs)
    }

    private func rounded(_ rect: CGRect, radius: CGFloat, fill: NSColor) {
        fill.setFill()
        NSBezierPath(roundedRect: rect, xRadius: radius, yRadius: radius).fill()
    }

    private func drawBar(x: CGFloat, y: CGFloat, width: CGFloat, height: CGFloat, fraction: Double, color: NSColor) {
        let rr = height / 2.0
        rounded(CGRect(x: x, y: y, width: width, height: height), radius: rr, fill: kTrack)
        let f = CGFloat(min(1.0, max(0.0, fraction)))
        if f > 0.001 {
            let w = max(height, width * f)
            rounded(CGRect(x: x, y: y, width: min(width, w), height: height), radius: rr, fill: color)
        }
    }

    private func uptimeString(_ t: TimeInterval) -> String {
        let total = Int(t)
        let h = total / 3600
        let m = (total % 3600) / 60
        if h > 0 { return String(format: "%d:%02d", h, m) }
        return String(format: "%d 分钟", m)
    }

    // MARK: drawing

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.clear(bounds)
        ctx.setShouldAntialias(true)

        let t = min(1.0, max(0.0, progress))
        let eased = CGFloat(1.0 - pow(Double(1.0 - t), 3.0))   // ease-out cubic
        let w = bounds.width
        let h = bounds.height

        let collapsedRadius: CGFloat = 17.0
        let expandedRadius: CGFloat = 30.0
        let radius = collapsedRadius + (expandedRadius - collapsedRadius) * eased
        let pillRect = bounds.insetBy(dx: 0.5, dy: 0.5)
        let pillPath = CGPath(roundedRect: pillRect, cornerWidth: radius, cornerHeight: radius, transform: nil)
        ctx.setFillColor(kPillFill.cgColor)
        ctx.addPath(pillPath)
        ctx.fillPath()
        ctx.setStrokeColor(kPillStroke.cgColor)
        ctx.setLineWidth(1.0)
        ctx.addPath(pillPath)
        ctx.strokePath()

        let date = Date()
        let fmt = DateFormatter()
        fmt.locale = Locale(identifier: "zh_CN")

        // ---- collapsed content ----
        let collapseAlpha = max(0.0, 1.0 - eased * 1.8)
        if collapseAlpha > 0.01 {
            NSGraphicsContext.current?.saveGraphicsState()
            let dotColor: NSColor
            if metrics.charging { dotColor = kAccentGreen }
            else if let b = metrics.batteryPercent, b <= 20 { dotColor = kAccentRed }
            else { dotColor = kAccentBlue }
            let dotR: CGFloat = fastPulse ? 4.6 : 3.6
            dotColor.withAlphaComponent(collapseAlpha).setFill()
            let dotRect = CGRect(x: 19 - dotR, y: 17 - dotR, width: dotR * 2, height: dotR * 2)
            NSBezierPath(ovalIn: dotRect).fill()

            fmt.dateFormat = "HH:mm"
            let timeFont = NSFont.monospacedDigitSystemFont(ofSize: 13.5, weight: .semibold)
            drawCentered(fmt.string(from: date), centerX: w / 2.0, top: 8.5, font: timeFont,
                         color: kTextPrimary.withAlphaComponent(collapseAlpha))

            if let b = metrics.batteryPercent {
                let txt = "\(b)%"
                let bf = NSFont.monospacedDigitSystemFont(ofSize: 11, weight: .medium)
                let color = (metrics.charging ? kAccentGreen : (b <= 20 ? kAccentRed : kTextSecondary))
                let attrs: [NSAttributedString.Key: Any] = [.font: bf, .foregroundColor: color.withAlphaComponent(collapseAlpha)]
                let size = (txt as NSString).size(withAttributes: attrs)
                (txt as NSString).draw(at: CGPoint(x: w - 16 - size.width, y: 9.5), withAttributes: attrs)
            }
            NSGraphicsContext.current?.restoreGraphicsState()
        }

        // ---- expanded content ----
        if eased > 0.02 {
            NSGraphicsContext.current?.saveGraphicsState()
            let a = eased

            fmt.dateFormat = "HH:mm:ss"
            let clockFont = NSFont.monospacedDigitSystemFont(ofSize: 31, weight: .bold)
            draw(fmt.string(from: date), at: CGPoint(x: 26, y: 16), font: clockFont, color: kTextPrimary.withAlphaComponent(a))

            let wd = Calendar(identifier: .gregorian).component(.weekday, from: date)
            let names = ["周日", "周一", "周二", "周三", "周四", "周五", "周六"]
            fmt.dateFormat = "M月d日"
            let dateText = "\(fmt.string(from: date)) \(names[max(0, min(6, wd - 1))])"
            draw(dateText, at: CGPoint(x: 27, y: 58), font: NSFont.systemFont(ofSize: 13, weight: .medium),
                 color: kTextSecondary.withAlphaComponent(a))

            // right column status
            if let b = metrics.batteryPercent {
                let status = metrics.charging ? "充电中  \(b)%" : "电量  \(b)%"
                let sc: NSColor = metrics.charging ? kAccentGreen : (b <= 20 ? kAccentRed : kTextSecondary)
                draw(status, at: CGPoint(x: w - 26, y: 22), font: NSFont.systemFont(ofSize: 13.5, weight: .semibold),
                     color: sc.withAlphaComponent(a), alignRight: true)
            } else {
                draw("已接通电源", at: CGPoint(x: w - 26, y: 22), font: NSFont.systemFont(ofSize: 13.5, weight: .semibold),
                     color: kTextSecondary.withAlphaComponent(a), alignRight: true)
            }
            draw("已运行 \(uptimeString(metrics.uptime))", at: CGPoint(x: w - 26, y: 45),
                 font: NSFont.monospacedDigitSystemFont(ofSize: 11.5, weight: .regular),
                 color: kTextTertiary.withAlphaComponent(a), alignRight: true)

            // bars
            let labelFont = NSFont.systemFont(ofSize: 11.5, weight: .medium)
            let valueFont = NSFont.monospacedDigitSystemFont(ofSize: 11.5, weight: .medium)
            let barX: CGFloat = 66
            let barRight: CGFloat = w - 96
            let barW = barRight - barX
            let rows: [(String, Double, NSColor, String?)] = [
                ("电量", (metrics.batteryPercent.map { Double($0) / 100.0 }) ?? 0.0, metrics.charging ? kAccentGreen : kAccentBlue,
                 metrics.batteryPercent.map { "\($0)%" }),
                ("内存", metrics.memoryFraction, kAccentPurple, "\(Int((metrics.memoryFraction * 100).rounded()))%"),
                ("CPU", metrics.cpuFraction, metrics.cpuFraction > 0.85 ? kAccentRed : kAccentOrange,
                 "\(Int((metrics.cpuFraction * 100).rounded()))%"),
            ]
            var rowY: CGFloat = 96
            for (label, frac, color, value) in rows {
                draw(label, at: CGPoint(x: 27, y: rowY - 5), font: labelFont, color: kTextSecondary.withAlphaComponent(a))
                drawBar(x: barX, y: rowY, width: barW, height: 7, fraction: frac, color: color.withAlphaComponent(a))
                if let v = value {
                    draw(v, at: CGPoint(x: w - 24, y: rowY - 6), font: valueFont,
                         color: kTextPrimary.withAlphaComponent(a * 0.85), alignRight: true)
                }
                rowY += 22
            }
            NSGraphicsContext.current?.restoreGraphicsState()
        }
    }
}

// MARK: - Panel

final class IslandPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

// MARK: - App

final class AppDelegate: NSObject, NSApplicationDelegate {
    private var panel: IslandPanel!
    private var view: IslandView!
    private let sampler = MetricsSampler()
    private var refreshTimer: Timer?
    private var animTimer: Timer?
    private var targetProgress: CGFloat = 0.0
    private var pulseToggle = false

    static let collapsedSize = CGSize(width: 200, height: 34)
    static let expandedSize = CGSize(width: 420, height: 164)
    static let topInset: CGFloat = 6.0
    static let expandDuration: CFTimeInterval = 0.30

    func applicationDidFinishLaunching(_ notification: Notification) {
        let initial = CGRect(origin: .zero, size: AppDelegate.collapsedSize)
        panel = IslandPanel(contentRect: initial, styleMask: [.borderless, .nonactivatingPanel],
                            backing: .buffered, defer: false)
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.hasShadow = true
        panel.level = .statusBar
        panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]
        panel.hidesOnDeactivate = false
        panel.isReleasedWhenClosed = false
        panel.isMovable = false
        panel.ignoresMouseEvents = false
        panel.becomesKeyOnlyIfNeeded = true
        panel.animationBehavior = .none
        panel.isFloatingPanel = true

        view = IslandView(frame: CGRect(origin: .zero, size: AppDelegate.collapsedSize))
        view.autoresizingMask = [.width, .height]
        panel.contentView = view

        view.onClick = { [weak self] in
            guard let self = self else { return }
            self.view.pinned.toggle()
            self.updateTarget()
        }
        view.onRightClick = { [weak self] event in
            self?.showMenu(event)
        }

        reposition(animated: false)
        panel.orderFrontRegardless()

        // initial metrics + refresh once a second
        view.metrics = sampler.sample()
        refreshTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            self.view.metrics = self.sampler.sample()
            self.pulseToggle.toggle()
            self.view.fastPulse = self.pulseToggle
            self.view.needsDisplay = true
        }
        RunLoop.main.add(refreshTimer!, forMode: .common)

        // animation driver (60 Hz, only alive while animating)
        animTimer = Timer.scheduledTimer(withTimeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in
            self?.tickAnimation()
        }
        RunLoop.main.add(animTimer!, forMode: .common)

        NotificationCenter.default.addObserver(self, selector: #selector(screensChanged),
                                               name: NSApplication.didChangeScreenParametersNotification, object: nil)
    }

    @objc private func screensChanged() {
        reposition(animated: false)
    }

    private func showMenu(_ event: NSEvent) {
        let menu = NSMenu()
        let pinItem = NSMenuItem(title: view.pinned ? "取消固定" : "固定展开", action: #selector(menuTogglePin), keyEquivalent: "")
        pinItem.target = self
        menu.addItem(pinItem)
        menu.addItem(.separator())
        let quitItem = NSMenuItem(title: "退出 Muyu 灵动岛", action: #selector(menuQuit), keyEquivalent: "")
        quitItem.target = self
        menu.addItem(quitItem)
        NSMenu.popUpContextMenu(menu, with: event, for: view)
    }

    @objc private func menuTogglePin() {
        view.pinned.toggle()
        updateTarget()
    }

    @objc private func menuQuit() {
        NSApp.terminate(nil)
    }

    private func updateTarget() {
        let expanded = view.pinned || view.hovered
        targetProgress = expanded ? 1.0 : 0.0
        if expanded { panel.orderFrontRegardless() }
    }

    private func currentSize(_ p: CGFloat) -> CGSize {
        let a = AppDelegate.collapsedSize, b = AppDelegate.expandedSize
        let e = CGFloat(1.0 - pow(Double(1.0 - p), 3.0))
        return CGSize(width: a.width + (b.width - a.width) * e, height: a.height + (b.height - a.height) * e)
    }

    private func reposition(animated: Bool) {
        let screen = NSScreen.main ?? NSScreen.screens.first
        guard let s = screen else { return }
        let size = currentSize(view.progress)
        let f = s.frame
        let origin = CGPoint(x: f.midX - size.width / 2.0,
                             y: f.maxY - size.height - AppDelegate.topInset)
        panel.setFrame(CGRect(origin: origin, size: size), display: true)
    }

    private func tickAnimation() {
        let hoverState = view.hovered
        let want: CGFloat = (view.pinned || hoverState) ? 1.0 : 0.0
        if targetProgress != want { targetProgress = want }
        let p = view.progress
        if abs(targetProgress - p) < 0.0005 {
            if p != targetProgress {
                view.progress = targetProgress
                reposition(animated: false)
                view.needsDisplay = true
            }
            return
        }
        let dt = 1.0 / 60.0
        let step = CGFloat(dt / AppDelegate.expandDuration)
        var np = p
        if targetProgress > p { np = min(targetProgress, p + step) } else { np = max(targetProgress, p - step) }
        view.progress = np
        reposition(animated: false)
        view.needsDisplay = true
    }
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.accessory)
app.run()
