#include "linux_capture.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <utility>

#include <xcb/composite.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>

namespace huxerui::desktop_capture::detail {
namespace {

template<class T>
auto Owned(T* reply) {
  return std::unique_ptr<T, decltype(&std::free)>(reply, &std::free);
}

class Connection {
public:
  Connection() : connection_(xcb_connect(nullptr, &screen_number_), xcb_disconnect) {
    if (xcb_connection_has_error(connection_.get())) {
      return;
    }
    auto screens = xcb_setup_roots_iterator(xcb_get_setup(connection_.get()));
    for (int i = 0; i < screen_number_ && screens.rem; ++i) {
      xcb_screen_next(&screens);
    }
    screen = screens.data;
  }

  operator xcb_connection_t*() const { return connection_.get(); }

  xcb_screen_t* screen = nullptr;

private:
  int screen_number_ = 0;
  std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> connection_;
};

xcb_atom_t Atom(xcb_connection_t* connection, std::string_view name) {
  const auto reply = Owned(xcb_intern_atom_reply(connection,
      xcb_intern_atom(connection, true, static_cast<std::uint16_t>(name.size()), name.data()), nullptr));
  return reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
}

std::string PropertyString(xcb_connection_t* connection, xcb_window_t window, xcb_atom_t atom) {
  if (!atom) {
    return {};
  }
  const auto reply = Owned(xcb_get_property_reply(connection,
      xcb_get_property(connection, false, window, atom, XCB_GET_PROPERTY_TYPE_ANY, 0, 1024), nullptr));
  if (!reply || reply->format != 8 || !xcb_get_property_value_length(reply.get())) {
    return {};
  }
  return {static_cast<const char*>(xcb_get_property_value(reply.get())),
          static_cast<std::size_t>(xcb_get_property_value_length(reply.get()))};
}

std::optional<Rect> Bounds(const Connection& connection, xcb_window_t window) {
  const auto geometry = xcb_get_geometry(connection, window);
  const auto translate = xcb_translate_coordinates(connection, window, connection.screen->root, 0, 0);
  const auto size = Owned(xcb_get_geometry_reply(connection, geometry, nullptr));
  const auto position = Owned(xcb_translate_coordinates_reply(connection, translate, nullptr));
  if (!size || !position || !position->same_screen) {
    return std::nullopt;
  }
  return Rect{static_cast<float>(position->dst_x), static_cast<float>(position->dst_y),
              static_cast<float>(size->width), static_cast<float>(size->height)};
}

bool CompositeAvailable(xcb_connection_t* connection) {
  const auto* extension = xcb_get_extension_data(connection, &xcb_composite_id);
  if (!extension || !extension->present) {
    return false;
  }
  const auto version = Owned(xcb_composite_query_version_reply(connection,
      xcb_composite_query_version(connection, 0, 4), nullptr));
  return version && (version->major_version || version->minor_version >= 2);
}

std::vector<CaptureSource> Displays(const Connection& connection) {
  std::vector<CaptureSource> displays;
  const auto* randr = xcb_get_extension_data(connection, &xcb_randr_id);
  if (randr && randr->present) {
    const auto monitors = Owned(xcb_randr_get_monitors_reply(connection,
        xcb_randr_get_monitors(connection, connection.screen->root, true), nullptr));
    if (monitors) {
      for (auto monitor = xcb_randr_get_monitors_monitors_iterator(monitors.get()); monitor.rem;
           xcb_randr_monitor_info_next(&monitor)) {
        const auto& m = *monitor.data;
        const auto name = Owned(xcb_get_atom_name_reply(connection, xcb_get_atom_name(connection, m.name), nullptr));
        displays.push_back({CaptureBackend::X11, CaptureSourceKind::Display, m.name,
            name ? std::string(xcb_get_atom_name_name(name.get()), xcb_get_atom_name_name_length(name.get()))
                 : "Display " + std::to_string(displays.size() + 1),
            Rect{static_cast<float>(m.x), static_cast<float>(m.y),
                 static_cast<float>(m.width), static_cast<float>(m.height)}});
      }
    }
  }
  if (displays.empty()) {
    if (auto bounds = Bounds(connection, connection.screen->root)) {
      displays.push_back({CaptureBackend::X11, CaptureSourceKind::Display, connection.screen->root, "X11 screen", bounds});
    }
  }
  return displays;
}

const xcb_visualtype_t* Visual(const Connection& connection, xcb_visualid_t id) {
  for (auto depth = xcb_screen_allowed_depths_iterator(connection.screen); depth.rem; xcb_depth_next(&depth)) {
    for (auto visual = xcb_depth_visuals_iterator(depth.data); visual.rem; xcb_visualtype_next(&visual)) {
      if (visual.data->visual_id == id) {
        return visual.data;
      }
    }
  }
  return nullptr;
}

unsigned Channel(std::uint32_t pixel, std::uint32_t mask) {
  if (!mask) {
    return 0;
  }
  const auto shift = std::countr_zero(mask);
  const auto max = mask >> shift;
  return static_cast<unsigned>((static_cast<std::uint64_t>((pixel & mask) >> shift) * 255 + max / 2) / max);
}

Bitmap ReadImage(const Connection& connection, const xcb_get_image_reply_t& reply, xcb_visualid_t id,
                 const PixelRect& rectangle, bool window) {
  const auto* visual = Visual(connection, id);
  const auto* setup = xcb_get_setup(connection);
  auto format = xcb_setup_pixmap_formats_iterator(setup);
  while (format.rem && format.data->depth != reply.depth) {
    xcb_format_next(&format);
  }
  if (!visual || visual->_class != XCB_VISUAL_CLASS_TRUE_COLOR || !format.rem ||
      (format.data->bits_per_pixel != 16 && format.data->bits_per_pixel != 24 && format.data->bits_per_pixel != 32)) {
    throw Failure(CaptureErrorCode::Unsupported, "The X11 drawable uses an unsupported pixel format");
  }
  const auto bits = format.data->bits_per_pixel;
  const auto padding = format.data->scanline_pad;
  const auto stride = static_cast<std::size_t>((rectangle.width * bits + padding - 1) / padding) * (padding / 8);
  const auto* data = xcb_get_image_data(&reply);
  if (stride * rectangle.height > static_cast<std::size_t>(xcb_get_image_data_length(&reply))) {
    throw Failure(CaptureErrorCode::BackendFailure, "X11 returned an incomplete image");
  }
  const bool little = setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST;
  // A 24-bit image can occupy four bytes per pixel. Treat the unused bits as alpha only for 32-bit window visuals.
  const auto alpha_mask = window && reply.depth == 32 ? ~(visual->red_mask | visual->green_mask | visual->blue_mask) : 0;
  if (!alpha_mask && bits == 32 && little && visual->red_mask == 0xff0000 && visual->green_mask == 0xff00 &&
      visual->blue_mask == 0xff) {
    return CopyPixels(rectangle.width, rectangle.height, data, stride);
  }
  Bytes rgba(static_cast<std::size_t>(rectangle.width) * rectangle.height * 4);
  auto* dst = rgba.data();
  for (int y = 0; y < rectangle.height; ++y) {
    const auto* src = data + static_cast<std::size_t>(y) * stride;
    for (int x = 0; x < rectangle.width; ++x, src += bits / 8, dst += 4) {
      std::uint32_t pixel = 0;
      for (int i = 0; i < bits / 8; ++i) {
        pixel = (pixel << 8) | src[little ? bits / 8 - i - 1 : i];
      }
      const auto alpha = alpha_mask ? Channel(pixel, alpha_mask) : 255;
      const auto straight = [pixel, alpha](std::uint32_t mask) {
        return std::byte(alpha ? std::min(255u, (Channel(pixel, mask) * 255 + alpha / 2) / alpha) : 0u);
      };
      dst[0] = straight(visual->red_mask);
      dst[1] = straight(visual->green_mask);
      dst[2] = straight(visual->blue_mask);
      dst[3] = std::byte(alpha);
    }
  }
  return Bitmap::FromRgba8(rectangle.width, rectangle.height, std::move(rgba));
}

class X11Capture final : public Capture {
public:
  explicit X11Capture(const CaptureSource& source) : source_(source) {
    if (!connection_.screen) {
      throw Failure(CaptureErrorCode::Unavailable, "Cannot connect to the X11 display");
    }
    if (source.id > std::numeric_limits<std::uint32_t>::max()) {
      throw Failure(CaptureErrorCode::Unsupported, "Invalid X11 source ID");
    }
    if (source_.kind == CaptureSourceKind::Window) {
      if (!CompositeAvailable(connection_)) {
        throw Failure(CaptureErrorCode::Unsupported, "X11 window capture requires XComposite");
      }
      // Automatic redirection gives the window separate storage while the X server still presents it normally.
      const auto cookie = xcb_composite_redirect_window_checked(connection_, Id(), XCB_COMPOSITE_REDIRECT_AUTOMATIC);
      if (auto error = Owned(xcb_request_check(connection_, cookie))) {
        throw Failure(error->error_code == XCB_WINDOW ? CaptureErrorCode::SourceLost : CaptureErrorCode::Unsupported,
                      "XComposite could not redirect the selected window");
      }
    }
  }

