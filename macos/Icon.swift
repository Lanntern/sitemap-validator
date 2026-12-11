import AppKit

let output = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
let color = NSColor(calibratedRed: 0.12, green: 0.19, blue: 0.32, alpha: 1)
let upper = NSColor(calibratedRed: 0.21, green: 0.38, blue: 0.57, alpha: 1)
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
        white.setStroke()
        let outline = NSBezierPath(roundedRect: NSRect(x: 307, y: 230, width: 410, height: 552), xRadius: 68, yRadius: 68)
        outline.lineWidth = 37
        outline.stroke()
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
        line([CGPoint(x: 409, y: 644), CGPoint(x: 613, y: 644)], width: 31, tint: white)
        line([CGPoint(x: 409, y: 545), CGPoint(x: 554, y: 545)], width: 31, tint: white)
        line([CGPoint(x: 414, y: 390), CGPoint(x: 483, y: 325), CGPoint(x: 610, y: 455)], width: 46, tint: mint)
        NSGraphicsContext.restoreGraphicsState()
        guard let data = bitmap.representation(using: NSBitmapImageRep.FileType.png, properties: [:]) else { exit(1) }
        let suffix = multiplier == 2 ? "@2x" : ""
        try data.write(to: output.appendingPathComponent("icon_\(base)x\(base)\(suffix).png"))
    }
}
