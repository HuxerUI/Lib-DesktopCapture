#include "qr_capture.h"

#include <cstdint>
#include <span>
#include <utility>

#include <huxerui/qrcode/codec.h>

namespace desktop_capture_preview {

std::optional<std::string> ReadQr(const huxerui::desktop_capture::CapturedFrame& frame,
                                 huxerui::desktop_capture::CaptureRegion region) {
  const auto bitmap = frame.ReadBitmap(region);
  if (!bitmap) {
    return std::nullopt;
  }
  const auto bytes = bitmap->Pixels();
  const std::span<const std::uint8_t> pixels{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
  auto code = huxerui::qrcode::Decode(
      {pixels, static_cast<int>(bitmap->PixelWidth()), static_cast<int>(bitmap->PixelHeight()),
       huxerui::qrcode::PixelFormat::RGBA8},
      {.formats = {huxerui::qrcode::BarcodeFormat::QRCode}});
  if (!code || code->text.empty()) {
    return std::nullopt;
  }
  return std::move(code->text);
}

} // namespace desktop_capture_preview
