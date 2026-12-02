#pragma once

#include <stdexcept>
#include <stop_token>

#include <huxerui/desktop_capture.h>

namespace huxerui::desktop_capture::detail {

// Carries a portable error category from a platform backend to the session worker.
struct Failure : std::runtime_error {
  Failure(CaptureErrorCode code, const std::string& message) : std::runtime_error(message), code(code) {}
  CaptureErrorCode code;
};

// The session worker owns the capture backend and calls Poll on the same thread that opened it.
class Capture {
public:
  virtual ~Capture() = default;
  // Returns owned pixels with the corresponding desktop bounds. A placement-only update leaves the bitmap empty.
  // A missing sample preserves the last frame. A terminal failure throws Failure.
  virtual std::optional<CapturedFrame> Poll() = 0;
};

std::unique_ptr<Capture> OpenCapture(const CaptureSource& source, const CaptureSessionOptions& options,
                                     std::stop_token stop);

// Publishes a crop to the SDK texture for this platform. Reuses the texture when its dimensions still match.
std::shared_ptr<ExternalTexture> PublishPreview(std::shared_ptr<ExternalTexture> texture, const Bitmap& bitmap);

// Copies top-down four-byte pixels from a borrowed capture buffer into owned RGBA8 storage.
// Premultiplied input uses its alpha channel. Opaque input is copied with alpha set to 255.
Bitmap CopyPixels(int width, int height, const void* pixels, std::size_t stride, bool premultiplied = false,
                  bool bgra = true);

} // namespace huxerui::desktop_capture::detail
