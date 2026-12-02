#include "linux_capture.h"

#include <cstdlib>
#include <string_view>

#include <huxerui/linux/external_texture.h>
#include <huxerui/linux/platform_registry.h>

#include <gtk/gtk.h>
#include <gdk/wayland/gdkwayland.h>
#include <gdk/x11/gdkx.h>

namespace huxerui::desktop_capture {
namespace {

CaptureBackend DesktopBackend() {
  // Prefer GTK's actual display connection. DISPLAY may also be set in a Wayland session for XWayland clients.
  if (auto* display = gdk_display_get_default()) {
    if (GDK_IS_X11_DISPLAY(display)) {
      return CaptureBackend::X11;
    }
    return GDK_IS_WAYLAND_DISPLAY(display) ? CaptureBackend::Wayland : CaptureBackend::Unavailable;
  }
  const auto env = [](const char* name) -> std::string_view {
    const char* value = std::getenv(name);
    return value ? value : "";
  };
  const auto requested = env("GDK_BACKEND");
  if (requested == "x11" || requested == "wayland") {
    return requested == "x11" ? CaptureBackend::X11 : CaptureBackend::Wayland;
  }
  if (env("XDG_SESSION_TYPE") == "wayland" || !env("WAYLAND_DISPLAY").empty()) {
    return CaptureBackend::Wayland;
  }
  return env("DISPLAY").empty() ? CaptureBackend::Unavailable : CaptureBackend::X11;
}

} // namespace

CaptureCapabilities QueryCapabilities() {
  switch (DesktopBackend()) {
    case CaptureBackend::X11: return detail::X11Capabilities();
    case CaptureBackend::Wayland: return detail::WaylandCapabilities();
    default: return {};
  }
}

std::vector<CaptureSource> EnumerateSources() {
  const auto backend = DesktopBackend();
  if (backend == CaptureBackend::X11) {
    return detail::X11Sources();
  }
  if (backend == CaptureBackend::Wayland) {
    const auto caps = detail::WaylandCapabilities();
    if (caps.displays && caps.windows) {
      return {{backend, CaptureSourceKind::DisplayOrWindow, 0, "Choose a display or window…", {}}};
    }
    if (caps.displays || caps.windows) {
      return {{backend, caps.displays ? CaptureSourceKind::Display : CaptureSourceKind::Window, 0, "Choose a source…", {}}};
    }
  }
  return {};
}

std::optional<DesktopWindowPlacement> LocateWindow(const WindowHandle& window) {
  const auto gtk_window = linux::GetPlatformWindow(window);
  auto* surface = gtk_window ? gtk_native_get_surface(GTK_NATIVE(gtk_window)) : nullptr;
  if (!surface || !GDK_IS_X11_SURFACE(surface)) {
    return std::nullopt;
  }
  const auto id = gdk_x11_surface_get_xid(surface);
  if (auto bounds = detail::X11WindowBounds(static_cast<std::uint32_t>(id))) {
    return DesktopWindowPlacement{{CaptureBackend::X11, id}, *bounds, static_cast<float>(gdk_surface_get_scale(surface))};
  }
  return std::nullopt;
}

std::unique_ptr<detail::Capture> detail::OpenCapture(const CaptureSource& source, const CaptureSessionOptions& options,
                                                   std::stop_token stop) {
  if (source.backend == CaptureBackend::X11 && source.id &&
      (source.kind == CaptureSourceKind::Display || source.kind == CaptureSourceKind::Window)) {
    if (source.kind == CaptureSourceKind::Display && !options.exclude.empty()) {
      throw Failure(CaptureErrorCode::Unsupported, "X11 display capture cannot reliably exclude individual windows");
    }
    return OpenX11(source);
  }
  if (source.backend == CaptureBackend::Wayland && !source.id) {
    return OpenWayland(source, stop);
  }
  throw Failure(CaptureErrorCode::Unsupported, "Select an X11 source or a Wayland picker");
}

std::shared_ptr<ExternalTexture> detail::PublishPreview(std::shared_ptr<ExternalTexture> texture, const Bitmap& bitmap) {
  const auto size = bitmap.IntrinsicSize();
  if (!texture || texture->IntrinsicSize() != size) {
    texture = std::make_shared<linux::PixelTexture>(size);
  }
  static_cast<linux::PixelTexture&>(*texture).Publish({
      static_cast<int>(bitmap.PixelWidth()), static_cast<int>(bitmap.PixelHeight()), bitmap.PixelWidth() * 4ULL,
      linux::PixelFormat::Rgba8888, bitmap.Pixels()
  });
  return texture;
}

} // namespace huxerui::desktop_capture
