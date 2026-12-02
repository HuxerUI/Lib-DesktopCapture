#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include "capture_internal.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <type_traits>
#include <utility>

#include <huxerui/macos/external_texture.h>
#include <huxerui/macos/platform_registry.h>
#include <unistd.h>

namespace huxerui::desktop_capture::detail {

// ScreenCaptureKit delivers samples on its dispatch queue. Retain only the newest complete sample for the worker.
struct MacMailbox {
  std::mutex mutex;
  __strong NSError* error = nil;
  CMSampleBufferRef sample = nullptr;

  ~MacMailbox() {
    if (sample) {
      CFRelease(sample);
    }
  }

  void Put(CMSampleBufferRef value) {
    std::scoped_lock lock(mutex);
    if (sample) {
      CFRelease(sample);
    }
    CFRetain(value);
    sample = value;
  }
};

} // namespace huxerui::desktop_capture::detail

API_AVAILABLE(macos(12.3))
@interface HUXDesktopCaptureOutput : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
  std::shared_ptr<huxerui::desktop_capture::detail::MacMailbox> mailbox;
}
@end

@implementation HUXDesktopCaptureOutput

- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) {
    return;
  }
  NSArray* attachments = (__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false);
  NSNumber* status = [attachments.firstObject objectForKey:SCStreamFrameInfoStatus];
  if (status && status.integerValue == SCFrameStatusComplete) {
    mailbox->Put(sample);
  }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  std::scoped_lock lock(mailbox->mutex);
  mailbox->error = error;
}

@end

namespace huxerui::desktop_capture {
namespace {

using namespace std::chrono_literals;

Rect Bounds(CGRect rect) {
  return {static_cast<float>(rect.origin.x), static_cast<float>(rect.origin.y),
          static_cast<float>(rect.size.width), static_cast<float>(rect.size.height)};
}

std::optional<Rect> BoundsOfWindow(CGWindowID id) {
  NSArray* windows = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, id));
  NSDictionary* window = windows.firstObject;
  CGRect bounds;
  if (!window || !CGRectMakeWithDictionaryRepresentation(
          (__bridge CFDictionaryRef)window[(__bridge NSString*)kCGWindowBounds], &bounds)) {
    return std::nullopt;
  }
  return Bounds(bounds);
}

std::string String(NSString* text) {
  const auto* value = text.UTF8String;
  return value ? value : "";
}

[[noreturn]] void StreamError(NSError* error, const char* fallback, CaptureErrorCode code = CaptureErrorCode::BackendFailure) {
  if (!CGPreflightScreenCaptureAccess()) {
    code = CaptureErrorCode::PermissionDenied;
  }
  throw detail::Failure(code, error ? String(error.localizedDescription) : fallback);
}

template<class Value>
struct Completion {
  std::mutex mutex;
  std::condition_variable_any wake;
  bool done = false;
  Value value = nil;
  __strong NSError* error = nil;

  void Resolve(Value result, NSError* failure) {
    std::scoped_lock lock(mutex);
    value = result;
    error = failure;
    done = true;
    wake.notify_all();
  }

  Value Wait(std::stop_token stop, const char* fallback) {
    std::unique_lock lock(mutex);
    if (!wake.wait_for(lock, stop, 30s, [this] { return done; })) {
      throw detail::Failure(stop.stop_requested() ? CaptureErrorCode::Cancelled : CaptureErrorCode::BackendFailure, fallback);
    }
    if (error) {
      StreamError(error, fallback);
    }
    return value;
  }
};

double DisplayScale(CGDirectDisplayID id) {
  auto mode = CGDisplayCopyDisplayMode(id);
  if (!mode) {
    return 1;
  }
  const auto points = CGDisplayModeGetWidth(mode);
  const auto pixels = CGDisplayModeGetPixelWidth(mode);
  CGDisplayModeRelease(mode);
  return points && pixels ? static_cast<double>(pixels) / points : 1;
}

class API_AVAILABLE(macos(12.3)) MacCapture final : public detail::Capture {
public:
  ~MacCapture() override {
    @autoreleasepool {
      if (stream_) {
        [stream_ removeStreamOutput:output_ type:SCStreamOutputTypeScreen error:nullptr];
        [stream_ stopCaptureWithCompletionHandler:nil];
      }
    }
  }

