/**
 * @file PedalboardCaptureMac.mm
 * @brief macOS-only Cocoa/CoreGraphics helper bridge for PedalboardView snapshots.
 *        Uses transient NSWindow ordering and CGWindowListCreateImage on the Main Thread
 *        to capture third-party VST3/AU plugin UIs cleanly without stealing stage focus.
 */

#include <JuceHeader.h>
#if JUCE_MAC
 #import <Cocoa/Cocoa.h>
 #import <CoreGraphics/CoreGraphics.h>

/// @brief Places a temporary plugin window directly behind the main RigMatrix window during snapshot capture.
void sendMacWindowBehindMain (juce::ComponentPeer* tempPeer, juce::ComponentPeer* mainPeer)
{
    if (tempPeer == nullptr) return;
    NSView* tmpView = (__bridge NSView*) tempPeer->getNativeHandle();
    NSWindow* tmpWin = (tmpView != nil) ? [tmpView window] : nil;
    if (tmpWin == nil) return;

    NSView* mainView = (mainPeer != nullptr) ? (__bridge NSView*) mainPeer->getNativeHandle() : nil;
    NSWindow* mainWin = (mainView != nil) ? [mainView window] : nil;
    if (mainWin != nil) {
        [tmpWin setCollectionBehavior: NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorTransient];
        [tmpWin setLevel: [mainWin level]];
        [tmpWin orderWindow: NSWindowBelow relativeTo: [mainWin windowNumber]];
        [mainWin orderFront: nil];
    }
}

/// @brief Captures a native macOS window image into a juce::Image (ARGB) via CoreGraphics.
juce::Image captureNativeMacWindowSnapshot (juce::ComponentPeer* peer, int w, int h)
{
    if (peer == nullptr || w <= 0 || h <= 0) return {};
    NSView* view = (__bridge NSView*) peer->getNativeHandle();
    if (view == nil || [view window] == nil) return {};

    [[view window] displayIfNeeded];
    CGWindowID winID = (CGWindowID) [[view window] windowNumber];
    CGImageRef cgImg = CGWindowListCreateImage (CGRectNull,
                                                kCGWindowListOptionIncludingWindow,
                                                winID,
                                                kCGWindowImageBoundsIgnoreFraming | kCGWindowImageNominalResolution);
    if (cgImg == nullptr) return {};

    int imgW = (int) CGImageGetWidth (cgImg);
    int imgH = (int) CGImageGetHeight (cgImg);
    juce::Image result (juce::Image::ARGB, imgW, imgH, true);
    juce::Image::BitmapData dest (result, juce::Image::BitmapData::writeOnly);

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate (dest.data, (size_t) imgW, (size_t) imgH, 8, (size_t) dest.lineStride,
                                              cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
    if (ctx != nullptr) {
        CGContextDrawImage (ctx, CGRectMake (0, 0, imgW, imgH), cgImg);
        CGContextRelease (ctx);
    }
    CGColorSpaceRelease (cs);
    CGImageRelease (cgImg);
    return result;
}
#endif
