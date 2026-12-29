#include "sf_vr.hpp"

#include "sf_png.hpp"

#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace sf {
namespace {

PoseSample make_pose(Vec3 p) {
  PoseSample s;
  s.valid = true;
  s.position = p;
  s.matrix = identity_at(p);
  s.orientation = mat_to_quat(s.matrix);
  return s;
}

PoseSample make_aim_pose(Vec3 origin, Vec3 forward) {
  PoseSample s;
  s.valid = true;
  s.position = origin;
  s.matrix = controller_aim_pose(origin, forward);
  s.orientation = mat_to_quat(s.matrix);
  return s;
}

OverlayQuad quad_from_sample(const OverlaySample& o) {
  OverlayQuad q;
  q.key = o.key;
  q.name = o.name;
  q.visible = o.visible;
  q.pose = o.pose.matrix;
  q.width_m = o.width_m;
  q.height_m = o.height_m;
  return q;
}

}  // namespace

class MockBackend : public VrBackend {
 public:
  bool poll_playspace_reset() override {
    const bool v = playspace_reset_;
    playspace_reset_ = false;
    return v;
  }
  void queue_playspace_reset() { playspace_reset_ = true; }

  bool init(std::string* error) override {
    (void)error;
    // Test hook (mock backend only): place the right controller resting on a
    // tabletop so passive surface detection can be exercised over RPC.
    if (const char* env = std::getenv("SF_MOCK_RESTING_RIGHT")) {
      if (env[0] == '1') {
        ControllerSample left;
        left.role = "left";
        left.connected = true;
        left.pose = make_pose({-0.1f, 1.4f, -0.2f});
        left.tracking_result = kTrackingResultRunningOk;
        left.origin = left.pose.position;
        left.direction = controller_forward(left.pose.matrix);
        left.trigger = true;
        left.trigger_value = 1.f;
        ControllerSample right;
        right.role = "right";
        right.connected = true;
        right.pose = make_pose({0.6f, 0.85f, -0.7f});
        right.tracking_result = kTrackingResultRunningOk;
        right.origin = right.pose.position;
        right.direction = controller_forward(right.pose.matrix);
        right.trigger = false;
        right.trigger_value = 0.f;
        set_controllers({left, right});
      }
    }
    ready_ = true;
    return true;
  }
  void shutdown() override { ready_ = false; }
  bool ready() const override { return ready_; }
  const char* name() const override { return "mock"; }

  bool dashboard_visible() override {
    std::lock_guard<std::mutex> lock(mu_);
    return dashboard_visible_;
  }

  void set_dashboard_visible(bool visible) {
    std::lock_guard<std::mutex> lock(mu_);
    dashboard_visible_ = visible;
  }

