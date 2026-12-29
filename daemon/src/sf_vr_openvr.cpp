#include "sf_vr.hpp"

#include "sf_json.hpp"
#include "scenegraph.hpp"

#include "sf_png.hpp"
#include "sf_overlay_tex.hpp"

#include <openvr.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace sf {
namespace {

// `vrcmd --overlays` is a separate OpenVR client. Each launch creates
// `/dev/shm/u*-Shm_*` IPC segments that vrserver does not free. Never spawn it
// from the 16 ms tick loop; cache keys and reuse them for laser hit tests.
constexpr float kVrcmdOverlayCacheS = 10.f;

void unlink_quiet(const std::string& path) {
  if (path.empty()) return;
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

Mat34 from_hmd(const vr::HmdMatrix34_t& in) {
  Mat34 out;
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 4; ++c) {
      out.m[r][c] = in.m[r][c];
    }
  }
  return out;
}

vr::HmdMatrix34_t to_hmd(const Mat34& in) {
  vr::HmdMatrix34_t out;
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 4; ++c) {
      out.m[r][c] = in.m[r][c];
    }
  }
  return out;
}

PoseSample pose_from_matrix(const Mat34& m, bool valid) {
  PoseSample s;
  s.valid = valid;
  s.matrix = m;
  s.position = mat_translation(m);
  s.orientation = mat_to_quat(m);
  return s;
}

const char* transform_type_name(vr::VROverlayTransformType t) {
  switch (t) {
    case vr::VROverlayTransform_Absolute:
      return "Absolute";
    case vr::VROverlayTransform_TrackedDeviceRelative:
      return "TrackedDeviceRelative";
    case vr::VROverlayTransform_TrackedComponent:
      return "TrackedComponent";
    case vr::VROverlayTransform_Cursor:
      return "Cursor";
    case vr::VROverlayTransform_DashboardTab:
      return "DashboardTab";
    case vr::VROverlayTransform_DashboardThumb:
      return "DashboardThumb";
    case vr::VROverlayTransform_Mountable:
      return "Mountable";
    default:
      return "Unknown";
  }
}

std::string run_capture(const std::string& cmd) {
  std::string out;
  FILE* fp = popen(cmd.c_str(), "r");
  if (!fp) return out;
  char buf[512];
  while (fgets(buf, sizeof(buf), fp)) {
    out += buf;
  }
  pclose(fp);
  return out;
}

std::string find_vrcmd() {
  if (const char* env = std::getenv("STEAMVR_VRCMD")) {
    if (access(env, X_OK) == 0) return env;
  }
  const char* candidates[] = {
      "/opt/steamvr/bin/linuxarm64/vrcmd",
      "/opt/steamvr/bin/linux64/vrcmd",
  };
  for (const char* c : candidates) {
    if (access(c, X_OK) == 0) return c;
  }
  return {};
}

std::vector<std::string> parse_vrcmd_overlay_keys(const std::string& listing) {
  std::vector<std::string> keys;
  std::istringstream in(listing);
  std::string line;
  while (std::getline(in, line)) {
    if (line.size() < 3 || line[0] != '\'') continue;
    const auto end = line.find('\'', 1);
    if (end == std::string::npos) continue;
    keys.push_back(line.substr(1, end - 1));
  }
  return keys;
}

std::string default_vrchap_path() {
  if (const char* home = std::getenv("HOME")) {
    return std::string(home) + "/.config/openvr/config/chaperone_info.vrchap";
  }
  return {};
}

const char* notification_error_name(vr::EVRNotificationError err) {
  switch (err) {
    case vr::VRNotificationError_OK:
      return "OK";
    case vr::VRNotificationError_InvalidNotificationId:
      return "InvalidNotificationId";
    case vr::VRNotificationError_NotificationQueueFull:
      return "NotificationQueueFull";
    case vr::VRNotificationError_InvalidOverlayHandle:
      return "InvalidOverlayHandle";
    case vr::VRNotificationError_SystemWithUserValueAlreadyExists:
      return "SystemWithUserValueAlreadyExists";
    default:
      // ServiceUnavailable (104) only exists in newer OpenVR headers; the
      // SteamVR runtime headers installed on the Frame predate it.
      return static_cast<int>(err) == 104 ? "ServiceUnavailable" : "Unknown";
  }
}

const char* screenshot_error_name(vr::EVRScreenshotError err) {
  switch (err) {
    case vr::VRScreenshotError_None:
      return "None";
    case vr::VRScreenshotError_RequestFailed:
      return "RequestFailed";
    case vr::VRScreenshotError_IncompatibleVersion:
      return "IncompatibleVersion";
    case vr::VRScreenshotError_NotFound:
      return "NotFound";
    case vr::VRScreenshotError_BufferTooSmall:
      return "BufferTooSmall";
    case vr::VRScreenshotError_ScreenshotAlreadyInProgress:
      return "ScreenshotAlreadyInProgress";
    default:
      return "Unknown";
  }
}

