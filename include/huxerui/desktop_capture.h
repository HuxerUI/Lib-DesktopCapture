#pragma once

/// @file
/// @brief Desktop source discovery, region selection, frame readback, and live HuxerUI previews.

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <huxerui/bitmap.h>
#include <huxerui/external_texture.h>
#include <huxerui/geometry.h>

namespace huxerui {
class WindowHandle;

namespace desktop_capture {

/// @brief Capture backend selected for the current desktop session.
enum class CaptureBackend {
  Unavailable, ///< No supported desktop backend was detected.
  Windows,     ///< Windows Graphics Capture.
  MacOS,       ///< ScreenCaptureKit.
  X11,         ///< X11 display capture and XComposite window capture.
  Wayland,     ///< The XDG Desktop Portal ScreenCast interface and PipeWire.
};

/// @brief Kind of source to capture or offer in the system source picker.
enum class CaptureSourceKind {
  Display,         ///< One display.
  Window,          ///< One window.
  DisplayOrWindow, ///< Offer both kinds in the system source picker.
};

/// @brief Snapshot of the capture features available on the current desktop.
///
/// Capture permission, source availability, and individual window exclusions are checked when a session starts.
struct CaptureCapabilities {
  /// Capture backend associated with this snapshot.
  CaptureBackend backend = CaptureBackend::Unavailable;
  /// Whether a display can be selected for capture.
  bool displays = false;
  /// Whether an individual window can be selected for capture.
  bool windows = false;
  /// Whether DesktopCaptureSession::Start() opens the system source picker to select a source.
  bool system_picker = false;
  /// Whether the backend exposes a desktop coordinate space for window placement and region mapping.
  bool desktop_coordinates = false;
  /// Whether display capture supports excluding specified windows owned by the current process.
  bool exclude_own_windows = false;
};

/// @brief Description of an enumerated source or a request to select one in the system source picker.
///
/// Desktop bounds use a top-left origin. Windows uses physical pixels, macOS uses Quartz points, and X11 uses root
/// window pixels. Origins may be negative. Re-enumerate sources when the display layout or window list changes.
struct CaptureSource {
  /// Backend that supplied the source or will open the picker.
  CaptureBackend backend = CaptureBackend::Unavailable;
  /// Selected source kind or set of kinds to offer in the picker.
  CaptureSourceKind kind = CaptureSourceKind::Display;
  /// Backend-provided display or window identifier, scoped to the current desktop. Use zero for a picker request.
  std::uintptr_t id = 0;
  /// Display label for a source list. Labels may change and multiple sources may share the same label.
  std::string name;
  /// Desktop bounds at enumeration time, if available. Wayland picker entries leave this empty.
  std::optional<Rect> desktop_bounds;
};

/// @brief Non-owning identifier of a window managed by the operating system or window server.
///
/// Obtain it from LocateWindow() for an attached HuxerUI window. The identifier is scoped to its backend and desktop
/// and may become invalid or be reused after the window closes.
struct NativeWindowId {
  /// Backend that interprets the identifier.
  CaptureBackend backend = CaptureBackend::Unavailable;
  /// HWND, CGWindowID, or X11 window ID encoded as an integer. Zero denotes an empty identifier.
  std::uintptr_t id = 0;

  bool operator==(const NativeWindowId&) const = default;
};

/// @brief Snapshot of an attached window's client area and scale in desktop coordinates.
///
/// Query the placement again as the window moves, resizes, or changes DPI.
struct DesktopWindowPlacement {
  /// Identifier of the window whose client area was queried.
  NativeWindowId window;
  /// Bounds of the client area in the backend's desktop units.
  Rect desktop_client_bounds;
  /// Desktop units per HuxerUI DIP for this window at the time of the query.
  float desktop_units_per_dip = 1.0F;