  std::optional<CapturedFrame> Poll() override {
    const bool is_window = source_.kind == CaptureSourceKind::Window;
    std::optional<Rect> bounds;
    auto drawable = connection_.screen->root;
    auto visual = connection_.screen->root_visual;
    if (is_window) {
      const auto attributes = Owned(xcb_get_window_attributes_reply(connection_,
          xcb_get_window_attributes(connection_, Id()), nullptr));
      if (!attributes) {
        throw Failure(CaptureErrorCode::SourceLost, "The selected X11 window was closed");
      }
      if (attributes->map_state != XCB_MAP_STATE_VIEWABLE) {
        return std::nullopt;
      }
      bounds = Bounds(connection_, Id());
      visual = attributes->visual;
      // A resize can replace the window's backing pixmap. Name the current pixmap for this read.
      drawable = xcb_generate_id(connection_);
      if (auto error = Owned(xcb_request_check(connection_,
          xcb_composite_name_window_pixmap_checked(connection_, Id(), drawable)))) {
        return std::nullopt;
      }
    } else {
      for (const auto& display : Displays(connection_)) {
        if (display.id == source_.id) {
          bounds = display.desktop_bounds;
          break;
        }
      }
      if (!bounds) {
        throw Failure(CaptureErrorCode::SourceLost, "The selected X11 display was disconnected");
      }
    }
    struct PixmapLease {
      xcb_connection_t* connection;
      xcb_pixmap_t pixmap;
      ~PixmapLease() { if (pixmap) xcb_free_pixmap(connection, pixmap); }
    } pixmap{connection_, is_window ? drawable : 0};

    if (!bounds || bounds->IsEmpty()) {
      return std::nullopt;
    }
    PixelRect rect{is_window ? 0 : static_cast<int>(bounds->x), is_window ? 0 : static_cast<int>(bounds->y),
                   static_cast<int>(bounds->width), static_cast<int>(bounds->height)};
    const auto reply = Owned(xcb_get_image_reply(connection_, xcb_get_image(connection_, XCB_IMAGE_FORMAT_Z_PIXMAP,
        drawable, rect.x, rect.y, rect.width, rect.height, ~0u), nullptr));
    if (!reply) {
      if (xcb_connection_has_error(connection_)) {
        throw Failure(CaptureErrorCode::SourceLost, "The X11 connection closed");
      }
      return std::nullopt;
    }
    return CapturedFrame{ReadImage(connection_, *reply, visual, rect, is_window), bounds};
  }

private:
  xcb_window_t Id() const { return static_cast<xcb_window_t>(source_.id); }

