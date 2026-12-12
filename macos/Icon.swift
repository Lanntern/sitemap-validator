import AppKit

let output = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
let color = NSColor(calibratedRed: 0.035, green: 0.065, blue: 0.24, alpha: 1)
let upper = NSColor(calibratedRed: 0.12, green: 0.39, blue: 0.91, alpha: 1)
let white = NSColor(calibratedRed: 0.93, green: 0.97, blue: 1, alpha: 1)
let mint = NSColor(calibratedRed: 0.46, green: 0.91, blue: 0.75, alpha: 1)

for base in [16, 32, 128, 256, 512] {
    for multiplier in [1, 2] {
        let pixels = base * multiplier
        guard let bitmap = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: pixels, pixelsHigh: pixels,
                                            bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                                            colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0),
              let graphics = NSGraphicsContext(bitmapImageRep: bitmap) else { exit(1) }
        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = graphics
        graphics.cgContext.scaleBy(x: CGFloat(pixels) / 1024, y: CGFloat(pixels) / 1024)
        let tile = NSBezierPath(roundedRect: NSRect(x: 100, y: 100, width: 824, height: 824), xRadius: 188, yRadius: 188)
        NSGradient(starting: upper, ending: color)?.draw(in: tile, angle: -70)
        let center = CGPoint(x: 512, y: 512)
        func arc(_ radius: CGFloat, _ start: CGFloat, _ end: CGFloat, _ tint: NSColor) {
            let path = NSBezierPath()
            path.appendArc(withCenter: center, radius: radius, startAngle: start, endAngle: end)
            path.lineWidth = pixels <= 32 ? 80 : 65
            path.lineCapStyle = .round
            tint.setStroke()
            path.stroke()
        }
        arc(277, 0, 360, white.withAlphaComponent(0.18))
        arc(277, 68, 254, white)
        arc(277, 278, 377, mint)
        if pixels >= 64 {
            let gloss = NSBezierPath(roundedRect: NSRect(x: 104, y: 104, width: 816, height: 816),
                                     xRadius: 184, yRadius: 184)
            white.withAlphaComponent(0.25).setStroke()
            gloss.lineWidth = 6
            gloss.stroke()
        }
        func line(_ points: [CGPoint], width: CGFloat, tint: NSColor) {
            guard let first = points.first else { return }
            tint.setStroke()
            let path = NSBezierPath()
            path.move(to: first)
            for point in points.dropFirst() { path.line(to: point) }
            path.lineWidth = width
            path.lineCapStyle = .round
            path.lineJoinStyle = .round
            path.stroke()
        }
        line([CGPoint(x: 382, y: 509), CGPoint(x: 476, y: 411), CGPoint(x: 660, y: 617)],
             width: pixels <= 32 ? 84 : 72, tint: white)
        NSGraphicsContext.restoreGraphicsState()
        guard let data = bitmap.representation(using: NSBitmapImageRep.FileType.png, properties: [:]) else { exit(1) }
        let suffix = multiplier == 2 ? "@2x" : ""
        try data.write(to: output.appendingPathComponent("icon_\(base)x\(base)\(suffix).png"))
    }
}