  /// @brief Converts a client-relative rectangle from HuxerUI DIPs to desktop coordinates.
  /// @param client_dips Rectangle relative to the top-left corner of the client area.
  /// @return The translated and scaled rectangle in the backend's desktop units, without clipping.
  Rect ToDesktop(Rect client_dips) const;
};

/// @brief Queries capture and placement features for the current desktop.
///
/// In a GTK application, call on its application thread so the query uses GTK's active display backend.
/// @return Current feature availability, independent of capture authorization.
CaptureCapabilities QueryCapabilities();

/// @brief Lists capture sources that are currently visible to the backend.
///
/// In a GTK application, call on its application thread. A Wayland picker entry presents the system source picker
/// when passed to DesktopCaptureSession::Start().
/// @return Descriptions of displays and windows where available, or a Wayland picker entry for the supported kinds.
/// Returns an empty list when the backend exposes no sources.
std::vector<CaptureSource> EnumerateSources();

/// @brief Reads the client bounds and scale of an attached HuxerUI window.
///
/// Call on the HuxerUI application thread after the platform window has been created.
/// @param window Handle for the window to query.
/// @return Its placement, or std::nullopt when the window is unavailable or the backend cannot expose global placement.
/// @throws std::logic_error If the SDK rejects access from a thread other than the window's application thread.
std::optional<DesktopWindowPlacement> LocateWindow(const WindowHandle& window);

/// @brief Integer crop in frame pixels, measured from the top-left corner of the full frame.
struct PixelRect {
  /// First included column.
  int x = 0;
  /// First included row.
  int y = 0;
  /// Number of included columns.
  int width = 0;
  /// Number of included rows.
  int height = 0;

  bool operator==(const PixelRect&) const = default;
};

/// @brief Request for a rectangular part of a capture source.
///
/// The origin is at the top left in each coordinate space. CapturedFrame::PixelsFor() resolves the request and clips
/// it to the frame's pixel grid.
struct CaptureRegion {
  /// @brief Coordinate system used by a region request.
  enum class CoordinateSpace {
    Full,       ///< Entire captured frame.
    Pixels,     ///< Coordinates in the captured frame's pixel grid.
    Normalized, ///< Fractional coordinates across the full frame.
    Desktop,    ///< Coordinates in the backend's desktop space.
  };

  /// Coordinate space of the request.
  CoordinateSpace space = CoordinateSpace::Full;
  /// Origin and extent in the selected space. A region with CoordinateSpace::Full covers the entire frame.
  Rect bounds;

  bool operator==(const CaptureRegion&) const = default;

  /// @brief Creates a region in frame pixels.
  /// @param bounds Rectangle relative to the top-left pixel of the frame. Fractional edges are allowed.
  /// @return A pixel-space region.
  static CaptureRegion InPixels(Rect bounds) { return {CoordinateSpace::Pixels, bounds}; }

  /// @brief Creates a region using fractions of the full frame width and height.
  /// @param bounds Rectangle in fractional coordinates, with zero at the top or left and one at the bottom or right.
  /// @return A normalized region. When mapping from a fitted image view, use the displayed image bounds.
  static CaptureRegion Normalized(Rect bounds) { return {CoordinateSpace::Normalized, bounds}; }

  /// @brief Creates a region in the backend's desktop coordinates.
  /// @param bounds Desktop rectangle in the coordinate system used by CaptureSource::desktop_bounds and
  /// DesktopWindowPlacement::desktop_client_bounds.
  /// @return A desktop-space region that resolves on frames with desktop bounds.
  static CaptureRegion InDesktop(Rect bounds) { return {CoordinateSpace::Desktop, bounds}; }
};

/// @brief Snapshot of the full capture source with immutable pixel storage retained independently of the session.
struct CapturedFrame {
  /// Full frame as top-down, straight-alpha RGBA8 pixels. Capture sessions publish at scale 1.
  Bitmap pixels;
  /// Desktop bounds associated with these pixels. Wayland frames leave this empty.
  std::optional<Rect> desktop_bounds;
  /// Session-local revision starting at one. It advances when the full frame's pixels or desktop bounds change.
  std::uint64_t revision = 0;

  /// @brief Resolves a region to the frame's pixel grid.
  /// @param region Region to map. The default covers the full frame.
  /// @return The intersecting pixel rectangle, rounded outward to include touched pixels. Returns std::nullopt for
  /// invalid bounds, an empty intersection, missing pixels, or a desktop-space request without desktop bounds.
  std::optional<PixelRect> PixelsFor(CaptureRegion region = {}) const;

