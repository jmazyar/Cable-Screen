#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <dispatch/dispatch.h>

#include "desktop.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
std::vector<CGDirectDisplayID> active_displays()
{
    uint32_t count = 0;
    if (CGGetActiveDisplayList(0, nullptr, &count) != kCGErrorSuccess)
        return {};
    std::vector<CGDirectDisplayID> ids(count);
    if (CGGetActiveDisplayList(count, ids.data(), &count) != kCGErrorSuccess)
        return {};
    ids.resize(count);
    return ids;
}

std::vector<MonitorInfo> monitor_info(const std::vector<CGDirectDisplayID> &ids)
{
    std::vector<MonitorInfo> monitors;
    for (auto id : ids) {
        auto bounds = CGDisplayBounds(id);
        int index = int(monitors.size()) + 1;
        monitors.push_back({index, "Display " + std::to_string(index), int(bounds.origin.x), int(bounds.origin.y),
            int(CGDisplayPixelsWide(id)), int(CGDisplayPixelsHigh(id)), bool(CGDisplayIsMain(id))});
    }
    return monitors;
}
}

@interface CableCapture : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    VideoFrame frame;
    CaptureError error;
    SCStream *stream;
    BOOL stopped;
}
- (void)fail:(NSString *)message;
- (void)stop;
@end

@implementation CableCapture
- (void)fail:(NSString *)message {
    @synchronized (self) {
        if (!stopped)
            error(message.UTF8String);
    }
}

- (void)stop {
    SCStream *active;
    @synchronized (self) {
        stopped = YES;
        active = stream;
        stream = nil;
    }
    [active stopCaptureWithCompletionHandler:^(NSError *detail) {}];
}

- (void)stream:(SCStream *)sender didStopWithError:(NSError *)detail {
    [self fail:detail.localizedDescription];
}

- (void)stream:(SCStream *)sender didOutputSampleBuffer:(CMSampleBufferRef)sample
        ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample))
        return;
    auto buffer = CMSampleBufferGetImageBuffer(sample);
    if (!buffer || CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_32BGRA
        || CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return;
    @synchronized (self) {
        if (!stopped) {
            int width = int(CVPixelBufferGetWidth(buffer));
            int height = int(CVPixelBufferGetHeight(buffer));
            auto *image = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width, height);
            auto *source = static_cast<const guchar *>(CVPixelBufferGetBaseAddress(buffer));
            auto *target = gdk_pixbuf_get_pixels(image);
            for (int y = 0; y < height; ++y) {
                auto *in = source + y * CVPixelBufferGetBytesPerRow(buffer);
                auto *out = target + y * gdk_pixbuf_get_rowstride(image);
                for (int x = 0; x < width; ++x, in += 4, out += 3) {
                    out[0] = in[2];
                    out[1] = in[1];
                    out[2] = in[0];
                }
            }
            frame(image);
            g_object_unref(image);
        }
    }
    CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
}
@end

namespace {
class MacDesktop final : public Desktop {
public:
    ~MacDesktop() override { [capture_ stop]; }

    void start(const Options &options, VideoFrame frame, AudioFrame, CaptureError error, CaptureError) override
    {
        if (!CGPreflightScreenCaptureAccess() && !CGRequestScreenCaptureAccess())
            throw std::runtime_error("Allow CableScreen under Privacy & Security → Screen & System Audio Recording, then reopen the app.");
        const auto ids = active_displays();
        auto display = choose_display(options, monitor_info(ids));
        auto target = ids.at(display.index - 1);
        auto settings = options;

        capture_ = [CableCapture new];
        capture_->frame = std::move(frame);
        capture_->error = std::move(error);
        CableCapture *capture = capture_;
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
            completionHandler:^(SCShareableContent *content, NSError *detail) {
                if (detail) {
                    [capture fail:detail.localizedDescription];
                    return;
                }
                SCDisplay *selected = nil;
                for (SCDisplay *screen in content.displays) {
                    if (screen.displayID == target) {
                        selected = screen;
                        break;
                    }
                }
                if (!selected) {
                    [capture fail:@"The selected macOS display is no longer available."];
                    return;
                }
                auto *filter = [[SCContentFilter alloc] initWithDisplay:selected excludingWindows:@[]];
                auto *configuration = [SCStreamConfiguration new];
                auto scale = std::min({1.0, double(settings.width) / display.width,
                                            double(settings.height) / display.height});
                configuration.width = std::max(1, int(display.width * scale));
                configuration.height = std::max(1, int(display.height * scale));
                configuration.pixelFormat = kCVPixelFormatType_32BGRA;
                configuration.minimumFrameInterval = CMTimeMake(1, settings.fps);
                configuration.queueDepth = 3;
                configuration.showsCursor = NO;
                @synchronized (capture) {
                    if (capture->stopped)
                        return;
                    capture->stream = [[SCStream alloc] initWithFilter:filter configuration:configuration delegate:capture];
                    auto queue = dispatch_queue_create("com.cablescreen.frames", DISPATCH_QUEUE_SERIAL);
                    NSError *output_error = nil;
                    if (![capture->stream addStreamOutput:capture type:SCStreamOutputTypeScreen
                        sampleHandlerQueue:queue error:&output_error]) {
                        [capture fail:output_error.localizedDescription];
                        return;
                    }
                    [capture->stream startCaptureWithCompletionHandler:^(NSError *start_error) {
                        if (start_error)
                            [capture fail:start_error.localizedDescription];
                    }];
                }
            }];
    }

private:
    CableCapture *capture_ = nil;
};
}

std::vector<MonitorInfo> displays() { return monitor_info(active_displays()); }
std::unique_ptr<Desktop> make_desktop() { return std::make_unique<MacDesktop>(); }

void initialize_desktop()
{
    @autoreleasepool {
        auto *resources = [[NSBundle mainBundle] resourcePath];
        auto *schemas = [resources stringByAppendingPathComponent:@"share/glib-2.0/schemas"];
        if ([[NSFileManager defaultManager] fileExistsAtPath:schemas])
            g_setenv("GSETTINGS_SCHEMA_DIR", schemas.fileSystemRepresentation, FALSE);
    }
}
