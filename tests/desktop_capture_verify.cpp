#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

#include <huxerui/desktop_capture.h>

#ifdef _WIN32
#include <windows.h>
#include <dwmapi.h>
#else
#include <xcb/xcb.h>
#endif

namespace {

namespace capture = huxerui::desktop_capture;
using namespace std::chrono_literals;
using huxerui::Rect;
using Rgb = std::array<unsigned, 3>;
constexpr Rgb red{220, 17, 32}, blue{14, 32, 220}, green{18, 205, 51};
constexpr int fixture_width = 240, fixture_height = 160, overlay_size = 42;

void Require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

#ifdef _WIN32
void Pump() {
  MSG msg;
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
}

class Tile {
public:
  Tile(int x, int y, int width, int height, Rgb color, bool topmost = false) : color_(color) {
    WNDCLASSW cls{};
    cls.lpfnWndProc = Procedure;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"HuxerUI.DesktopCapture.Verify";
    RegisterClassW(&cls);
    window_ = CreateWindowExW(topmost ? WS_EX_TOPMOST : 0, cls.lpszClassName, L"Desktop capture fixture",
                              WS_POPUP | WS_VISIBLE, x, y, width, height, nullptr, nullptr, cls.hInstance, this);
    Require(window_ != nullptr, "Cannot create the fixture window");
    UpdateWindow(window_);
    DwmFlush();
  }
  ~Tile() { DestroyWindow(window_); }
  std::uintptr_t Id() const { return reinterpret_cast<std::uintptr_t>(window_); }
  void Move(int x, int y) {
    SetWindowPos(window_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    DwmFlush();
  }
  void Color(Rgb color) {
    color_ = color;
    InvalidateRect(window_, nullptr, false);
    UpdateWindow(window_);
    DwmFlush();
  }
  bool Restored() const {
    DWORD affinity = 0;
    return GetWindowDisplayAffinity(window_, &affinity) && affinity == WDA_NONE;
  }
private:
  static LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_NCCREATE) {
      const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
      SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    if (message == WM_PAINT) {
      auto* tile = reinterpret_cast<Tile*>(GetWindowLongPtrW(window, GWLP_USERDATA));
      PAINTSTRUCT paint;
      HDC dc = BeginPaint(window, &paint);
      const auto& [r, g, b] = tile->color_;
      auto brush = CreateSolidBrush(RGB(r, g, b));
      FillRect(dc, &paint.rcPaint, brush);
      DeleteObject(brush);
      EndPaint(window, &paint);
      return 0;
    }
    return DefWindowProcW(window, message, wp, lp);
  }
  Rgb color_;
  HWND window_ = nullptr;
};

#else
void Pump() {}

class Tile {
public:
  Tile(int x, int y, int width, int height, Rgb color, bool = false)
      : connection_(xcb_connect(nullptr, nullptr), xcb_disconnect) {
    Require(!xcb_connection_has_error(connection_.get()), "Cannot connect to the fixture X server");
    const auto* screen = xcb_setup_roots_iterator(xcb_get_setup(connection_.get())).data;
    id_ = xcb_generate_id(connection_.get());
    const std::uint32_t pixel = NativeColor(color);
    xcb_create_window(connection_.get(), XCB_COPY_FROM_PARENT, id_, screen->root, x, y, width, height, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL, &pixel);
    xcb_map_window(connection_.get(), id_);
    xcb_flush(connection_.get());
  }
  std::uintptr_t Id() const { return id_; }
  void Move(int x, int y) {
    const std::uint32_t values[]{static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)};
    xcb_configure_window(connection_.get(), id_, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, values);
    xcb_flush(connection_.get());
  }
  void Color(Rgb color) {
    const auto pixel = NativeColor(color);
    xcb_change_window_attributes(connection_.get(), id_, XCB_CW_BACK_PIXEL, &pixel);
    xcb_clear_area(connection_.get(), false, id_, 0, 0, 0, 0);
    xcb_flush(connection_.get());
  }
  bool Restored() const { return true; }
private:
  static std::uint32_t NativeColor(Rgb value) { return (value[0] << 16) | (value[1] << 8) | value[2]; }
  std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> connection_;
  xcb_window_t id_ = 0;
};
#endif

template<class Ready>
void Wait(capture::DesktopCaptureSession& session, Ready ready, const char* description) {
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < deadline) {
    Pump();
    if (const auto status = session.GetStatus(); status.state == capture::CaptureSessionState::Failed) {
      throw std::runtime_error(status.message);
    }
    if (ready()) {
      return;
    }
    std::this_thread::sleep_for(20ms);
  }
  throw std::runtime_error(description);
}