  Connection connection_;
  CaptureSource source_;
};

} // namespace

CaptureCapabilities X11Capabilities() {
  Connection connection;
  return {CaptureBackend::X11, connection.screen != nullptr, connection.screen && CompositeAvailable(connection),
          false, connection.screen != nullptr, false};
}

std::vector<CaptureSource> X11Sources() {
  Connection connection;
  if (!connection.screen) {
    return {};
  }
  auto sources = Displays(connection);
  if (!CompositeAvailable(connection)) {
    return sources;
  }
  std::vector<xcb_window_t> windows;
  if (const auto clients = Atom(connection, "_NET_CLIENT_LIST_STACKING")) {
    const auto reply = Owned(xcb_get_property_reply(connection,
        xcb_get_property(connection, false, connection.screen->root, clients, XCB_ATOM_WINDOW, 0, 65536), nullptr));
    if (reply && reply->format == 32 && reply->value_len) {
      const auto* ids = static_cast<const xcb_window_t*>(xcb_get_property_value(reply.get()));
      windows.assign(ids, ids + reply->value_len);
    }
  }
  if (windows.empty()) {
    const auto reply = Owned(xcb_query_tree_reply(connection, xcb_query_tree(connection, connection.screen->root), nullptr));
    if (reply && reply->children_len) {
      auto* ids = xcb_query_tree_children(reply.get());
      windows.assign(ids, ids + reply->children_len);
    }
  }
  const auto utf8_name = Atom(connection, "_NET_WM_NAME");
  for (const auto id : windows) {
    const auto attrs = Owned(xcb_get_window_attributes_reply(connection,
        xcb_get_window_attributes(connection, id), nullptr));
    if (!attrs || attrs->map_state != XCB_MAP_STATE_VIEWABLE || attrs->override_redirect) {
      continue;
    }
    auto name = PropertyString(connection, id, utf8_name);
    if (name.empty()) {
      name = PropertyString(connection, id, XCB_ATOM_WM_NAME);
    }
    if (!name.empty()) {
      sources.push_back({CaptureBackend::X11, CaptureSourceKind::Window, id, std::move(name), Bounds(connection, id)});
    }
  }
  return sources;
}

std::optional<Rect> X11WindowBounds(std::uint32_t id) {
  Connection connection;
  return connection.screen ? Bounds(connection, id) : std::nullopt;
}

std::unique_ptr<Capture> OpenX11(const CaptureSource& source) {
  return std::make_unique<X11Capture>(source);
}

} // namespace huxerui::desktop_capture::detail
