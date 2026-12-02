#include "linux_capture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

namespace huxerui::desktop_capture::detail {
namespace {

using namespace std::chrono_literals;

template<class T>
using Object = std::unique_ptr<T, decltype(&g_object_unref)>;

template<class T>
Object<T> Own(T* value) { return {value, &g_object_unref}; }

constexpr char portal_name[] = "org.freedesktop.portal.Desktop";
constexpr char portal_path[] = "/org/freedesktop/portal/desktop";
constexpr char screencast[] = "org.freedesktop.portal.ScreenCast";
constexpr char request_interface[] = "org.freedesktop.portal.Request";
constexpr char session_interface[] = "org.freedesktop.portal.Session";
constexpr unsigned monitor_type = 1, window_type = 2;
constexpr unsigned hidden_cursor = 1, embedded_cursor = 2, metadata_cursor = 4;

using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

Variant OwnVariant(GVariant* value) { return {value, g_variant_unref}; }

unsigned PortalProperty(const char* name) {
  const auto bus = Own(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr));
  if (!bus) {
    return 0;
  }
  const auto reply = OwnVariant(g_dbus_connection_call_sync(bus.get(), portal_name, portal_path,
      "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", screencast, name), G_VARIANT_TYPE("(v)"),
      G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, nullptr));
  if (!reply) {
    return 0;
  }
  GVariant* value = nullptr;
  g_variant_get(reply.get(), "(v)", &value);
  const auto result = g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(value) : 0;
  g_variant_unref(value);
  return result;
}

class PortalContext {
public:
  PortalContext() : context_(g_main_context_new()) { g_main_context_push_thread_default(context_); }
  ~PortalContext() {
    g_main_context_pop_thread_default(context_);
    g_main_context_unref(context_);
  }
  void Dispatch() const {
    for (int i = 0; i < 32 && g_main_context_iteration(context_, false); ++i) {
    }
  }
private:
  GMainContext* context_;
};

struct Subscription {
  GDBusConnection* bus;
  guint id;
  ~Subscription() {
    if (id) {
      g_dbus_connection_signal_unsubscribe(bus, id);
    }
  }
};

struct LoopLock {
  explicit LoopLock(pw_thread_loop* loop) : loop(loop) { pw_thread_loop_lock(loop); }
  ~LoopLock() { pw_thread_loop_unlock(loop); }
  pw_thread_loop* loop;
};

[[noreturn]] void PortalFailure(GError* error, const char* fallback) {
  const std::unique_ptr<GError, decltype(&g_error_free)> owned(error, g_error_free);
  const bool cancelled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  const bool denied = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) ||
      g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED);
  throw Failure(cancelled ? CaptureErrorCode::Cancelled : denied ? CaptureErrorCode::PermissionDenied : CaptureErrorCode::BackendFailure,
                error ? error->message : fallback);
}

std::string Token() {
  static std::atomic<std::uint64_t> sequence{0};
  return "huxerui_" + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

void Close(GDBusConnection* bus, const char* path, const char* interface) {
  g_dbus_connection_call(bus, portal_name, path, interface, "Close", nullptr, nullptr,
                         G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, nullptr, nullptr);
}

template<class Parameters>
Variant Request(GDBusConnection* bus, const PortalContext& context, const char* method, Parameters parameters,
                std::stop_token stop) {
  const auto token = Token();
  std::string sender = g_dbus_connection_get_unique_name(bus) + 1;
  std::ranges::replace(sender, '.', '_');
  auto path = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;
  struct Response {
    guint code = 2;
    Variant results = OwnVariant(nullptr);
  } response;
  // Subscribe using the path derived from the caller's token before sending the request. A fast response can arrive
  // before the method call returns its request path.
  const Subscription signal{bus, g_dbus_connection_signal_subscribe(bus, portal_name, request_interface, "Response",
      path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* args, gpointer user) {
        auto& reply = *static_cast<Response*>(user);
        GVariant* results = nullptr;
        g_variant_get(args, "(u@a{sv})", &reply.code, &results);
        reply.results = OwnVariant(results);
      }, &response, nullptr)};
  auto cancel = Own(g_cancellable_new());
  const std::stop_callback on_stop(stop, [&] { g_cancellable_cancel(cancel.get()); });
  GError* error = nullptr;
  const auto sent = OwnVariant(g_dbus_connection_call_sync(bus, portal_name, portal_path, screencast, method,
      parameters(token.c_str()), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 5000, cancel.get(), &error));
  if (!sent) {
    Close(bus, path.c_str(), request_interface);
    PortalFailure(error, "Cannot start the screencast portal request");
  }
  const char* returned_path = nullptr;
  g_variant_get(sent.get(), "(&o)", &returned_path);
  if (path != returned_path) {
    Close(bus, returned_path, request_interface);
    throw Failure(CaptureErrorCode::Unsupported, "The screencast portal does not implement predictable request handles");
  }
  const auto deadline = std::chrono::steady_clock::now() + 2min;
  while (!response.results && !stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
    context.Dispatch();
    if (!response.results) {
      std::this_thread::sleep_for(10ms);
    }
  }
  if (!response.results) {
    Close(bus, path.c_str(), request_interface);
    throw Failure(stop.stop_requested() ? CaptureErrorCode::Cancelled : CaptureErrorCode::BackendFailure, "The screencast request ended");
  }
  if (response.code) {
    throw Failure(response.code == 1 ? CaptureErrorCode::Cancelled : CaptureErrorCode::BackendFailure,
                  std::string("The screencast portal declined ") + method);
  }
  return std::move(response.results);
}