  PoseSample hmd_pose() override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.hmd_pose_calls;
    if (hmd_override_.valid) return hmd_override_;
    return make_pose({0.f, 1.6f, 0.f});
  }

  HmdProjection hmd_projection() override { return steam_frame_default_projection(); }

  HeadsetViewFrame read_headset_view() override {
    HeadsetViewFrame frame;
    frame.found = true;
    frame.visible = true;
    RgbaImage img = mock_headset_view_pattern();
    frame.width = img.width;
    frame.height = img.height;
    frame.rgba = std::move(img.rgba);
    return frame;
  }

  VrScreenshotFrame capture_vr_screenshot(const std::string& output_path,
                                          bool keep_stereo) override {
    VrScreenshotFrame out;
    std::string dir;
    std::string err;
    if (!make_screenshot_temp_dir(&dir, &err)) {
      out.error = err.empty() ? "mkdtemp failed" : err;
      return out;
    }
    const std::string preview_base = (std::filesystem::path(dir) / "preview").string();
    const std::string vr_base = (std::filesystem::path(dir) / "stereo").string();
    RgbaImage img = mock_vr_screenshot_pattern();
    if (!write_png_rgba(preview_base + ".png", img.width, img.height, img.rgba.data(), &err)) {
      out.error = err.empty() ? "failed to write mock preview png" : err;
      schedule_screenshot_cleanup(dir, preview_base + ".png", vr_base + ".png");
      return out;
    }
    if (keep_stereo) {
      RgbaImage stereo = mock_vr_stereo_pattern();
      write_png_rgba(vr_base + ".png", stereo.width, stereo.height, stereo.rgba.data(), nullptr);
    } else {
      uint8_t stereo_px[16] = {16, 32, 64, 255, 32, 64, 96, 255, 48, 80, 112, 255, 64, 96, 128, 255};
      write_png_rgba(vr_base + ".png", 2, 2, stereo_px, nullptr);
    }
    if (!settle_vr_screenshot(preview_base, vr_base, dir, output_path, &out.width, &out.height,
                              &out.error, /*defer_cleanup=*/false, keep_stereo, &out.stereo_path)) {
      return out;
    }
    out.ok = true;
    out.path = output_path;
    return out;
  }

  std::vector<ControllerSample> controllers(bool compute_overlay_hits) override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++stats_.controller_calls;
      if (compute_overlay_hits) ++stats_.controller_hit_scans;
      if (controllers_override_ && !compute_overlay_hits) return controllers_custom_;
    }
    std::vector<OverlayQuad> quads;
    if (compute_overlay_hits) {
      for (const auto& o : overlays()) {
        quads.push_back(quad_from_sample(o));
      }
    }
    if (controllers_override_) {
      std::vector<ControllerSample> custom;
      {
        std::lock_guard<std::mutex> lock(mu_);
        custom = controllers_custom_;
      }
      if (compute_overlay_hits) {
        for (auto& c : custom) {
          if (c.connected && c.pose.valid) c.hit = closest_overlay_hit(c.origin, c.direction, quads);
        }
      }
      return custom;
    }

    ControllerSample left;
    left.role = "left";
    left.connected = true;
    left.pose = make_pose({-0.1f, 1.4f, -0.2f});
    left.tracking_result = kTrackingResultRunningOk;
    left.origin = left.pose.position;
    left.direction = controller_forward(left.pose.matrix);
    left.trigger = true;
    left.trigger_value = 1.f;
    if (compute_overlay_hits) {
      left.hit = closest_overlay_hit(left.origin, left.direction, quads);
    }

    ControllerSample right;
    right.role = "right";
    right.connected = true;
    const Vec3 right_origin{0.3f, 1.5f, -0.2f};
    const Vec3 right_aim{1.f, 0.f, 0.f};
    right.pose = make_aim_pose(right_origin, right_aim);
    right.tracking_result = kTrackingResultRunningOk;
    right.origin = right.pose.position;
    right.direction = controller_forward(right.pose.matrix);
    if (compute_overlay_hits) {
      right.hit = closest_overlay_hit(right.origin, right.direction, quads);
    }

    return {left, right};
  }

  ChaperoneBounds chaperone(bool* used_file_fallback) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.chaperone_calls;
    if (used_file_fallback) *used_file_fallback = false;
    return chaperone_from_play_area(2.0f, 2.0f);
  }

  std::vector<OverlaySample> overlays() override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_list_calls;
    std::vector<OverlaySample> out;
    auto add_system = [&](const char* key, const char* type, Vec3 pos, float width) {
      OverlaySample o;
      o.key = key;
      o.name = key;
      o.visible = true;
      o.width_m = width;
      o.height_m = overlay_height_m(width, 0.f);
      o.transform_type = type;
      o.pose = make_pose(pos);
      o.used_overlay_coordinates = true;
      o.flags = 0;
      out.push_back(o);
    };
    add_system("valve.steam.gamepadui.main", "DashboardTab", {0.f, 1.4f, -1.2f}, 1.4f);
    add_system("valve.steam.gamepadui.bar", "Absolute", {0.f, 0.9f, -1.1f}, 1.1f);
    add_system("gamescope.gamescope-0.window.1001", "DashboardTab", {0.7f, 1.35f, -1.0f}, 0.9f);
    for (const auto& kv : overlays_) {
      OverlaySample o;
      o.key = kv.first;
      o.name = kv.second.name;
      o.visible = kv.second.visible;
      o.width_m = kv.second.width_m;
      o.height_m = kv.second.height_m;
      o.transform_type = kv.second.tracked_relative ? "TrackedDeviceRelative" : "Absolute";
      o.pose = make_pose(mat_translation(kv.second.transform));
      o.pose.matrix = kv.second.transform;
      o.pose.orientation = mat_to_quat(kv.second.transform);
      o.used_overlay_coordinates = true;
      o.flags = kv.second.flags;
      o.sort_order = kv.second.sort_order;
      o.steam_frame_flags = kv.second.steam_frame_flags;
      out.push_back(o);
    }
    return out;
  }

  bool create_overlay(const std::string& key, const std::string& name, float width_m,
                      std::string* error) override {
    (void)error;
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_creates;
    Overlay o;
    o.name = name;
    o.width_m = width_m;
    o.height_m = overlay_height_m(width_m, 0.f);
    o.visible = false;
    o.transform = identity_at({0.f, 1.4f, -1.f});
    const OverlayPresentConfig cfg = mcp_overlay_present_config_for_key(key);
    o.flags = cfg.flags;
    o.sort_order = cfg.sort_order;
    o.steam_frame_flags = cfg.steam_frame_flags;
    overlays_[key] = o;
    return true;
  }

  bool set_overlay_texture(const std::string& key, const OverlayTexture& tex,
                           std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_texture_uploads;
    auto it = overlays_.find(key);
    if (it == overlays_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    it->second.texture = tex;
    if (tex.width > 0 && tex.height > 0) {
      it->second.height_m =
          it->second.width_m * (static_cast<float>(tex.height) / static_cast<float>(tex.width));
    }
    return true;
  }

  bool set_overlay_transform(const std::string& key, const Mat34& transform,
                             std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_transform_sets;
    auto it = overlays_.find(key);
    if (it == overlays_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    it->second.transform = transform;
    it->second.tracked_relative = false;
    it->second.tracked_device = 0;
    return true;
  }

  bool set_overlay_transform_tracked_device_relative(const std::string& key, uint32_t device_index,
                                                     const Mat34& local,
                                                     std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_tracked_relative_sets;
    auto it = overlays_.find(key);
    if (it == overlays_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    it->second.transform = local;
    it->second.tracked_relative = true;
    it->second.tracked_device = device_index;
    return true;
  }

  bool show_overlay(const std::string& key, bool visible, std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_show_calls;
    auto it = overlays_.find(key);
    if (it == overlays_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    it->second.visible = visible;
    return true;
  }

  bool set_overlay_alpha(const std::string& key, float alpha, std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_alpha_sets;
    auto it = overlays_.find(key);
    if (it == overlays_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    it->second.alpha = clampf(alpha, 0.f, 1.f);
    return true;
  }

  bool set_overlay_width(const std::string& key, float width_m, std::string* error) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_width_sets;
    auto it = overlays_.find(key);
    if (it == overlays_.end()) {
      if (error) *error = "unknown overlay";
      return false;
    }
    it->second.width_m = width_m;
    if (it->second.texture.width > 0 && it->second.texture.height > 0) {
      it->second.height_m = width_m * (static_cast<float>(it->second.texture.height) /
                                       static_cast<float>(it->second.texture.width));
    } else {
      it->second.height_m = overlay_height_m(width_m, 0.f);
    }
    return true;
  }

  bool destroy_overlay(const std::string& key) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.overlay_destroys;
    overlays_.erase(key);
    overlay_mouse_events_.erase(key);
    return true;
  }

  bool set_overlay_interactive(const std::string& key, bool interactive) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = overlays_.find(key);
    if (it == overlays_.end()) return false;
    it->second.interactive = interactive;
    return true;
  }

  bool set_overlay_intersection_mask(const std::string& key,
                                     const std::vector<OverlayMaskRect>& rects) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (!overlays_.count(key)) return false;
    overlay_masks_[key] = rects;
    return true;
  }

  std::vector<OverlayMaskRect> overlay_mask(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = overlay_masks_.find(key);
    return it == overlay_masks_.end() ? std::vector<OverlayMaskRect>{} : it->second;
  }

  float overlay_width(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = overlays_.find(key);
    return it == overlays_.end() ? -1.f : it->second.width_m;
  }

  bool overlay_visible(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = overlays_.find(key);
    return it != overlays_.end() && it->second.visible;
  }

  std::vector<OverlayMouseEvent> poll_overlay_mouse(const std::string& key) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = overlay_mouse_events_.find(key);
    if (it == overlay_mouse_events_.end()) return {};
    std::vector<OverlayMouseEvent> out = std::move(it->second);
    it->second.clear();
    return out;
  }

  void push_overlay_mouse(const std::string& key, const OverlayMouseEvent& ev) {
    std::lock_guard<std::mutex> lock(mu_);
    overlay_mouse_events_[key].push_back(ev);
  }

  bool trigger_haptic_pulse(const std::string& role, unsigned short duration_us) override {
    std::lock_guard<std::mutex> lock(mu_);
    haptic_role_ = role;
    haptic_us_ = duration_us;
    ++haptic_count_;
    return true;
  }

  ToastResult show_toast(const std::string& text, const std::string& overlay_key) override {
    std::lock_guard<std::mutex> lock(mu_);
    ToastResult out;
    const std::string preferred =
        overlay_key.empty() ? std::string(kToastDefaultOverlayKey) : overlay_key;
    std::string used = preferred;
    if (overlays_.find(used) == overlays_.end()) {
      used = kToastFallbackOverlayKey;
      if (overlays_.find(used) == overlays_.end()) {
        Overlay o;
        o.name = kToastFallbackOverlayName;
        o.width_m = 0.001f;
        o.height_m = overlay_height_m(o.width_m, 0.f);
        o.visible = false;
        o.transform = identity_at({0.f, 1.4f, -1.f});
        overlays_[used] = o;
        ++stats_.overlay_creates;
      }
    }
    const std::string clipped = truncate_toast_text(text);
    ++toast_count_;
    toast_text_ = clipped;
    toast_overlay_key_ = used;
    toast_notification_id_ = static_cast<uint32_t>(toast_count_);
    out.ok = true;
    out.notification_id = toast_notification_id_;
    return out;
  }

  void set_controllers(std::vector<ControllerSample> controllers) {
    std::lock_guard<std::mutex> lock(mu_);
    controllers_custom_ = std::move(controllers);
    controllers_override_ = true;
  }

  void set_hmd(PoseSample pose) {
    std::lock_guard<std::mutex> lock(mu_);
    hmd_override_ = pose;
  }

  int haptic_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return haptic_count_;
  }
  std::string haptic_role() const {
    std::lock_guard<std::mutex> lock(mu_);
    return haptic_role_;
  }
  unsigned short haptic_duration_us() const {
    std::lock_guard<std::mutex> lock(mu_);
    return haptic_us_;
  }

  int toast_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return toast_count_;
  }
  std::string toast_text() const {
    std::lock_guard<std::mutex> lock(mu_);
    return toast_text_;
  }
  std::string toast_overlay_key() const {
    std::lock_guard<std::mutex> lock(mu_);
    return toast_overlay_key_;
  }
  uint32_t toast_notification_id() const {
    std::lock_guard<std::mutex> lock(mu_);
    return toast_notification_id_;
  }

  MockVrStats stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
  }

  void reset_stats() {
    std::lock_guard<std::mutex> lock(mu_);
    stats_ = MockVrStats{};
  }

  bool overlay_tracked_relative(const std::string& key, uint32_t* device_out, Mat34* local_out) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = overlays_.find(key);
    if (it == overlays_.end() || !it->second.tracked_relative) return false;
    if (device_out) *device_out = it->second.tracked_device;
    if (local_out) *local_out = it->second.transform;
    return true;
  }

 private:
  struct Overlay {
    std::string name;
    float width_m = 0.2f;
    float height_m = 0.f;
    bool visible = false;
    float alpha = 1.f;
    Mat34 transform;
    OverlayTexture texture;
    uint32_t flags = 0;
    uint32_t sort_order = 0;
    uint64_t steam_frame_flags = 0;
    bool tracked_relative = false;
    uint32_t tracked_device = 0;
    bool interactive = false;
  };

  bool ready_ = false;
  bool dashboard_visible_ = false;
  mutable std::mutex mu_;
  std::map<std::string, Overlay> overlays_;
  std::map<std::string, std::vector<OverlayMouseEvent>> overlay_mouse_events_;
  std::map<std::string, std::vector<OverlayMaskRect>> overlay_masks_;
  bool playspace_reset_ = false;
  bool controllers_override_ = false;
  std::vector<ControllerSample> controllers_custom_;
  PoseSample hmd_override_{};
  int haptic_count_ = 0;
  std::string haptic_role_;
  unsigned short haptic_us_ = 0;
  int toast_count_ = 0;
  std::string toast_text_;
  std::string toast_overlay_key_;
  uint32_t toast_notification_id_ = 0;
  MockVrStats stats_{};
};