class OpenVrBackend : public VrBackend {
 public:
  bool init(std::string* error) override {
    vr::EVRInitError err = vr::VRInitError_None;
    vr::VR_Init(&err, vr::VRApplication_Overlay);
    if (err != vr::VRInitError_None) {
      if (error) {
        *error = vr::VR_GetVRInitErrorAsEnglishDescription(err);
      }
      return false;
    }
    if (!vr::VROverlay() || !vr::VRSystem()) {
      if (error) *error = "OpenVR overlay/system interface unavailable";
      vr::VR_Shutdown();
      return false;
    }
    ready_ = true;
    return true;
  }

  void shutdown() override {
    if (!ready_) return;
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& kv : handles_) {
      vr::VROverlay()->DestroyOverlay(kv.second);
    }
    handles_.clear();
    for (auto& kv : texture_files_) {
      for (const std::string& path : kv.second.release_all()) unlink_quiet(path);
    }
    texture_files_.clear();
    vr::VR_Shutdown();
    ready_ = false;
  }

  bool ready() const override { return ready_; }
  const char* name() const override { return "openvr"; }

  bool dashboard_visible() override {
    return vr::VROverlay() && vr::VROverlay()->IsDashboardVisible();
  }

  PoseSample hmd_pose() override {
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0.f, poses,
                                                    vr::k_unMaxTrackedDeviceCount);
    const auto& hmd = poses[vr::k_unTrackedDeviceIndex_Hmd];
    return pose_from_matrix(from_hmd(hmd.mDeviceToAbsoluteTracking), hmd.bPoseIsValid);
  }

  HmdProjection hmd_projection() override {
    HmdProjection p = steam_frame_default_projection();
    if (!vr::VRSystem()) return p;
    auto fill_eye = [&](vr::EVREye eye, HmdProjection::Eye* dst) {
      float l = dst->left, r = dst->right, t = dst->top, b = dst->bottom;
      vr::VRSystem()->GetProjectionRaw(eye, &l, &r, &t, &b);
      dst->left = l;
      dst->right = r;
      dst->top = t;
      dst->bottom = b;
      const vr::HmdMatrix34_t e2h = vr::VRSystem()->GetEyeToHeadTransform(eye);
      dst->eye_to_head_x = e2h.m[0][3];
    };
    fill_eye(vr::Eye_Left, &p.left_eye);
    fill_eye(vr::Eye_Right, &p.right_eye);
    vr::ETrackedPropertyError perr = vr::TrackedProp_Success;
    const float fov_h = vr::VRSystem()->GetFloatTrackedDeviceProperty(
        vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_ScreenshotHorizontalFieldOfViewDegrees_Float, &perr);
    if (perr == vr::TrackedProp_Success && fov_h > 1.f) p.screenshot_fov_h_deg = fov_h;
    perr = vr::TrackedProp_Success;
    const float fov_v = vr::VRSystem()->GetFloatTrackedDeviceProperty(
        vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_ScreenshotVerticalFieldOfViewDegrees_Float, &perr);
    if (perr == vr::TrackedProp_Success && fov_v > 1.f) p.screenshot_fov_v_deg = fov_v;
    return p;
  }

  HeadsetViewFrame read_headset_view() override {
    HeadsetViewFrame out;
    if (!vr::VROverlay()) {
      out.error = "overlay interface unavailable";
      return out;
    }
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    auto err = vr::VROverlay()->FindOverlay(vr::k_pchHeadsetViewOverlayKey, &handle);
    if (err != vr::VROverlayError_None) {
      out.error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return out;
    }
    out.found = true;
    out.visible = vr::VROverlay()->IsOverlayVisible(handle);

    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<uint8_t> buf(static_cast<size_t>(2048) * 1280u * 4u);
    err = vr::VROverlay()->GetOverlayImageData(handle, buf.data(), static_cast<uint32_t>(buf.size()),
                                               &w, &h);
    if (err == vr::VROverlayError_ArrayTooSmall && w > 0 && h > 0) {
      buf.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
      err = vr::VROverlay()->GetOverlayImageData(handle, buf.data(), static_cast<uint32_t>(buf.size()),
                                                 &w, &h);
    }
    if (err != vr::VROverlayError_None) {
      out.error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return out;
    }
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    const size_t nbytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    if (buf.size() > nbytes) buf.resize(nbytes);
    out.rgba = std::move(buf);
    return out;
  }

  VrScreenshotFrame capture_vr_screenshot(const std::string& output_path,
                                          bool keep_stereo) override {
    VrScreenshotFrame out;
    if (!vr::VRScreenshots()) {
      out.error = "screenshots interface unavailable";
      return out;
    }
    std::string dir;
    std::string err;
    if (!make_screenshot_temp_dir(&dir, &err)) {
      out.error = err.empty() ? "mkdtemp failed" : err;
      return out;
    }
    const std::string preview_base = (std::filesystem::path(dir) / "preview").string();
    const std::string vr_base = (std::filesystem::path(dir) / "stereo").string();
    vr::ScreenshotHandle_t handle = vr::k_unScreenshotHandleInvalid;
    auto ss_err = vr::VRScreenshots()->TakeStereoScreenshot(&handle, preview_base.c_str(),
                                                            vr_base.c_str());
    if (ss_err == vr::VRScreenshotError_ScreenshotAlreadyInProgress) {
      usleep(50000);
      ss_err = vr::VRScreenshots()->TakeStereoScreenshot(&handle, preview_base.c_str(),
                                                         vr_base.c_str());
    }
    if (ss_err != vr::VRScreenshotError_None) {
      out.error = screenshot_error_name(ss_err);
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
      return out;
    }
    if (!settle_vr_screenshot(preview_base, vr_base, dir, output_path, &out.width, &out.height,
                              &out.error, /*defer_cleanup=*/true, keep_stereo, &out.stereo_path)) {
      return out;
    }
    out.ok = true;
    out.path = output_path;
    return out;
  }

  std::vector<ControllerSample> controllers(bool compute_overlay_hits) override {
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0.f, poses,
                                                    vr::k_unMaxTrackedDeviceCount);
    return {
        sample_hand("left", vr::TrackedControllerRole_LeftHand, poses, compute_overlay_hits),
        sample_hand("right", vr::TrackedControllerRole_RightHand, poses, compute_overlay_hits),
    };
  }

  ChaperoneBounds chaperone(bool* used_file_fallback) override {
    if (used_file_fallback) *used_file_fallback = false;
    float sx = 0.f, sz = 0.f;
    bool live_ok = false;
    vr::HmdQuad_t play_rect{};
    bool have_rect = false;
    if (vr::VRChaperone()) {
      live_ok = vr::VRChaperone()->GetPlayAreaSize(&sx, &sz);
      have_rect = vr::VRChaperone()->GetPlayAreaRect(&play_rect);
    }
    ChaperoneBounds bounds = chaperone_from_play_area(sx > 0.f ? sx : 2.f, sz > 0.f ? sz : 2.f);
    if (have_rect) {
      for (int i = 0; i < 4; ++i) {
        bounds.play_rect[i] = {play_rect.vCorners[i].v[0], play_rect.vCorners[i].v[1],
                               play_rect.vCorners[i].v[2]};
      }
      bounds.has_play_rect = true;
    }

    if (vr::VRChaperoneSetup()) {
      uint32_t count = 0;
      vr::VRChaperoneSetup()->GetLiveCollisionBoundsInfo(nullptr, &count);
      if (count > 0) {
        std::vector<vr::HmdQuad_t> quads(count);
        if (vr::VRChaperoneSetup()->GetLiveCollisionBoundsInfo(quads.data(), &count)) {
          bool any = false;
          float min_x = 0, max_x = 0, min_z = 0, max_z = 0;
          for (uint32_t i = 0; i < count; ++i) {
            for (int k = 0; k < 4; ++k) {
              const float x = quads[i].vCorners[k].v[0];
              const float z = quads[i].vCorners[k].v[2];
              if (!any) {
                min_x = max_x = x;
                min_z = max_z = z;
                any = true;
              } else {
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
                min_z = std::min(min_z, z);
                max_z = std::max(max_z, z);
              }
            }
          }
          if (any) {
            bounds.min_x = min_x;
            bounds.max_x = max_x;
            bounds.min_z = min_z;
            bounds.max_z = max_z;
            bounds.valid = true;
          }
        }
      }
    }

    const bool stub = !live_ok || chaperone_looks_like_standby_stub(sx, sz);
    if (stub) {
      ChaperoneBounds file_bounds;
      std::string err;
      const std::string path = default_vrchap_path();
      if (!path.empty() && load_vrchap_file(path, &file_bounds, &err)) {
        if (used_file_fallback) *used_file_fallback = true;
        return file_bounds;
      }
    }
    return bounds;
  }

  std::vector<OverlaySample> overlays() override {
    const std::vector<std::string> keys = overlay_keys(/*refresh_external=*/true);

    std::vector<OverlaySample> out;
    std::map<std::string, bool> seen;
    for (const auto& key : keys) {
      if (seen[key]) continue;
      seen[key] = true;
      vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
      if (vr::VROverlay()->FindOverlay(key.c_str(), &handle) != vr::VROverlayError_None) {
        continue;
      }
      OverlaySample sample;
      sample.key = key;
      char name[vr::k_unVROverlayMaxNameLength] = {0};
      vr::VROverlay()->GetOverlayName(handle, name, sizeof(name));
      sample.name = name;
      sample.visible = vr::VROverlay()->IsOverlayVisible(handle);
      vr::VROverlay()->GetOverlayWidthInMeters(handle, &sample.width_m);
      vr::VROverlayTransformType ttype = vr::VROverlayTransform_Invalid;
      vr::VROverlay()->GetOverlayTransformType(handle, &ttype);
      sample.transform_type = transform_type_name(ttype);
      // DashboardTab overlays return WrongTransformType from GetOverlayTransformAbsolute.
      // Always read the 3D pose from overlay coordinates at the center.
      vr::HmdVector2_t uv;
      uv.v[0] = 0.5f;
      uv.v[1] = 0.5f;
      vr::HmdMatrix34_t mat{};
      const auto pose_err = vr::VROverlay()->GetTransformForOverlayCoordinates(
          handle, vr::TrackingUniverseStanding, uv, &mat);
      sample.used_overlay_coordinates = true;
      sample.pose = pose_from_matrix(from_hmd(mat), pose_err == vr::VROverlayError_None);
      uint32_t flags = 0;
      vr::VROverlay()->GetOverlayFlags(handle, &flags);
      sample.flags = flags;
      uint32_t sort_order = 0;
      vr::VROverlay()->GetOverlaySortOrder(handle, &sort_order);
      sample.sort_order = sort_order;
      out.push_back(sample);
    }
    return out;
  }

  bool create_overlay(const std::string& key, const std::string& name, float width_m,
                      std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    auto err = vr::VROverlay()->FindOverlay(key.c_str(), &handle);
    if (err != vr::VROverlayError_None) {
      err = vr::VROverlay()->CreateOverlay(key.c_str(), name.c_str(), &handle);
    }
    if (err != vr::VROverlayError_None) {
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return false;
    }
    vr::VROverlay()->SetOverlayWidthInMeters(handle, width_m);
    vr::VROverlay()->SetOverlayAlpha(handle, 1.0f);
    vr::VROverlay()->SetOverlayColor(handle, 1.0f, 1.0f, 1.0f);
    const OverlayPresentConfig cfg = mcp_overlay_present_config_for_key(key);
    auto set_flag = [&](uint32_t bit, bool enabled) {
      vr::VROverlay()->SetOverlayFlag(handle, static_cast<vr::VROverlayFlags>(bit), enabled);
    };
    set_flag(kOverlayFlagVisibleInDashboard, true);
    set_flag(kOverlayFlagHideLaserIntersection, true);
    set_flag(kOverlayFlagNoBackside, false);
    set_flag(kOverlayFlagSortWithNonSceneOverlays,
             (cfg.flags & kOverlayFlagSortWithNonSceneOverlays) != 0);
    if (cfg.steam_frame_flags & kSteamFrameOverlayNoDepthTest) {
      // Public OpenVR 2.18 VROverlayFlags is 32-bit, so bits 32/33 cannot be named in
      // the enum. When a Steam Frame runtime widens the flag type, apply the same
      // no_depth_test / no_depth_write bits that system.pointer uses (0x300200000).
      if constexpr (sizeof(vr::VROverlayFlags) >= 8) {
        vr::VROverlay()->SetOverlayFlag(
            handle, static_cast<vr::VROverlayFlags>(kSteamFrameOverlayNoDepthTest), true);
        vr::VROverlay()->SetOverlayFlag(
            handle, static_cast<vr::VROverlayFlags>(kSteamFrameOverlayNoDepthWrite), true);
      }
    }
    vr::VROverlay()->SetOverlaySortOrder(handle, cfg.sort_order);
    handles_[key] = handle;
    return true;
  }

  bool set_overlay_texture(const std::string& key, const OverlayTexture& tex,
                           std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(key);
    if (it == handles_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    // Steam Frame's vrclient leaks one shared-memory block per SetOverlayRaw call
    // and refuses new blocks after 200 ("Refusing to create memory block because
    // 201 blocks are already outstanding"), returning VROverlayError_RequestFailed.
    // The marquee re-uploads the cursor texture many times per second, so the
    // cursor and bubbles went permanently invisible. SetOverlayFromFile does not
    // allocate those blocks. SteamVR caches file textures by path, so every upload
    // gets a fresh, monotonically increasing path (<pid>_<key>_<seq>.png). The
    // previous scheme alternated two paths, and once both were cached a 3rd+
    // upload could show a stale texture.
    if (tex.width <= 0 || tex.height <= 0 ||
        tex.rgba.size() < static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height) * 4) {
      if (error) *error = "invalid overlay texture";
      return false;
    }
    OverlayTextureFiles& files = texture_files_[key];
    const std::string path =
        overlay_texture_png_path(key, static_cast<long>(getpid()), files.next_seq());
    const std::string tmp = path + ".tmp.png";
    if (!write_png_rgba(tmp, tex.width, tex.height, tex.rgba.data(), error)) return false;
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
      unlink_quiet(tmp);
      if (error) *error = "failed to stage overlay texture png";
      return false;
    }
    auto err = vr::VROverlay()->SetOverlayFromFile(it->second, path.c_str());
    if (err != vr::VROverlayError_None) {
      unlink_quiet(path);
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return false;
    }
    // Keep this upload and the one before it; unlink anything older.
    for (const std::string& stale : files.commit(path)) unlink_quiet(stale);
    return true;
  }

  bool set_overlay_transform(const std::string& key, const Mat34& transform,
                             std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(key);
    if (it == handles_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    auto mat = to_hmd(transform);
    auto err = vr::VROverlay()->SetOverlayTransformAbsolute(it->second, vr::TrackingUniverseStanding,
                                                            &mat);
    if (err != vr::VROverlayError_None) {
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return false;
    }
    return true;
  }

  bool set_overlay_transform_tracked_device_relative(const std::string& key, uint32_t device_index,
                                                     const Mat34& local,
                                                     std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(key);
    if (it == handles_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    auto mat = to_hmd(local);
    auto err = vr::VROverlay()->SetOverlayTransformTrackedDeviceRelative(
        it->second, static_cast<vr::TrackedDeviceIndex_t>(device_index), &mat);
    if (err != vr::VROverlayError_None) {
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return false;
    }
    return true;
  }

  bool show_overlay(const std::string& key, bool visible, std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(key);
    if (it == handles_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    auto err = visible ? vr::VROverlay()->ShowOverlay(it->second)
                       : vr::VROverlay()->HideOverlay(it->second);
    if (err != vr::VROverlayError_None) {
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return false;
    }
    return true;
  }

  bool set_overlay_alpha(const std::string& key, float alpha, std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(key);
    if (it == handles_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    auto err = vr::VROverlay()->SetOverlayAlpha(it->second, clampf(alpha, 0.f, 1.f));
    if (err != vr::VROverlayError_None) {
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return false;
    }
    return true;
  }

  bool set_overlay_width(const std::string& key, float width_m, std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(key);
    if (it == handles_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    auto err = vr::VROverlay()->SetOverlayWidthInMeters(it->second, width_m);
    if (err != vr::VROverlayError_None) {
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return false;
    }
    return true;
  }

  bool destroy_overlay(const std::string& key) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(key);
    if (it == handles_.end()) return true;
    vr::VROverlay()->DestroyOverlay(it->second);
    handles_.erase(it);
    release_texture_files(key);
    return true;
  }

  bool set_overlay_interactive(const std::string& key, bool interactive) override {
    std::lock_guard<std::mutex> lock(mu_);
    const vr::VROverlayHandle_t handle = lookup_overlay_handle(key);
    if (handle == vr::k_ulOverlayHandleInvalid) return false;
    vr::VROverlay()->SetOverlayInputMethod(
        handle, interactive ? vr::VROverlayInputMethod_Mouse : vr::VROverlayInputMethod_None);
    vr::VROverlay()->SetOverlayFlag(
        handle, static_cast<vr::VROverlayFlags>(kOverlayFlagVisibleInDashboard), true);
    vr::VROverlay()->SetOverlayFlag(
        handle, static_cast<vr::VROverlayFlags>(kOverlayFlagHideLaserIntersection), !interactive);
    vr::VROverlay()->SetOverlayFlag(
        handle, static_cast<vr::VROverlayFlags>(kOverlayFlagMultiCursor), interactive);
    vr::VROverlay()->SetOverlayFlag(
        handle, static_cast<vr::VROverlayFlags>(kOverlayFlagNoBackside), true);
    return true;
  }

  bool set_overlay_intersection_mask(const std::string& key,
                                     const std::vector<OverlayMaskRect>& rects) override {
    std::lock_guard<std::mutex> lock(mu_);
    const vr::VROverlayHandle_t handle = lookup_overlay_handle(key);
    if (handle == vr::k_ulOverlayHandleInvalid || !vr::VROverlay()) return false;
    std::vector<vr::VROverlayIntersectionMaskPrimitive_t> prims;
    prims.reserve(rects.size());
    for (const auto& r : rects) {
      vr::VROverlayIntersectionMaskPrimitive_t p{};
      p.m_nPrimitiveType = vr::OverlayIntersectionPrimitiveType_Rectangle;
      p.m_Primitive.m_Rectangle.m_flTopLeftX = r.x;
      p.m_Primitive.m_Rectangle.m_flTopLeftY = r.y;
      p.m_Primitive.m_Rectangle.m_flWidth = r.w;
      p.m_Primitive.m_Rectangle.m_flHeight = r.h;
      prims.push_back(p);
    }
    // Zero primitives clears the mask, making the whole overlay hittable again.
    return vr::VROverlay()->SetOverlayIntersectionMask(
               handle, prims.empty() ? nullptr : prims.data(),
               static_cast<uint32_t>(prims.size())) == vr::VROverlayError_None;
  }

  std::vector<OverlayMouseEvent> poll_overlay_mouse(const std::string& key) override {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<OverlayMouseEvent> out;
    const vr::VROverlayHandle_t handle = lookup_overlay_handle(key);
    if (handle == vr::k_ulOverlayHandleInvalid || !vr::VROverlay()) return out;
    vr::VREvent_t ev{};
    for (int i = 0; i < 64 && vr::VROverlay()->PollNextOverlayEvent(handle, &ev, sizeof(ev)); ++i) {
      OverlayMouseEvent m;
      if (vr::VRSystem() && ev.trackedDeviceIndex != vr::k_unTrackedDeviceIndexInvalid) {
        const auto role =
            vr::VRSystem()->GetControllerRoleForTrackedDeviceIndex(ev.trackedDeviceIndex);
        if (role == vr::TrackedControllerRole_LeftHand) m.role = "left";
        else if (role == vr::TrackedControllerRole_RightHand) m.role = "right";
      }
      if (ev.eventType == vr::VREvent_MouseButtonDown ||
          ev.eventType == vr::VREvent_MouseButtonUp) {
        m.has_uv = true;
        m.u = ev.data.mouse.x;
        m.v = ev.data.mouse.y;
      }
      if (ev.eventType == vr::VREvent_MouseButtonDown) {
        m.down = true;
        out.push_back(std::move(m));
      } else if (ev.eventType == vr::VREvent_MouseButtonUp) {
        m.up = true;
        out.push_back(std::move(m));
      } else if (ev.eventType == kVrEventMouseLeave) {
        m.focus_leave = true;
        out.push_back(std::move(m));
      }
    }
    return out;
  }

 private:
  struct ControllerTipCache {
    vr::TrackedDeviceIndex_t idx = vr::k_unTrackedDeviceIndexInvalid;
    Mat34 tip_local{};
    bool valid = false;
  };

  // Caller must hold mu_. Does not take ownership of overlays found by key.
  vr::VROverlayHandle_t lookup_overlay_handle(const std::string& key) {
    auto it = handles_.find(key);
    if (it != handles_.end()) return it->second;
    if (!vr::VROverlay()) return vr::k_ulOverlayHandleInvalid;
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    if (vr::VROverlay()->FindOverlay(key.c_str(), &handle) != vr::VROverlayError_None) {
      return vr::k_ulOverlayHandleInvalid;
    }
    return handle;
  }

  // Caller must hold mu_. Overlay stays hidden (no ShowOverlay).
  vr::VROverlayHandle_t create_hidden_toast_overlay(std::string* error) {
    if (!vr::VROverlay()) {
      if (error) *error = "overlay interface unavailable";
      return vr::k_ulOverlayHandleInvalid;
    }
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    auto err = vr::VROverlay()->FindOverlay(kToastFallbackOverlayKey, &handle);
    if (err != vr::VROverlayError_None) {
      err = vr::VROverlay()->CreateOverlay(kToastFallbackOverlayKey, kToastFallbackOverlayName,
                                           &handle);
    }
    if (err != vr::VROverlayError_None) {
      if (error) *error = vr::VROverlay()->GetOverlayErrorNameFromEnum(err);
      return vr::k_ulOverlayHandleInvalid;
    }
    vr::VROverlay()->SetOverlayWidthInMeters(handle, 0.001f);
    vr::VROverlay()->HideOverlay(handle);
    handles_[kToastFallbackOverlayKey] = handle;
    return handle;
  }

  void refresh_vrcmd_overlay_keys(bool force) {
    const auto now = std::chrono::steady_clock::now();
    if (!force && vrcmd_keys_ok_) {
      const float age = std::chrono::duration<float>(now - vrcmd_keys_refreshed_).count();
      if (age < kVrcmdOverlayCacheS) return;
    }
    std::vector<std::string> keys;
    const std::string vrcmd = find_vrcmd();
    if (!vrcmd.empty()) {
      std::string cmd = "LD_LIBRARY_PATH=/opt/steamvr/bin/linuxarm64:/opt/steamvr/bin/linux64 ";
      cmd += vrcmd;
      cmd += " --overlays 2>/dev/null";
      keys = parse_vrcmd_overlay_keys(run_capture(cmd));
    }
    std::lock_guard<std::mutex> lock(mu_);
    cached_vrcmd_keys_ = std::move(keys);
    vrcmd_keys_ok_ = true;
    vrcmd_keys_refreshed_ = now;
  }

  std::vector<std::string> overlay_keys(bool refresh_external) {
    if (refresh_external) refresh_vrcmd_overlay_keys(false);
    std::vector<std::string> keys;
    {
      std::lock_guard<std::mutex> lock(mu_);
      keys = cached_vrcmd_keys_;
      for (const auto& kv : handles_) keys.push_back(kv.first);
    }
    const char* well_known[] = {
        "valve.steam.gamepadui.main",
        "valve.steam.gamepadui.bar",
        "system.HeadsetView",
        "system.pointer",
    };
    for (const char* k : well_known) {
      keys.push_back(k);
    }
    return keys;
  }

  OverlayHit closest_openvr_hit(Vec3 origin, Vec3 direction) {
    OverlayHit best;
    vr::VROverlayIntersectionParams_t params{};
    params.vSource.v[0] = origin.x;
    params.vSource.v[1] = origin.y;
    params.vSource.v[2] = origin.z;
    params.vDirection.v[0] = direction.x;
    params.vDirection.v[1] = direction.y;
    params.vDirection.v[2] = direction.z;
    params.eOrigin = vr::TrackingUniverseStanding;

    std::map<std::string, bool> seen;
    for (const auto& key : overlay_keys(/*refresh_external=*/false)) {
      if (seen[key] || is_helper_overlay_key(key)) continue;
      seen[key] = true;
      vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
      if (vr::VROverlay()->FindOverlay(key.c_str(), &handle) != vr::VROverlayError_None) {
        continue;
      }
      if (!vr::VROverlay()->IsOverlayVisible(handle)) continue;
      vr::VROverlayIntersectionResults_t results{};
      if (!vr::VROverlay()->ComputeOverlayIntersection(handle, &params, &results)) {
        continue;
      }
      if (results.fDistance < 1e-4f) continue;
      if (best.hit && results.fDistance >= best.distance_m) continue;
      char name[vr::k_unVROverlayMaxNameLength] = {0};
      vr::VROverlay()->GetOverlayName(handle, name, sizeof(name));
      best.hit = true;
      best.overlay_key = key;
      best.overlay_name = name;
      best.point = {results.vPoint.v[0], results.vPoint.v[1], results.vPoint.v[2]};
      best.normal = {results.vNormal.v[0], results.vNormal.v[1], results.vNormal.v[2]};
      best.uv = {results.vUVs.v[0], results.vUVs.v[1]};
      best.distance_m = results.fDistance;
    }
    return best;
  }

  ControllerTipCache& tip_cache_for_role(const char* role) {
    return (role && std::strcmp(role, "left") == 0) ? tip_left_ : tip_right_;
  }

  LaserRay cached_tip_ray(const char* role, vr::TrackedDeviceIndex_t idx, const Mat34& world_pose,
                          const vr::VRControllerState_t& st) {
    LaserRay ray = laser_ray_from_world_pose(world_pose, false);
    ControllerTipCache& cache = tip_cache_for_role(role);
    if (cache.valid && cache.idx == idx) {
      ray = controller_laser_from_tip(world_pose, cache.tip_local);
      return ray;
    }
    cache = ControllerTipCache{};
    cache.idx = idx;
    vr::IVRRenderModels* models = vr::VRRenderModels();
    if (!models) return ray;
    char render_model[256] = {};
    vr::ETrackedPropertyError perr = vr::TrackedProp_Success;
    vr::VRSystem()->GetStringTrackedDeviceProperty(idx, vr::Prop_RenderModelName_String,
                                                   render_model, sizeof(render_model), &perr);
    if (perr != vr::TrackedProp_Success || render_model[0] == '\0') return ray;
    vr::RenderModel_ControllerMode_State_t mode_state{};
    vr::RenderModel_ComponentState_t component_state{};
    if (!models->GetComponentState(render_model, kControllerTipComponent, &st, &mode_state,
                                   &component_state)) {
      return ray;
    }
    cache.tip_local = from_hmd(component_state.mTrackingToComponentLocal);
    cache.valid = true;
    return controller_laser_from_tip(world_pose, cache.tip_local);
  }

  ControllerSample sample_hand(const char* role, vr::ETrackedControllerRole hand,
                               const vr::TrackedDevicePose_t* poses, bool compute_overlay_hits) {
    ControllerSample c;
    c.role = role;
    const vr::TrackedDeviceIndex_t idx =
        vr::VRSystem()->GetTrackedDeviceIndexForControllerRole(hand);
    if (idx == vr::k_unTrackedDeviceIndexInvalid || idx >= vr::k_unMaxTrackedDeviceCount) {
      tip_cache_for_role(role) = ControllerTipCache{};
      return c;
    }
    const auto& p = poses[idx];
    c.connected = p.bDeviceIsConnected || vr::VRSystem()->IsTrackedDeviceConnected(idx);
    c.pose = pose_from_matrix(from_hmd(p.mDeviceToAbsoluteTracking),
                              p.bPoseIsValid && p.bDeviceIsConnected);
    c.tracking_result = static_cast<int>(p.eTrackingResult);
    vr::VRControllerState_t st{};
    const bool have_state = vr::VRSystem()->GetControllerState(idx, &st, sizeof(st));
    if (have_state) {
      c.trigger = (st.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Trigger)) != 0;
      c.grip = (st.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_Grip)) != 0;
      c.grip_touched = (st.ulButtonTouched & vr::ButtonMaskFromId(vr::k_EButton_Grip)) != 0;
      c.menu = (st.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_ApplicationMenu)) != 0;
      if (vr::k_unControllerStateAxisCount > 1) {
        c.trigger_value = st.rAxis[1].x;
      }
      if (vr::k_unControllerStateAxisCount > 2) {
        c.grip_value = st.rAxis[2].x;
      }
      // Axis 0 is the SteamVR touchpad; axis 3 is the Index-style joystick.
      // Trigger axes keep y=0, so the largest |y| is the scroll/trackpad axis.
      float stick = 0.f;
      for (uint32_t axis = 0; axis < vr::k_unControllerStateAxisCount; ++axis) {
        const float y = st.rAxis[axis].y;
        if (std::fabs(y) > std::fabs(stick)) stick = y;
      }
      c.stick_y = stick;
    }
    if (!c.connected) {
      tip_cache_for_role(role) = ControllerTipCache{};
    }
    if (c.connected && c.pose.valid) {
      const LaserRay ray = cached_tip_ray(role, idx, c.pose.matrix, st);
      c.origin = ray.origin;
      c.direction = ray.direction;
      c.tip_calibrated = ray.tip_calibrated;
      if (compute_overlay_hits) c.hit = closest_openvr_hit(c.origin, c.direction);
    }
    return c;
  }

  bool trigger_haptic_pulse(const std::string& role, unsigned short duration_us) override {
    if (!vr::VRSystem()) return false;
    const vr::ETrackedControllerRole hand =
        (role == "left") ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand;
    const vr::TrackedDeviceIndex_t idx = vr::VRSystem()->GetTrackedDeviceIndexForControllerRole(hand);
    if (idx == vr::k_unTrackedDeviceIndexInvalid || idx >= vr::k_unMaxTrackedDeviceCount) {
      return false;
    }
    vr::VRSystem()->TriggerHapticPulse(idx, 0, duration_us);
    return true;
  }

  ToastResult show_toast(const std::string& text, const std::string& overlay_key) override {
    ToastResult out;
    try {
      if (!vr::VRNotifications()) {
        out.error = "notifications interface unavailable";
        return out;
      }
      if (!vr::VROverlay()) {
        out.error = "overlay interface unavailable";
        return out;
      }
      std::lock_guard<std::mutex> lock(mu_);
      const std::string preferred =
          overlay_key.empty() ? std::string(kToastDefaultOverlayKey) : overlay_key;
      vr::VROverlayHandle_t handle = lookup_overlay_handle(preferred);
      if (handle == vr::k_ulOverlayHandleInvalid) {
        handle = lookup_overlay_handle(kToastFallbackOverlayKey);
        if (handle == vr::k_ulOverlayHandleInvalid) {
          std::string err;
          handle = create_hidden_toast_overlay(&err);
          if (handle == vr::k_ulOverlayHandleInvalid) {
            out.error = err.empty() ? "failed to create toast overlay" : err;
            return out;
          }
        }
      }
      const std::string clipped = truncate_toast_text(text);
      vr::VRNotificationId nid = 0;
      const vr::EVRNotificationError nerr = vr::VRNotifications()->CreateNotification(
          handle, 0, vr::EVRNotificationType_Transient, clipped.c_str(),
          vr::EVRNotificationStyle_Application, nullptr, &nid);
      if (nerr != vr::VRNotificationError_OK) {
        out.error = notification_error_name(nerr);
        return out;
      }
      out.ok = true;
      out.notification_id = nid;
      return out;
    } catch (...) {
      out.ok = false;
      out.notification_id = 0;
      if (out.error.empty()) out.error = "notifications exception";
      return out;
    }
  }

  bool poll_playspace_reset() override {
    if (!vr::VRSystem()) return false;
    bool reset = false;
    vr::VREvent_t ev{};
    // Note: the daemon owns this OpenVR client connection, so consuming its event
    // queue here does not affect SteamVR or other clients.
    for (int i = 0; i < 64 && vr::VRSystem()->PollNextEvent(&ev, sizeof(ev)); ++i) {
      if (ev.eventType == vr::VREvent_SeatedZeroPoseReset ||
          ev.eventType == vr::VREvent_ChaperoneUniverseHasChanged ||
          ev.eventType == vr::VREvent_ChaperoneDataHasChanged) {
        reset = true;
      }
    }
    return reset;
  }

  bool ready_ = false;
  std::mutex mu_;
  std::map<std::string, vr::VROverlayHandle_t> handles_;
  std::map<std::string, OverlayTextureFiles> texture_files_;

  // Caller must hold mu_.
  void release_texture_files(const std::string& key) {
    auto fit = texture_files_.find(key);
    if (fit == texture_files_.end()) return;
    // Keep the entry so the per-overlay sequence never restarts and reuses a path.
    for (const std::string& path : fit->second.release_all()) unlink_quiet(path);
  }
  std::vector<std::string> cached_vrcmd_keys_;
  bool vrcmd_keys_ok_ = false;
  std::chrono::steady_clock::time_point vrcmd_keys_refreshed_{};
  ControllerTipCache tip_left_;
  ControllerTipCache tip_right_;
};

}  // namespace

std::unique_ptr<VrBackend> make_openvr_backend() { return std::make_unique<OpenVrBackend>(); }

IVRMailbox* openvr_mailbox_interface() {
  vr::EVRInitError err = vr::VRInitError_None;
  void* iface = vr::VR_GetGenericInterface(kIVRMailboxVersion, &err);
  if (!iface || err != vr::VRInitError_None) return nullptr;
  return reinterpret_cast<IVRMailbox*>(iface);
}

}  // namespace sf
