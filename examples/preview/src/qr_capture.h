#pragma once

#include <optional>
#include <string>

#include <huxerui/desktop_capture.h>

namespace desktop_capture_preview {

// Decodes text from the selected region of a retained capture frame on a worker.
std::optional<std::string> ReadQr(const huxerui::desktop_capture::CapturedFrame& frame,
                                 huxerui::desktop_capture::CaptureRegion region);

} // namespace desktop_capture_preview