  /// @brief Reads pixels from the retained frame.
  /// @param region Region to read. The default covers the full frame.
  /// @return A bitmap with the frame's scale, or std::nullopt when PixelsFor() yields no rectangle. A full-frame
  /// read shares pixel storage. A smaller crop copies its pixels.
  std::optional<Bitmap> ReadBitmap(CaptureRegion region = {}) const;
};

/// @brief Lifecycle of a capture session.
enum class CaptureSessionState {
  Starting,  ///< Opening the source, waiting for selection, or waiting for the first frame.
  Capturing, ///< At least one frame was published and the session remains active.
  Stopped,   ///< The session completed a requested stop.
  Failed,    ///< Capture ended with the error reported in CaptureSessionStatus.
};

/// @brief Capture failure categories suitable for programmatic handling.
enum class CaptureErrorCode {
  None,             ///< No failure is reported.
  Unavailable,      ///< The backend or a required desktop service is unavailable.
  Unsupported,      ///< The backend cannot honor the requested source, format, or exclusion.
  PermissionDenied, ///< The operating system or desktop service denied capture access.
  Cancelled,        ///< The source picker was dismissed or its request was cancelled.
  SourceLost,       ///< The selected source closed, disappeared, or disconnected during capture.
  BackendFailure,   ///< A capture or publication error without a more specific category.
};

/// @brief Snapshot of the session lifecycle and its diagnostic information.
struct CaptureSessionStatus {
  /// Latest lifecycle state published by the capture worker.
  CaptureSessionState state = CaptureSessionState::Starting;
  /// Failure category when state is CaptureSessionState::Failed.
  CaptureErrorCode error = CaptureErrorCode::None;
  /// Human-readable diagnostic text. Use error for programmatic handling.
  std::string message;
};

/// @brief Settings for opening one capture session.
struct CaptureSessionOptions {
  /// Initial preview crop. The session retains the full source frame for readback.
  CaptureRegion region;
  /// Whether to publish the selected crop to an ExternalTexture.
  bool preview = false;
  /// Worker wait after each poll, clamped to at least 10 milliseconds. A new preview region can wake it early.
  std::chrono::milliseconds interval{33};
  /// Windows to omit from display capture. Use identifiers from the same backend and desktop as the source.
  /// The session fails if a required exclusion cannot be applied. Window capture already isolates the selected target.
  /// Listing that target as an exclusion is invalid. Wayland picker sessions require an empty exclusion list.
  std::vector<NativeWindowId> exclude;
};

/// @brief Preview publication metadata and a reference to its live texture.
///
/// The crop and revision are copied at the time of the query. The texture can continue to receive new pixels.
struct CapturePreviewSnapshot {
  /// Live HuxerUI texture for the crop. Empty until the first publication or while the crop lies outside the frame.
  std::shared_ptr<ExternalTexture> texture;
  /// Rectangle displayed by the texture, measured in pixels of the full frame.
  std::optional<PixelRect> crop;
  /// Preview revision starting at zero. It advances when the crop moves, its pixels change, or the crop is cleared.
  std::uint64_t revision = 0;
};

/// @brief Owns one selected source and retains its latest full frame.
///
/// Capture and preview publication run on a worker thread. The public methods synchronize access to the session.
/// Keep the session alive for the duration of each call. A CapturedFrame returned by LatestFrame() retains its pixels
/// independently.
class DesktopCaptureSession {
public:
  /// @brief Starts a worker that opens a selected source or presents the system source picker.
  /// @param source Capture source or system picker entry obtained from EnumerateSources().
  /// @param options Preview settings, polling interval, and required exclusions.
  /// @return An owning session. Query GetStatus() for asynchronous capture startup and failures.
  /// @throws std::system_error If the capture worker cannot be created.
  static std::unique_ptr<DesktopCaptureSession> Start(CaptureSource source, CaptureSessionOptions options = {});

  ~DesktopCaptureSession();
  DesktopCaptureSession(const DesktopCaptureSession&) = delete;
  DesktopCaptureSession& operator=(const DesktopCaptureSession&) = delete;

  /// @brief Changes the region published to the preview.
  /// @param region New region to apply on the worker. LatestFrame() continues to provide the full source frame.
  void SetRegion(CaptureRegion region);

  /// @brief Reads the latest lifecycle state and error information.
  /// @return A status snapshot. Starting remains visible until the first frame is published or startup ends.
  CaptureSessionStatus GetStatus() const;

  /// @brief Retains the latest full capture frame.
  /// @return A frame snapshot, or std::nullopt before the first capture. The last frame remains available after Stop().
  std::optional<CapturedFrame> LatestFrame() const;

  /// @brief Reads the latest preview texture, crop, and revision.
  /// @return A preview snapshot. Update the image binding when the texture identity changes, such as when the crop
  /// resizes or re-enters the frame. The same texture receives subsequent pixel publications at that size.
  CapturePreviewSnapshot Preview() const;

  /// @brief Requests a stop and joins the capture worker.
  ///
  /// This call can block while the backend releases capture resources. Calling it again has no effect.
  void Stop();

private:
  struct Impl;
  explicit DesktopCaptureSession(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

} // namespace desktop_capture
} // namespace huxerui
