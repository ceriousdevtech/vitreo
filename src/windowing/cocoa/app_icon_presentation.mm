// SPDX-License-Identifier: LGPL-2.1-only

#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>

#include "windowing/cocoa/app_icon_presentation.hpp"

#include <algorithm>

namespace vitreo::windowing {

AppIconPresentationGeometry app_icon_presentation_geometry(
    double width, double height) noexcept {
    if (width <= 0.0 || height <= 0.0) return {};

    const double edge = std::min(width, height);
    const double plate_size = edge * (824.0 / 1024.0);
    const double artwork_size = edge * 0.68;
    return {
        .plate_x = (width - plate_size) * 0.5,
        .plate_y = (height - plate_size) * 0.5,
        .plate_size = plate_size,
        .corner_radius = plate_size * 0.225,
        .artwork_x = (width - artwork_size) * 0.5,
        .artwork_y = (height - artwork_size) * 0.5,
        .artwork_size = artwork_size,
    };
}

namespace {

constexpr CGFloat kRenderedIconSize = 1024.0;

NSRect aspect_fit_rect(NSSize source_size, NSRect bounds) {
    if (source_size.width <= 0.0 || source_size.height <= 0.0) return bounds;

    const CGFloat scale =
        std::min(NSWidth(bounds) / source_size.width,
                 NSHeight(bounds) / source_size.height);
    const NSSize fitted =
        NSMakeSize(source_size.width * scale, source_size.height * scale);
    return NSMakeRect(
        NSMidX(bounds) - fitted.width * 0.5,
        NSMidY(bounds) - fitted.height * 0.5,
        fitted.width,
        fitted.height);
}

} // namespace

NSImage* create_macos_presented_app_icon(NSImage* source_icon) {
    if (!source_icon || ![source_icon isValid]) return nil;

    const NSInteger pixel_size = static_cast<NSInteger>(kRenderedIconSize);
    NSBitmapImageRep* representation = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:nil
                      pixelsWide:pixel_size
                      pixelsHigh:pixel_size
                   bitsPerSample:8
                 samplesPerPixel:4
                        hasAlpha:YES
                        isPlanar:NO
                  colorSpaceName:NSCalibratedRGBColorSpace
                     bytesPerRow:0
                    bitsPerPixel:0];
    if (!representation) return nil;

    const NSSize output_size = NSMakeSize(kRenderedIconSize, kRenderedIconSize);
    [representation setSize:output_size];
    NSGraphicsContext* bitmap_context =
        [NSGraphicsContext graphicsContextWithBitmapImageRep:representation];
    if (!bitmap_context) {
        [representation release];
        return nil;
    }

    const AppIconPresentationGeometry geometry =
        app_icon_presentation_geometry(output_size.width, output_size.height);
    const NSRect plate_rect = NSMakeRect(
        geometry.plate_x, geometry.plate_y,
        geometry.plate_size, geometry.plate_size);
    const NSRect artwork_bounds = NSMakeRect(
        geometry.artwork_x, geometry.artwork_y,
        geometry.artwork_size, geometry.artwork_size);
    NSBezierPath* plate =
        [NSBezierPath bezierPathWithRoundedRect:plate_rect
                                       xRadius:geometry.corner_radius
                                       yRadius:geometry.corner_radius];

    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:bitmap_context];
    [[NSColor clearColor] setFill];
    NSRectFill(NSMakeRect(0.0, 0.0, output_size.width, output_size.height));

    [NSGraphicsContext saveGraphicsState];
    NSShadow* shadow = [[[NSShadow alloc] init] autorelease];
    [shadow setShadowColor:[NSColor colorWithWhite:0.0 alpha:0.32]];
    [shadow setShadowBlurRadius:kRenderedIconSize * 0.035];
    [shadow setShadowOffset:NSMakeSize(0.0, -kRenderedIconSize * 0.012)];
    [shadow set];
    NSGradient* plate_gradient = [[[NSGradient alloc]
        initWithStartingColor:[NSColor colorWithSRGBRed:0.89
                                                 green:0.89
                                                  blue:0.89
                                                 alpha:1.0]
                  endingColor:[NSColor colorWithSRGBRed:0.77
                                                 green:0.77
                                                  blue:0.77
                                                 alpha:1.0]] autorelease];
    [plate_gradient drawInBezierPath:plate angle:-90.0];
    [NSGraphicsContext restoreGraphicsState];

    [[NSColor colorWithWhite:0.0 alpha:0.12] setStroke];
    [plate setLineWidth:kRenderedIconSize * 0.006];
    [plate stroke];

    const NSRect artwork_rect =
        aspect_fit_rect([source_icon size], artwork_bounds);
    [source_icon drawInRect:artwork_rect
                   fromRect:NSZeroRect
                  operation:NSCompositingOperationSourceOver
                   fraction:1.0
             respectFlipped:YES
                      hints:@{NSImageHintInterpolation:
                                  @(NSImageInterpolationHigh)}];

    [bitmap_context flushGraphics];
    [NSGraphicsContext restoreGraphicsState];

    NSImage* result = [[[NSImage alloc] initWithSize:output_size] autorelease];
    [result addRepresentation:representation];
    [representation release];
    return result;
}

