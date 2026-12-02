#include "capture_internal.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace huxerui::desktop_capture {
namespace {

bool EqualPixels(const Bitmap& first, const Bitmap& second) {
  if (first == second) {
    return true;
  }
  return first.PixelWidth() == second.PixelWidth() && first.PixelHeight() == second.PixelHeight() &&
      first.HasValue() && std::memcmp(first.Pixels().data(), second.Pixels().data(), first.Pixels().size()) == 0;
}

} // namespace

Rect DesktopWindowPlacement::ToDesktop(Rect rect) const {
  const auto scale = desktop_units_per_dip;
  return {desktop_client_bounds.x + rect.x * scale, desktop_client_bounds.y + rect.y * scale,
          rect.width * scale, rect.height * scale};
}

std::optional<PixelRect> CapturedFrame::PixelsFor(CaptureRegion region) const {
  const double width = pixels.PixelWidth(), height = pixels.PixelHeight();
  if (!pixels.HasValue() || width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  if (region.space == CaptureRegion::CoordinateSpace::Full) {
    return PixelRect{0, 0, static_cast<int>(width), static_cast<int>(height)};
  }
  const auto [x, y, w, h] = region.bounds;
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0) {
    return std::nullopt;
  }
  double origin_x = 0, origin_y = 0, scale_x = 1, scale_y = 1;
  if (region.space == CaptureRegion::CoordinateSpace::Desktop) {
    if (!desktop_bounds || desktop_bounds->IsEmpty() || !std::isfinite(desktop_bounds->x) ||
        !std::isfinite(desktop_bounds->y) || !std::isfinite(desktop_bounds->width) ||
        !std::isfinite(desktop_bounds->height)) {
      return std::nullopt;
    }
    origin_x = desktop_bounds->x;
    origin_y = desktop_bounds->y;
    scale_x = width / desktop_bounds->width;
    scale_y = height / desktop_bounds->height;
  } else if (region.space == CaptureRegion::CoordinateSpace::Normalized) {
    scale_x = width;
    scale_y = height;
  }
  // Round both edges after mapping so a fractional origin still includes every touched pixel.
  const auto left = std::clamp(std::floor((x - origin_x) * scale_x), 0.0, width);
  const auto top = std::clamp(std::floor((y - origin_y) * scale_y), 0.0, height);
  const auto right = std::clamp(std::ceil((static_cast<double>(x) + w - origin_x) * scale_x), 0.0, width);
  const auto bottom = std::clamp(std::ceil((static_cast<double>(y) + h - origin_y) * scale_y), 0.0, height);
  if (!(right > left && bottom > top)) {
    return std::nullopt;
  }
  return PixelRect{static_cast<int>(left), static_cast<int>(top), static_cast<int>(right - left),
                   static_cast<int>(bottom - top)};
}

std::optional<Bitmap> CapturedFrame::ReadBitmap(CaptureRegion region) const {
  const auto crop = PixelsFor(region);
  if (!crop) {
    return std::nullopt;
  }
  return pixels.Crop(crop->x, crop->y, crop->width, crop->height);
}

Bitmap detail::CopyPixels(int width, int height, const void* pixels, std::size_t stride, bool premultiplied, bool bgra) {
  if (width <= 0 || height <= 0 || !pixels || stride < static_cast<std::size_t>(width) * 4) {
    throw Failure(CaptureErrorCode::BackendFailure, "Invalid capture buffer dimensions, address, or row stride");
  }
  const auto* data = static_cast<const std::uint8_t*>(pixels);
  Bytes rgba(static_cast<std::size_t>(width) * height * 4);
  const int red = bgra ? 2 : 0, blue = bgra ? 0 : 2;
  for (int y = 0; y < height; ++y) {
    const auto* src = data + static_cast<std::size_t>(y) * stride;
    auto* dst = rgba.data() + static_cast<std::size_t>(y) * width * 4;
    for (int x = 0; x < width; ++x, src += 4, dst += 4) {
      const unsigned alpha = premultiplied ? src[3] : 255;
      const auto straight = [alpha](unsigned value) {
        return std::byte(alpha == 255 ? value : alpha ? std::min(255u, (value * 255 + alpha / 2) / alpha) : 0);
      };
      dst[0] = straight(src[red]);
      dst[1] = straight(src[1]);
      dst[2] = straight(src[blue]);
      dst[3] = std::byte(alpha);
    }
  }
  return Bitmap::FromRgba8(width, height, std::move(rgba));
}

struct DesktopCaptureSession::Impl {
  explicit Impl(CaptureSource source, CaptureSessionOptions options)
      : region(options.region),
        worker([this, source = std::move(source), options = std::move(options)](std::stop_token stop) {
          Run(source, options, stop);
        }) {}

