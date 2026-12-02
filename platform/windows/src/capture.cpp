#include "capture_internal.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <utility>

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <roapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <huxerui/windows/external_texture.h>
#include <huxerui/windows/platform_registry.h>

namespace huxerui::desktop_capture {
namespace {

using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;

class DpiContext {
public:
  // Query Win32 geometry in the same physical pixel space used by Windows Graphics Capture.
  DpiContext() : previous_(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
  ~DpiContext() {
    if (previous_) {
      SetThreadDpiAwarenessContext(previous_);
    }
  }
private:
  DPI_AWARENESS_CONTEXT previous_;
};

class Apartment {
public:
  Apartment() { winrt::check_hresult(RoInitialize(RO_INIT_MULTITHREADED)); }
  ~Apartment() { RoUninitialize(); }
};

Rect Bounds(const RECT& rect) {
  return {static_cast<float>(rect.left), static_cast<float>(rect.top),
          static_cast<float>(rect.right - rect.left), static_cast<float>(rect.bottom - rect.top)};
}

std::optional<Rect> MonitorBounds(HMONITOR monitor) {
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info)) {
    return std::nullopt;
  }
  return Bounds(info.rcMonitor);
}

std::optional<Rect> WindowBounds(HWND window) {
  RECT rect{};
  if (!IsWindow(window) || FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect)))) {
    return std::nullopt;
  }
  return Bounds(rect);
}

bool SupportsExclusion() {
  // WDA_EXCLUDEFROMCAPTURE has exclusion semantics starting with Windows 10 version 2004.
  using VersionFunction = LONG (WINAPI*)(OSVERSIONINFOW*);
  const auto version = reinterpret_cast<VersionFunction>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
  OSVERSIONINFOW info{};
  info.dwOSVersionInfoSize = sizeof(info);
  return version && version(&info) == 0 && info.dwBuildNumber >= 19041;
}

template<class Class, class Interface>
auto CaptureFactory() {
  // The named overload avoids caching an activation pointer beyond a worker's COM apartment.
  return winrt::get_activation_factory<Interface>(winrt::name_of<Class>());
}

bool CaptureAvailable() {
  return CaptureFactory<GraphicsCaptureSession, IGraphicsCaptureSessionStatics>().IsSupported();
}

bool SupportsCapture() {
  // An existing STA returns RPC_E_CHANGED_MODE and can still query the activation factory.
  // Only a successful RoInitialize call acquires an apartment reference to balance.
  const auto hr = RoInitialize(RO_INIT_MULTITHREADED);
  if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
    return false;
  }
  bool supported = false;
  try {
    supported = CaptureAvailable();
  } catch (const winrt::hresult_error&) {
  }
  if (SUCCEEDED(hr)) {
    RoUninitialize();
  }
  return supported;
}

constexpr wchar_t affinity_property[] = L"HuxerUI.DesktopCapture.AffinityLease";
// Windows applies display affinity to the window itself. Concurrent sessions share one exclusion per HWND.
struct AffinityRecord {
  DWORD previous = 0;
  std::size_t users = 0;
};
std::mutex affinity_mutex;
std::map<HWND, AffinityRecord> affinities;

class Exclusions {
public:
  ~Exclusions() {
    std::scoped_lock lock(affinity_mutex);
    for (HWND window : windows_) {
      auto entry = affinities.find(window);
      if (entry == affinities.end() || --entry->second.users != 0) {
        continue;
      }
      // The property identifies the original window if Windows has recycled its HWND.
      // Preserve affinity changes made by the application while capture was active.
      if (GetPropW(window, affinity_property) == &entry->second) {
        DWORD affinity = 0;
        if (GetWindowDisplayAffinity(window, &affinity) && affinity == WDA_EXCLUDEFROMCAPTURE) {
          SetWindowDisplayAffinity(window, entry->second.previous);
        }
        RemovePropW(window, affinity_property);
      }
      affinities.erase(entry);
    }
  }

