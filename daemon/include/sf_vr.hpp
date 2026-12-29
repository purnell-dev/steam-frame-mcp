#pragma once

#include "sf_math.hpp"
#include "sf_spatial.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sf {

struct PoseSample {
  bool valid = false;
  Vec3 position;
  Quat orientation;
  Mat34 matrix;
};

// OpenVR ETrackingResult values. Names match vr::ETrackingResult.
constexpr int kTrackingResultUninitialized = 1;
constexpr int kTrackingResultCalibratingInProgress = 100;
constexpr int kTrackingResultCalibratingOutOfRange = 101;
constexpr int kTrackingResultRunningOk = 200;
constexpr int kTrackingResultRunningOutOfRange = 201;
constexpr int kTrackingResultFallbackRotationOnly = 300;

inline const char* tracking_result_name(int result) {
  switch (result) {
    case kTrackingResultUninitialized:
      return "Uninitialized";
    case kTrackingResultCalibratingInProgress:
      return "Calibrating_InProgress";
    case kTrackingResultCalibratingOutOfRange:
      return "Calibrating_OutOfRange";
    case kTrackingResultRunningOk:
      return "Running_OK";
    case kTrackingResultRunningOutOfRange:
      return "Running_OutOfRange";
    case kTrackingResultFallbackRotationOnly:
      return "Fallback_RotationOnly";
    default:
      return "Unknown";
  }
}

struct ControllerSample {
  std::string role;  // left, right
  bool connected = false;
  PoseSample pose;
  int tracking_result = kTrackingResultUninitialized;
  Vec3 origin;
  Vec3 direction{0.f, 0.f, -1.f};
  bool tip_calibrated = false;  // true when origin/direction use the render-model "tip"
  OverlayHit hit;
  bool trigger = false;
  bool grip = false;
  bool grip_touched = false;
  bool menu = false;
  float trigger_value = 0.f;
  float grip_value = 0.f;
  // Thumbstick / trackpad Y in [-1, 1]. Positive is forward/up on the pad.
  float stick_y = 0.f;
};

constexpr const char* kControllerTipComponent = "tip";

struct OverlaySample {
  std::string key;
  std::string name;
  bool visible = false;
  float width_m = 1.f;
  std::string transform_type;  // Absolute, DashboardTab, ...
  PoseSample pose;             // from GetTransformForOverlayCoordinates center
  bool used_overlay_coordinates = true;
  uint32_t flags = 0;
  uint32_t sort_order = 0;
  uint64_t steam_frame_flags = 0;
  float height_m = 0.f;  // 0 means 16:9 from width_m
};

// Public OpenVR overlay flags used by MCP overlays. Values match openvr.h.
constexpr uint32_t kOverlayFlagSortWithNonSceneOverlays = 1u << 14;
constexpr uint32_t kOverlayFlagVisibleInDashboard = 1u << 15;
constexpr uint32_t kOverlayFlagHideLaserIntersection = 1u << 19;
constexpr uint32_t kOverlayFlagIsPremultiplied = 1u << 21;
constexpr uint32_t kOverlayFlagMultiCursor = 1u << 28;
constexpr uint32_t kOverlayFlagNoBackside = 1u << 29;
// VREvent_FocusLeave (older headers) / VREvent_MouseLeave (newer headers) == 304.
constexpr uint32_t kVrEventMouseLeave = 304u;
// Steam Frame compositor bits reported by `vrcmd --overlays` on system.pointer
// (flags=0x300200000 is_premult, no_depth_test, no_depth_write). Public OpenVR
// 2.18 VROverlayFlags is a 32-bit enum; these bits are applied when the runtime
// overlay interface accepts a widened flag value.
constexpr uint64_t kSteamFrameOverlayNoDepthTest = 1ull << 32;
constexpr uint64_t kSteamFrameOverlayNoDepthWrite = 1ull << 33;

struct OverlayPresentConfig {
  uint32_t flags = 0;
  uint64_t steam_frame_flags = 0;
  uint32_t sort_order = 0;
};

// Callouts / drawings share one compositor sort list. Cursor family (orb, name
// pill, thought/reply bubbles) uses a much higher order so it stays on top of
// other MCP overlays and typical dashboard chrome.
constexpr uint32_t kMcpOverlaySortOrder = 100u;
constexpr uint32_t kMcpCursorSortOrder = 10000u;

inline OverlayPresentConfig mcp_overlay_present_config(bool cursor) {
  OverlayPresentConfig cfg;
  // Same sort bucket for every MCP overlay so SetOverlaySortOrder actually
  // compares cursor family vs callout cards / floating MCP overlays.
  cfg.flags = kOverlayFlagVisibleInDashboard | kOverlayFlagHideLaserIntersection |
              kOverlayFlagSortWithNonSceneOverlays;
  cfg.sort_order = cursor ? kMcpCursorSortOrder : kMcpOverlaySortOrder;
  if (cursor) {
    cfg.steam_frame_flags = kSteamFrameOverlayNoDepthTest | kSteamFrameOverlayNoDepthWrite;
  }
  return cfg;
}