std::optional<Rgb> CenterColor(capture::DesktopCaptureSession& session, capture::CaptureRegion region) {
  auto frame = session.LatestFrame();
  auto bitmap = frame ? frame->ReadBitmap(region) : std::nullopt;
  if (!bitmap) {
    return std::nullopt;
  }
  auto bytes = bitmap->Pixels();
  const auto center = (static_cast<std::size_t>(bitmap->PixelHeight() / 2) * bitmap->PixelWidth() +
                       bitmap->PixelWidth() / 2) * 4;
  return Rgb{std::to_integer<unsigned>(bytes[center]), std::to_integer<unsigned>(bytes[center + 1]),
             std::to_integer<unsigned>(bytes[center + 2])};
}

bool HasColor(capture::DesktopCaptureSession& session, capture::CaptureRegion region, Rgb color) {
  const auto observed = CenterColor(session, region);
  if (!observed) {
    return false;
  }
  for (std::size_t i = 0; i < color.size(); ++i) {
    if (std::abs(static_cast<int>((*observed)[i]) - static_cast<int>(color[i])) > 5) {
      return false;
    }
  }
  return true;
}

void VerifyGeometry() {
  capture::CapturedFrame frame{huxerui::Bitmap::FromRgba8(300, 200, huxerui::Bytes(300 * 200 * 4)),
                       Rect{-200, 40, 150, 100}};
  Require(frame.PixelsFor(capture::CaptureRegion::InDesktop({-210, 60, 20, 15})) == capture::PixelRect{0, 40, 20, 30},
          "Desktop clipping or 2x mapping failed");
  frame.desktop_bounds = Rect{100, -50, 240, 160};
  Require(frame.PixelsFor(capture::CaptureRegion::InDesktop({110, -40, 10, 10})) == capture::PixelRect{12, 12, 13, 13},
          "Fractional 1.25x mapping or negative-origin math failed");
  Require(frame.PixelsFor(capture::CaptureRegion::Normalized({0.25F, 0.5F, 0.25F, 0.25F})) ==
              capture::PixelRect{75, 100, 75, 50}, "Normalized crop failed");
  frame.desktop_bounds.reset();
  Require(!frame.PixelsFor(capture::CaptureRegion::InDesktop({0, 0, 10, 10})), "Missing placement was treated as valid");
  const capture::DesktopWindowPlacement placement{{}, {-320, -100, 500, 200}, 1.25F};
  Require(placement.ToDesktop({20, 40, 80, 32}) == Rect{-295, -50, 100, 40}, "Client DIP conversion failed");
}