  void Add(NativeWindowId target) {
    const auto window = reinterpret_cast<HWND>(target.id);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != GetCurrentProcessId() || GetAncestor(window, GA_ROOT) != window) {
      throw detail::Failure(CaptureErrorCode::Unsupported, "Exclusion requires an owned top-level window");
    }
    std::scoped_lock lock(affinity_mutex);
    if (std::ranges::find(windows_, window) != windows_.end()) {
      return;
    }
    windows_.reserve(windows_.size() + 1);
    auto [entry, inserted] = affinities.try_emplace(window);
    if (inserted) {
      auto& record = entry->second;
      if (!GetWindowDisplayAffinity(window, &record.previous) || !SetPropW(window, affinity_property, &record) ||
          !SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE)) {
        RemovePropW(window, affinity_property);
        affinities.erase(entry);
        throw detail::Failure(CaptureErrorCode::Unsupported, "Windows rejected the window exclusion");
      }
    } else if (GetPropW(window, affinity_property) != &entry->second) {
      throw detail::Failure(CaptureErrorCode::Unsupported, "The exclusion window changed during capture");
    }
    ++entry->second.users;
    windows_.push_back(window);
  }

  void Check() const {
    std::scoped_lock lock(affinity_mutex);
    for (const auto window : windows_) {
      // A destroyed window has nothing to exclude.
      if (!IsWindow(window)) {
        continue;
      }
      DWORD affinity = 0;
      const auto entry = affinities.find(window);
      if (entry == affinities.end() || GetPropW(window, affinity_property) != &entry->second ||
          !GetWindowDisplayAffinity(window, &affinity) || affinity != WDA_EXCLUDEFROMCAPTURE) {
        throw detail::Failure(CaptureErrorCode::Unsupported, "Window exclusion is no longer active");
      }
    }
  }

private:
  std::vector<HWND> windows_;
};

