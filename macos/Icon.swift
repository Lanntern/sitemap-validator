import AppKit

let output = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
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
        let white = NSColor.white
        let ink = NSColor(calibratedRed: 0.06, green: 0.09, blue: 0.31, alpha: 1)
        let aqua = NSColor(calibratedRed: 0.04, green: 0.88, blue: 0.98, alpha: 1)
        let violet = NSColor(calibratedRed: 0.34, green: 0.13, blue: 0.91, alpha: 1)
        func glass(_ shape: NSBezierPath, _ top: NSColor, _ bottom: NSColor, rim: CGFloat) {
            NSGradient(starting: top, ending: bottom)?.draw(in: shape, angle: -65)
            white.withAlphaComponent(0.65).setStroke()
            shape.lineWidth = rim
            shape.stroke()
        }
        func raised(_ shape: NSBezierPath, blur: CGFloat) {
            NSGraphicsContext.saveGraphicsState()
            let shadow = NSShadow()
            shadow.shadowOffset = NSSize(width: 0, height: -blur * 0.5)
            shadow.shadowBlurRadius = blur
            shadow.shadowColor = ink.withAlphaComponent(0.55)
            shadow.set()
            ink.withAlphaComponent(0.65).setFill()
            shape.fill()
            NSGraphicsContext.restoreGraphicsState()
        }
        let tile = NSBezierPath(roundedRect: NSRect(x: 100, y: 100, width: 824, height: 824), xRadius: 188, yRadius: 188)
        glass(tile, aqua, violet, rim: 5)
        let window = NSBezierPath(roundedRect: NSRect(x: 203, y: 299, width: 618, height: 448), xRadius: 84, yRadius: 84)
        raised(window, blur: 36)
        glass(window, white.withAlphaComponent(0.94), aqua.withAlphaComponent(0.28), rim: 9)
        if pixels >= 32 {
            ink.withAlphaComponent(0.5).setFill()
            for x in [265, 310, 355] {
                NSBezierPath(ovalIn: NSRect(x: CGFloat(x), y: 680, width: 25, height: 25)).fill()
            }
            white.withAlphaComponent(0.72).setFill()
            NSBezierPath(rect: NSRect(x: 207, y: 637, width: 610, height: 7)).fill()
        }
        // A polished handle sits behind the lens, angled toward the lower right.
        let handle = NSBezierPath(roundedRect: NSRect(x: -47, y: -153, width: 94, height: 306), xRadius: 47, yRadius: 47)
        var transform = AffineTransform()
        transform.translate(x: 690, y: 326)
        transform.rotate(byDegrees: 45)
        handle.transform(using: transform)
        raised(handle, blur: 24)
        glass(handle, white, NSColor(calibratedWhite: 0.73, alpha: 1), rim: 6)
        let bezel = NSBezierPath(ovalIn: NSRect(x: 291, y: 307, width: 410, height: 410))
        raised(bezel, blur: 28)
        glass(bezel, white, NSColor(calibratedRed: 0.73, green: 0.88, blue: 1, alpha: 1), rim: 7)
        let lens = NSBezierPath(ovalIn: NSRect(x: 333, y: 349, width: 326, height: 326))
        glass(lens, ink, violet, rim: 5)
        if pixels >= 32 {
            let bars = [(404, 87), (476, 138), (548, 190)]
            for (x, height) in bars {
                let bar = NSBezierPath(roundedRect: NSRect(x: CGFloat(x), y: 432, width: 40, height: CGFloat(height)),
                                       xRadius: 18, yRadius: 18)
                glass(bar, white, aqua, rim: 2)
            }
        }
        NSGraphicsContext.restoreGraphicsState()
        guard let data = bitmap.representation(using: NSBitmapImageRep.FileType.png, properties: [:]) else { exit(1) }
        let suffix = multiplier == 2 ? "@2x" : ""
        try data.write(to: output.appendingPathComponent("icon_\(base)x\(base)\(suffix).png"))
    }
}
