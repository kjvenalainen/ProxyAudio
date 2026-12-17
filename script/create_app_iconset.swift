import AppKit
import Darwin
import ImageIO
import UniformTypeIdentifiers

guard CommandLine.arguments.count == 3,
      let sourceImage = NSImage(contentsOfFile: CommandLine.arguments[1]),
      let sourceCGImage = sourceImage.cgImage(forProposedRect: nil, context: nil, hints: nil) else {
    fputs("Usage: create_app_iconset.swift source.png destination.iconset\n", stderr)
    exit(1)
}

let outputDirectory = URL(fileURLWithPath: CommandLine.arguments[2], isDirectory: true)
let sizes: [(Int, String)] = [
    (16, "icon_16x16.png"),
    (32, "icon_16x16@2x.png"),
    (32, "icon_32x32.png"),
    (64, "icon_32x32@2x.png"),
    (128, "icon_128x128.png"),
    (256, "icon_128x128@2x.png"),
    (256, "icon_256x256.png"),
    (512, "icon_256x256@2x.png"),
    (512, "icon_512x512.png"),
    (1024, "icon_512x512@2x.png")
]

let colorSpace = CGColorSpace(name: CGColorSpace.sRGB)!
let sourceBounds = CGRect(x: 0, y: 0, width: sourceCGImage.width, height: sourceCGImage.height)
guard let maskedSourceContext = CGContext(
    data: nil,
    width: sourceCGImage.width,
    height: sourceCGImage.height,
    bitsPerComponent: 8,
    bytesPerRow: sourceCGImage.width * 4,
    space: colorSpace,
    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
) else {
    fatalError("Could not create rounded icon source")
}
maskedSourceContext.setShouldAntialias(true)
let cornerRadius = CGFloat(min(sourceCGImage.width, sourceCGImage.height)) * 0.22
let iconMask = CGPath(
    roundedRect: sourceBounds,
    cornerWidth: cornerRadius,
    cornerHeight: cornerRadius,
    transform: nil
)
maskedSourceContext.addPath(iconMask)
maskedSourceContext.clip()
maskedSourceContext.draw(sourceCGImage, in: sourceBounds)
guard let maskedSourceImage = maskedSourceContext.makeImage() else {
    fatalError("Could not render rounded icon source")
}

for (size, filename) in sizes {
    guard let context = CGContext(
        data: nil,
        width: size,
        height: size,
        bitsPerComponent: 8,
        bytesPerRow: size * 4,
        space: colorSpace,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    ) else {
        fatalError("Could not create bitmap for \(size)x\(size) icon")
    }
    context.interpolationQuality = .high
    context.draw(maskedSourceImage, in: CGRect(x: 0, y: 0, width: size, height: size))

    let outputURL = outputDirectory.appendingPathComponent(filename)
    guard let image = context.makeImage(),
          let destination = CGImageDestinationCreateWithURL(
            outputURL as CFURL,
            UTType.png.identifier as CFString,
            1,
            nil
          ) else {
        fatalError("Could not write \(outputURL.path)")
    }
    CGImageDestinationAddImage(destination, image, nil)
    guard CGImageDestinationFinalize(destination) else {
        fatalError("Could not finish \(outputURL.path)")
    }
}