class WindowsCapture final : public detail::Capture {
public:
  WindowsCapture(CaptureSource source, const CaptureSessionOptions& options) : source_(std::move(source)) {
    if (!CaptureAvailable()) {
      throw detail::Failure(CaptureErrorCode::Unavailable, "Windows Graphics Capture is unavailable");
    }
    if (source_.kind == CaptureSourceKind::Display && !options.exclude.empty()) {
      if (!SupportsExclusion()) {
        throw detail::Failure(CaptureErrorCode::Unsupported, "Window exclusion requires Windows 10 version 2004 or later");
      }
      for (const auto& window : options.exclude) {
        exclusions_.Add(window);
      }
    }

    constexpr UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    auto hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION,
                               device_.put(), nullptr, context_.put());
    if (FAILED(hr)) {
      winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0,
                                            D3D11_SDK_VERSION, device_.put(), nullptr, context_.put()));
    }
    auto dxgi = device_.as<IDXGIDevice>();
    winrt::com_ptr<::IInspectable> device;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), device.put()));
    capture_device_ = device.as<IDirect3DDevice>();

    auto interop = CaptureFactory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    if (source_.kind == CaptureSourceKind::Display) {
      winrt::check_hresult(interop->CreateForMonitor(reinterpret_cast<HMONITOR>(source_.id),
          winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item_)));
    } else {
      winrt::check_hresult(interop->CreateForWindow(reinterpret_cast<HWND>(source_.id),
          winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item_)));
    }
    const auto closed = closed_;
    closed_event_ = item_.Closed(winrt::auto_revoke, [closed](const auto&, const auto&) {
      closed->store(true, std::memory_order_release);
    });
    size_ = item_.Size();
    auto factory = CaptureFactory<Direct3D11CaptureFramePool, IDirect3D11CaptureFramePoolStatics2>();
    pool_ = factory.CreateFreeThreaded(capture_device_, format_, 2, size_);
    session_ = pool_.CreateCaptureSession(item_);
    if (const auto cursor = session_.try_as<IGraphicsCaptureSession2>()) {
      cursor.IsCursorCaptureEnabled(false);
    }
    session_.StartCapture();
  }

  ~WindowsCapture() override {
    try {
      session_.Close();
      pool_.Close();
    } catch (const winrt::hresult_error&) {
    }
  }

  std::optional<CapturedFrame> Poll() override {
    exclusions_.Check();
    if (closed_->load(std::memory_order_acquire)) {
      throw detail::Failure(CaptureErrorCode::SourceLost, "Windows closed the capture source");
    }
    const auto bounds = source_.kind == CaptureSourceKind::Display
        ? MonitorBounds(reinterpret_cast<HMONITOR>(source_.id))
        : WindowBounds(reinterpret_cast<HWND>(source_.id));
    if (!bounds) {
      throw detail::Failure(CaptureErrorCode::SourceLost, "The selected monitor or window no longer exists");
    }
    auto frame = pool_.TryGetNextFrame();
    if (!frame) {
      // Report current placement even when Windows has no new pixels to deliver.
      return CapturedFrame{{}, bounds};
    }
    if (auto next = pool_.TryGetNextFrame()) {
      frame = std::move(next);
    }
    const auto size = frame.ContentSize();
    if (size.Width <= 0 || size.Height <= 0) {
      return std::nullopt;
    }
    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    winrt::com_ptr<ID3D11Texture2D> gpu;
    winrt::check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), gpu.put_void()));
    D3D11_TEXTURE2D_DESC desc{};
    gpu->GetDesc(&desc);
    Bitmap bitmap;
    if (desc.Width >= static_cast<UINT>(size.Width) && desc.Height >= static_cast<UINT>(size.Height)) {
      bitmap = Read(gpu.get(), size);
    }
    if (size.Width != size_.Width || size.Height != size_.Height) {
      // Return the frame before recreating the pool that owns its surface.
      frame.Close();
      pool_.Recreate(capture_device_, format_, 2, size);
      size_ = size;
    }
    return CapturedFrame{std::move(bitmap), bounds};
  }

private:
  Bitmap Read(ID3D11Texture2D* gpu, SizeInt32 size) {
    if (!staging_ || size.Width != staging_size_.Width || size.Height != staging_size_.Height) {
      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = size.Width;
      desc.Height = size.Height;
      desc.MipLevels = desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_STAGING;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging_ = nullptr;
      winrt::check_hresult(device_->CreateTexture2D(&desc, nullptr, staging_.put()));
      staging_size_ = size;
    }
    const D3D11_BOX box{0, 0, 0, static_cast<UINT>(size.Width), static_cast<UINT>(size.Height), 1};
    context_->CopySubresourceRegion(staging_.get(), 0, 0, 0, 0, gpu, 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(context_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped));
    struct Unmap {
      ID3D11DeviceContext* context;
      ID3D11Texture2D* texture;
      ~Unmap() { context->Unmap(texture, 0); }
    } unmap{context_.get(), staging_.get()};
    return detail::CopyPixels(size.Width, size.Height, mapped.pData, mapped.RowPitch, source_.kind == CaptureSourceKind::Window);
  }

  static constexpr auto format_ = DirectXPixelFormat::B8G8R8A8UIntNormalized;
  Apartment apartment_;
  DpiContext dpi_;
  Exclusions exclusions_;
  CaptureSource source_;
  winrt::com_ptr<ID3D11Device> device_;
  winrt::com_ptr<ID3D11DeviceContext> context_;
  winrt::com_ptr<ID3D11Texture2D> staging_;
  IDirect3DDevice capture_device_{nullptr};
  GraphicsCaptureItem item_{nullptr};
  GraphicsCaptureItem::Closed_revoker closed_event_;
  Direct3D11CaptureFramePool pool_{nullptr};
  GraphicsCaptureSession session_{nullptr};
  SizeInt32 size_{}, staging_size_{};
  std::shared_ptr<std::atomic<bool>> closed_ = std::make_shared<std::atomic<bool>>(false);
};

} // namespace