inline OverlayPresentConfig mcp_overlay_present_config_for_key(const std::string& key) {
  return mcp_overlay_present_config(is_cursor_family_overlay_key(key));
}

struct OverlayTexture {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> rgba;  // width * height * 4
};

// Steam Frame HMD projection raw values (live on SteamVR 2.19.7) used as mock
// defaults and as a fallback when OpenVR properties are unavailable.
struct HmdProjection {
  struct Eye {
    float left = -1.f;
    float right = 1.f;
    float top = -1.f;
    float bottom = 1.f;
    float eye_to_head_x = 0.f;
  };
  Eye left_eye;
  Eye right_eye;
  float screenshot_fov_h_deg = 85.f;
  float screenshot_fov_v_deg = 85.f;
};

inline HmdProjection steam_frame_default_projection() {
  HmdProjection p;
  p.left_eye.left = -1.670f;
  p.left_eye.right = 1.206f;
  p.left_eye.top = -1.722f;
  p.left_eye.bottom = 1.175f;
  p.left_eye.eye_to_head_x = -0.03478f;
  p.right_eye.left = -1.206f;
  p.right_eye.right = 1.670f;
  p.right_eye.top = -1.722f;
  p.right_eye.bottom = 1.175f;
  p.right_eye.eye_to_head_x = 0.03478f;
  p.screenshot_fov_h_deg = 85.f;
  p.screenshot_fov_v_deg = 85.f;
  return p;
}

struct HeadsetViewFrame {
  bool found = false;
  bool visible = false;
  int width = 0;
  int height = 0;
  std::vector<uint8_t> rgba;
  std::string error;
};

struct VrScreenshotFrame {
  bool ok = false;
  int width = 0;
  int height = 0;
  std::string path;
  std::string stereo_path;
  std::string error;
};

constexpr const char* kHeadsetViewOverlayKey = "system.HeadsetView";
constexpr const char* kToastDefaultOverlayKey = "steam.frame.mcp.scenegraph";
constexpr const char* kToastFallbackOverlayKey = "steam.frame.mcp.toast";
constexpr const char* kToastFallbackOverlayName = "Frame MCP Toast";
// OpenVR k_unNotificationTextMaxSize is 256 including the terminating NUL.
constexpr size_t kToastTextMaxBytes = 255;

inline std::string truncate_toast_text(const std::string& text,
                                       size_t max_bytes = kToastTextMaxBytes) {
  if (text.size() <= max_bytes) return text;
  size_t n = max_bytes;
  while (n > 0 && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) {
    --n;
  }
  return text.substr(0, n);
}

struct ToastResult {
  bool ok = false;
  uint32_t notification_id = 0;
  std::string error;
};

// One rectangle of an overlay intersection mask, in overlay texture pixels.
struct OverlayMaskRect {
  float x = 0.f;  // left
  float y = 0.f;  // top
  float w = 0.f;
  float h = 0.f;
};

struct OverlayMouseEvent {
  bool down = false;
  bool up = false;
  bool focus_leave = false;
  std::string role;  // "left", "right", or "" if unspecified
  // Laser hit in overlay GL UV space (bottom-left origin), when the event carried it.
  bool has_uv = false;
  float u = 0.f;
  float v = 0.f;
};

class VrBackend {
 public:
  virtual ~VrBackend() = default;
  virtual bool init(std::string* error) = 0;
  virtual void shutdown() = 0;
  virtual bool ready() const = 0;
  virtual const char* name() const = 0;

  virtual PoseSample hmd_pose() = 0;
  // Overlay ray-hits allocate OpenVR IPC (and used to spawn `vrcmd`). Idle ticks
  // must pass false; spatial_state and other RPC readers pass true / default.
  virtual std::vector<ControllerSample> controllers(bool compute_overlay_hits = true) = 0;
  virtual ChaperoneBounds chaperone(bool* used_file_fallback) = 0;
  virtual std::vector<OverlaySample> overlays() = 0;
  virtual HmdProjection hmd_projection() = 0;
  virtual HeadsetViewFrame read_headset_view() = 0;
  virtual VrScreenshotFrame capture_vr_screenshot(const std::string& output_path,
                                                  bool keep_stereo = false) = 0;

  virtual bool create_overlay(const std::string& key, const std::string& name, float width_m,
                              std::string* error) = 0;
  virtual bool set_overlay_texture(const std::string& key, const OverlayTexture& tex,
                                   std::string* error) = 0;
  virtual bool set_overlay_transform(const std::string& key, const Mat34& transform,
                                     std::string* error) = 0;
  // IVROverlay::SetOverlayTransformTrackedDeviceRelative. device_index 0 is the HMD
  // (vr::k_unTrackedDeviceIndex_Hmd). local is the device-to-overlay offset.
  virtual bool set_overlay_transform_tracked_device_relative(const std::string& key,
                                                             uint32_t device_index,
                                                             const Mat34& local,
                                                             std::string* error) {
    (void)key;
    (void)device_index;
    (void)local;
    if (error) *error = "tracked-device-relative overlay transform unsupported";
    return false;
  }
  virtual bool show_overlay(const std::string& key, bool visible, std::string* error) = 0;
  virtual bool set_overlay_alpha(const std::string& key, float alpha, std::string* error) = 0;
  virtual bool set_overlay_width(const std::string& key, float width_m, std::string* error) {
    (void)key;
    (void)width_m;
    if (error) *error = "set_overlay_width unsupported";
    return false;
  }
  virtual bool destroy_overlay(const std::string& key) = 0;