  void Run(const CaptureSource& source, const CaptureSessionOptions& options, std::stop_token stop) {
    try {
      for (const auto& window : options.exclude) {
        if (!window.id || window.backend != source.backend) {
          throw detail::Failure(CaptureErrorCode::Unsupported,
                                "Exclusion requires a native window on the selected desktop");
        }
        if (source.kind == CaptureSourceKind::Window && window.id == source.id) {
          throw detail::Failure(CaptureErrorCode::Unsupported, "The selected window is also marked for exclusion");
        }
      }
      if (source.backend == CaptureBackend::Wayland && !options.exclude.empty()) {
        throw detail::Failure(CaptureErrorCode::Unsupported,
                              "The Wayland screen cast portal does not support window exclusion");
      }
      const auto interval = std::max(options.interval, std::chrono::milliseconds(10));
      auto capture = detail::OpenCapture(source, options, stop);
      std::optional<CapturedFrame> latest;
      CapturePreviewSnapshot preview;
      Bitmap crop_bitmap;
      std::uint64_t applied_region = 0;
      while (!stop.stop_requested()) {
        CaptureRegion requested;
        std::uint64_t selection;
        {
          std::scoped_lock lock(mutex);
          requested = region;
          selection = region_revision;
        }
        auto sample = capture->Poll();
        bool changed = false;
        if (sample && (latest || sample->pixels.HasValue())) {
          const bool has_pixels = sample->pixels.HasValue();
          const bool new_pixels = has_pixels && (!latest || !EqualPixels(latest->pixels, sample->pixels));
          // A move can reuse pixels from the same extent. Hold the previous bounds until a resized frame arrives.
          const bool same_extent = latest && latest->desktop_bounds && sample->desktop_bounds &&
              latest->desktop_bounds->width == sample->desktop_bounds->width &&
              latest->desktop_bounds->height == sample->desktop_bounds->height;
          const bool geometry_changed = latest && latest->desktop_bounds != sample->desktop_bounds &&
              (has_pixels || same_extent);
          if (new_pixels || geometry_changed) {
            const auto revision = latest ? latest->revision + 1 : 1;
            latest = CapturedFrame{
                new_pixels ? std::move(sample->pixels) : latest->pixels, sample->desktop_bounds, revision};
            changed = true;
          }
        }
        // Revisit the crop on source changes and when the selection moves over a still source.
        if (options.preview && latest && (changed || selection != applied_region)) {
          const auto crop = latest->PixelsFor(requested);
          if (crop) {
            auto bitmap = latest->pixels.Crop(crop->x, crop->y, crop->width, crop->height);
            if (crop != preview.crop || !EqualPixels(crop_bitmap, bitmap)) {
              preview.texture = detail::PublishPreview(std::move(preview.texture), bitmap);
              preview.crop = crop;
              ++preview.revision;
              crop_bitmap = std::move(bitmap);
            }
          } else if (preview.crop) {
            preview = {.texture = {}, .crop = {}, .revision = preview.revision + 1};
            crop_bitmap = {};
          }
          applied_region = selection;
        }
        std::unique_lock lock(mutex);
        if (changed) {
          frame = latest;
          status.state = CaptureSessionState::Capturing;
        }
        public_preview = preview;
        wake.wait_for(lock, stop, interval, [&] { return region_revision != selection; });
      }
      SetStatus({CaptureSessionState::Stopped, CaptureErrorCode::None, {}});
    } catch (const detail::Failure& error) {
      SetStatus(stop.stop_requested()
                    ? CaptureSessionStatus{CaptureSessionState::Stopped, CaptureErrorCode::None, {}}
                    : CaptureSessionStatus{CaptureSessionState::Failed, error.code, error.what()});
    } catch (const std::exception& error) {
      SetStatus(stop.stop_requested()
                    ? CaptureSessionStatus{CaptureSessionState::Stopped, CaptureErrorCode::None, {}}
                    : CaptureSessionStatus{CaptureSessionState::Failed, CaptureErrorCode::BackendFailure, error.what()});
    }
  }

  void SetStatus(CaptureSessionStatus next) {
    std::scoped_lock lock(mutex);
    status = std::move(next);
  }

  mutable std::mutex mutex;
  std::mutex stop_mutex;
  std::condition_variable_any wake;
  CaptureRegion region;
  std::uint64_t region_revision = 0;
  CaptureSessionStatus status;
  std::optional<CapturedFrame> frame;
  CapturePreviewSnapshot public_preview;
  // Destroy the worker first so it joins while its mutex, condition variable, and snapshots still exist.
  std::jthread worker;
};

std::unique_ptr<DesktopCaptureSession> DesktopCaptureSession::Start(CaptureSource source, CaptureSessionOptions options) {
  return std::unique_ptr<DesktopCaptureSession>(
      new DesktopCaptureSession(std::make_unique<Impl>(std::move(source), std::move(options))));
}

DesktopCaptureSession::DesktopCaptureSession(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DesktopCaptureSession::~DesktopCaptureSession() = default;

void DesktopCaptureSession::SetRegion(CaptureRegion region) {
  {
    std::scoped_lock lock(impl_->mutex);
    if (impl_->region == region) {
      return;
    }
    impl_->region = region;
    ++impl_->region_revision;
  }
  impl_->wake.notify_all();
}

CaptureSessionStatus DesktopCaptureSession::GetStatus() const {
  std::scoped_lock lock(impl_->mutex);
  return impl_->status;
}

std::optional<CapturedFrame> DesktopCaptureSession::LatestFrame() const {
  std::scoped_lock lock(impl_->mutex);
  return impl_->frame;
}

CapturePreviewSnapshot DesktopCaptureSession::Preview() const {
  std::scoped_lock lock(impl_->mutex);
  return impl_->public_preview;
}

void DesktopCaptureSession::Stop() {
  std::scoped_lock lock(impl_->stop_mutex);
  if (impl_->worker.joinable()) {
    impl_->worker.request_stop();
    impl_->worker.join();
  }
}

} // namespace huxerui::desktop_capture