std::unique_ptr<VrBackend> make_mock_backend() { return std::make_unique<MockBackend>(); }

bool mock_set_controllers(VrBackend* backend, const std::vector<ControllerSample>& controllers) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock) return false;
  mock->set_controllers(controllers);
  return true;
}

bool mock_set_hmd(VrBackend* backend, const PoseSample& pose) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock) return false;
  mock->set_hmd(pose);
  return true;
}

bool mock_set_dashboard_visible(VrBackend* backend, bool visible) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock) return false;
  mock->set_dashboard_visible(visible);
  return true;
}

bool mock_push_overlay_mouse(VrBackend* backend, const std::string& key,
                             const OverlayMouseEvent& ev) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock) return false;
  mock->push_overlay_mouse(key, ev);
  return true;
}

int mock_haptic_count(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->haptic_count() : 0;
}

std::string mock_haptic_role(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->haptic_role() : std::string();
}

unsigned short mock_haptic_duration_us(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->haptic_duration_us() : 0;
}

int mock_toast_count(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->toast_count() : 0;
}

std::string mock_toast_text(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->toast_text() : std::string();
}

std::string mock_toast_overlay_key(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->toast_overlay_key() : std::string();
}

uint32_t mock_toast_notification_id(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->toast_notification_id() : 0;
}

bool mock_vr_stats(VrBackend* backend, MockVrStats* out) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock || !out) return false;
  *out = mock->stats();
  return true;
}

bool mock_reset_vr_stats(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock) return false;
  mock->reset_stats();
  return true;
}

bool mock_overlay_tracked_relative(VrBackend* backend, const std::string& key, uint32_t* device_out,
                                   Mat34* local_out) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock) return false;
  return mock->overlay_tracked_relative(key, device_out, local_out);
}

}  // namespace sf

namespace sf {
bool mock_queue_playspace_reset(VrBackend* backend) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock) return false;
  mock->queue_playspace_reset();
  return true;
}
}  // namespace sf

namespace sf {
bool mock_overlay_mask(VrBackend* backend, const std::string& key, std::vector<OverlayMaskRect>* out) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  if (!mock || !out) return false;
  *out = mock->overlay_mask(key);
  return true;
}

float mock_overlay_width(VrBackend* backend, const std::string& key) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock ? mock->overlay_width(key) : -1.f;
}

bool mock_overlay_visible(VrBackend* backend, const std::string& key) {
  auto* mock = dynamic_cast<MockBackend*>(backend);
  return mock && mock->overlay_visible(key);
}
}  // namespace sf