  // IVRSystem::TriggerHapticPulse on the named hand ("left"/"right"). Mock is a recorded no-op.
  virtual bool trigger_haptic_pulse(const std::string& role, unsigned short duration_us) {
    (void)role;
    (void)duration_us;
    return false;
  }

  // IVRNotifications_002 toast on system.toast. Never throws; mock records the call.
  virtual ToastResult show_toast(const std::string& text, const std::string& overlay_key) {
    (void)text;
    (void)overlay_key;
    ToastResult out;
    out.error = "show_toast unsupported";
    return out;
  }

  // True if a play-space reset happened since the last call (VREvent_SeatedZeroPoseReset,
  // VREvent_ChaperoneUniverseHasChanged, VREvent_ChaperoneDataHasChanged). Consumes the flag.
  virtual bool poll_playspace_reset() { return false; }

  // IVROverlay::IsDashboardVisible. Mock defaults to false.
  virtual bool dashboard_visible() { return false; }

  // Enable/disable OpenVR laser-mouse input on an overlay (dashboard-open interaction).
  virtual bool set_overlay_interactive(const std::string& key, bool interactive) {
    (void)key;
    (void)interactive;
    return false;
  }

  // Restrict which parts of an overlay the SteamVR laser can hit (pixel-space
  // rectangles, top-left origin). Empty clears the mask (whole quad hittable).
  virtual bool set_overlay_intersection_mask(const std::string& key,
                                             const std::vector<OverlayMaskRect>& rects) {
    (void)key;
    (void)rects;
    return false;
  }

  // Drain pending VREvent_MouseButtonDown/Up/FocusLeave events for an overlay.
  virtual std::vector<OverlayMouseEvent> poll_overlay_mouse(const std::string& key) {
    (void)key;
    return {};
  }
};

// Test hook for the mock backend (no-op / false on the OpenVR backend).
bool mock_queue_playspace_reset(VrBackend* backend);

std::unique_ptr<VrBackend> make_mock_backend();
std::unique_ptr<VrBackend> make_openvr_backend();

// Test hooks for the mock backend (no-ops / false on the OpenVR backend).
bool mock_set_controllers(VrBackend* backend, const std::vector<ControllerSample>& controllers);
bool mock_set_hmd(VrBackend* backend, const PoseSample& pose);
bool mock_set_dashboard_visible(VrBackend* backend, bool visible);
bool mock_push_overlay_mouse(VrBackend* backend, const std::string& key,
                             const OverlayMouseEvent& ev);
bool mock_overlay_mask(VrBackend* backend, const std::string& key,
                       std::vector<OverlayMaskRect>* out);
float mock_overlay_width(VrBackend* backend, const std::string& key);
bool mock_overlay_visible(VrBackend* backend, const std::string& key);
int mock_haptic_count(VrBackend* backend);
std::string mock_haptic_role(VrBackend* backend);
unsigned short mock_haptic_duration_us(VrBackend* backend);
int mock_toast_count(VrBackend* backend);
std::string mock_toast_text(VrBackend* backend);
std::string mock_toast_overlay_key(VrBackend* backend);
uint32_t mock_toast_notification_id(VrBackend* backend);

// Call counters for idle-tick / dirty-flag tests. OpenVR backend returns false.
struct MockVrStats {
  int overlay_creates = 0;
  int overlay_destroys = 0;
  int overlay_texture_uploads = 0;
  int overlay_transform_sets = 0;
  int overlay_tracked_relative_sets = 0;
  int overlay_show_calls = 0;
  int overlay_alpha_sets = 0;
  int overlay_width_sets = 0;
  int overlay_list_calls = 0;
  int controller_calls = 0;
  int controller_hit_scans = 0;
  int chaperone_calls = 0;
  int hmd_pose_calls = 0;
};

bool mock_vr_stats(VrBackend* backend, MockVrStats* out);
bool mock_reset_vr_stats(VrBackend* backend);
bool mock_overlay_tracked_relative(VrBackend* backend, const std::string& key, uint32_t* device_out,
                                   Mat34* local_out);

// Parse chaperone_info.vrchap JSON text into standing-space AABB.
bool parse_vrchap(const std::string& text, ChaperoneBounds* out, std::string* error);
bool load_vrchap_file(const std::string& path, ChaperoneBounds* out, std::string* error);
bool chaperone_looks_like_standby_stub(float width, float depth);

}  // namespace sf