  void Start(const CaptureSource& source, const CaptureSessionOptions& options, std::stop_token stop) {
    @autoreleasepool {
      source_ = source;
      auto content_reply = std::make_shared<Completion<SCShareableContent*>>();
      [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO
          completionHandler:^(SCShareableContent* content, NSError* error) { content_reply->Resolve(content, error); }];
      SCShareableContent* content = content_reply->Wait(stop, "ScreenCaptureKit did not provide capture sources");
      if (!content) {
        StreamError(nil, "No shareable screen content");
      }
      SCContentFilter* filter = nil;
      Rect bounds;
      double scale = 1;
      if (source.kind == CaptureSourceKind::Display) {
        for (SCDisplay* display in content.displays) {
          if (display.displayID != source.id) {
            continue;
          }
          NSMutableArray<SCWindow*>* excluded = [NSMutableArray array];
          for (const auto& target : options.exclude) {
            SCWindow* found = nil;
            for (SCWindow* window in content.windows) {
              if (window.windowID == target.id) {
                found = window;
                break;
              }
            }
            if (!found || found.owningApplication.processID != getpid()) {
              throw detail::Failure(CaptureErrorCode::Unsupported, "ScreenCaptureKit could not exclude an owned window");
            }
            [excluded addObject:found];
          }
          filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:excluded];
          bounds = Bounds(CGDisplayBounds(display.displayID));
          scale = DisplayScale(display.displayID);
          break;
        }
      } else {
        for (SCWindow* window in content.windows) {
          if (window.windowID == source.id) {
            filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
            bounds = Bounds(window.frame);
            CGDirectDisplayID display = CGMainDisplayID();
            uint32_t count = 0;
            CGGetDisplaysWithPoint(CGPointMake(CGRectGetMidX(window.frame), CGRectGetMidY(window.frame)),
                                   1, &display, &count);
            scale = DisplayScale(display);
            break;
          }
        }
      }
      if (!filter || bounds.IsEmpty()) {
        throw detail::Failure(CaptureErrorCode::SourceLost, "The selected display or window is unavailable");
      }
      SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
      config.width = static_cast<size_t>(std::ceil(bounds.width * scale));
      config.height = static_cast<size_t>(std::ceil(bounds.height * scale));
      config.pixelFormat = kCVPixelFormatType_32BGRA;
      config.colorSpaceName = kCGColorSpaceSRGB;
      config.showsCursor = NO;
      config.queueDepth = 3;
      config.minimumFrameInterval = CMTimeMake(std::max<std::int64_t>(10, options.interval.count()), 1000);
      if (@available(macOS 14.2, *)) {
        config.ignoreShadowsSingleWindow = YES;
      }
      output_ = [[HUXDesktopCaptureOutput alloc] init];
      output_->mailbox = mailbox_;
      stream_ = [[SCStream alloc] initWithFilter:filter configuration:config delegate:output_];
      NSError* error = nil;
      queue_ = dispatch_queue_create("org.huxerui.desktopcapture", DISPATCH_QUEUE_SERIAL);
      if (![stream_ addStreamOutput:output_ type:SCStreamOutputTypeScreen sampleHandlerQueue:queue_ error:&error]) {
        StreamError(error, "Cannot register ScreenCaptureKit output");
      }
      auto started = std::make_shared<Completion<NSNumber*>>();
      [stream_ startCaptureWithCompletionHandler:^(NSError* failure) { started->Resolve(@YES, failure); }];
      started->Wait(stop, "ScreenCaptureKit did not start");
    }
  }

  std::optional<CapturedFrame> Poll() override {
    @autoreleasepool {
      CMSampleBufferRef pending = nullptr;
      {
        std::scoped_lock lock(mailbox_->mutex);
        if (mailbox_->error) {
          StreamError(mailbox_->error, "ScreenCaptureKit stopped", CaptureErrorCode::SourceLost);
        }
        pending = std::exchange(mailbox_->sample, nullptr);
      }
      const std::unique_ptr<std::remove_pointer_t<CMSampleBufferRef>, decltype(&CFRelease)> sample(pending, CFRelease);
      const bool window = source_.kind == CaptureSourceKind::Window;
      const auto id = static_cast<std::uint32_t>(source_.id);
      const auto bounds = window ? BoundsOfWindow(id) : std::optional<Rect>(Bounds(CGDisplayBounds(id)));
      if (!bounds || bounds->IsEmpty()) {
        throw detail::Failure(CaptureErrorCode::SourceLost, "The selected display or window is gone");
      }
      if (!sample) {
        return CapturedFrame{{}, bounds};
      }
      CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample.get());
      if (!image || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_32BGRA ||
          CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return std::nullopt;
      }
      struct Unlock {
        CVPixelBufferRef image;
        ~Unlock() { CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly); }
      } unlock{image};
      const auto width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
      if (!width || !height || width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max()) {
        return std::nullopt;
      }
      PixelRect crop{0, 0, static_cast<int>(width), static_cast<int>(height)};
      if (window) {
        // The stream buffer can include padding around a window. Map its content rectangle to buffer pixels first.
        NSArray* attachments = (__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample.get(), false);
        NSDictionary* info = attachments.firstObject;
        auto rect_value = (__bridge CFDictionaryRef)info[SCStreamFrameInfoContentRect];
        const double scale = [info[SCStreamFrameInfoScaleFactor] doubleValue];
        CGRect rect;
        if (scale > 0 && rect_value && CGRectMakeWithDictionaryRepresentation(rect_value, &rect)) {
          rect = CGRectIntersection(CGRectIntegral(CGRectApplyAffineTransform(rect, CGAffineTransformMakeScale(scale, scale))),
                                    CGRectMake(0, 0, width, height));
          if (CGRectIsEmpty(rect)) {
            return std::nullopt;
          }
          crop = {static_cast<int>(rect.origin.x), static_cast<int>(rect.origin.y),
                  static_cast<int>(rect.size.width), static_cast<int>(rect.size.height)};
        }
      }
      const auto stride = CVPixelBufferGetBytesPerRow(image);
      const auto* pixels = static_cast<const std::byte*>(CVPixelBufferGetBaseAddress(image));
      if (!pixels) {
        return std::nullopt;
      }
      return CapturedFrame{detail::CopyPixels(crop.width, crop.height,
          pixels + static_cast<std::size_t>(crop.y) * stride + crop.x * 4, stride, window), bounds};
    }
  }