class WaylandCapture final : public Capture {
public:
  ~WaylandCapture() override {
    if (loop_started_) {
      pw_thread_loop_stop(loop_);
    }
    if (stream_) {
      pw_stream_destroy(stream_);
    }
    if (core_) {
      pw_core_disconnect(core_);
    }
    if (context_) {
      pw_context_destroy(context_);
    }
    if (loop_) {
      pw_thread_loop_destroy(loop_);
    }
    if (closed_subscription_) {
      g_dbus_connection_signal_unsubscribe(bus_.get(), closed_subscription_);
    }
    if (!session_.empty() && !closed_) {
      Close(bus_.get(), session_.c_str(), session_interface);
    }
  }

  void Start(CaptureSourceKind kind, std::stop_token stop) {
    const auto available = PortalProperty("AvailableSourceTypes");
    const auto requested = kind == CaptureSourceKind::Display ? monitor_type : kind == CaptureSourceKind::Window
        ? window_type : monitor_type | window_type;
    const auto outputs = available & requested;
    if (!outputs) {
      throw Failure(available ? CaptureErrorCode::Unsupported : CaptureErrorCode::Unavailable,
                    "The Wayland screencast portal does not offer the requested source type");
    }
    const auto cursors = PortalProperty("AvailableCursorModes");
    const auto cursor = (cursors & hidden_cursor) ? hidden_cursor
        : (cursors & metadata_cursor) ? metadata_cursor : embedded_cursor;
    bus_ = Own(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr));
    if (!bus_) {
      throw Failure(CaptureErrorCode::Unavailable, "Cannot connect to the Wayland screencast portal");
    }
    const auto session_token = Token();
    const auto created = Request(bus_.get(), portal_context_, "CreateSession", [&](const char* token) {
      GVariantBuilder options;
      g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
      g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string(session_token.c_str()));
      return g_variant_new("(a{sv})", &options);
    }, stop);
    // Accept the string form used by the portal and the object-path form returned by some implementations.
    const char* session = nullptr;
    if (!(g_variant_lookup(created.get(), "session_handle", "&s", &session) ||
          g_variant_lookup(created.get(), "session_handle", "&o", &session)) || !g_variant_is_object_path(session)) {
      throw Failure(CaptureErrorCode::BackendFailure, "The screencast portal did not return a session handle");
    }
    session_ = session;
    closed_subscription_ = g_dbus_connection_signal_subscribe(bus_.get(), portal_name, session_interface, "Closed",
        session_.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant*, gpointer user) {
          static_cast<WaylandCapture*>(user)->closed_ = true;
        }, this, nullptr);
    Request(bus_.get(), portal_context_, "SelectSources", [&](const char* token) {
      GVariantBuilder options;
      g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
      g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(outputs));
      if (cursors) {
        g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(cursor));
      }
      return g_variant_new("(oa{sv})", session_.c_str(), &options);
    }, stop);
    const auto started = Request(bus_.get(), portal_context_, "Start", [&](const char* token) {
      GVariantBuilder options;
      g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
      return g_variant_new("(osa{sv})", session_.c_str(), "", &options);
    }, stop);
    const auto streams = OwnVariant(g_variant_lookup_value(started.get(), "streams", G_VARIANT_TYPE("a(ua{sv})")));
    if (!streams || g_variant_n_children(streams.get()) != 1) {
      throw Failure(CaptureErrorCode::BackendFailure, "The Wayland picker did not return exactly one stream");
    }
    guint node = PW_ID_ANY, selected_type = 0;
    GVariant* properties = nullptr;
    g_variant_get_child(streams.get(), 0, "(u@a{sv})", &node, &properties);
    g_variant_lookup(properties, "source_type", "u", &selected_type);
    g_variant_unref(properties);
    window_stream_ = selected_type == window_type || (!selected_type && kind == CaptureSourceKind::Window);
    Connect(node, stop);
  }

  std::optional<CapturedFrame> Poll() override {
    portal_context_.Dispatch();
    if (closed_ || g_dbus_connection_is_closed(bus_.get())) {
      throw Failure(CaptureErrorCode::SourceLost, "The compositor closed the screencast");
    }
    // The GLib context dispatches portal messages here. The PipeWire thread loop owns the frame callbacks.
    const LoopLock lock(loop_);
    if (callback_error_) {
      std::rethrow_exception(callback_error_);
    }
    const char* error = nullptr;
    const auto state = pw_stream_get_state(stream_, &error);
    if (core_error_ || state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
      throw Failure(had_frame_ ? CaptureErrorCode::SourceLost : CaptureErrorCode::BackendFailure,
                    error ? error : "PipeWire disconnected the screencast");
    }
    if (!had_frame_ && std::chrono::steady_clock::now() >= first_frame_deadline_) {
      throw Failure(CaptureErrorCode::BackendFailure, "PipeWire did not deliver a readable video frame");
    }
    return std::exchange(latest_, std::nullopt);
  }