void Verify() {
  VerifyGeometry();
#ifdef _WIN32
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  const auto caps = capture::QueryCapabilities();
  const auto sources = capture::EnumerateSources();
  const auto display = std::ranges::find_if(sources, [](const auto& source) {
    return source.kind == capture::CaptureSourceKind::Display && source.desktop_bounds &&
        source.desktop_bounds->width >= 450 && source.desktop_bounds->height >= 350;
  });
  Require(display != sources.end(), "This verification requires a display of at least 450 × 350 pixels");
  const int x = static_cast<int>(display->desktop_bounds->x) + 100;
  const int y = static_cast<int>(display->desktop_bounds->y) + 100;
  Tile background(x, y, fixture_width, fixture_height, red, true);
  Tile overlay(x + 20, y + 20, overlay_size, overlay_size, green, true);
  const auto region_at = [&](int offset) {
    return capture::CaptureRegion::InDesktop({static_cast<float>(x + offset), static_cast<float>(y + 20),
                                       overlay_size, overlay_size});
  };
  auto region = region_at(20);
  const capture::NativeWindowId target{caps.backend, overlay.Id()};

  if (caps.backend == capture::CaptureBackend::X11) {
    auto rejected = capture::DesktopCaptureSession::Start(*display, {.exclude = {target}});
    std::this_thread::sleep_for(100ms);
    Require(rejected->GetStatus().error == capture::CaptureErrorCode::Unsupported, "X11 exclusion was not rejected");
    std::cout << "PASS X11 exclusion capability and rejection\n";
  }
  auto session = capture::DesktopCaptureSession::Start(*display, {.region = region, .preview = true,
      .exclude = caps.exclude_own_windows ? std::vector{target} : std::vector<capture::NativeWindowId>{}});
  const auto expected = caps.exclude_own_windows ? red : green;
  Wait(*session, [&] { return session->Preview().revision && HasColor(*session, region, expected); },
       "The initial crop did not contain the expected pixel color");
  if (caps.exclude_own_windows) {
    std::cout << "PASS display exclusion reveals covered pixels\n";
  }
  const auto preview = session->Preview();
  Require(preview.texture && preview.texture->Revision() > 0, "No ExternalTexture frame was published");
  for (int i = 0; i < 15; ++i) {
    Pump();
    std::this_thread::sleep_for(20ms);
  }
  Require(session->Preview().revision == preview.revision, "A stationary crop was republished");
  std::cout << "PASS stationary crop keeps its revision\n";

  overlay.Move(x + 100, y + 20);
  region = region_at(100);
  session->SetRegion(region);
  Wait(*session, [&] {
    const auto latest = session->Preview();
    return latest.revision > preview.revision && latest.crop && preview.crop &&
        latest.crop->x - preview.crop->x == 80 && HasColor(*session, region, expected);
  }, "Moving the sampling area did not update the crop");
  std::cout << "PASS moving the overlay and region updates the crop\n";

  const auto fixed = region_at(180);
  session->SetRegion(fixed);
  Wait(*session, [&] {
    auto view = session->Preview();
    const auto frame = session->LatestFrame();
    return view.crop && frame && view.crop == frame->PixelsFor(fixed) && HasColor(*session, fixed, red);
  }, "Cannot sample the uncovered background");
  const auto before = session->Preview().revision;
  background.Color(blue);
  Wait(*session, [&] { return session->Preview().revision > before && HasColor(*session, fixed, blue); },
       "Changing only the background did not publish the new color");
  std::cout << "PASS background-only changes update preview and Bitmap\n";
  session->Stop();
  Require(overlay.Restored(), "Previous window display affinity was not restored");

  auto window = capture::DesktopCaptureSession::Start(
      {caps.backend, capture::CaptureSourceKind::Window, background.Id(), "Fixture", {}});
  Wait(*window, [&] { return HasColor(*window, capture::CaptureRegion::Normalized({0.39F, 0.15F, 0.1F, 0.1F}), blue); },
       "The isolated window frame included its occluder or had the wrong color");
  std::cout << "PASS selected window stays isolated when covered\n";
}

#ifndef _WIN32
void VerifyWayland() {
  VerifyGeometry();
  const auto caps = capture::QueryCapabilities();
  Require(caps.backend == capture::CaptureBackend::Wayland && caps.displays && caps.system_picker &&
          !caps.desktop_coordinates && !caps.exclude_own_windows, "Unexpected Wayland capabilities");
  auto session = capture::DesktopCaptureSession::Start(
      {caps.backend, capture::CaptureSourceKind::Display}, {.preview = true});
  const auto first = capture::CaptureRegion::Normalized({0.25F, 0.25F, 0.25F, 0.25F});
  Wait(*session, [&] { return session->Preview().revision != 0; }, "The Wayland stream delivered no preview frame");
  if (!HasColor(*session, first, red)) {
    const auto color = CenterColor(*session, first);
    if (color) {
      std::cout << "The first crop was RGB " << (*color)[0] << ", " << (*color)[1] << ", " << (*color)[2] << '\n';
    }
    Wait(*session, [&] { return HasColor(*session, first, red); }, "The Wayland picker did not deliver the red display");
  }
  Require(!session->LatestFrame()->desktop_bounds, "Wayland supplied global desktop placement");
  session->SetRegion(first);
  Wait(*session, [&] { return session->Preview().revision > 1; }, "Wayland did not publish the normalized selection");
  const auto revision = session->Preview().revision;
  std::this_thread::sleep_for(300ms);
  Require(session->Preview().revision == revision, "A stationary Wayland crop was republished");
  std::cout << "PASS Wayland portal, PipeWire, normalized crop and stationary revision\n";
  std::cout << "READY for the fixture background to turn blue\n";
  Wait(*session, [&] { return session->Preview().revision > revision && HasColor(*session, first, blue); },
       "Wayland did not publish the changed background");
  std::cout << "PASS Wayland background-only changes update preview and Bitmap\n";
}
#endif

} // namespace

int main(int argc, char** argv) {
  std::cout << std::unitbuf;
  try {
#ifndef _WIN32
    if (argc == 2 && std::string_view(argv[1]) == "--wayland") {
      VerifyWayland();
      return 0;
    }
#else
    static_cast<void>(argc);
    static_cast<void>(argv);
#endif
    Verify();
  } catch (const std::exception& failure) {
    std::cerr << "FAIL " << failure.what() << '\n';
    return 1;
  }
}