private:
  CaptureSource source_;
  std::shared_ptr<detail::MacMailbox> mailbox_ = std::make_shared<detail::MacMailbox>();
  __strong HUXDesktopCaptureOutput* output_ = nil;
  __strong SCStream* stream_ = nil;
  dispatch_queue_t queue_ = nullptr;
};

} // namespace

CaptureCapabilities QueryCapabilities() {
  if (@available(macOS 12.3, *)) {
    return {CaptureBackend::MacOS, true, true, false, true, true};
  }
  return {CaptureBackend::MacOS};
}

std::vector<CaptureSource> EnumerateSources() {
  @autoreleasepool {
    std::vector<CaptureSource> sources;
    if (!QueryCapabilities().displays) {
      return sources;
    }
    uint32_t count = 0;
    if (CGGetActiveDisplayList(0, nullptr, &count) == kCGErrorSuccess) {
      std::vector<CGDirectDisplayID> displays(count);
      if (CGGetActiveDisplayList(count, displays.data(), &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; ++i) {
          sources.push_back({CaptureBackend::MacOS, CaptureSourceKind::Display, displays[i], "Display " + std::to_string(i + 1),
                             Bounds(CGDisplayBounds(displays[i]))});
        }
      }
    }
    NSArray<NSDictionary*>* windows = CFBridgingRelease(
        CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    for (NSDictionary* entry in windows) {
      if ([entry[(__bridge NSString*)kCGWindowLayer] intValue] != 0) {
        continue;
      }
      NSNumber* id = entry[(__bridge NSString*)kCGWindowNumber];
      NSString* title = entry[(__bridge NSString*)kCGWindowName];
      if (!title.length) {
        title = entry[(__bridge NSString*)kCGWindowOwnerName];
      }
      CGRect rect;
      if (id && title.length && CGRectMakeWithDictionaryRepresentation(
              (__bridge CFDictionaryRef)entry[(__bridge NSString*)kCGWindowBounds], &rect) && !CGRectIsEmpty(rect)) {
        sources.push_back({CaptureBackend::MacOS, CaptureSourceKind::Window, id.unsignedIntValue, String(title), Bounds(rect)});
      }
    }
    return sources;
  }
}

std::optional<DesktopWindowPlacement> LocateWindow(const WindowHandle& window) {
  NSWindow* ns_window = macos::GetPlatformWindow(window);
  if (!ns_window || !ns_window.contentView || ns_window.windowNumber <= 0) {
    return std::nullopt;
  }
  const auto client_rect = [ns_window.contentView convertRect:ns_window.contentView.bounds toView:nil];
  const auto screen_rect = [ns_window convertRectToScreen:client_rect];
  // AppKit screen Y increases upward. Quartz desktop coordinates start at the top of the primary display.
  const auto primary_top = NSMaxY(NSScreen.screens.firstObject.frame);
  auto bounds = Bounds(screen_rect);
  bounds.y = static_cast<float>(primary_top - NSMaxY(screen_rect));
  return DesktopWindowPlacement{{CaptureBackend::MacOS, static_cast<std::uintptr_t>(ns_window.windowNumber)}, bounds};
}

std::unique_ptr<detail::Capture> detail::OpenCapture(const CaptureSource& source, const CaptureSessionOptions& options,
                                                   std::stop_token stop) {
  if (source.backend != CaptureBackend::MacOS || !source.id || source.id > std::numeric_limits<std::uint32_t>::max() ||
      (source.kind != CaptureSourceKind::Display && source.kind != CaptureSourceKind::Window)) {
    throw Failure(CaptureErrorCode::Unsupported, "Select a macOS display or window");
  }
  if (@available(macOS 12.3, *)) {
    auto capture = std::make_unique<MacCapture>();
    capture->Start(source, options, stop);
    return capture;
  }
  throw Failure(CaptureErrorCode::Unavailable, "ScreenCaptureKit requires macOS 12.3 or later");
}

std::shared_ptr<ExternalTexture> detail::PublishPreview(std::shared_ptr<ExternalTexture> texture, const Bitmap& bitmap) {
  @autoreleasepool {
    const auto size = bitmap.IntrinsicSize();
    if (!texture || texture->IntrinsicSize() != size) {
      texture = std::make_shared<macos::PixelBufferTexture>(size);
    }
    NSDictionary* attributes = @{(__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVPixelBufferRef buffer = nullptr;
    if (CVPixelBufferCreate(kCFAllocatorDefault, bitmap.PixelWidth(), bitmap.PixelHeight(),
        kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attributes, &buffer) != kCVReturnSuccess) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot allocate a preview pixel buffer");
    }
    const std::unique_ptr<std::remove_pointer_t<CVPixelBufferRef>, decltype(&CVPixelBufferRelease)>
        owned(buffer, CVPixelBufferRelease);
    if (CVPixelBufferLockBaseAddress(buffer, 0) != kCVReturnSuccess) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot lock the preview pixel buffer");
    }
    // The preview texture takes premultiplied BGRA. The retained capture bitmap uses straight RGBA.
    const auto* src = reinterpret_cast<const std::uint8_t*>(bitmap.Pixels().data());
    auto* base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
    const auto stride = CVPixelBufferGetBytesPerRow(buffer);
    for (std::uint32_t y = 0; y < bitmap.PixelHeight(); ++y) {
      auto* dst = base + y * stride;
      for (std::uint32_t x = 0; x < bitmap.PixelWidth(); ++x, src += 4, dst += 4) {
        dst[0] = (src[2] * src[3] + 127) / 255;
        dst[1] = (src[1] * src[3] + 127) / 255;
        dst[2] = (src[0] * src[3] + 127) / 255;
        dst[3] = src[3];
      }
    }
    CVPixelBufferUnlockBaseAddress(buffer, 0);
    static_cast<macos::PixelBufferTexture&>(*texture).Publish(buffer);
    return texture;
  }
}

} // namespace huxerui::desktop_capture