private:
  int OpenRemote(std::stop_token stop) {
    auto cancel = Own(g_cancellable_new());
    const std::stop_callback on_stop(stop, [&] { g_cancellable_cancel(cancel.get()); });
    GError* error = nullptr;
    GUnixFDList* descriptors = nullptr;
    const auto reply = OwnVariant(g_dbus_connection_call_with_unix_fd_list_sync(bus_.get(), portal_name, portal_path,
        screencast, "OpenPipeWireRemote", g_variant_new("(o@a{sv})", session_.c_str(),
            g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &descriptors, cancel.get(), &error));
    const auto owned = Own(descriptors);
    if (!reply || !owned) {
      PortalFailure(error, "Cannot open the authorized PipeWire remote");
    }
    gint handle = -1;
    g_variant_get(reply.get(), "(h)", &handle);
    const int fd = g_unix_fd_list_get(owned.get(), handle, &error);
    if (fd < 0) {
      PortalFailure(error, "The authorized PipeWire descriptor is invalid");
    }
    return fd;
  }

  void Connect(guint node, std::stop_token stop) {
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
    loop_ = pw_thread_loop_new("desktop-capture", nullptr);
    if (!loop_) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot allocate the PipeWire loop");
    }
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    if (!context_) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot allocate the PipeWire context");
    }
    if (pw_thread_loop_start(loop_) < 0) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot start the PipeWire loop");
    }
    loop_started_ = true;
    const LoopLock lock(loop_);
    // PipeWire takes ownership of the descriptor for the remote authorized by the portal.
    core_ = pw_context_connect_fd(context_, OpenRemote(stop), nullptr, 0);
    if (!core_) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot connect to the authorized PipeWire remote");
    }
    pw_core_add_listener(core_, &core_listener_, &core_events_, this);
    stream_ = pw_stream_new(core_, "HuxerUI Desktop Capture",
                            pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", nullptr));
    if (!stream_) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot allocate the PipeWire stream");
    }
    pw_stream_add_listener(stream_, &stream_listener_, &stream_events_, this);
    alignas(8) std::uint8_t bytes[512];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof(bytes));
    const spa_pod* format = static_cast<spa_pod*>(spa_pod_builder_add_object(&builder,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA)));
    const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);
    if (pw_stream_connect(stream_, PW_DIRECTION_INPUT, node, flags, &format, 1) < 0) {
      throw Failure(CaptureErrorCode::BackendFailure, "Cannot start the PipeWire video stream");
    }
    first_frame_deadline_ = std::chrono::steady_clock::now() + 15s;
  }

  void FormatChanged(const spa_pod* param) {
    format_ = {};
    if (!param || spa_format_video_raw_parse(param, &format_) < 0) {
      return;
    }
    alignas(8) std::uint8_t bytes[256];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof(bytes));
    // Preview and bitmap readback share CPU pixels. Negotiate buffer types that can be read without a GPU import.
    const spa_pod* params[] = {
        static_cast<spa_pod*>(spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)))),
        static_cast<spa_pod*>(spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
            SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoCrop), SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_region))))
    };
    if (pw_stream_update_params(stream_, params, 2) < 0) {
      core_error_ = true;
    }
  }

  std::optional<CapturedFrame> ReadFrame() {
    pw_buffer* newest = nullptr;
    while (auto* next = pw_stream_dequeue_buffer(stream_)) {
      if (newest) {
        pw_stream_queue_buffer(stream_, newest);
      }
      newest = next;
    }
    if (!newest) {
      return std::nullopt;
    }
    struct Requeue {
      pw_stream* stream;
      pw_buffer* buffer;
      ~Requeue() { pw_stream_queue_buffer(stream, buffer); }
    } requeue{stream_, newest};
    const auto width = format_.size.width, height = format_.size.height;
    auto* buffer = newest->buffer;
    if (!buffer || !buffer->n_datas || !width || !height || width > INT_MAX / 4 || height > INT_MAX) {
      return std::nullopt;
    }
    const auto& data = buffer->datas[0];
    if (!data.data || !data.chunk || !data.maxsize || (data.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
      return std::nullopt;
    }
    const auto stride = data.chunk->stride ? data.chunk->stride : static_cast<int>(width * 4);
    const auto offset = data.chunk->offset % data.maxsize;
    if (stride < static_cast<int>(width * 4)) {
      return std::nullopt;
    }
    const auto bytes = static_cast<std::uint64_t>(height - 1) * stride + width * 4;
    if (bytes > data.chunk->size || bytes > data.maxsize - offset) {
      return std::nullopt;
    }
    // The compositor can describe a visible rectangle inside the negotiated buffer.
    PixelRect region{0, 0, static_cast<int>(width), static_cast<int>(height)};
    const auto* crop = static_cast<const spa_meta_region*>(
        spa_buffer_find_meta_data(buffer, SPA_META_VideoCrop, sizeof(spa_meta_region)));
    if (crop) {
      const auto [position, size] = crop->region;
      if (position.x >= 0 && position.y >= 0 && size.width && size.height &&
          static_cast<unsigned>(position.x) <= width && static_cast<unsigned>(position.y) <= height &&
          size.width <= width - position.x && size.height <= height - position.y) {
        region = {position.x, position.y, static_cast<int>(size.width), static_cast<int>(size.height)};
      }
    }
    const bool bgra = format_.format == SPA_VIDEO_FORMAT_BGRx || format_.format == SPA_VIDEO_FORMAT_BGRA;
    const bool rgba = format_.format == SPA_VIDEO_FORMAT_RGBx || format_.format == SPA_VIDEO_FORMAT_RGBA;
    if (!bgra && !rgba) {
      return std::nullopt;
    }
    const bool alpha = window_stream_ && (format_.format == SPA_VIDEO_FORMAT_BGRA ||
                                           format_.format == SPA_VIDEO_FORMAT_RGBA);
    const auto* pixels = static_cast<const std::byte*>(data.data) + offset;
    had_frame_ = true;
    return CapturedFrame{CopyPixels(region.width, region.height,
        pixels + static_cast<std::size_t>(region.y) * stride + region.x * 4, stride, alpha, bgra), {}};
  }

  bool core_error_ = false;
  std::exception_ptr callback_error_;
  std::optional<CapturedFrame> latest_;

  static constexpr pw_core_events core_events_ = [] {
    pw_core_events events{};
    events.version = PW_VERSION_CORE_EVENTS;
    events.error = [](void* self, uint32_t id, int, int, const char*) {
      if (id == PW_ID_CORE) {
        static_cast<WaylandCapture*>(self)->core_error_ = true;
      }
    };
    return events;
  }();
  static constexpr pw_stream_events stream_events_ = [] {
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.param_changed = [](void* self, uint32_t id, const spa_pod* param) {
      if (id == SPA_PARAM_Format) {
        static_cast<WaylandCapture*>(self)->FormatChanged(param);
      }
    };
    events.process = [](void* self) {
      auto& capture = *static_cast<WaylandCapture*>(self);
      try {
        if (auto frame = capture.ReadFrame()) {
          capture.latest_ = std::move(frame);
        }
      } catch (...) {
        capture.callback_error_ = std::current_exception();
      }
    };
    return events;
  }();

  PortalContext portal_context_;
  Object<GDBusConnection> bus_ = Own<GDBusConnection>(nullptr);
  std::string session_;
  guint closed_subscription_ = 0;
  bool closed_ = false;
  pw_thread_loop* loop_ = nullptr;
  bool loop_started_ = false;
  pw_context* context_ = nullptr;
  pw_core* core_ = nullptr;
  pw_stream* stream_ = nullptr;
  spa_hook core_listener_{}, stream_listener_{};
  spa_video_info_raw format_{};
  std::chrono::steady_clock::time_point first_frame_deadline_;
  bool had_frame_ = false;
  bool window_stream_ = false;
};

} // namespace

CaptureCapabilities WaylandCapabilities() {
  const auto types = PortalProperty("AvailableSourceTypes");
  return {CaptureBackend::Wayland, (types & monitor_type) != 0, (types & window_type) != 0,
          (types & (monitor_type | window_type)) != 0, false, false};
}

std::unique_ptr<Capture> OpenWayland(const CaptureSource& source, std::stop_token stop) {
  auto capture = std::make_unique<WaylandCapture>();
  capture->Start(source.kind, stop);
  return capture;
}

} // namespace huxerui::desktop_capture::detail
