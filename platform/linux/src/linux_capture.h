#pragma once

#include "capture_internal.h"

namespace huxerui::desktop_capture::detail {

CaptureCapabilities X11Capabilities();
CaptureCapabilities WaylandCapabilities();
std::vector<CaptureSource> X11Sources();
std::unique_ptr<Capture> OpenX11(const CaptureSource& source);
std::unique_ptr<Capture> OpenWayland(const CaptureSource& source, std::stop_token stop);
std::optional<Rect> X11WindowBounds(std::uint32_t id);

} // namespace huxerui::desktop_capture::detail