bool system_plates_app_icons() noexcept {
    if (@available(macOS 26.0, *)) return true;
    return false;
}

namespace {

/// @p image drawn at @p pixels square, as a PNG file; nil on failure.
NSData* scaled_png(CGImageRef image, size_t pixels) {
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(
        nullptr, pixels, pixels, 8, 0, srgb,
        static_cast<uint32_t>(kCGImageAlphaPremultipliedLast));
    CGColorSpaceRelease(srgb);
    if (!context) return nil;
    CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
    CGContextDrawImage(context, CGRectMake(0, 0, pixels, pixels), image);
    CGImageRef scaled = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    if (!scaled) return nil;
    NSMutableData* data = [NSMutableData data];
    CGImageDestinationRef destination = CGImageDestinationCreateWithData(
        static_cast<CFMutableDataRef>(data), CFSTR("public.png"), 1, nullptr);
    bool written = false;
    if (destination) {
        CGImageDestinationAddImage(destination, scaled, nullptr);
        written = CGImageDestinationFinalize(destination);
        CFRelease(destination);
    }
    CGImageRelease(scaled);
    return written ? data : nil;
}

void append_icns_header(std::vector<u8>& out, const char* type, size_t length) {
    out.insert(out.end(), type, type + 4);
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<u8>(length >> shift));
}

} // namespace

std::vector<u8> macos_presented_icon_file(std::span<const u8> ico) {
    if (ico.empty()) return {};
    std::vector<u8> file;
    @autoreleasepool {
        NSImage* source = [[[NSImage alloc]
            initWithData:[NSData dataWithBytes:ico.data() length:ico.size()]] autorelease];
        NSImage* plated = create_macos_presented_app_icon(source);
        if (!plated) return {};
        CGImageRef full = [static_cast<NSBitmapImageRep*>([[plated representations] firstObject])
            CGImage];
        if (!full) return {};

        // An ICNS file is a list of elements: type, length with this header,
        // picture. ImageIO's own writer drops the 1024 pixel picture, which
        // exists only as 512 points at double resolution.
        struct Element { const char* type; size_t pixels; };
        constexpr Element kElements[] = {
            {"icp4", 16},  {"ic11", 32},  {"icp5", 32},  {"ic12", 64},  {"ic07", 128},
            {"ic13", 256}, {"ic08", 256}, {"ic14", 512}, {"ic09", 512}, {"ic10", 1024}};
        constexpr size_t kHeaderBytes = 8;
        std::vector<u8> elements;
        for (const Element& element : kElements) {
            NSData* png = scaled_png(full, element.pixels);
            if (!png) return {};
            append_icns_header(elements, element.type, kHeaderBytes + [png length]);
            const auto* bytes = static_cast<const u8*>([png bytes]);
            elements.insert(elements.end(), bytes, bytes + [png length]);
        }
        append_icns_header(file, "icns", kHeaderBytes + elements.size());
        file.insert(file.end(), elements.begin(), elements.end());
    }
    return file;
}

} // namespace vitreo::windowing