CaptureCapabilities QueryCapabilities() {
  const bool supported = SupportsCapture();
  return {CaptureBackend::Windows, supported, supported, false, true, supported && SupportsExclusion()};
}

std::vector<CaptureSource> EnumerateSources() {
  if (!SupportsCapture()) {
    return {};
  }
  DpiContext dpi;
  std::vector<CaptureSource> sources;
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
    auto& list = *reinterpret_cast<std::vector<CaptureSource>*>(data);
    if (auto bounds = MonitorBounds(monitor)) {
      list.push_back({CaptureBackend::Windows, CaptureSourceKind::Display, reinterpret_cast<std::uintptr_t>(monitor),
                      "Display " + std::to_string(list.size() + 1), bounds});
    }
    return TRUE;
  }, reinterpret_cast<LPARAM>(&sources));
  EnumWindows([](HWND window, LPARAM data) -> BOOL {
    if (!IsWindowVisible(window) || IsIconic(window) || (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
      return TRUE;
    }
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
      return TRUE;
    }
    wchar_t title[512];
    const int count = GetWindowTextW(window, title, static_cast<int>(std::size(title)));
    if (count > 0) {
      auto& list = *reinterpret_cast<std::vector<CaptureSource>*>(data);
      list.push_back({CaptureBackend::Windows, CaptureSourceKind::Window, reinterpret_cast<std::uintptr_t>(window),
                      winrt::to_string(std::wstring_view(title, count)), WindowBounds(window)});
    }
    return TRUE;
  }, reinterpret_cast<LPARAM>(&sources));
  return sources;
}

std::optional<DesktopWindowPlacement> LocateWindow(const WindowHandle& window) {
  const auto hwnd = windows::GetPlatformWindow(window);
  DpiContext dpi;
  RECT rect{};
  POINT top_left{};
  if (!hwnd || !GetClientRect(hwnd, &rect) || !ClientToScreen(hwnd, &top_left)) {
    return std::nullopt;
  }
  OffsetRect(&rect, top_left.x, top_left.y);
  const auto dpi_value = GetDpiForWindow(hwnd);
  return DesktopWindowPlacement{{CaptureBackend::Windows, reinterpret_cast<std::uintptr_t>(hwnd)}, Bounds(rect),
                         dpi_value ? dpi_value / 96.0F : 1.0F};
}

std::unique_ptr<detail::Capture> detail::OpenCapture(const CaptureSource& source, const CaptureSessionOptions& options,
                                                   std::stop_token) {
  if (source.backend != CaptureBackend::Windows || !source.id ||
      (source.kind != CaptureSourceKind::Display && source.kind != CaptureSourceKind::Window)) {
    throw Failure(CaptureErrorCode::Unsupported, "Select a Windows display or window");
  }
  try {
    return std::make_unique<WindowsCapture>(source, options);
  } catch (const winrt::hresult_error& error) {
    throw Failure(error.code() == E_ACCESSDENIED ? CaptureErrorCode::PermissionDenied : CaptureErrorCode::BackendFailure,
                  winrt::to_string(error.message()));
  }
}

std::shared_ptr<ExternalTexture> detail::PublishPreview(std::shared_ptr<ExternalTexture> texture, const Bitmap& bitmap) {
  const auto size = bitmap.IntrinsicSize();
  if (!texture || texture->IntrinsicSize() != size) {
    texture = std::make_shared<windows::PixelTexture>(size);
  }
  static_cast<windows::PixelTexture&>(*texture).Publish({
      static_cast<int>(bitmap.PixelWidth()), static_cast<int>(bitmap.PixelHeight()), bitmap.PixelWidth() * 4ULL,
      windows::PixelFormat::Rgba8888, bitmap.Pixels()
  });
  return texture;
}

} // namespace huxerui::desktop_capture
