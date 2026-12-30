#include "sf_scene.hpp"

#include "sf_png.hpp"
#include "sf_raster.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace sf {
namespace {

constexpr const char* kCursorKey = "steam.frame.mcp.cursor";
constexpr float kOverlayPresentAlphaEps = 0.004f;
constexpr float kOverlayPresentWidthEps = 0.004f;
constexpr float kCalloutScrollPxPerSec = 780.f;
constexpr float kCalloutStickDeadzone = 0.15f;

Vec3 json_xyz(const Json& params, Vec3 fallback) {
  Vec3 v = fallback;
  if (params.has("x")) v.x = static_cast<float>(params.at("x").as_number(v.x));
  if (params.has("y")) v.y = static_cast<float>(params.at("y").as_number(v.y));
  if (params.has("z")) v.z = static_cast<float>(params.at("z").as_number(v.z));
  if (params.at("position").is_object()) {
    const Json& p = params.at("position");
    if (p.has("x")) v.x = static_cast<float>(p.at("x").as_number(v.x));
    if (p.has("y")) v.y = static_cast<float>(p.at("y").as_number(v.y));
    if (p.has("z")) v.z = static_cast<float>(p.at("z").as_number(v.z));
  }
  return v;
}

bool has_explicit_xyz(const Json& params) {
  if (params.has("x") && params.has("y") && params.has("z")) return true;
  const Json& p = params.at("position");
  return p.is_object() && p.has("x") && p.has("y") && p.has("z");
}

Color parse_color(const Json& params, Color fallback) {
  Color c = fallback;
  if (params.at("color").is_object()) {
    const Json& col = params.at("color");
    c.r = static_cast<uint8_t>(col.at("r").as_number(c.r));
    c.g = static_cast<uint8_t>(col.at("g").as_number(c.g));
    c.b = static_cast<uint8_t>(col.at("b").as_number(c.b));
    c.a = static_cast<uint8_t>(col.at("a").as_number(c.a));
  }
  return c;
}

float env_float(const char* name, float fallback, float lo, float hi) {
  const char* env = std::getenv(name);
  if (!env || !*env) return fallback;
  char* end = nullptr;
  const float v = std::strtof(env, &end);
  if (end == env) return fallback;
  return clampf(v, lo, hi);
}

// Locks the scene and batches scene-graph publishes: every mutation made while
// held is sent as at most one payload when the outermost lock is released.
class SceneLock {
 public:
  SceneLock(std::mutex& mu, SceneGraphManager& sg) : lock_(mu), sg_(sg) {
    sg_.set_publish_deferred(true);
  }
  ~SceneLock() {
    std::string err;
    sg_.flush_publish(&err);
    sg_.set_publish_deferred(false);
  }
  SceneLock(const SceneLock&) = delete;
  SceneLock& operator=(const SceneLock&) = delete;

 private:
  std::lock_guard<std::mutex> lock_;
  SceneGraphManager& sg_;
};

bool env_flag(const char* name) {
  const char* env = std::getenv(name);
  return env && (std::strcmp(env, "1") == 0 || std::strcmp(env, "true") == 0 ||
                 std::strcmp(env, "on") == 0);
}

}  // namespace

// Runtime resting-surface switch, persisted in settings.json next to surfaces.json.
std::string settings_json_path() { return default_config_dir() + "/settings.json"; }

Json read_settings() {
  std::ifstream in(settings_json_path());
  if (!in) return Json::object();
  std::ostringstream ss;
  ss << in.rdbuf();
  std::string err;
  Json root = Json::parse(ss.str(), &err);
  return err.empty() && root.is_object() ? root : Json::object();
}

Scene::Scene(VrBackend* backend) : backend_(backend), scenegraph_(backend) {
  idle_timeout_s_ = env_float("SF_CURSOR_IDLE_S", kCursorIdleTimeoutS, 0.f, 60.f);
  fade_duration_s_ = env_float("SF_CURSOR_FADE_S", kCursorFadeDurationS, 0.f, 5.f);
  last_activity_ = std::chrono::steady_clock::now();
  surfaces_.load_default();
  resting_detection_ = env_flag("STEAM_FRAME_MCP_RESTING_SURFACES");
  const Json settings = read_settings();
  if (settings.at("resting_surface").is_bool()) {
    resting_detection_ = settings.at("resting_surface").as_bool(false);
  }
  sync_surface_colors();
  cached_chaperone(nullptr, true);
}

Json Scene::vec_json(Vec3 v) const {
  Json o = Json::object();
  o.set("x", Json(v.x));
  o.set("y", Json(v.y));
  o.set("z", Json(v.z));
  return o;
}

Json Scene::uv_json(Vec2 uv) const {
  Json o = Json::object();
  o.set("u", Json(uv.x));
  o.set("v", Json(uv.y));
  return o;
}

Json Scene::hit_json(const OverlayHit& hit) const {
  if (!hit.hit) return Json(nullptr);
  Json o = Json::object();
  o.set("overlay_key", Json(hit.overlay_key));
  o.set("name", Json(hit.overlay_name));
  o.set("point", vec_json(hit.point));
  o.set("normal", vec_json(hit.normal));
  o.set("distance_m", Json(hit.distance_m));
  o.set("uv", uv_json(hit.uv));
  return o;
}

Json Scene::controller_json(const ControllerSample& c) const {
  Json item = Json::object();
  item.set("role", Json(c.role));
  item.set("connected", Json(c.connected));
  item.set("valid", Json(c.pose.valid));
  item.set("tracking_result", Json(c.tracking_result));
  item.set("tracking_result_name", Json(tracking_result_name(c.tracking_result)));
  item.set("pose", pose_json(c.pose));
  item.set("origin", vec_json(c.origin));
  item.set("direction", vec_json(c.direction));
  item.set("tip_calibrated", Json(c.tip_calibrated));
  Json buttons = Json::object();
  buttons.set("trigger", Json(c.trigger));
  buttons.set("grip", Json(c.grip));
  buttons.set("grip_touched", Json(c.grip_touched));
  buttons.set("menu", Json(c.menu));
  buttons.set("trigger_value", Json(c.trigger_value));
  buttons.set("grip_value", Json(c.grip_value));
  item.set("buttons", std::move(buttons));
  item.set("stick_y", Json(c.stick_y));
  item.set("hit", hit_json(c.hit));
  if (c.connected && c.pose.valid) {
    const Vec3 aim =
        c.hit.hit ? c.hit.point : open_air_aim_point(c.origin, c.direction, kOpenAirAimDistanceM);
    item.set("aim_point", vec_json(aim));
  } else {
    item.set("aim_point", Json(nullptr));
  }
  return item;
}

Json Scene::projection_json(const HmdProjection& p) const {
  auto eye_json = [](const HmdProjection::Eye& e) {
    Json o = Json::object();
    o.set("left", Json(static_cast<double>(e.left)));
    o.set("right", Json(static_cast<double>(e.right)));
    o.set("top", Json(static_cast<double>(e.top)));
    o.set("bottom", Json(static_cast<double>(e.bottom)));
    o.set("eye_to_head_x", Json(static_cast<double>(e.eye_to_head_x)));
    return o;
  };
  Json o = Json::object();
  o.set("left_eye", eye_json(p.left_eye));
  o.set("right_eye", eye_json(p.right_eye));
  o.set("screenshot_fov_h_deg", Json(static_cast<double>(p.screenshot_fov_h_deg)));
  o.set("screenshot_fov_v_deg", Json(static_cast<double>(p.screenshot_fov_v_deg)));
  return o;
}

Json Scene::pose_json(const PoseSample& p) const {
  Json o = Json::object();
  o.set("valid", Json(p.valid));
  o.set("position", vec_json(p.position));
  Json q = Json::object();
  q.set("w", Json(p.orientation.w));
  q.set("x", Json(p.orientation.x));
  q.set("y", Json(p.orientation.y));
  q.set("z", Json(p.orientation.z));
  o.set("orientation", std::move(q));
  Json matrix = Json::array();
  for (int r = 0; r < 3; ++r) {
    Json row = Json::array();
    for (int c = 0; c < 4; ++c) {
      row.push(Json(p.matrix.m[r][c]));
    }
    matrix.push(std::move(row));
  }
  o.set("matrix", std::move(matrix));
  return o;
}

Json Scene::chaperone_json(const ChaperoneBounds& b, bool fallback) const {
  Json o = Json::object();
  o.set("valid", Json(b.valid));
  o.set("min_x", Json(b.min_x));
  o.set("max_x", Json(b.max_x));
  o.set("min_z", Json(b.min_z));
  o.set("max_z", Json(b.max_z));
  o.set("play_width", Json(b.play_width));
  o.set("play_depth", Json(b.play_depth));
  o.set("floor_y", Json(b.floor_y));
  o.set("file_fallback", Json(fallback));
  o.set("has_play_rect", Json(b.has_play_rect));
  if (b.has_play_rect) {
    Json rect = Json::array();
    for (int i = 0; i < 4; ++i) rect.push(vec_json(b.play_rect[i]));
    o.set("play_rect", std::move(rect));
  }
  return o;
}

Json Scene::ping() const {
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("backend", Json(backend_ ? backend_->name() : "none"));
  r.set("ready", Json(backend_ && backend_->ready()));
  return r;
}

Json Scene::spatial_state() {
  SceneLock lock(mu_, scenegraph_);
  Json r = Json::object();
  r.set("backend", Json(backend_->name()));
  r.set("dashboard_visible", Json(backend_->dashboard_visible()));
  Json hmd = pose_json(backend_->hmd_pose());
  hmd.set("projection", projection_json(backend_->hmd_projection()));
  r.set("hmd", std::move(hmd));
  bool fallback = false;
  r.set("chaperone", chaperone_json(cached_chaperone(&fallback), fallback));
  Json overlays = Json::array();
  for (const auto& o : backend_->overlays()) {
    Json item = Json::object();
    item.set("key", Json(o.key));
    item.set("name", Json(o.name));
    item.set("visible", Json(o.visible));
    item.set("width_m", Json(o.width_m));
    item.set("transform_type", Json(o.transform_type));
    item.set("pose", pose_json(o.pose));
    item.set("pose_source", Json("GetTransformForOverlayCoordinates"));
    item.set("flags", Json(static_cast<int>(o.flags)));
    item.set("sort_order", Json(static_cast<int>(o.sort_order)));
    item.set("steam_frame_flags", Json(static_cast<double>(o.steam_frame_flags)));
    overlays.push(std::move(item));
  }
  r.set("overlays", std::move(overlays));
  ControllerSample left;
  left.role = "left";
  ControllerSample right;
  right.role = "right";
  for (const auto& c : backend_->controllers(true)) {
    if (c.role == "left")
      left = c;
    else if (c.role == "right")
      right = c;
  }
  Json controllers = Json::object();
  controllers.set("left", controller_json(left));
  controllers.set("right", controller_json(right));
  r.set("controllers", std::move(controllers));
  r.set("cursor", cursor_block_json(true));
  r.set("cursor_bubbles", bubbles_json(scene_clock()));
  Json drawings = Json::array();
  for (const auto& kv : drawings_) {
    drawings.push(drawing_json(kv.second));
  }
  r.set("drawings", std::move(drawings));
  r.set("models", scenegraph_.list_models());
  r.set("surfaces", surfaces_.to_json());
  r.set("surface_outline_visible", Json(outline_.visible));
  r.set("surface_outline_id", Json(outline_.surface_id));
  return r;
}

namespace {

std::string default_capture_png_path(const char* filename) {
  std::filesystem::path dir;
  if (const char* runtime = std::getenv("XDG_RUNTIME_DIR")) {
    dir = std::filesystem::path(runtime) / "steam-frame-mcp";
  } else {
    dir = "/tmp/steam-frame-mcp";
  }
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return (dir / filename).string();
}

std::string screenshot_output_path(const Json& params, const std::string& fallback) {
  std::string path = params.at("output_path").as_string("");
  if (path.empty() && params.at("path").is_string()) {
    path = params.at("path").as_string("");
  }
  if (path.empty()) path = fallback;
  return path;
}

}  // namespace

Json Scene::capture_headset_view(const Json& params) {
  const auto t0 = std::chrono::steady_clock::now();
  SceneLock lock(mu_, scenegraph_);
  std::string path = screenshot_output_path(params, default_capture_png_path("headset_view.png"));

  HeadsetViewFrame frame = backend_->read_headset_view();
  int out_w = frame.width;
  int out_h = frame.height;
  std::vector<uint8_t> pixels = frame.rgba;
  bool non_blank = false;
  if (out_w > 0 && out_h > 0 && !pixels.empty()) {
    non_blank = !rgba_is_uniform(pixels.data(), out_w, out_h);
    RgbaImage cropped = crop_letterbox(pixels.data(), out_w, out_h);
    if (cropped.width > 0 && cropped.height > 0 && !cropped.rgba.empty()) {
      pixels = std::move(cropped.rgba);
      out_w = cropped.width;
      out_h = cropped.height;
      if (non_blank) {
        non_blank = !rgba_is_uniform(pixels.data(), out_w, out_h);
      }
    }
  }

  std::string err = frame.error;
  bool wrote = false;
  if (!pixels.empty() && out_w > 0 && out_h > 0) {
    std::string png_err;
    wrote = write_png_rgba(path, out_w, out_h, pixels.data(), &png_err);
    if (!wrote && err.empty()) err = png_err;
  } else if (err.empty()) {
    err = frame.found ? "empty headset view buffer" : "system.HeadsetView not found";
  }

  const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0)
                       .count();
  Json r = Json::object();
  r.set("ok", Json(wrote));
  r.set("visible", Json(frame.visible));
  r.set("non_blank", Json(non_blank));
  r.set("width", Json(out_w));
  r.set("height", Json(out_h));
  r.set("latency_ms", Json(static_cast<double>(ms)));
  r.set("path", Json(path));
  if (!err.empty()) r.set("error", Json(err));
  return r;
}

Json Scene::capture_vr_screenshot(const Json& params) {
  const auto t0 = std::chrono::steady_clock::now();
  SceneLock lock(mu_, scenegraph_);
  std::string path = screenshot_output_path(params, default_capture_png_path("vr_screenshot.png"));
  const bool keep_stereo = params.at("keep_stereo").as_bool(false);
  VrScreenshotFrame frame = backend_->capture_vr_screenshot(path, keep_stereo);
  const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0)
                       .count();
  Json r = Json::object();
  r.set("ok", Json(frame.ok));
  r.set("path", Json(frame.path.empty() ? path : frame.path));
  r.set("width", Json(frame.width));
  r.set("height", Json(frame.height));
  r.set("latency_ms", Json(static_cast<double>(ms)));
  r.set("source", Json("vr_screenshot"));
  if (!frame.stereo_path.empty()) r.set("stereo_path", Json(frame.stereo_path));
  if (!frame.error.empty()) r.set("error", Json(frame.error));
  return r;
}

Vec3 Scene::current_cursor_pos() const {
  if (!gliding_) return cursor_pos_;
  const auto now = std::chrono::steady_clock::now();
  const float elapsed =
      std::chrono::duration<float>(now - glide_start_).count();
  const float t = ease_in_out(elapsed / std::max(0.05f, glide_duration_s_));
  return lerp(glide_from_, glide_to_, t);
}

bool Scene::refresh_cursor_texture(std::string* error) {
  const CursorPillLayout layout = cursor_pill_layout(320, cursor_status_);
  const int offset =
      static_cast<int>(cursor_marquee_offset_px(cursor_marquee_s_, layout.overflow_px) + 0.5f);
  if (rendered_status_ == cursor_status_ && rendered_marquee_px_ == offset) return true;
  OverlayTexture tex = render_cursor_orb(320, cursor_status_, cursor_marquee_s_);
  if (!backend_->set_overlay_texture(kCursorKey, tex, error)) return false;
  rendered_status_ = cursor_status_;
  rendered_marquee_px_ = offset;
  return true;
}

bool Scene::ensure_cursor(std::string* error) {
  if (!cursor_overlay_ready_) {
    if (!backend_->create_overlay(kCursorKey, "Frame MCP Cursor", kCursorOverlayWidthM, error)) {
      return false;
    }
    cursor_overlay_ready_ = true;
    forget_overlay_present(kCursorKey);
  }
  return refresh_cursor_texture(error);
}

bool Scene::present_overlay(const std::string& key, const Mat34& transform, float alpha,
                            bool visible) {
  OverlayPresentCache& st = overlay_present_[key];
  std::string err;
  bool ok = true;
  if (!st.have_transform || st.tracked_relative != 2 || !mat_nearly_equal(st.transform, transform)) {
    if (!backend_->set_overlay_transform(key, transform, &err)) ok = false;
    st.transform = transform;
    st.have_transform = true;
    st.tracked_relative = 2;
  }
  if (st.alpha < 0.f || std::fabs(st.alpha - alpha) > kOverlayPresentAlphaEps) {
    if (!backend_->set_overlay_alpha(key, alpha, &err)) ok = false;
    st.alpha = alpha;
  }
  const int vis = visible ? 1 : 0;
  if (st.visible != vis) {
    if (!backend_->show_overlay(key, visible, &err)) ok = false;
    st.visible = vis;
  }
  return ok;
}

bool Scene::present_overlay_hmd_relative(const std::string& key, const Mat34& local, float alpha,
                                         bool visible) {
  OverlayPresentCache& st = overlay_present_[key];
  std::string err;
  bool ok = true;
  if (!st.have_transform || st.tracked_relative != 1 || !mat_nearly_equal(st.transform, local)) {
    if (!backend_->set_overlay_transform_tracked_device_relative(key, 0, local, &err)) ok = false;
    st.transform = local;
    st.have_transform = true;
    st.tracked_relative = 1;
  }
  if (st.alpha < 0.f || std::fabs(st.alpha - alpha) > kOverlayPresentAlphaEps) {
    if (!backend_->set_overlay_alpha(key, alpha, &err)) ok = false;
    st.alpha = alpha;
  }
  const int vis = visible ? 1 : 0;
  if (st.visible != vis) {
    if (!backend_->show_overlay(key, visible, &err)) ok = false;
    st.visible = vis;
  }
  return ok;
}

bool Scene::present_overlay_width(const std::string& key, float width_m) {
  OverlayPresentCache& st = overlay_present_[key];
  if (st.width_m >= 0.f && std::fabs(st.width_m - width_m) <= kOverlayPresentWidthEps) {
    return true;
  }
  std::string err;
  if (!backend_->set_overlay_width(key, width_m, &err)) return false;
  st.width_m = width_m;
  return true;
}

void Scene::forget_overlay_present(const std::string& key) { overlay_present_.erase(key); }

bool Scene::overlay_is_shown(const std::string& key) const {
  auto it = overlay_present_.find(key);
  return it != overlay_present_.end() && it->second.visible == 1;
}

void Scene::route_status_to_bubble(const std::string& status) {
  std::string text = sanitize_overlay_text(status);
  while (!text.empty() && text.front() == ' ') text.erase(text.begin());
  while (!text.empty() && text.back() == ' ') text.pop_back();
  if (text.empty()) return;
  // Skip if this status is already showing in the bubble stack.
  for (const auto& b : bubbles_) {
    if (b.text == text) return;
  }
  push_bubble(text, "thought", kBubbleTtlThoughtS);
}

void Scene::set_cursor_status(const std::string& status) {
  std::string next = sanitize_cursor_status(status);
  if (next == cursor_status_) return;
  cursor_status_ = std::move(next);
  cursor_marquee_s_ = 0.f;
  rendered_marquee_px_ = -1;
}

void Scene::wake_cursor() {
  last_activity_ = have_last_tick_ ? last_tick_ : std::chrono::steady_clock::now();
  cursor_alpha_ = 1.f;
  cursor_visible_ = true;
  cursor_ever_shown_ = true;
}

void Scene::apply_cursor_pose(const PoseSample& hmd) {
  const Vec3 pos = current_cursor_pos();
  Mat34 m = billboard_facing_hmd(pos, hmd.valid ? hmd.position : pos + Vec3{0, 0, 1});
  const bool show = cursor_visible_ && cursor_alpha_ > 0.01f;
  present_overlay(kCursorKey, m, cursor_alpha_, show);
}

void Scene::apply_cursor_idle(const std::chrono::steady_clock::time_point& now) {
  if (gliding_ || cursor_is_ray_held() || !cursor_visible_) return;
  if (!bubbles_.empty()) {
    last_activity_ = now;
    cursor_alpha_ = 1.f;
    return;
  }
  const float idle = std::chrono::duration<float>(now - last_activity_).count();
  if (!cursor_status_.empty() && idle >= status_hold_s_) {
    set_cursor_status("");
    std::string err;
    refresh_cursor_texture(&err);
  }
  const float alpha = cursor_idle_alpha(idle, idle_timeout_s_, fade_duration_s_);
  cursor_alpha_ = alpha;
  if (alpha <= 0.01f) {
    cursor_alpha_ = 0.f;
    cursor_visible_ = false;
    set_cursor_status("");
  }
}

StagingInput Scene::make_staging_input() {
  StagingInput in;
  PoseSample hmd = backend_->hmd_pose();
  in.hmd_position = hmd.position;
  in.hmd_pose = hmd.matrix;
  bool fallback = false;
  in.chaperone = cached_chaperone(&fallback);
  for (const auto& o : backend_->overlays()) {
    if (!o.visible) continue;
    if (o.key == kCursorKey) continue;
    if (is_helper_overlay_key(o.key)) continue;
    if (o.key.find(".cursor.") != std::string::npos) continue;
    if (o.key == kCursorBubblesOverlayKey) continue;
    PanelPose p;
    p.key = o.key;
    p.position = o.pose.position;
    p.width_m = o.width_m;
    in.panels.push_back(p);
  }
  for (const auto& kv : drawings_) {
    bool already = false;
    for (const auto& panel : in.panels) {
      if (panel.key == kv.second.overlay_key) {
        already = true;
        break;
      }
    }
    if (already) continue;
    PanelPose p;
    p.key = kv.second.overlay_key;
    p.position = kv.second.position;
    p.width_m = kv.second.width_m;
    in.panels.push_back(p);
  }
  for (const auto& model : scenegraph_.models()) {
    if (model.helper) continue;
    PanelPose p;
    p.key = "steam.frame.mcp.model." + model.id;
    p.position = model.position;
    p.width_m = std::max(model.scale.x, std::max(model.scale.y, model.scale.z));
    in.panels.push_back(p);
  }
  return in;
}

Vec3 Scene::resolve_target(const Json& params, bool* staged, StagingResult* staging) {
  if (staged) *staged = false;
  if (has_explicit_xyz(params) && !params.at("auto_stage").as_bool(false)) {
    return json_xyz(params, cursor_pos_);
  }
  StagingResult s = compute_staging_point(make_staging_input());
  if (staging) *staging = s;
  if (staged) *staged = true;
  return s.point;
}

Json Scene::cursor_block_json(bool include_idle) const {
  Json cursor = Json::object();
  cursor.set("visible", Json(cursor_visible_ && cursor_alpha_ > 0.01f));
  cursor.set("position", vec_json(current_cursor_pos()));
  cursor.set("gliding", Json(gliding_ && !cursor_is_ray_held()));
  cursor.set("alpha", Json(cursor_alpha_));
  cursor.set("status", Json(cursor_status_));
  cursor.set("label", Json(format_cursor_label(cursor_status_)));
  cursor.set("bubble_count", Json(static_cast<int>(bubbles_.size())));
  const std::string hand = cursor_drag_hand();
  cursor.set("dragging", Json(!hand.empty()));
  cursor.set("dragged_by", hand.empty() ? Json(nullptr) : Json(hand));
  if (include_idle) {
    cursor.set("idle_timeout_s", Json(idle_timeout_s_));
  }
  return cursor;
}

Json Scene::cursor_state() const {
  std::lock_guard<std::mutex> lock(mu_);
  return cursor_block_json(false);
}

std::string Scene::cursor_drag_hand() const {
  for (const auto& drag : ray_drags_) {
    if (drag.target == RayDragState::Target::Cursor) return drag.hand;
  }
  return {};
}

Json Scene::cursor_glide(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  if (params.has("status") && params.at("status").is_string()) {
    set_cursor_status(params.at("status").as_string());
    route_status_to_bubble(params.at("status").as_string());
  } else if (params.has("label") && params.at("label").is_string()) {
    // Legacy alias: `label` on cursor_glide was a status string.
    set_cursor_status(params.at("label").as_string());
    route_status_to_bubble(params.at("label").as_string());
  }
  if (params.has("cursor_label") && params.at("cursor_label").is_string()) {
    set_cursor_label(params.at("cursor_label").as_string());
    rendered_status_ = "\x1";
  }
  if (params.has("idle_timeout_s")) {
    idle_timeout_s_ = clampf(static_cast<float>(params.at("idle_timeout_s").as_number(idle_timeout_s_)),
                             0.f, 60.f);
  }
  if (params.has("fade_duration_s")) {
    fade_duration_s_ =
        clampf(static_cast<float>(params.at("fade_duration_s").as_number(fade_duration_s_)), 0.f, 5.f);
  }
  std::string err;
  if (!ensure_cursor(&err)) {
    Json r = Json::object();
    r.set("ok", Json(false));
    r.set("error", Json(err));
    return r;
  }
  bool staged = false;
  StagingResult staging;
  Vec3 target = resolve_target(params, &staged, &staging);
  const bool held = cursor_is_ray_held();
  glide_from_ = current_cursor_pos();
  glide_duration_s_ = static_cast<float>(params.at("duration_s").as_number(0.45));
  wake_cursor();
  if (held) {
    // Trigger-laser drag owns the pose. Drop any interpolation so a concurrent
    // cursor_glide cannot fight the wearer's hand; the next glide after release
    // works normally.
    gliding_ = false;
    glide_to_ = cursor_pos_;
    glide_duration_s_ = 0.f;
  } else if (glide_duration_s_ <= 0.f) {
    gliding_ = false;
    cursor_pos_ = target;
    glide_to_ = target;
    glide_duration_s_ = 0.f;
  } else {
    if (glide_duration_s_ < 0.05f) glide_duration_s_ = 0.05f;
    gliding_ = true;
    glide_start_ = std::chrono::steady_clock::now();
    glide_to_ = target;
    cursor_pos_ = glide_from_;
  }
  const PoseSample hmd = backend_->hmd_pose();
  apply_cursor_pose(hmd);

  const std::string thought = params.at("thought").as_string("");
  if (!thought.empty()) {
    float thought_ttl = kBubbleTtlThoughtS;
    if (params.has("thought_ttl_s") && params.at("thought_ttl_s").is_number()) {
      thought_ttl = clampf(static_cast<float>(params.at("thought_ttl_s").as_number(thought_ttl)),
                           0.05f, 120.f);
    }
    push_bubble(thought, "thought", thought_ttl);
    std::string bubble_err;
    if (ensure_bubbles(&bubble_err)) {
      const float remaining =
          bubbles_.back().ttl_s -
          std::chrono::duration<float>(scene_clock() - bubbles_.back().created_at).count();
      bubble_alpha_ = bubble_fade_alpha(remaining);
      ensure_cursor_for_bubbles(hmd);
      apply_bubble_pose(1.f, hmd);
    }
  }

  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("from", vec_json(glide_from_));
  r.set("to", vec_json(glide_to_));
  r.set("staged", Json(staged));
  r.set("duration_s", Json(glide_duration_s_));
  r.set("status", Json(cursor_status_));
  r.set("label", Json(format_cursor_label(cursor_status_)));
  r.set("alpha", Json(cursor_alpha_));
  {
    Json bubble_summary = bubbles_json(scene_clock());
    r.set("active_count", Json(static_cast<int>(bubbles_.size())));
    r.set("bubbles", bubble_summary.at("bubbles"));
  }
  if (staged) {
    r.set("stage_reason", Json(staging.reason));
    r.set("avoided_panels", Json(staging.avoided_panels));
    r.set("clamped", Json(staging.clamped));
  }
  return r;
}

Json Scene::cursor_set_label(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  std::string label;
  if (params.has("label") && params.at("label").is_string()) {
    label = params.at("label").as_string();
  } else if (params.has("name") && params.at("name").is_string()) {
    label = params.at("name").as_string();
  }
  set_cursor_label(label);
  rendered_status_ = "\x1";  // force the cursor texture to rebake with the new name
  std::string err;
  if (cursor_overlay_ready_) refresh_cursor_texture(&err);
  Json r = cursor_block_json(false);
  r.set("ok", Json(err.empty()));
  r.set("cursor_label", Json(cursor_label()));
  if (!err.empty()) r.set("error", Json(err));
  return r;
}

Json Scene::cursor_hide() {
  SceneLock lock(mu_, scenegraph_);
  for (auto& drag : ray_drags_) {
    if (drag.target == RayDragState::Target::Cursor) {
      drag = RayDragState{};
    }
  }
  cursor_visible_ = false;
  gliding_ = false;
  cursor_alpha_ = 0.f;
  set_cursor_status("");
  OverlayPresentCache& st = overlay_present_[kCursorKey];
  std::string err;
  backend_->set_overlay_alpha(kCursorKey, 0.f, &err);
  backend_->show_overlay(kCursorKey, false, &err);
  st.alpha = 0.f;
  st.visible = 0;
  clear_bubbles();
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("visible", Json(false));
  r.set("alpha", Json(0.0));
  r.set("active_count", Json(0));
  return r;
}

std::chrono::steady_clock::time_point Scene::scene_clock() const {
  return have_last_tick_ ? last_tick_ : std::chrono::steady_clock::now();
}

Json Scene::bubbles_json(const std::chrono::steady_clock::time_point& now) const {
  Json list = Json::array();
  float newest_remaining = 0.f;
  for (const auto& b : bubbles_) {
    const float age = std::chrono::duration<float>(now - b.created_at).count();
    const float remaining = b.ttl_s - age;
    Json item = Json::object();
    item.set("id", Json(b.id));
    item.set("text", Json(b.text));
    item.set("kind", Json(b.kind));
    item.set("ttl_s", Json(static_cast<double>(b.ttl_s)));
    item.set("age_s", Json(static_cast<double>(std::max(0.f, age))));
    item.set("remaining_s", Json(static_cast<double>(remaining)));
    list.push(std::move(item));
    newest_remaining = remaining;
  }
  Json o = Json::object();
  o.set("count", Json(static_cast<int>(bubbles_.size())));
  o.set("visible", Json(bubbles_visible_ && bubble_alpha_ > 0.01f && !bubbles_.empty() &&
                       cursor_visible_ && cursor_alpha_ > 0.01f));
  o.set("alpha", Json(bubbles_.empty() ? 0.0 : static_cast<double>(bubble_fade_alpha(newest_remaining))));
  o.set("bubbles", std::move(list));
  return o;
}

Json Scene::bubbles_result(bool ok, const std::string& error) const {
  Json r = bubbles_json(scene_clock());
  r.set("ok", Json(ok));
  r.set("active_count", Json(static_cast<int>(bubbles_.size())));
  if (!error.empty()) r.set("error", Json(error));
  return r;
}

void Scene::push_bubble(std::string text, std::string kind, float ttl_s) {
  if (kind == "reply" || kind == "thought") {
    bubbles_.erase(std::remove_if(bubbles_.begin(), bubbles_.end(),
                                  [](const CursorBubble& b) { return b.kind == "typing"; }),
                   bubbles_.end());
  }
  if (text.size() > 512) text.resize(512);
  if (kind == "typing") text = "• • •";
  CursorBubble b;
  b.id = "bubble-" + std::to_string(next_id_++);
  b.text = std::move(text);
  b.kind = std::move(kind);
  b.created_at = scene_clock();
  b.ttl_s = clampf(ttl_s, 0.05f, 120.f);
  bubbles_.push_back(std::move(b));
  while (static_cast<int>(bubbles_.size()) > kBubbleMaxVisible) {
    bubbles_.erase(bubbles_.begin());
  }
  bubbles_dirty_ = true;
}

void Scene::hide_bubbles_overlay() {
  if (!bubbles_visible_ && bubble_alpha_ <= 0.01f) {
    bubble_pose_valid_ = false;
    return;
  }
  bubble_alpha_ = 0.f;
  bubbles_visible_ = false;
  bubble_pose_valid_ = false;
  if (!bubbles_overlay_ready_) return;
  OverlayPresentCache& st = overlay_present_[kCursorBubblesOverlayKey];
  if (st.visible == 0 && st.alpha <= 0.01f) return;
  std::string err;
  backend_->set_overlay_alpha(kCursorBubblesOverlayKey, 0.f, &err);
  backend_->show_overlay(kCursorBubblesOverlayKey, false, &err);
  st.alpha = 0.f;
  st.visible = 0;
}

void Scene::clear_bubbles() {
  bubbles_.clear();
  bubbles_dirty_ = false;
  hide_bubbles_overlay();
}

bool Scene::ensure_bubbles(std::string* error) {
  if (!bubbles_overlay_ready_) {
    if (!backend_->create_overlay(kCursorBubblesOverlayKey, "Frame MCP Cursor Bubbles",
                                  bubble_width_m_, error)) {
      return false;
    }
    bubbles_overlay_ready_ = true;
    bubbles_dirty_ = true;
  }
  if (bubbles_dirty_) return refresh_bubbles_texture(error);
  return true;
}

bool Scene::refresh_bubbles_texture(std::string* error) {
  std::vector<BubbleDrawItem> items;
  items.reserve(bubbles_.size());
  const int n = static_cast<int>(bubbles_.size());
  for (int i = 0; i < n; ++i) {
    BubbleDrawItem d;
    d.text = bubbles_[static_cast<size_t>(i)].text;
    d.kind = bubbles_[static_cast<size_t>(i)].kind;
    d.newest = (i == n - 1);
    d.dim = (n <= 1) ? 1.f : (0.62f + 0.38f * (static_cast<float>(i) / static_cast<float>(n - 1)));
    items.push_back(std::move(d));
  }
  OverlayTexture tex = render_cursor_bubbles(items);
  if (!backend_->set_overlay_texture(kCursorBubblesOverlayKey, tex, error)) return false;
  bubbles_dirty_ = false;
  return true;
}

void Scene::apply_bubble_pose(float dt, const PoseSample& hmd) {
  if (bubbles_.empty() || !bubbles_overlay_ready_) return;
  if (!cursor_visible_ || cursor_alpha_ <= 0.01f) {
    bubbles_visible_ = false;
    OverlayPresentCache& st = overlay_present_[kCursorBubblesOverlayKey];
    const Mat34 hidden = st.have_transform ? st.transform : identity_at(current_cursor_pos());
    present_overlay(kCursorBubblesOverlayKey, hidden, 0.f, false);
    return;
  }
  const Vec3 cursor = current_cursor_pos();
  const Vec3 hmd_pos = hmd.valid ? hmd.position : cursor + Vec3{0.f, 0.f, 1.f};
  const Mat34 cursor_bb = billboard_facing_hmd(cursor, hmd_pos);
  const Vec3 right = normalize(mat_axis_x(cursor_bb));
  const Vec3 up = normalize(mat_axis_y(cursor_bb));
  const float dist = std::max(0.05f, length(hmd_pos - cursor));
  const float width = bubble_overlay_width_m(dist);
  const float height_m =
      width * (static_cast<float>(kBubbleCanvasH) / static_cast<float>(kBubbleCanvasW));
  const float m_per_px = width / static_cast<float>(kBubbleCanvasW);
  // Horizontal: put the primary bubble's tail tip just right of the cursor overlay.
  const float tail_tip_px =
      static_cast<float>(std::max(2, kBubbleLeftPadPx - kBubblePrimaryTailPx));
  const float left_edge_from_cursor = kBubbleTailAnchorXM - tail_tip_px * m_per_px;
  // Vertical: center the primary (newest, bottom-most) bubble on the cursor so its
  // tail sits right beside the cursor body; older bubbles stack upward from it.
  float primary_center_px = static_cast<float>(kBubbleCanvasH) * 0.5f;
  {
    std::vector<BubbleDrawItem> items;
    const int n = static_cast<int>(bubbles_.size());
    for (int i = 0; i < n; ++i) {
      BubbleDrawItem d;
      d.text = bubbles_[static_cast<size_t>(i)].text;
      d.kind = bubbles_[static_cast<size_t>(i)].kind;
      d.newest = (i == n - 1);
      items.push_back(std::move(d));
    }
    const std::vector<BubbleLayout> laid = layout_cursor_bubbles(items);
    if (!laid.empty()) {
      primary_center_px = static_cast<float>(laid.front().y) + laid.front().h * 0.5f;
    }
  }
  const float primary_above_center_m =
      (static_cast<float>(kBubbleCanvasH) * 0.5f - primary_center_px) * m_per_px;
  const Vec3 target = cursor + right * (left_edge_from_cursor + width * 0.5f) +
                      up * (kBubblePrimaryCenterYM - primary_above_center_m);
  if (!bubble_pose_valid_ || cursor_is_ray_held()) {
    bubble_pos_ = target;
    bubble_pose_valid_ = true;
  } else {
    const float k = clampf(dt * kBubbleFollowHz, 0.f, 1.f);
    bubble_pos_ = bubble_pos_ + (target - bubble_pos_) * k;
  }
  if (std::fabs(width - bubble_width_m_) > kOverlayPresentWidthEps || !bubbles_visible_) {
    bubble_width_m_ = width;
    present_overlay_width(kCursorBubblesOverlayKey, bubble_width_m_);
  }
  const Mat34 m = billboard_facing_hmd(bubble_pos_, hmd_pos);
  const bool show = bubble_alpha_ > 0.01f;
  bubbles_visible_ = show;
  present_overlay(kCursorBubblesOverlayKey, m, bubble_alpha_, show);
}

void Scene::ensure_cursor_for_bubbles(const PoseSample& hmd) {
  if (bubbles_.empty()) return;
  std::string err;
  if (!ensure_cursor(&err)) return;
  if (!cursor_visible_ || cursor_alpha_ <= 0.01f) {
    if (!cursor_ever_shown_) {
      const StagingResult staged = compute_staging_point(make_staging_input());
      cursor_pos_ = staged.point;
      gliding_ = false;
    }
    wake_cursor();
  } else {
    last_activity_ = scene_clock();
    cursor_alpha_ = 1.f;
  }
  apply_cursor_pose(hmd);
}

void Scene::tick_bubbles(float dt, const std::chrono::steady_clock::time_point& now,
                         const PoseSample& hmd) {
  if (bubbles_.empty()) {
    if (bubbles_visible_ || bubble_alpha_ > 0.01f) hide_bubbles_overlay();
    return;
  }
  bool expired = false;
  bubbles_.erase(std::remove_if(bubbles_.begin(), bubbles_.end(),
                                [&](const CursorBubble& b) {
                                  const float remaining =
                                      b.ttl_s - std::chrono::duration<float>(now - b.created_at).count();
                                  if (remaining <= 0.f) {
                                    expired = true;
                                    return true;
                                  }
                                  return false;
                                }),
                 bubbles_.end());
  if (bubbles_.empty()) {
    bubbles_dirty_ = false;
    hide_bubbles_overlay();
    return;
  }
  if (expired) bubbles_dirty_ = true;
  const float remaining = bubbles_.back().ttl_s -
                          std::chrono::duration<float>(now - bubbles_.back().created_at).count();
  bubble_alpha_ = bubble_fade_alpha(remaining);
  std::string err;
  if (!ensure_bubbles(&err)) return;
  ensure_cursor_for_bubbles(hmd);
  apply_bubble_pose(dt, hmd);
}

Json Scene::cursor_bubble(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  if (params.at("clear").as_bool(false)) {
    clear_bubbles();
    return bubbles_result(true);
  }
  std::string kind = params.at("kind").as_string("reply");
  if (kind.empty()) kind = "reply";
  if (!is_bubble_kind(kind)) {
    return bubbles_result(false, "invalid kind");
  }
  std::string text = params.at("text").as_string("");
  if (kind != "typing" && text.empty()) {
    return bubbles_result(false, "text is required");
  }
  float ttl = bubble_default_ttl_s(kind);
  if (params.has("ttl_s") && params.at("ttl_s").is_number()) {
    const float requested = static_cast<float>(params.at("ttl_s").as_number(ttl));
    if (requested <= 0.f) return bubbles_result(false, "ttl_s must be positive");
    ttl = requested;
  }
  push_bubble(std::move(text), kind, ttl);
  // Raster + texture upload (~20 ms) is deferred to the next tick_bubbles(), which
  // runs as soon as this client disconnects, so the reply returns immediately.
  const float remaining = bubbles_.back().ttl_s -
                          std::chrono::duration<float>(scene_clock() - bubbles_.back().created_at).count();
  bubble_alpha_ = bubble_fade_alpha(remaining);
  return bubbles_result(true);
}

Json Scene::stage_point(const Json& params) {
  (void)params;
  SceneLock lock(mu_, scenegraph_);
  StagingResult s = compute_staging_point(make_staging_input());
  Json r = Json::object();
  r.set("point", vec_json(s.point));
  r.set("avoided_panels", Json(s.avoided_panels));
  r.set("clamped", Json(s.clamped));
  r.set("reason", Json(s.reason));
  return r;
}

Json Scene::draw_callout(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const bool cursor_first =
      params.at("move_cursor").as_bool(params.at("cursor_first").as_bool(true));
  if (params.has("status") && params.at("status").is_string()) {
    set_cursor_status(params.at("status").as_string());
    route_status_to_bubble(params.at("status").as_string());
  } else if (cursor_first) {
    set_cursor_status("drawing");
  }
  bool staged = false;
  StagingResult staging;
  Vec3 target = resolve_target(params, &staged, &staging);

  std::string err;
  if (!ensure_cursor(&err)) {
    Json r = Json::object();
    r.set("ok", Json(false));
    r.set("error", Json(err));
    return r;
  }
  PoseSample hmd = backend_->hmd_pose();
  if (cursor_first) {
    glide_from_ = current_cursor_pos();
    glide_to_ = target;
    glide_duration_s_ = 0.35f;
    gliding_ = true;
    glide_start_ = std::chrono::steady_clock::now();
    wake_cursor();
    // Snap for RPC determinism after requesting the glide; tick() continues easing.
    cursor_pos_ = target;
    gliding_ = false;
    apply_cursor_pose(hmd);
  }

  const std::string id = params.at("id").as_string("callout-" + std::to_string(next_id_++));
  const std::string key = "steam.frame.mcp." + id;
  const std::string title = params.at("title").as_string("Callout");
  const std::string body = params.at("body").as_string("");
  const std::string badge = params.at("badge").as_string("");
  Color accent = parse_color(params, {56, 189, 248, 255});
  const int requested_scroll = static_cast<int>(params.at("scroll_offset").as_number(0));
  CalloutMetrics metrics = measure_callout(title, body, badge, requested_scroll);
  OverlayTexture tex = render_callout(title, body, badge, accent, metrics.scroll_offset);
  if (!backend_->create_overlay(key, title, 0.45f, &err) ||
      !backend_->set_overlay_texture(key, tex, &err)) {
    Json r = Json::object();
    r.set("ok", Json(false));
    r.set("error", Json(err));
    return r;
  }
  forget_overlay_present(key);
  Mat34 m = billboard_facing_hmd(target, hmd.position);
  present_overlay(key, m, 1.f, true);

  Drawing d;
  d.id = id;
  d.kind = "callout";
  d.overlay_key = key;
  d.position = target;
  d.width_m = 0.45f;
  d.title = title;
  d.body = body;
  d.badge = badge;
  d.accent_r = accent.r;
  d.accent_g = accent.g;
  d.accent_b = accent.b;
  d.accent_a = accent.a;
  d.scroll_offset = metrics.scroll_offset;
  d.max_scroll = metrics.max_scroll;
  d.canvas_w = metrics.canvas_w;
  d.canvas_h = metrics.canvas_h;
  d.overflowing = metrics.overflowing;
  drawings_[id] = d;

  if (cursor_first) {
    const Vec3 right = hmd_right(hmd.matrix);
    Vec3 to_hmd = hmd.position - target;
    const float len = length(to_hmd);
    if (len > 1e-4f) to_hmd = to_hmd * (1.f / len);
    cursor_pos_ = target + right * (0.45f * 0.55f) + Vec3{0.f, -0.10f, 0.f} + to_hmd * 0.03f;
    wake_cursor();
    apply_cursor_pose(hmd);
  }

  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("id", Json(id));
  r.set("position", vec_json(target));
  r.set("cursor_first", Json(cursor_first));
  r.set("staged", Json(staged));
  r.set("cursor", vec_json(current_cursor_pos()));
  r.set("status", Json(cursor_status_));
  r.set("label", Json(format_cursor_label(cursor_status_)));
  r.set("scroll_offset", Json(d.scroll_offset));
  r.set("max_scroll", Json(d.max_scroll));
  r.set("overflowing", Json(d.overflowing));
  r.set("canvas_width", Json(d.canvas_w));
  r.set("canvas_height", Json(d.canvas_h));
  r.set("frozen", Json(d.frozen));
  return r;
}

Json Scene::callout_scroll_json(const Drawing& d, bool ok, const std::string& error) const {
  Json r = Json::object();
  r.set("ok", Json(ok));
  if (!ok) r.set("error", Json(error));
  r.set("id", Json(d.id));
  r.set("scroll_offset", Json(d.scroll_offset));
  r.set("max_scroll", Json(d.max_scroll));
  r.set("overflowing", Json(d.overflowing));
  r.set("canvas_width", Json(d.canvas_w));
  r.set("canvas_height", Json(d.canvas_h));
  return r;
}

bool Scene::refresh_callout_texture(Drawing* d, std::string* error) {
  if (!d) return false;
  Color accent{d->accent_r, d->accent_g, d->accent_b, d->accent_a};
  CalloutMetrics metrics = measure_callout(d->title, d->body, d->badge, d->scroll_offset);
  d->scroll_offset = metrics.scroll_offset;
  d->max_scroll = metrics.max_scroll;
  d->canvas_w = metrics.canvas_w;
  d->canvas_h = metrics.canvas_h;
  d->overflowing = metrics.overflowing;
  OverlayTexture tex =
      render_callout(d->title, d->body, d->badge, accent, d->scroll_offset);
  return backend_->set_overlay_texture(d->overlay_key, tex, error);
}

Json Scene::apply_callout_scroll(Drawing* d, int scroll_offset, std::string* error) {
  if (!d) {
    Json r = Json::object();
    r.set("ok", Json(false));
    r.set("error", Json("callout not found"));
    return r;
  }
  const int clamped = clamp_callout_scroll(scroll_offset, d->max_scroll);
  if (clamped == d->scroll_offset) return callout_scroll_json(*d);
  d->scroll_offset = clamped;
  if (!refresh_callout_texture(d, error)) {
    return callout_scroll_json(*d, false, error ? *error : "texture upload failed");
  }
  return callout_scroll_json(*d);
}

OverlayQuad Scene::callout_overlay_quad(const Drawing& d, const PoseSample& hmd) const {
  OverlayQuad q;
  q.key = d.overlay_key;
  q.name = d.title;
  q.visible = true;
  q.pose = billboard_facing_hmd(d.position, hmd.position);
  q.width_m = d.width_m;
  if (d.canvas_w > 0) {
    q.height_m = d.width_m * (static_cast<float>(d.canvas_h) / static_cast<float>(d.canvas_w));
  }
  return q;
}

Json Scene::scroll_callout(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string id = params.at("id").as_string(params.at("drawing_id").as_string(""));
  Json missing = Json::object();
  missing.set("ok", Json(false));
  if (id.empty()) {
    missing.set("error", Json("id is required"));
    return missing;
  }
  auto it = drawings_.find(id);
  if (it == drawings_.end() || it->second.kind != "callout") {
    missing.set("error", Json("callout not found"));
    missing.set("id", Json(id));
    return missing;
  }
  Drawing& d = it->second;
  int next = d.scroll_offset;
  if (params.has("scroll_offset") && params.at("scroll_offset").is_number()) {
    next = static_cast<int>(params.at("scroll_offset").as_number(static_cast<double>(next)));
  } else if (params.has("delta") && params.at("delta").is_number()) {
    next += static_cast<int>(params.at("delta").as_number(0));
  }
  std::string err;
  return apply_callout_scroll(&d, next, &err);
}

void Scene::tick_callout_scroll(float dt, const PoseSample& hmd,
                                const std::vector<ControllerSample>& controllers) {
  for (auto& kv : drawings_) {
    Drawing& d = kv.second;
    if (d.kind != "callout" || d.max_scroll <= 0) continue;
    const OverlayQuad quad = callout_overlay_quad(d, hmd);
    float stick = 0.f;
    bool hovered = false;
    for (const auto& c : controllers) {
      if (!c.connected || !c.pose.valid) continue;
      if (hand_is_ray_dragging(c.role)) continue;
      OverlayHit hit;
      if (!ray_hits_overlay(c.origin, c.direction, quad, &hit)) continue;
      hovered = true;
      if (std::fabs(c.stick_y) > std::fabs(stick)) stick = c.stick_y;
    }
    if (!hovered || std::fabs(stick) < kCalloutStickDeadzone) continue;
    const float px = -stick * kCalloutScrollPxPerSec * dt;
    const int delta = static_cast<int>(px + (px >= 0.f ? 0.5f : -0.5f));
    if (delta == 0) continue;
    const int next = clamp_callout_scroll(d.scroll_offset + delta, d.max_scroll);
    if (next == d.scroll_offset) continue;
    d.scroll_offset = next;
    std::string err;
    refresh_callout_texture(&d, &err);
  }
}

Json Scene::draw_3d_object(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const bool cursor_first =
      params.at("move_cursor").as_bool(params.at("cursor_first").as_bool(true));
  if (params.has("status") && params.at("status").is_string()) {
    set_cursor_status(params.at("status").as_string());
    route_status_to_bubble(params.at("status").as_string());
  } else if (cursor_first) {
    set_cursor_status("drawing");
  }
  bool staged = false;
  StagingResult staging;
  Vec3 target = resolve_target(params, &staged, &staging);
  std::string err;
  if (!ensure_cursor(&err)) {
    Json r = Json::object();
    r.set("ok", Json(false));
    r.set("error", Json(err));
    return r;
  }
  PoseSample hmd = backend_->hmd_pose();
  if (cursor_first) {
    cursor_pos_ = target;
    gliding_ = false;
    wake_cursor();
    apply_cursor_pose(hmd);
  }
  std::string kind = params.at("kind").as_string(params.at("shape").as_string("cube"));
  if (kind != "cube" && kind != "sphere" && kind != "pyramid" && kind != "ring") {
    kind = "cube";
  }
  const std::string id = params.at("id").as_string("object-" + std::to_string(next_id_++));
  const std::string key = "steam.frame.mcp." + id;
  Color color = parse_color(params, {56, 189, 248, 255});
  OverlayTexture tex = render_primitive(kind, color);
  const float width = static_cast<float>(params.at("width_m").as_number(0.28));
  if (!backend_->create_overlay(key, kind, width, &err) ||
      !backend_->set_overlay_texture(key, tex, &err)) {
    Json r = Json::object();
    r.set("ok", Json(false));
    r.set("error", Json(err));
    return r;
  }
  forget_overlay_present(key);
  Mat34 m = billboard_facing_hmd(target, hmd.position);
  present_overlay(key, m, 1.f, true);
  Drawing d;
  d.id = id;
  d.kind = kind;
  d.overlay_key = key;
  d.position = target;
  d.width_m = width;
  drawings_[id] = d;

  if (cursor_first) {
    const Vec3 right = hmd_right(hmd.matrix);
    Vec3 to_hmd = hmd.position - target;
    const float len = length(to_hmd);
    if (len > 1e-4f) to_hmd = to_hmd * (1.f / len);
    cursor_pos_ = target + right * (width * 0.55f) + Vec3{0.f, -0.10f, 0.f} + to_hmd * 0.03f;
    wake_cursor();
    apply_cursor_pose(hmd);
  }

  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("id", Json(id));
  r.set("kind", Json(kind));
  r.set("position", vec_json(target));
  r.set("cursor_first", Json(cursor_first));
  r.set("staged", Json(staged));
  r.set("cursor", vec_json(current_cursor_pos()));
  r.set("status", Json(cursor_status_));
  r.set("label", Json(format_cursor_label(cursor_status_)));
  r.set("frozen", Json(d.frozen));
  return r;
}

Json Scene::clear_drawings(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  Json cleared = Json::array();
  if (params.has("id") && params.at("id").is_string() && !params.at("id").as_string().empty()) {
    const std::string id = params.at("id").as_string();
    auto it = drawings_.find(id);
    if (it != drawings_.end()) {
      forget_overlay_present(it->second.overlay_key);
      backend_->destroy_overlay(it->second.overlay_key);
      cleared.push(Json(id));
      drawings_.erase(it);
    }
  } else {
    for (auto& kv : drawings_) {
      forget_overlay_present(kv.second.overlay_key);
      backend_->destroy_overlay(kv.second.overlay_key);
      cleared.push(Json(kv.first));
    }
    drawings_.clear();
  }
  const bool include_models = params.at("include_models").as_bool(true);
  Json models_cleared = Json::array();
  if (include_models && !(params.has("id") && params.at("id").is_string() &&
                          !params.at("id").as_string().empty())) {
    for (const auto& m : scenegraph_.models()) models_cleared.push(Json(m.id));
    scenegraph_.clear_3d_models();
  }
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("cleared", std::move(cleared));
  r.set("cleared_models", std::move(models_cleared));
  r.set("include_models", Json(include_models));
  return r;
}

Json Scene::spawn_3d_model(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  if (params.has("anchor") && params.at("anchor").is_string()) {
    std::string anchor;
    std::string anchor_err;
    if (!parse_model_anchor(params.at("anchor").as_string(), &anchor, &anchor_err)) {
      Json err = Json::object();
      err.set("ok", Json(false));
      err.set("error", Json(anchor_err));
      return err;
    }
    const std::string surface_id = params.at("surface_id").as_string();
    if (!surface_id.empty() && !anchor_is_world(anchor)) {
      Json err = Json::object();
      err.set("ok", Json(false));
      err.set("error", Json("surface_id requires world anchor"));
      return err;
    }
  }
  const std::string surface_id = params.at("surface_id").as_string();
  if (surface_id.empty()) {
    Json res = scenegraph_.spawn_3d_model(params);
    const PoseSample hmd = backend_->hmd_pose();
    const auto controllers = backend_->controllers(false);
    scenegraph_.resolve_anchor_world_poses(hmd, controller_pose(controllers, "left"),
                                           controller_pose(controllers, "right"), 0.f);
    return res;
  }

  const Json& pos_obj = params.at("position");
  const bool has_x = params.has("x") || (pos_obj.is_object() && pos_obj.has("x"));
  const bool has_y = params.has("y") || (pos_obj.is_object() && pos_obj.has("y"));
  const bool has_z = params.has("z") || (pos_obj.is_object() && pos_obj.has("z"));

  const Surface* surface = nullptr;
  if (surface_id == "nearest") {
    const auto& all = surfaces_.surfaces();
    if (all.empty()) {
      Json err = Json::object();
      err.set("ok", Json(false));
      err.set("error", Json("no surfaces available"));
      return err;
    }
    const PoseSample hmd = backend_->hmd_pose();
    Vec3 ref = hmd.valid ? hmd.position : Vec3{0.f, 1.4f, 0.f};
    if (has_x) ref.x = static_cast<float>(params.has("x") ? params.at("x").as_number(ref.x) : pos_obj.at("x").as_number(ref.x));
    if (has_z) ref.z = static_cast<float>(params.has("z") ? params.at("z").as_number(ref.z) : pos_obj.at("z").as_number(ref.z));
    float best_d2 = std::numeric_limits<float>::infinity();
    for (const auto& s : all) {
      const float dx = s.center.x - ref.x;
      const float dz = s.center.z - ref.z;
      const float dy = (has_x || has_z) ? 0.f : (s.center.y - ref.y);
      const float d2 = dx * dx + dy * dy + dz * dz;
      if (d2 < best_d2) {
        best_d2 = d2;
        surface = &s;
      }
    }
  } else {
    surface = surfaces_.find(surface_id);
    if (!surface) {
      Json err = Json::object();
      err.set("ok", Json(false));
      err.set("error", Json("unknown surface_id: " + surface_id));
      return err;
    }
  }

  std::string source = params.at("source").as_string();
  Vec3 scale{0.2f, 0.2f, 0.2f};
  if (params.has("scale")) {
    const Json& sv = params.at("scale");
    if (sv.is_number()) {
      const float s = static_cast<float>(sv.as_number(0.2));
      scale = {s, s, s};
    } else if (sv.is_array() && sv.items().size() == 1 && sv.items()[0].is_number()) {
      const float s = static_cast<float>(sv.items()[0].as_number(0.2));
      scale = {s, s, s};
    } else if (sv.is_array() && sv.items().size() >= 3) {
      scale = {
          static_cast<float>(sv.items()[0].as_number(0.2)),
          static_cast<float>(sv.items()[1].as_number(0.2)),
          static_cast<float>(sv.items()[2].as_number(0.2)),
      };
    }
  }
  Vec3 half{};
  float bottom_offset_y = scale.y * 0.5f;
  compute_model_collider(source, scale, &half, &bottom_offset_y);

  Json adjusted = params;
  if (!has_x) adjusted.set("x", Json(static_cast<double>(surface->center.x)));
  if (!has_z) adjusted.set("z", Json(static_cast<double>(surface->center.z)));
  if (!has_y) adjusted.set("y", Json(static_cast<double>(surface->center.y + bottom_offset_y)));
  Json res = scenegraph_.spawn_3d_model(adjusted);
  res.set("surface_id", Json(surface->id));
  const PoseSample hmd = backend_->hmd_pose();
  const auto controllers = backend_->controllers(false);
  scenegraph_.resolve_anchor_world_poses(hmd, controller_pose(controllers, "left"),
                                         controller_pose(controllers, "right"), 0.f);
  return res;
}

Json Scene::update_3d_model(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string id = params.at("id").as_string();
  const bool pose_change = params.has("x") || params.has("y") || params.has("z") ||
                           params.has("rotation") || params.has("euler_deg") ||
                           params.has("anchor") || params.has("scale") || params.has("velocity") ||
                           params.has("physics");
  if (pose_change && !id.empty()) {
    for (const auto& model : scenegraph_.models()) {
      if (model.id == id && model.frozen) {
        Json err = Json::object();
        err.set("ok", Json(false));
        err.set("error", Json("model is frozen"));
        err.set("id", Json(id));
        err.set("frozen", Json(true));
        return err;
      }
    }
  }
  Json adjusted = params;
  if (!id.empty() && params.has("anchor") && params.at("anchor").is_string()) {
    std::string want;
    std::string anchor_err;
    if (!parse_model_anchor(params.at("anchor").as_string(), &want, &anchor_err)) {
      Json err = Json::object();
      err.set("ok", Json(false));
      err.set("error", Json(anchor_err));
      return err;
    }
    for (auto& model : scenegraph_.mutable_models()) {
      if (model.id != id) continue;
      if (anchor_is_world(want) && !anchor_is_world(model.anchor)) {
        const PoseSample hmd = backend_->hmd_pose();
        const auto controllers = backend_->controllers(false);
        scenegraph_.resolve_anchor_world_poses(hmd, controller_pose(controllers, "left"),
                                               controller_pose(controllers, "right"), 0.f);
        scenegraph_.detach_model_to_world(&model);
        if (!has_explicit_xyz(params)) {
          adjusted.set("x", Json(static_cast<double>(model.position.x)));
          adjusted.set("y", Json(static_cast<double>(model.position.y)));
          adjusted.set("z", Json(static_cast<double>(model.position.z)));
          Json rot = Json::array();
          rot.push(Json(static_cast<double>(model.rotation.w)));
          rot.push(Json(static_cast<double>(model.rotation.x)));
          rot.push(Json(static_cast<double>(model.rotation.y)));
          rot.push(Json(static_cast<double>(model.rotation.z)));
          adjusted.set("rotation", std::move(rot));
        }
      }
      break;
    }
  }
  return scenegraph_.update_3d_model(adjusted);
}

Json Scene::remove_3d_model(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string id = params.at("id").as_string();
  for (auto& drag : ray_drags_) {
    if (drag.target == RayDragState::Target::Model && drag.model_id == id) {
      drag = RayDragState{};
    }
  }
  return scenegraph_.remove_3d_model(params);
}

Json Scene::clear_3d_models(const Json& params) {
  (void)params;
  SceneLock lock(mu_, scenegraph_);
  for (auto& drag : ray_drags_) {
    if (drag.target == RayDragState::Target::Model) drag = RayDragState{};
  }
  return scenegraph_.clear_3d_models();
}

Json Scene::list_3d_models() const {
  std::lock_guard<std::mutex> lock(mu_);
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("models", scenegraph_.list_models());
  return r;
}

Json Scene::drawing_json(const Drawing& d) const {
  Json o = Json::object();
  o.set("id", Json(d.id));
  o.set("kind", Json(d.kind));
  o.set("overlay_key", Json(d.overlay_key));
  o.set("position", vec_json(d.position));
  o.set("width_m", Json(d.width_m));
  o.set("frozen", Json(d.frozen));
  if (d.kind == "callout") {
    o.set("scroll_offset", Json(d.scroll_offset));
    o.set("max_scroll", Json(d.max_scroll));
    o.set("overflowing", Json(d.overflowing));
    o.set("canvas_width", Json(d.canvas_w));
    o.set("canvas_height", Json(d.canvas_h));
  }
  return o;
}

void Scene::freeze_model(Model3D* model, bool frozen) {
  if (!model) return;
  if (frozen) {
    for (auto& drag : ray_drags_) {
      if (drag.target == RayDragState::Target::Model && drag.model_id == model->id) {
        drag = RayDragState{};
      }
    }
    if (!anchor_is_world(model->anchor)) {
      const PoseSample hmd = backend_->hmd_pose();
      const auto controllers = backend_->controllers(false);
      scenegraph_.resolve_anchor_world_poses(hmd, controller_pose(controllers, "left"),
                                             controller_pose(controllers, "right"), 0.f);
      scenegraph_.detach_model_to_world(model);
    }
    model->frozen = true;
    model->velocity = {};
    model->sleeping = true;
    model->grabbed_by.clear();
    model->ray_grabbed = false;
  } else {
    model->frozen = false;
  }
}

Json Scene::freeze_one_locked(const std::string& id, const std::string& kind, bool frozen) {
  Json r = Json::object();
  const bool want_model = kind.empty() || kind == "model" || kind == "models";
  const bool want_drawing = kind.empty() || kind == "callout" || kind == "callouts" ||
                            kind == "drawing" || kind == "drawings" || kind == "object" ||
                            kind == "objects" || kind == "marker" || kind == "markers" ||
                            kind == "annotation" || kind == "annotations";
  if (want_model) {
    for (auto& model : scenegraph_.mutable_models()) {
      if (model.helper) continue;
      if (model.id != id) continue;
      freeze_model(&model, frozen);
      r.set("ok", Json(true));
      r.set("kind", Json("model"));
      r.set("id", Json(model.id));
      r.set("frozen", Json(model.frozen));
      r.set("model", scenegraph_.model_json(model));
      return r;
    }
  }
  if (want_drawing) {
    for (auto& kv : drawings_) {
      Drawing& d = kv.second;
      if (d.id != id && d.overlay_key != id) continue;
      d.frozen = frozen;
      r.set("ok", Json(true));
      r.set("kind", Json(d.kind == "callout" ? "callout" : "object"));
      r.set("id", Json(d.id));
      r.set("overlay_key", Json(d.overlay_key));
      r.set("frozen", Json(d.frozen));
      r.set("drawing", drawing_json(d));
      return r;
    }
  }
  r.set("ok", Json(false));
  r.set("error", Json("unknown id"));
  r.set("id", Json(id));
  if (!kind.empty()) r.set("kind", Json(kind));
  return r;
}

Json Scene::set_frozen(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string id = params.at("id").as_string(params.at("target").as_string());
  std::string kind = params.at("kind").as_string();
  for (char& c : kind) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  const bool frozen = params.has("frozen") ? params.at("frozen").as_bool(true) : true;
  const bool all = kind == "all" || id.empty() || id == "all" || id == "*";
  if (!all) {
    return freeze_one_locked(id, kind, frozen);
  }
  Json items = Json::array();
  const bool want_model = kind.empty() || kind == "all" || kind == "model" || kind == "models";
  const bool want_drawing = kind.empty() || kind == "all" || kind == "callout" ||
                            kind == "callouts" || kind == "drawing" || kind == "drawings" ||
                            kind == "object" || kind == "objects";
  if (want_model) {
    for (auto& model : scenegraph_.mutable_models()) {
      if (model.helper) continue;
      freeze_model(&model, frozen);
      Json item = Json::object();
      item.set("kind", Json("model"));
      item.set("id", Json(model.id));
      item.set("frozen", Json(model.frozen));
      items.push(std::move(item));
    }
  }
  if (want_drawing) {
    for (auto& kv : drawings_) {
      kv.second.frozen = frozen;
      Json item = Json::object();
      item.set("kind", Json(kv.second.kind == "callout" ? "callout" : "object"));
      item.set("id", Json(kv.second.id));
      item.set("overlay_key", Json(kv.second.overlay_key));
      item.set("frozen", Json(kv.second.frozen));
      items.push(std::move(item));
    }
  }
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("frozen", Json(frozen));
  r.set("count", Json(static_cast<int>(items.size())));
  r.set("items", std::move(items));
  return r;
}

Json Scene::list_frozen() const {
  std::lock_guard<std::mutex> lock(mu_);
  Json models = Json::array();
  Json drawings = Json::array();
  Json items = Json::array();
  for (const auto& model : scenegraph_.models()) {
    if (model.helper || !model.frozen) continue;
    models.push(scenegraph_.model_json(model));
    Json item = Json::object();
    item.set("kind", Json("model"));
    item.set("id", Json(model.id));
    item.set("frozen", Json(true));
    items.push(std::move(item));
  }
  for (const auto& kv : drawings_) {
    if (!kv.second.frozen) continue;
    drawings.push(drawing_json(kv.second));
    Json item = Json::object();
    item.set("kind", Json(kv.second.kind == "callout" ? "callout" : "object"));
    item.set("id", Json(kv.second.id));
    item.set("overlay_key", Json(kv.second.overlay_key));
    item.set("frozen", Json(true));
    items.push(std::move(item));
  }
  const int count = static_cast<int>(items.size());
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("models", std::move(models));
  r.set("drawings", std::move(drawings));
  r.set("items", std::move(items));
  r.set("count", Json(count));
  return r;
}

ControllerSample Scene::pick_hand(const std::string& role) const {
  ControllerSample left;
  left.role = "left";
  ControllerSample right;
  right.role = "right";
  for (const auto& c : backend_->controllers(false)) {
    if (c.role == "left")
      left = c;
    else if (c.role == "right")
      right = c;
  }
  const std::string want = role.empty() ? "auto" : role;
  if (want == "left") return left;
  if (want == "right") return right;
  if (right.connected && right.pose.valid && right.trigger_value >= 0.5f) return right;
  if (left.connected && left.pose.valid && left.trigger_value >= 0.5f) return left;
  if (right.connected && right.pose.valid) return right;
  return left;
}

void Scene::persist_surfaces() { surfaces_.save_default(); }

// Explicit corner-handle edit promotes a passive session-only surface to persisted.
void Scene::promote_surface(Surface* surface) {
  if (!surface || !surface_is_passive(*surface)) return;
  surface->persistent = true;
  surface->source = "manual";
}

namespace {

// SteamVR stock rendermodels, referenced by install path only (never copied).
bool stock_rendermodel_present(const char* name) {
  const std::filesystem::path path = std::filesystem::path("/opt/steamvr/resources/rendermodels") /
                                     name / (std::string(name) + ".obj");
  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

}  // namespace

namespace {

constexpr const char* kSurfaceInputOverlayKey = "steam.frame.mcp.surface.input";

// Quaternion for a rotation about +Y by the surface yaw convention
// (rotate_yaw: x' = x cos - z sin), i.e. a right-handed Y rotation by -yaw.
Quat quat_surface_yaw(float yaw_rad) { return quat_from_euler_deg(0.f, -yaw_rad * kRadToDeg, 0.f); }

// Controller yaw in the surface yaw convention, gimbal-lock safe when pointing
// steeply downward at a tabletop.
float controller_yaw(const ControllerSample& c) {
  const float horiz = std::sqrt(c.direction.x * c.direction.x + c.direction.z * c.direction.z);
  if (horiz >= 0.15f) return yaw_from_forward(c.direction);
  const Vec3 right = quat_rotate(c.pose.orientation, {1.f, 0.f, 0.f});
  return std::atan2(right.z, right.x);
}

}  // namespace

void Scene::show_surface_outline(const Surface& surface, float fade_after_s, bool explicit_show) {
  if (surfaces_hidden_) return;
  // Handing the outline to another surface: drop the previous surface's pieces so
  // no stale outline is left behind (ids embed the surface id).
  if (!outline_.surface_id.empty() && outline_.surface_id != surface.id) {
    scenegraph_.remove_helpers_with_prefix("__sf_outline_");
  }
  const float clamped_fade = std::max(0.05f, fade_after_s);
  outline_.surface_id = surface.id;
  outline_.visible = true;
  outline_.explicit_show = explicit_show;
  outline_.dragging = false;
  outline_.drag_corner = -1;
  outline_.hover_handle = -1;
  outline_.age_s = 0.f;
  outline_.fade_after_s = clamped_fade;
  outline_.base_fade_after_s = clamped_fade;
  outline_.opacity = explicit_show ? 0.9f : 0.55f;
  upsert_outline_models(surface, outline_.opacity);
  sync_surface_input_overlay(&surface);
}

void Scene::hide_surface_outline() {
  sync_surface_input_overlay(nullptr);
  if (outline_.surface_id.empty() && !outline_.visible) return;
  scenegraph_.remove_helpers_with_prefix("__sf_outline_");
  outline_ = SurfaceVisualizer{};
}

void Scene::sync_surface_colors() {
  if (surfaces_hidden_) {
    scenegraph_.remove_helpers_with_prefix("__sf_scolor_");
    return;
  }
  static const bool has_square = stock_rendermodel_present("unit_square");
  std::vector<std::string> keep;
  for (const auto& s : surfaces_.surfaces()) {
    if (s.color.empty()) continue;
    const std::string id = "__sf_scolor_" + s.id;
    keep.push_back(id);
    const Quat yaw_q = quat_surface_yaw(s.yaw_rad);
    const Quat rot = has_square ? quat_mul(yaw_q, quat_from_euler_deg(90.f, 0.f, 0.f)) : yaw_q;
    Json p = Json::object();
    p.set("id", Json(id));
    p.set("source", Json(has_square ? "unit_square" : "unit_cube"));
    p.set("x", Json(s.center.x));
    p.set("y", Json(s.center.y + 0.0006f));
    p.set("z", Json(s.center.z));
    Json sc = Json::array();
    if (has_square) {
      sc.push(Json(s.width_m * 0.5f));
      sc.push(Json(s.depth_m * 0.5f));
      sc.push(Json(1.f));
    } else {
      sc.push(Json(s.width_m));
      sc.push(Json(0.002f));
      sc.push(Json(s.depth_m));
    }
    p.set("scale", std::move(sc));
    Json r = Json::array();
    r.push(Json(rot.w));
    r.push(Json(rot.x));
    r.push(Json(rot.y));
    r.push(Json(rot.z));
    p.set("rotation", std::move(r));
    p.set("color", Json(s.color));
    p.set("solid", Json(true));
    p.set("opacity", Json(static_cast<double>(clampf(s.color_opacity, 0.05f, 1.f))));
    p.set("helper", Json(true));
    scenegraph_.spawn_3d_model(p);
  }
  std::vector<std::string> stale;
  for (const auto& m : scenegraph_.models()) {
    if (m.helper && m.id.rfind("__sf_scolor_", 0) == 0 &&
        std::find(keep.begin(), keep.end(), m.id) == keep.end()) {
      stale.push_back(m.id);
    }
  }
  for (const auto& id : stale) scenegraph_.remove_3d_model(id);
}

void Scene::sync_surface_input_overlay(const Surface* surface) {
  const bool want = !surfaces_hidden_ && outline_.visible && surface &&
                    backend_ && backend_->dashboard_visible();
  if (!want) {
    if (surface_input_overlay_visible_ && backend_) {
      backend_->show_overlay(kSurfaceInputOverlayKey, false, nullptr);
    }
    surface_input_overlay_visible_ = false;
    surface_input_have_pose_ = false;
    surface_mouse_down_ = false;
    surface_mouse_role_.clear();
    surface_mouse_has_uv_ = false;
    surface_input_mask_valid_ = false;
    return;
  }
  if (!surface_input_overlay_ready_) {
    if (!backend_->create_overlay(kSurfaceInputOverlayKey, "Surface Input", 1.f, nullptr)) {
      return;
    }
    backend_->set_overlay_interactive(kSurfaceInputOverlayKey, true);
    backend_->set_overlay_alpha(kSurfaceInputOverlayKey, 1.f, nullptr);
    surface_input_overlay_ready_ = true;
  }
  // Sized to the surface plus its handle margin. Drags follow the controller pose,
  // so the quad never needs to grow while dragging.
  const float w = surface->width_m + 0.16f;
  const float d = surface->depth_m + 0.16f;
  const int tw = 64;
  const int th =
      std::max(16, std::min(256, static_cast<int>(std::lround(64.f * d / std::max(0.05f, w)))));
  if (tw != surface_input_tex_w_ || th != surface_input_tex_h_) {
    OverlayTexture tex;
    tex.width = tw;
    tex.height = th;
    tex.rgba.assign(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u, 0u);
    for (size_t i = 3; i < tex.rgba.size(); i += 4) tex.rgba[i] = 1u;  // 1/255 alpha: invisible but hit-tested
    backend_->set_overlay_texture(kSurfaceInputOverlayKey, tex, nullptr);
    surface_input_tex_w_ = tw;
    surface_input_tex_h_ = th;
  }
  if (std::fabs(w - surface_input_width_m_) > 0.005f) {
    backend_->set_overlay_width(kSurfaceInputOverlayKey, w, nullptr);
    surface_input_width_m_ = w;
  }
  const bool pose_moved = !surface_input_have_pose_ ||
                          length(surface->center - surface_input_center_) > 0.002f ||
                          std::fabs(wrap_angle_rad(surface->yaw_rad - surface_input_yaw_)) > 0.005f;
  if (pose_moved) {
    // OpenVR overlays lie in local XY facing +Z; pitching -90 deg about X points +Z straight up (+Y).
    const Quat q = quat_mul(quat_surface_yaw(surface->yaw_rad), quat_from_euler_deg(-90.f, 0.f, 0.f));
    Vec3 pos = surface->center;
    pos.y += 0.003f;
    backend_->set_overlay_transform(kSurfaceInputOverlayKey, quat_to_mat(q, pos), nullptr);
    surface_input_center_ = surface->center;
    surface_input_yaw_ = surface->yaw_rad;
    surface_input_have_pose_ = true;
  }
  if (!surface_input_overlay_visible_) {
    backend_->show_overlay(kSurfaceInputOverlayKey, true, nullptr);
    surface_input_overlay_visible_ = true;
    surface_input_mask_valid_ = false;
  }
  sync_surface_input_mask(*surface);
}

namespace {

// Axis-aligned rectangle in the surface's local XZ frame.
struct LocalRect {
  float x0, z0, x1, z1;
};

// rect minus hole, as up to four rectangles.
void subtract_rect(const LocalRect& r, const LocalRect& h, std::vector<LocalRect>* out) {
  const float hx0 = std::max(r.x0, h.x0);
  const float hz0 = std::max(r.z0, h.z0);
  const float hx1 = std::min(r.x1, h.x1);
  const float hz1 = std::min(r.z1, h.z1);
  if (hx0 >= hx1 || hz0 >= hz1) {
    out->push_back(r);
    return;
  }
  if (hx0 > r.x0) out->push_back({r.x0, r.z0, hx0, r.z1});
  if (hx1 < r.x1) out->push_back({hx1, r.z0, r.x1, r.z1});
  if (hz0 > r.z0) out->push_back({hx0, r.z0, hx1, hz0});
  if (hz1 < r.z1) out->push_back({hx0, hz1, hx1, r.z1});
}

}  // namespace

// Laser targets on the input overlay: the surface plus the bar hit margin, which
// already contains the corner squares, the grab bars, and the fill.
// The margin around the surface is see-through, and so is the footprint of any
// grabbable model resting over the surface, so the SteamVR laser reaches it.
void Scene::sync_surface_input_mask(const Surface& surface) {
  if (!backend_ || surface_input_tex_w_ <= 0 || surface_input_tex_h_ <= 0) return;
  const float w = surface.width_m + 0.16f;
  const float d = surface.depth_m + 0.16f;
  const float hx = surface.width_m * 0.5f;
  const float hz = surface.depth_m * 0.5f;

  std::vector<LocalRect> holes;
  for (const auto& model : scenegraph_.models()) {
    if (model.helper || model.frozen) continue;
    const ModelRayBounds b = model_ray_bounds(model);
    const Vec3 c = model_collider_center(b.position, b.half_extents, b.bottom_offset_y);
    // Only models sitting on or just above this surface cast a footprint on it.
    const float bottom = c.y - b.half_extents.y;
    if (bottom > surface.center.y + 0.25f || c.y + b.half_extents.y < surface.center.y - 0.05f) {
      continue;
    }
    LocalRect h{1e9f, 1e9f, -1e9f, -1e9f};
    for (int i = 0; i < 4; ++i) {
      const Vec3 corner = {c.x + ((i & 1) ? b.half_extents.x : -b.half_extents.x), c.y,
                           c.z + ((i & 2) ? b.half_extents.z : -b.half_extents.z)};
      const Vec3 l = rotate_yaw(corner - surface.center, -surface.yaw_rad);
      h.x0 = std::min(h.x0, l.x);
      h.x1 = std::max(h.x1, l.x);
      h.z0 = std::min(h.z0, l.z);
      h.z1 = std::max(h.z1, l.z);
    }
    holes.push_back(h);
  }

  std::vector<LocalRect> pieces = {{-(hx + kBarHitRadiusM), -(hz + kBarHitRadiusM),
                                    hx + kBarHitRadiusM, hz + kBarHitRadiusM}};
  for (const auto& hole : holes) {
    std::vector<LocalRect> next;
    for (const auto& r : pieces) subtract_rect(r, hole, &next);
    pieces.swap(next);
  }

  // Overlay local +X is surface local +X; overlay local +Y is surface local -Z.
  // Mask pixels use a top-left origin, and the texture top is overlay +Y.
  const float tw = static_cast<float>(surface_input_tex_w_);
  const float th = static_cast<float>(surface_input_tex_h_);
  std::vector<OverlayMaskRect> mask;
  for (const auto& r : pieces) {
    if (r.x1 - r.x0 < 1e-4f || r.z1 - r.z0 < 1e-4f) continue;
    OverlayMaskRect m;
    m.x = (r.x0 / w + 0.5f) * tw;
    m.w = (r.x1 - r.x0) / w * tw;
    m.y = (0.5f - r.z1 / d) * th;
    m.h = (r.z1 - r.z0) / d * th;
    mask.push_back(m);
  }
  bool same = surface_input_mask_valid_ && mask.size() == surface_input_mask_.size();
  for (size_t i = 0; same && i < mask.size(); ++i) {
    same = std::fabs(mask[i].x - surface_input_mask_[i].x) < 0.25f &&
           std::fabs(mask[i].y - surface_input_mask_[i].y) < 0.25f &&
           std::fabs(mask[i].w - surface_input_mask_[i].w) < 0.25f &&
           std::fabs(mask[i].h - surface_input_mask_[i].h) < 0.25f;
  }
  if (same) return;
  backend_->set_overlay_intersection_mask(kSurfaceInputOverlayKey, mask);
  surface_input_mask_ = mask;
  surface_input_mask_valid_ = true;
}

namespace {

constexpr float kBeamThicknessM = 0.003f;

// Where the controller ray meets the surface plane, or the controller itself
// projected onto that plane when the ray misses it.
Vec3 outline_plane_point(const ControllerSample& c, float y) {
  Vec3 plane;
  if (!ray_hit_plane_y(c.origin, c.direction, y, &plane)) {
    plane = c.origin;
    plane.y = y;
  }
  return plane;
}

Quat quat_rotate_z_to(Vec3 dir) {
  const Vec3 from{0.f, 0.f, 1.f};
  const float c = dot(from, dir);
  if (c < -0.9999f) return quat_from_euler_deg(0.f, 180.f, 0.f);
  const Vec3 axis = cross(from, dir);
  return quat_normalize(Quat{1.f + c, axis.x, axis.y, axis.z});
}

}  // namespace

// Dashboard hidden: SteamVR draws no laser, so show a thin beam from the tip to
// whatever this hand's trigger is holding. A press that grabs nothing draws
// nothing. Never shown while the dashboard is visible (SteamVR draws its own),
// never pickable (helper model).
void Scene::tick_laser_beam(const std::vector<ControllerSample>& controllers) {
  const bool allowed = backend_ && !backend_->dashboard_visible();
  for (int slot = 0; slot < 2; ++slot) {
    const char* role = slot == 0 ? "left" : "right";
    const std::string id = std::string("__sf_beam_") + role;
    const ControllerSample* hand = nullptr;
    for (const auto& c : controllers) {
      if (c.role == role) hand = &c;
    }
    const Vec3 from = hand ? hand->origin : Vec3{};
    Vec3 to{};
    bool holding = false;
    if (allowed && hand && hand->connected && hand->pose.valid &&
        hand->trigger_value >= kRayGrabTrigger) {
      const RayDragState& drag = ray_drags_[slot];
      if (drag.active() && drag.hand == role) {
        holding = true;
        to = drag.last_pos;
      } else if (outline_.dragging && outline_.drag_hand == role) {
        const Surface* s = surfaces_.find(outline_.surface_id);
        if (s) {
          holding = true;
          to = outline_plane_point(*hand, s->center.y);
        }
      } else {
        for (const auto& model : scenegraph_.models()) {
          if (!model.helper && model.grabbed_by == role) {
            holding = true;
            to = model_ray_bounds(model).position;
            break;
          }
        }
      }
    }
    BeamCache& cache = beam_[slot];
    if (!holding) {
      if (cache.shown) {
        scenegraph_.remove_3d_model(id);
        cache = BeamCache{};
      }
      continue;
    }
    const Vec3 dir = normalize(hand->direction);
    const float len = length(to - from);
    if (len < 0.01f) to = from + dir * 0.01f;
    if (cache.shown && length(from - cache.from_) < 0.001f &&
        length(to - cache.to_) < 0.001f) {
      continue;
    }
    const Vec3 mid = (from + to) * 0.5f;
    const Vec3 axis = normalize(to - from);
    const Quat rot = quat_rotate_z_to(axis);
    Json p = Json::object();
    p.set("id", Json(id));
    p.set("source", Json("unit_cube"));
    p.set("x", Json(mid.x));
    p.set("y", Json(mid.y));
    p.set("z", Json(mid.z));
    Json sc = Json::array();
    sc.push(Json(kBeamThicknessM));
    sc.push(Json(kBeamThicknessM));
    sc.push(Json(std::max(0.01f, length(to - from))));
    p.set("scale", std::move(sc));
    Json r = Json::array();
    r.push(Json(rot.w));
    r.push(Json(rot.x));
    r.push(Json(rot.y));
    r.push(Json(rot.z));
    p.set("rotation", std::move(r));
    p.set("color", Json("#ffffff"));
    p.set("solid", Json(true));
    p.set("helper", Json(true));
    scenegraph_.spawn_3d_model(p);
    cache.shown = true;
    cache.from_ = from;
    cache.to_ = to;
  }
}

void Scene::upsert_outline_models(const Surface& surface, float opacity) {
  const float yaw = surface.yaw_rad;
  const Quat yaw_q = quat_surface_yaw(yaw);
  // C3 style from SteamVR stock rendermodels (referenced by install path, never
  // copied): unit_square fill and unit_cube handles/bars.
  static const bool c3 = stock_rendermodel_present("unit_cube") &&
                         stock_rendermodel_present("unit_square");
  const std::string prefix = "__sf_outline_" + surface.id + "_";
  std::vector<std::string> keep;
  const float op = clampf(opacity, 0.02f, 1.f);
  auto spawn_piece = [&](const std::string& suffix, const char* source, Vec3 local, float lift,
                         Vec3 scale, Quat local_rot, const char* color, float piece_opacity) {
    Vec3 pos = surface.center + rotate_yaw(local, yaw);
    pos.y = surface.center.y + lift;
    const Quat rot = quat_mul(yaw_q, local_rot);
    Json p = Json::object();
    const std::string id = prefix + suffix;
    keep.push_back(id);
    p.set("id", Json(id));
    p.set("source", Json(source));
    p.set("x", Json(pos.x));
    p.set("y", Json(pos.y));
    p.set("z", Json(pos.z));
    Json sc = Json::array();
    sc.push(Json(scale.x));
    sc.push(Json(scale.y));
    sc.push(Json(scale.z));
    p.set("scale", std::move(sc));
    Json r = Json::array();
    r.push(Json(rot.w));
    r.push(Json(rot.x));
    r.push(Json(rot.y));
    r.push(Json(rot.z));
    p.set("rotation", std::move(r));
    p.set("color", Json(color));
    p.set("solid", Json(true));
    p.set("opacity", Json(static_cast<double>(clampf(piece_opacity, 0.02f, 1.f))));
    p.set("helper", Json(true));
    scenegraph_.spawn_3d_model(p);
  };
  auto drop_stale = [&]() {
    // Remove outline pieces that are no longer part of this outline (another
    // surface's pieces, or leftovers from an earlier style).
    std::vector<std::string> stale;
    for (const auto& m : scenegraph_.models()) {
      if (m.helper && m.id.rfind("__sf_outline_", 0) == 0 &&
          std::find(keep.begin(), keep.end(), m.id) == keep.end()) {
        stale.push_back(m.id);
      }
    }
    for (const auto& id : stale) scenegraph_.remove_3d_model(id);
  };

  if (!c3) {
    // Legacy fallback when the stock models are not installed: cyan edge cubes and
    // amber corner cubes, now using the same yaw convention as the corners.
    const float thick = 0.012f;
    const float lhx = surface.width_m * 0.5f;
    const float lhz = surface.depth_m * 0.5f;
    const Vec3 edge_mid[4] = {{lhx, 0.f, 0.f}, {0.f, 0.f, -lhz}, {-lhx, 0.f, 0.f}, {0.f, 0.f, lhz}};
    const Vec3 corner_local[4] = {{lhx, 0.f, lhz}, {lhx, 0.f, -lhz}, {-lhx, 0.f, -lhz},
                                  {-lhx, 0.f, lhz}};
    const char* edge_ids[4] = {"e0", "e1", "e2", "e3"};
    for (int i = 0; i < 4; ++i) {
      const bool along_z = (i % 2) == 0;
      const Vec3 scale = along_z ? Vec3{thick, thick, surface.depth_m}
                                 : Vec3{surface.width_m, thick, thick};
      spawn_piece(edge_ids[i], "unit_cube", edge_mid[i], 0.f, scale,
                  Quat{}, "#38bdf8", op);
    }
    const char* corner_ids[4] = {"c0", "c1", "c2", "c3"};
    for (int i = 0; i < 4; ++i) {
      spawn_piece(corner_ids[i], "unit_cube", corner_local[i], 0.f,
                  {0.03f, 0.03f, 0.03f}, Quat{}, "#fbbf24", op);
    }
    drop_stale();
    return;
  }

  const int held = outline_.dragging ? outline_.drag_corner : -1;
  const int hover = outline_.hover_handle;
  const bool handle_hover = (hover >= 0 && hover < kOutlineFill) || (held >= 0 && held < kOutlineFill);
  // Corner squares and grab bars are Steam selected cyan (#43B8E7) at rest and
  // brighten to #69B4FF on hover. The held handle turns white while dragging.
  auto handle_color = [&](int handle) -> const char* {
    if (held == handle) return "#ffffff";
    return (handle_hover || hover == handle) ? "#69b4ff" : "#43b8e7";
  };

  // Tinted translucent fill, Steam blue #1F83E0 at 18 % at rest (brightens on
  // hover/drag, scaled down while fading). unit_square lies in XY and faces -Z,
  // so pitch it +90 deg about X to lie flat facing up.
  const float fill_base = (held == kOutlineFill) ? 0.32f : (hover == kOutlineFill ? 0.26f : 0.18f);
  const char* fill_col =
      (held == kOutlineFill) ? "#69b4ff" : (hover == kOutlineFill ? "#43b8e7" : "#1f83e0");
  const float fill_opacity = fill_base * std::min(1.f, op / 0.55f);
  spawn_piece("fill", "unit_square", {0.f, 0.f, 0.f}, 0.001f,
              {surface.width_m * 0.5f, surface.depth_m * 0.5f, 1.f},
              quat_from_euler_deg(90.f, 0.f, 0.f), fill_col, fill_opacity);

  const float hx = surface.width_m * 0.5f;
  const float hz = surface.depth_m * 0.5f;
  const float stroke_h = 0.003f;
  const float lift = 0.0025f;
  const float ix = std::min(kCornerHandleSizeM * 0.5f, hx);
  const float iz = std::min(kCornerHandleSizeM * 0.5f, hz);
  const float px = hx - ix;
  const float pz = hz - iz;
  const float cx[4] = {px, px, -px, -px};
  const float cz[4] = {pz, -pz, -pz, pz};
  const Quat ident{};
  // One flat 4x4 cm square handle tucked inside each corner, flush with both edges.
  for (int i = 0; i < 4; ++i) {
    spawn_piece("k" + std::to_string(i), "unit_cube", {cx[i], 0.f, cz[i]}, lift,
                {kCornerHandleSizeM, stroke_h, kCornerHandleSizeM}, ident, handle_color(i), op);
  }

  // Straight mid-span grab bars on the near (+Z) and far (-Z) edges (no round end-caps).
  const float bar_len = surface_bar_length(surface);
  const float bar_t = kGrabBarThicknessM * (bar_len / kGrabBarLengthM);
  for (int b = 0; b < 2; ++b) {
    const int handle = kOutlineNearBar + b;
    const char* col = handle_color(handle);
    const float z = (b == 0 ? 1.f : -1.f) * hz;
    const std::string id = b == 0 ? "bn" : "bf";
    spawn_piece(id, "unit_cube", {0.f, 0.f, z}, lift,
                {std::max(0.005f, bar_len), stroke_h, bar_t}, ident, col, op);
  }
  drop_stale();
}

Json Scene::trigger_haptic(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  std::string hand = params.at("hand").as_string("auto");
  int duration = params.at("duration_us").as_int(static_cast<int>(kHapticCaptureDurationUs));
  if (duration <= 0) duration = static_cast<int>(kHapticCaptureDurationUs);
  if (duration > 65535) duration = 65535;
  ControllerSample picked = pick_hand(hand);
  if (hand == "auto" || hand.empty()) hand = picked.role.empty() ? "right" : picked.role;
  const bool fired =
      backend_->trigger_haptic_pulse(hand, static_cast<unsigned short>(duration));
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("fired", Json(fired));
  r.set("hand", Json(hand));
  r.set("duration_us", Json(duration));
  r.set("mock", Json(std::string(backend_->name()) == "mock"));
  return r;
}

Json Scene::show_toast(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  Json r = Json::object();
  r.set("ok", Json(false));
  r.set("notification_id", Json(0));
  r.set("error", Json(""));
  if (!params.at("text").is_string()) {
    r.set("error", Json("text is required"));
    return r;
  }
  const std::string text = truncate_toast_text(params.at("text").as_string());
  std::string overlay_key = params.at("overlay_key").as_string(kToastDefaultOverlayKey);
  if (overlay_key.empty()) overlay_key = kToastDefaultOverlayKey;
  ToastResult toast;
  try {
    toast = backend_->show_toast(text, overlay_key);
  } catch (...) {
    r.set("error", Json("notifications exception"));
    return r;
  }
  r.set("ok", Json(toast.ok));
  r.set("notification_id", Json(static_cast<double>(toast.notification_id)));
  r.set("error", Json(toast.error));
  return r;
}

Json Scene::set_resting_surface(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  Json r = Json::object();
  if (!params.at("enabled").is_bool()) {
    r.set("ok", Json(false));
    r.set("error", Json("enabled (bool) is required"));
    r.set("resting_surface", Json(resting_detection_));
    return r;
  }
  resting_detection_ = params.at("enabled").as_bool(false);
  if (!resting_detection_) {
    const std::string removed = surfaces_.clear_resting();
    if (!removed.empty()) {
      if (outline_.surface_id == removed) hide_surface_outline();
      sync_surface_colors();
    }
    rest_left_ = rest_right_ = RestingHandState{};
  }
  Json settings = read_settings();
  settings.set("resting_surface", Json(resting_detection_));
  std::error_code ec;
  std::filesystem::create_directories(default_config_dir(), ec);
  const std::string path = settings_json_path();
  {
    std::ofstream out(path + ".tmp");
    out << settings.dump() << "\n";
  }
  std::filesystem::rename(path + ".tmp", path, ec);
  r.set("ok", Json(!ec));
  if (ec) r.set("error", Json(ec.message()));
  r.set("resting_surface", Json(resting_detection_));
  return r;
}

Json Scene::list_surfaces() const {
  std::lock_guard<std::mutex> lock(mu_);
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("surfaces", surfaces_.to_json());
  r.set("outline_visible", Json(outline_.visible));
  r.set("outline_surface_id", Json(outline_.surface_id));
  r.set("outline_fade_after_s", Json(static_cast<double>(outline_.visible ? outline_.fade_after_s : 0.f)));
  r.set("surfaces_hidden", Json(surfaces_hidden_));
  r.set("resting_surface", Json(resting_detection_));
  return r;
}

Json Scene::show_surface_outline_for(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  std::string id = params.at("surface_id").as_string(params.at("id").as_string());
  const bool visible = params.at("visible").as_bool(true);
  // All outlines auto-fade (even if legacy persist=true is passed). Only
  // set_surface_color keeps a surface visible indefinitely.
  float fade_after_s = kOutlineFadeExplicitDefaultS;
  if (params.has("fade_after_s") && params.at("fade_after_s").is_number()) {
    const float req = static_cast<float>(params.at("fade_after_s").as_number(kOutlineFadeExplicitDefaultS));
    if (req > 0.f) fade_after_s = req;
  }
  Json r = Json::object();
  if (id.empty() && !surfaces_.surfaces().empty()) id = surfaces_.surfaces().back().id;
  Surface* surface = id.empty() ? nullptr : surfaces_.find(id);
  if (!surface) {
    r.set("ok", Json(false));
    r.set("id", Json(id));
    r.set("error", Json(id.empty() ? "no surfaces registered" : "unknown surface id"));
    r.set("outline_visible", Json(outline_.visible));
    r.set("surfaces_hidden", Json(surfaces_hidden_));
    return r;
  }
  if (visible) {
    if (!surfaces_hidden_) {
      show_surface_outline(*surface, fade_after_s, /*explicit_show=*/true);
    }
  } else if (outline_.surface_id == id) {
    hide_surface_outline();
  }
  r.set("ok", Json(true));
  r.set("id", Json(id));
  r.set("outline_visible", Json(outline_.visible && outline_.surface_id == id));
  r.set("outline_surface_id", Json(outline_.surface_id));
  r.set("fade_after_s", Json(static_cast<double>(outline_.visible ? outline_.fade_after_s : fade_after_s)));
  r.set("surfaces_hidden", Json(surfaces_hidden_));
  return r;
}

Json Scene::set_surface_color(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  std::string id = params.at("surface_id").as_string(params.at("id").as_string());
  Json r = Json::object();
  if (id.empty() && !surfaces_.surfaces().empty()) id = surfaces_.surfaces().back().id;
  Surface* surface = id.empty() ? nullptr : surfaces_.find(id);
  if (!surface) {
    r.set("ok", Json(false));
    r.set("id", Json(id));
    r.set("error", Json(id.empty() ? "no surfaces registered" : "unknown surface id"));
    return r;
  }
  const bool has_color = params.has("color");
  if (has_color) {
    const Json& cval = params.at("color");
    if (cval.is_null() || (cval.is_string() && cval.as_string().empty())) {
      surface->color.clear();
    } else if (cval.is_string()) {
      std::string norm;
      if (!normalize_hex_color(cval.as_string(), &norm)) {
        r.set("ok", Json(false));
        r.set("id", Json(id));
        r.set("error", Json("invalid hex color (expected #rgb or #rrggbb)"));
        return r;
      }
      surface->color = norm;
    } else {
      r.set("ok", Json(false));
      r.set("id", Json(id));
      r.set("error", Json("color must be a hex string or null"));
      return r;
    }
  }
  if (params.has("opacity") && params.at("opacity").is_number()) {
    surface->color_opacity = clampf(
        static_cast<float>(params.at("opacity").as_number(kDefaultSurfaceColorOpacity)), 0.05f, 1.f);
  }
  if (!surface_is_passive(*surface)) persist_surfaces();
  sync_surface_colors();
  r.set("ok", Json(true));
  r.set("id", Json(surface->id));
  r.set("color", surface->color.empty() ? Json(nullptr) : Json(surface->color));
  r.set("color_opacity", Json(static_cast<double>(surface->color_opacity)));
  r.set("rendered", Json(!surfaces_hidden_ && !surface->color.empty()));
  r.set("surfaces_hidden", Json(surfaces_hidden_));
  r.set("surface", surface_json(*surface));
  return r;
}

Json Scene::toggle_surfaces_hidden(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  if (params.has("hidden") && params.at("hidden").is_bool()) {
    surfaces_hidden_ = params.at("hidden").as_bool(false);
  } else {
    surfaces_hidden_ = !surfaces_hidden_;
  }
  if (surfaces_hidden_) {
    hide_surface_outline();
  }
  sync_surface_colors();
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("surfaces_hidden", Json(surfaces_hidden_));
  return r;
}

Json Scene::remove_surface(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string id = params.at("surface_id").as_string(params.at("id").as_string());
  Json r = Json::object();
  if (id.empty()) {
    r.set("ok", Json(false));
    r.set("error", Json("surface_id is required"));
    return r;
  }
  const bool removed = surfaces_.remove(id);
  if (removed && id == "surface-rest") rest_left_ = rest_right_ = RestingHandState{};
  if (removed) persist_surfaces();
  if (outline_.surface_id == id) hide_surface_outline();
  if (removed) sync_surface_colors();
  r.set("ok", Json(removed));
  r.set("id", Json(id));
  r.set("removed", Json(removed));
  if (!removed) r.set("error", Json("unknown surface id"));
  return r;
}

Json Scene::mark_surface(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string name = params.at("name").as_string("table");
  const std::string hand = params.at("hand").as_string("auto");
  const float width = static_cast<float>(params.at("width_m").as_number(kDefaultSurfaceWidthM));
  const float depth = static_cast<float>(params.at("depth_m").as_number(kDefaultSurfaceDepthM));
  const float y_off =
      static_cast<float>(params.at("y_offset_m").as_number(kControllerShellOffsetM));
  ControllerSample c = pick_hand(hand);
  RestingSample sample = sample_from_controller(c);
  Vec3 pos = sample.position;
  if (params.has("x") || params.has("y") || params.has("z")) {
    pos = json_xyz(params, pos);
  }
  Surface s;
  s.name = name;
  s.center = surface_center_from_controller(pos, y_off);
  s.width_m = std::max(kMinSurfaceSizeM, width);
  s.depth_m = std::max(kMinSurfaceSizeM, depth);
  s.yaw_rad = surface_yaw_from_sample(sample);
  s.source = "manual";
  if (params.has("yaw_rad")) s.yaw_rad = static_cast<float>(params.at("yaw_rad").as_number(s.yaw_rad));
  // Newest wins: drop every surface within kSurfaceOverrideMarginM of this footprint.
  SurfaceOverrideResult placed = surfaces_.add_overriding(s);
  Surface added = placed.surface;
  bool outline_replaced = false;
  for (const auto& id : placed.replaced_ids) {
    if (outline_.surface_id == id) outline_replaced = true;
  }
  if (!placed.replaced_ids.empty()) {
    std::string ids;
    for (const auto& id : placed.replaced_ids) ids += (ids.empty() ? "" : ",") + id;
    std::fprintf(stderr, "mark_surface %s replaced nearby surfaces: %s\n", added.id.c_str(),
                 ids.c_str());
  }
  persist_surfaces();
  sync_surface_colors();
  const bool show_outline = params.at("show_outline").as_bool(true);
  if (show_outline && !surfaces_hidden_) {
    show_surface_outline(added, kOutlineFadeUntouchedS, /*explicit_show=*/false);
  } else if (outline_replaced) {
    hide_surface_outline();
  }
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("surface", surface_json(added));
  Json replaced = Json::array();
  for (const auto& id : placed.replaced_ids) replaced.push(Json(id));
  r.set("replaced_ids", std::move(replaced));
  r.set("outline_visible", Json(outline_.visible && outline_.surface_id == added.id));
  r.set("id", Json(added.id));
  r.set("hand", Json(c.role));
  return r;
}

Json Scene::apply_impulse(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string id =
      params.at("object_id").as_string(params.at("id").as_string());
  Json r = Json::object();
  if (id.empty()) {
    r.set("ok", Json(false));
    r.set("error", Json("object_id is required"));
    return r;
  }
  Model3D* model = nullptr;
  for (auto& m : scenegraph_.mutable_models()) {
    if (m.id == id) {
      model = &m;
      break;
    }
  }
  if (!model) {
    r.set("ok", Json(false));
    r.set("error", Json("unknown model id"));
    return r;
  }
  if (model->frozen) {
    r.set("ok", Json(false));
    r.set("error", Json("model is frozen"));
    r.set("id", Json(id));
    r.set("frozen", Json(true));
    return r;
  }
  if (!anchor_is_world(model->anchor)) {
    r.set("ok", Json(false));
    r.set("error", Json("physics is only supported for world-anchored models"));
    return r;
  }
  Vec3 impulse;
  if (params.at("impulse").is_array() && params.at("impulse").items().size() >= 3) {
    const auto& v = params.at("impulse").items();
    impulse.x = static_cast<float>(v[0].as_number());
    impulse.y = static_cast<float>(v[1].as_number());
    impulse.z = static_cast<float>(v[2].as_number());
  } else {
    impulse.x = static_cast<float>(params.at("x").as_number(0.0));
    impulse.y = static_cast<float>(params.at("y").as_number(0.0));
    impulse.z = static_cast<float>(params.at("z").as_number(0.0));
  }
  if (!model->physics) {
    model->physics = true;
    model->mass = std::max(model->mass, 0.001f);
  }
  PhysicsBody body;
  body.position = model->position;
  body.velocity = model->velocity;
  body.half_extents = model->scale * 0.5f;
  body.mass = model->mass;
  body.restitution = model->restitution;
  body.friction = model->friction;
  body.enabled = true;
  body.sleeping = model->sleeping;
  sf::apply_impulse(&body, impulse);
  model->velocity = body.velocity;
  model->sleeping = body.sleeping;
  r.set("ok", Json(true));
  r.set("id", Json(id));
  r.set("velocity", vec_json(model->velocity));
  r.set("sleeping", Json(model->sleeping));
  return r;
}

Json Scene::set_object_physics(const Json& params) {
  SceneLock lock(mu_, scenegraph_);
  const std::string id =
      params.at("object_id").as_string(params.at("id").as_string());
  Json r = Json::object();
  if (id.empty()) {
    r.set("ok", Json(false));
    r.set("error", Json("object_id is required"));
    return r;
  }
  Model3D* model = nullptr;
  for (auto& m : scenegraph_.mutable_models()) {
    if (m.id == id) {
      model = &m;
      break;
    }
  }
  if (!model) {
    r.set("ok", Json(false));
    r.set("error", Json("unknown model id"));
    return r;
  }
  if (model->frozen) {
    r.set("ok", Json(false));
    r.set("error", Json("model is frozen"));
    r.set("id", Json(id));
    r.set("frozen", Json(true));
    return r;
  }
  const bool enable_physics =
      params.has("physics") ? params.at("physics").as_bool(true) : true;
  if (enable_physics && !anchor_is_world(model->anchor)) {
    r.set("ok", Json(false));
    r.set("error", Json("physics is only supported for world-anchored models"));
    return r;
  }
  if (params.has("physics")) model->physics = params.at("physics").as_bool(true);
  else model->physics = true;
  if (!model->physics && !model->ray_grabbed) model->grabbed_by.clear();
  if (params.has("mass"))
    model->mass = std::max(0.001f, static_cast<float>(params.at("mass").as_number(model->mass)));
  if (params.has("restitution"))
    model->restitution =
        clampf(static_cast<float>(params.at("restitution").as_number(model->restitution)), 0.f, 1.f);
  if (params.has("friction"))
    model->friction =
        clampf(static_cast<float>(params.at("friction").as_number(model->friction)), 0.f, 2.f);
  if (params.at("velocity").is_array() && params.at("velocity").items().size() >= 3) {
    const auto& v = params.at("velocity").items();
    model->velocity.x = static_cast<float>(v[0].as_number());
    model->velocity.y = static_cast<float>(v[1].as_number());
    model->velocity.z = static_cast<float>(v[2].as_number());
    model->sleeping = false;
  }
  if (params.has("sleeping")) model->sleeping = params.at("sleeping").as_bool(false);
  r.set("ok", Json(true));
  r.set("id", Json(id));
  r.set("model", scenegraph_.model_json(*model));
  return r;
}

void Scene::tick_resting(float dt, const PoseSample& hmd,
                         const std::vector<ControllerSample>& controllers) {
  // Off by default; resting hands then do no surface work. Hide-all makes every
  // surface inert, so resting neither creates nor moves one while hidden.
  if (!resting_detection_ || surfaces_hidden_ || outline_.dragging) return;
  const Vec3 hmd_pos = hmd.valid ? hmd.position : Vec3{0.f, 1.6f, 0.f};
  RestingHandState* states[2] = {&rest_left_, &rest_right_};
  int i = 0;
  for (const char* role : {"left", "right"}) {
    RestingSample sample;
    sample.role = role;
    for (const auto& c : controllers) {
      if (c.role == role) sample = sample_from_controller(c);
    }
    sample.role = role;
    bool rested = false;
    resting_update(states[i++], sample, hmd_pos, dt, &rested);
    if (!rested) continue;

    Surface pose;
    pose.center = surface_center_from_controller(sample.position);
    pose.yaw_rad = surface_yaw_from_sample(sample);
    Surface* rest = surfaces_.find("surface-rest");
    if (rest && !surface_is_passive(*rest)) continue;  // promoted to manual by a handle edit
    if (rest) {
      // Dead zone: jitter and tiny shifts leave the surface untouched.
      if (length(pose.center - rest->center) <= kRestingDeadZoneM &&
          std::fabs(angle_diff_rad(pose.yaw_rad, rest->yaw_rad)) <= kRestingDeadZoneRad) {
        continue;
      }
      rest->center = pose.center;
      rest->yaw_rad = pose.yaw_rad;
    } else {
      pose.id = "surface-rest";
      pose.name = "resting";
      pose.source = "resting";
      pose.persistent = false;
      surfaces_.add(pose);
      rest = surfaces_.find("surface-rest");
    }
    // Silent: never shows the outline. If it is already shown on this surface, or
    // the surface has a persistent color, follow the new pose in place.
    if (outline_.visible && outline_.surface_id == "surface-rest") {
      upsert_outline_models(*rest, outline_.opacity);
    }
    if (!rest->color.empty()) sync_surface_colors();
  }
}

ChaperoneBounds Scene::cached_chaperone(bool* fallback, bool force) {
  const auto now = std::chrono::steady_clock::now();
  bool stale = !chaperone_cache_ok_;
  if (!stale && !force) {
    const float age = std::chrono::duration<float>(now - chaperone_refreshed_).count();
    stale = age >= kChaperoneCacheRefreshS;
  }
  if (force || stale) {
    chaperone_cache_ = backend_->chaperone(&chaperone_cache_fallback_);
    chaperone_cache_ok_ = true;
    chaperone_refreshed_ = now;
  }
  if (fallback) *fallback = chaperone_cache_fallback_;
  return chaperone_cache_;
}

void Scene::poll_playspace_reset() {
  if (!backend_->poll_playspace_reset()) return;
  cached_chaperone(nullptr, true);
  const std::string removed = surfaces_.clear_resting();
  rest_left_ = rest_right_ = RestingHandState{};
  if (!removed.empty()) {
    if (outline_.surface_id == removed) hide_surface_outline();
    sync_surface_colors();
  }
  if (scenegraph_.has_anchored_models()) {
    const PoseSample hmd = backend_->hmd_pose();
    const auto controllers = backend_->controllers(false);
    scenegraph_.resolve_anchor_world_poses(hmd, controller_pose(controllers, "left"),
                                           controller_pose(controllers, "right"), 0.f);
    std::string err;
    scenegraph_.publish_now(&err, /*force=*/true);
  }
}

void Scene::tick_outline(float dt, const std::vector<ControllerSample>& controllers) {
  if (surfaces_hidden_) {
    hide_surface_outline();
    return;
  }
  if (!outline_.visible || outline_.surface_id.empty()) {
    sync_surface_input_overlay(nullptr);
    return;
  }
  Surface* surface = surfaces_.find(outline_.surface_id);
  if (!surface) {
    hide_surface_outline();
    return;
  }
  sync_surface_input_overlay(surface);
  bool holding = false;
  for (const auto& c : controllers) {
    if (!c.connected || !c.pose.valid) continue;
    // Grab via legacy trigger/grip when dashboard is closed, or interactive
    // overlay mouse click when the SteamVR dashboard owns controller input.
    const bool grab = hand_outline_pressed(c, controllers);
    if (outline_.dragging && outline_.drag_hand == c.role) {
      if (!grab) continue;
      holding = true;
      const Vec3 plane = outline_plane_point(c, surface->center.y);
      if (outline_.drag_corner == kOutlineFill) {
        // Fill grab: move in plane AND rotate yaw following controller yaw delta.
        const float delta_yaw =
            wrap_angle_rad(controller_yaw(c) - outline_.drag_start_hand_yaw);
        surface->yaw_rad = wrap_angle_rad(outline_.drag_start_yaw + delta_yaw);
        const Vec3 rot_off = rotate_yaw(outline_.drag_offset, delta_yaw);
        surface->center.x = plane.x + rot_off.x;
        surface->center.z = plane.z + rot_off.z;
      } else if (outline_.drag_corner >= kOutlineNearBar) {
        // Grab bar: move the whole surface in its plane, keeping yaw and height.
        surface->center.x = plane.x + outline_.drag_offset.x;
        surface->center.z = plane.z + outline_.drag_offset.z;
      } else {
        *surface = resize_surface_corner(*surface, outline_.drag_corner, plane);
      }
      promote_surface(surface);
      persist_surfaces();
      sync_surface_colors();
      outline_.age_s = 0.f;
      outline_.opacity = 1.f;
      upsert_outline_models(*surface, outline_.opacity);
      sync_surface_input_overlay(surface);
      continue;
    }
    // New outline drags are started by the shared nearest-hit grab decision in
    // tick_ray_drag, which runs earlier in the tick.
  }
  if (outline_.dragging && !holding) {
    outline_.dragging = false;
    outline_.drag_corner = -1;
    outline_.drag_hand.clear();
    outline_.age_s = 0.f;
    outline_.fade_after_s =
        outline_.explicit_show ? outline_.base_fade_after_s : kOutlineFadeAfterDragS;
    outline_.opacity = outline_.explicit_show ? 0.9f : 1.f;
    persist_surfaces();
    sync_surface_colors();
    upsert_outline_models(*surface, outline_.opacity);
    sync_surface_input_overlay(surface);
  }
  if (outline_.dragging) return;
  // Hover feedback: brighten handles/fill and reset the auto-fade timer while hovering.
  int hover = -1;
  for (const auto& c : controllers) {
    if (!c.connected || !c.pose.valid) continue;
    hover = pick_outline_handle(*surface, c.origin, c.direction, c.origin);
    if (hover >= 0) break;
  }
  const float rest_opacity = outline_.explicit_show ? 0.9f : 0.55f;
  bool redraw = (hover != outline_.hover_handle);
  outline_.hover_handle = hover;
  if (hover >= 0) {
    outline_.age_s = 0.f;
    if (outline_.opacity < rest_opacity) {
      outline_.opacity = rest_opacity;
      redraw = true;
    }
    if (redraw) upsert_outline_models(*surface, outline_.opacity);
    return;
  }
  if (redraw) upsert_outline_models(*surface, outline_.opacity);
  outline_.age_s += dt;
  if (outline_.age_s < outline_.fade_after_s) return;
  const float fade_s = 0.4f;
  const float t = (outline_.age_s - outline_.fade_after_s) / fade_s;
  if (t >= 1.f) {
    hide_surface_outline();
    return;
  }
  outline_.opacity = lerpf(rest_opacity, 0.02f, t);
  upsert_outline_models(*surface, outline_.opacity);
}

int Scene::ray_drag_slot(const std::string& role) const {
  return role == "left" ? 0 : 1;
}

GripGestureState* Scene::grip_state_for(const std::string& role) {
  return role == "left" ? &grip_left_ : &grip_right_;
}

void Scene::sync_grip_gestures(const std::vector<ControllerSample>& controllers) {
  for (const auto& c : controllers) {
    if (c.role != "left" && c.role != "right") continue;
    GripGestureState* st = grip_state_for(c.role);
    if (!c.connected) {
      *st = GripGestureState{};
      continue;
    }
    update_grip_gesture(st, c.grip_value, c.grip);
  }
}

bool Scene::grip_gesture_held(const std::string& role) const {
  if (role == "left") return grip_left_.held;
  if (role == "right") return grip_right_.held;
  return false;
}

bool Scene::hand_in_direct_physics_model_reach(const ControllerSample& c) const {
  const Vec3 hand = c.pose.valid ? c.pose.position : c.origin;
  for (const auto& model : scenegraph_.models()) {
    if (model.helper || model.frozen) continue;
    if (!model.physics && anchor_is_world(model.anchor)) continue;
    const ModelRayBounds b = model_ray_bounds(model);
    const Vec3 center = model_collider_center(b.position, b.half_extents, b.bottom_offset_y);
    if (aabb_surface_distance(center, b.half_extents, hand) <= kGrabReachM) return true;
  }
  return false;
}

bool Scene::ray_drag_input_held(const ControllerSample& c, RayDragState::Input input) const {
  if (input == RayDragState::Input::Trigger) return c.trigger_value >= kRayGrabTrigger;
  if (input == RayDragState::Input::Grip) return grip_gesture_held(c.role);
  return false;
}

bool Scene::cursor_is_ray_held() const {
  for (const auto& drag : ray_drags_) {
    if (drag.target == RayDragState::Target::Cursor) return true;
  }
  return false;
}

bool Scene::hand_is_ray_dragging(const std::string& role) const {
  const int slot = ray_drag_slot(role);
  return ray_drags_[slot].active() && ray_drags_[slot].hand == role;
}

// SteamVR laser-mouse click on the surface input overlay, attributed to this hand.
// The event names the controller; when it does not, the hit UV picks the hand
// whose ray meets the surface plane closest to that point.
bool Scene::hand_mouse_pressed(const ControllerSample& c,
                              const std::vector<ControllerSample>& controllers) const {
  if (!surface_input_overlay_visible_ || !surface_mouse_down_) return false;
  if (!surface_mouse_role_.empty()) return surface_mouse_role_ == c.role;
  if (!surface_mouse_has_uv_ || !surface_input_have_pose_) return true;
  const Vec3 hit = surface_input_center_ +
                   rotate_yaw({(surface_mouse_u_ - 0.5f) * surface_input_width_m_, 0.f,
                               (0.5f - surface_mouse_v_) * surface_input_width_m_ *
                                   static_cast<float>(surface_input_tex_h_) /
                                   static_cast<float>(std::max(1, surface_input_tex_w_))},
                              surface_input_yaw_);
  const ControllerSample* best = nullptr;
  float best_d = 1e9f;
  for (const auto& o : controllers) {
    if (!o.connected || !o.pose.valid) continue;
    const Vec3 p = outline_plane_point(o, surface_input_center_.y);
    const float d = std::sqrt((p.x - hit.x) * (p.x - hit.x) + (p.z - hit.z) * (p.z - hit.z));
    if (d < best_d) {
      best_d = d;
      best = &o;
    }
  }
  return !best || best->role == c.role;
}

// One press source for every grab: trigger/grip while the dashboard is hidden,
// the overlay laser click while it is visible (SteamVR withholds trigger there).
bool Scene::hand_outline_pressed(const ControllerSample& c,
                                 const std::vector<ControllerSample>& controllers) const {
  if ((backend_ && backend_->dashboard_visible())) return hand_mouse_pressed(c, controllers);
  return c.trigger_value >= 0.5f || grip_gesture_held(c.role);
}

void Scene::poll_surface_input_mouse() {
  if (!surface_input_overlay_visible_ || !backend_) return;
  for (const auto& ev : backend_->poll_overlay_mouse(kSurfaceInputOverlayKey)) {
    if (ev.down) {
      surface_mouse_down_ = true;
      surface_mouse_role_ = ev.role;
      surface_mouse_has_uv_ = ev.has_uv;
      surface_mouse_u_ = ev.u;
      surface_mouse_v_ = ev.v;
    } else if (ev.up || ev.focus_leave) {
      surface_mouse_down_ = false;
      surface_mouse_role_.clear();
      surface_mouse_has_uv_ = false;
    }
  }
}

// Nearest hit along the tip ray. A hand within reach of a physics body is
// touching it, so that contact sits at distance 0 and wins; the proximity grab
// in tick_physics then owns the press. An outline part touched directly (ray
// misses its plane) is likewise at distance 0.
Scene::LaserHit Scene::nearest_laser_hit(const ControllerSample& c, const PoseSample& hmd,
                                        bool want_cursor, bool want_models, bool want_outline,
                                        bool direct_reach,
                                        const std::vector<std::string>* taken_models,
                                        bool taken_cursor) {
  LaserHit best;
  if (direct_reach && hand_in_direct_physics_model_reach(c)) {
    best.kind = LaserHitKind::Direct;
    best.t = 0.f;
  }
  const auto closer = [&best](float t) { return t < best.t; };
  if (want_cursor && !taken_cursor && cursor_visible_ && cursor_alpha_ > 0.01f) {
    float t = 0.f;
    if (ray_hits_mcp_cursor(c.origin, c.direction, hmd, &t) && closer(t)) {
      best = LaserHit{};
      best.kind = LaserHitKind::Cursor;
      best.t = t;
      best.pos = current_cursor_pos();
    }
  }
  if (want_models) {
    for (const auto& model : scenegraph_.models()) {
      if (model.helper || model.frozen) continue;
      if (taken_models) {
        if (!model.grabbed_by.empty() && model.grabbed_by != c.role) continue;
        if (std::find(taken_models->begin(), taken_models->end(), model.id) !=
            taken_models->end()) {
          continue;
        }
      }
      float t = 0.f;
      const ModelRayBounds b = model_ray_bounds(model);
      if (!ray_hits_model_bounds(c.origin, c.direction, b, &t) || !closer(t)) continue;
      best = LaserHit{};
      best.kind = LaserHitKind::Model;
      best.t = t;
      best.model_id = model.id;
      best.pos = b.position;
    }
  }
  if (want_outline && !surfaces_hidden_ && outline_.visible && !outline_.surface_id.empty() &&
      !outline_.dragging) {
    Surface* surface = surfaces_.find(outline_.surface_id);
    if (surface) {
      const int hit = pick_outline_handle(*surface, c.origin, c.direction, c.origin);
      if (hit >= 0) {
        Vec3 plane;
        const float t =
            ray_hit_plane_y(c.origin, c.direction, surface->center.y, &plane)
                ? dot(plane - c.origin, normalize(c.direction))
                : 0.f;
        if (closer(t)) {
          best = LaserHit{};
          best.kind = LaserHitKind::Outline;
          best.outline = hit;
          best.surface = surface;
          best.t = t;
        }
      }
    }
  }
  return best;
}

void Scene::begin_outline_drag(Surface* surface, const ControllerSample& c, int hit) {
  outline_.dragging = true;
  outline_.drag_corner = hit;
  outline_.drag_hand = c.role;
  outline_.hover_handle = hit;
  outline_.age_s = 0.f;
  outline_.opacity = 1.f;
  const Vec3 plane = outline_plane_point(c, surface->center.y);
  if (hit == kOutlineFill) {
    outline_.drag_offset = surface->center - plane;
    outline_.drag_offset.y = 0.f;
    outline_.drag_start_yaw = surface->yaw_rad;
    outline_.drag_start_hand_yaw = controller_yaw(c);
  } else if (hit >= kOutlineNearBar) {
    outline_.drag_offset = surface->center - plane;
    outline_.drag_offset.y = 0.f;
  } else {
    *surface = resize_surface_corner(*surface, hit, plane);
    promote_surface(surface);
    persist_surfaces();
    sync_surface_colors();
  }
  upsert_outline_models(*surface, outline_.opacity);
  sync_surface_input_overlay(surface);
}

ModelRayBounds Scene::model_ray_bounds(const Model3D& model) const {
  ModelRayBounds b;
  b.id = model.id;
  const bool use_world = !anchor_is_world(model.anchor) && model.world_pose_valid;
  b.position = use_world ? model.world_position : model.position;
  b.half_extents = model.has_bounds ? model.half_extents : (model.scale * 0.5f);
  b.bottom_offset_y = model.has_bounds ? model.bottom_offset_y : b.half_extents.y;
  b.rotation = use_world ? model.world_rotation : model.rotation;
  return b;
}

void Scene::begin_ray_drag(int slot, const ControllerSample& c, RayDragState::Target target,
                           const std::string& model_id, float distance_m, Vec3 pos,
                           RayDragState::Input input) {
  RayDragState& drag = ray_drags_[slot];
  drag.target = target;
  drag.input = input;
  drag.hand = c.role;
  drag.model_id = model_id;
  drag.distance_m = std::max(kRayDragMinDistanceM, distance_m);
  drag.last_pos = pos;
  drag.vel_smooth = {};
  if (target == RayDragState::Target::Cursor) {
    gliding_ = false;
    cursor_pos_ = pos;
    wake_cursor();
    apply_cursor_pose(backend_->hmd_pose());
    backend_->trigger_haptic_pulse(c.role, kHapticGrabDurationUs);
    return;
  }
  for (auto& model : scenegraph_.mutable_models()) {
    if (model.id != model_id) continue;
    if (!anchor_is_world(model.anchor)) scenegraph_.detach_model_to_world(&model);
    model.grabbed_by = c.role;
    model.ray_grabbed = true;
    model.sleeping = false;
    model.velocity = {};
    model.grab_vel_smooth = {};
    backend_->trigger_haptic_pulse(c.role, kHapticGrabDurationUs);
    break;
  }
}

void Scene::update_ray_drag(RayDragState* drag, const ControllerSample& c, float dt,
                            bool* pose_changed) {
  if (!drag || !drag->active()) return;
  drag->distance_m = apply_ray_drag_stick(drag->distance_m, c.stick_y, dt);
  const Vec3 dir = normalize(c.direction);
  const Vec3 pos = c.origin + dir * drag->distance_m;
  if (dt > 1e-5f) {
    const Vec3 inst = (pos - drag->last_pos) * (1.f / dt);
    const float tau = std::max(kGrabVelTauS, 1e-4f);
    const float a = 1.f - std::exp(-std::max(dt, 0.f) / tau);
    drag->vel_smooth = drag->vel_smooth + (inst - drag->vel_smooth) * a;
  }
  drag->last_pos = pos;
  if (drag->target == RayDragState::Target::Cursor) {
    cursor_pos_ = pos;
    gliding_ = false;
    wake_cursor();
    apply_cursor_pose(backend_->hmd_pose());
    return;
  }
  for (auto& model : scenegraph_.mutable_models()) {
    if (model.id != drag->model_id) continue;
    model.position = pos;
    model.grabbed_by = c.role;
    model.ray_grabbed = true;
    model.sleeping = false;
    model.velocity = drag->vel_smooth;
    model.grab_vel_smooth = drag->vel_smooth;
    if (pose_changed) *pose_changed = true;
    return;
  }
  // Model vanished; drop the drag.
  *drag = RayDragState{};
}

void Scene::release_ray_drag(RayDragState* drag, bool* pose_changed) {
  if (!drag || !drag->active()) return;
  if (drag->target == RayDragState::Target::Cursor) {
    last_activity_ = scene_clock();
    cursor_pos_ = drag->last_pos;
    wake_cursor();
    apply_cursor_pose(backend_->hmd_pose());
    backend_->trigger_haptic_pulse(drag->hand, kHapticReleaseDurationUs);
    *drag = RayDragState{};
    return;
  }
  for (auto& model : scenegraph_.mutable_models()) {
    if (model.id != drag->model_id) continue;
    model.ray_grabbed = false;
    model.grabbed_by.clear();
    if (model.physics) {
      model.velocity = drag->vel_smooth;
      model.sleeping = false;
    } else {
      model.velocity = {};
    }
    if (pose_changed) *pose_changed = true;
    backend_->trigger_haptic_pulse(drag->hand, kHapticReleaseDurationUs);
    break;
  }
  *drag = RayDragState{};
}

void Scene::publish_dragged_models() {
  const auto now = std::chrono::steady_clock::now();
  if (have_physics_publish_) {
    const float since = std::chrono::duration<float>(now - last_physics_publish_).count();
    if (since < kPhysicsPublishMinDt) return;
  }
  std::string err;
  if (!scenegraph_.publish_now(&err)) return;
  last_physics_publish_ = now;
  have_physics_publish_ = true;
  for (auto& model : scenegraph_.mutable_models()) {
    if (!model.ray_grabbed) continue;
    model.published_position = model.position;
    model.published_rotation = model.rotation;
    model.published_pose_valid = true;
  }
}

OverlayQuad Scene::cursor_overlay_quad(const PoseSample& hmd) const {
  OverlayQuad q;
  q.key = kCursorKey;
  q.visible = cursor_visible_ && cursor_alpha_ > 0.01f;
  const Vec3 pos = current_cursor_pos();
  const Vec3 hmd_pos = hmd.valid ? hmd.position : pos + Vec3{0.f, 0.f, 1.f};
  q.pose = billboard_facing_hmd(pos, hmd_pos);
  q.width_m = cursor_overlay_grab_width_m(kCursorOverlayWidthM);
  q.height_m = cursor_overlay_grab_width_m(kCursorOverlayWidthM);
  return q;
}

OverlayQuad Scene::bubble_overlay_quad(const PoseSample& hmd) const {
  OverlayQuad q;
  q.key = kCursorBubblesOverlayKey;
  q.visible = bubbles_visible_ && bubble_alpha_ > 0.01f && bubble_pose_valid_ && !bubbles_.empty();
  const Vec3 hmd_pos = hmd.valid ? hmd.position : bubble_pos_ + Vec3{0.f, 0.f, 1.f};
  q.pose = billboard_facing_hmd(bubble_pos_, hmd_pos);
  const float visual_h =
      bubble_width_m_ * (static_cast<float>(kBubbleCanvasH) / static_cast<float>(kBubbleCanvasW));
  q.width_m = bubble_width_m_ + 2.f * kCursorGrabPadM;
  q.height_m = visual_h + 2.f * kCursorGrabPadM;
  return q;
}

bool Scene::ray_hits_mcp_cursor(Vec3 origin, Vec3 direction, const PoseSample& hmd,
                                float* t_hit) const {
  const OverlayQuad cursor_q = cursor_overlay_quad(hmd);
  OverlayQuad bubble_q = bubble_overlay_quad(hmd);
  const OverlayQuad* bubble = bubble_q.visible ? &bubble_q : nullptr;
  return ray_hits_cursor_family(origin, direction, current_cursor_pos(), kCursorOverlayWidthM,
                                &cursor_q, bubble, t_hit);
}

void Scene::tick_ray_drag(float dt, const PoseSample& hmd,
                          const std::vector<ControllerSample>& controllers) {
  bool pose_changed = false;
  bool occupying_cursor = false;
  std::vector<std::string> occupying_models;

  auto controller_for = [&](const std::string& role) -> const ControllerSample* {
    for (const auto& c : controllers) {
      if (c.role == role) return &c;
    }
    return nullptr;
  };

  for (auto& drag : ray_drags_) {
    if (!drag.active()) continue;
    const ControllerSample* hand = controller_for(drag.hand);
    const bool holding = hand && hand->connected && hand->pose.valid &&
                         (drag.input == RayDragState::Input::Mouse
                              ? hand_mouse_pressed(*hand, controllers)
                              : (!(backend_ && backend_->dashboard_visible()) && ray_drag_input_held(*hand, drag.input)));
    if (!holding) {
      release_ray_drag(&drag, &pose_changed);
      continue;
    }
    update_ray_drag(&drag, *hand, dt, &pose_changed);
    if (drag.target == RayDragState::Target::Cursor) occupying_cursor = true;
    if (drag.target == RayDragState::Target::Model) occupying_models.push_back(drag.model_id);
  }

  for (const auto& c : controllers) {
    if (!c.connected || !c.pose.valid) continue;
    const bool mouse_mode = (backend_ && backend_->dashboard_visible());
    const bool mouse_down = mouse_mode && hand_mouse_pressed(c, controllers);
    const bool trigger_down = !mouse_mode && c.trigger_value >= kRayGrabTrigger;
    const bool grip_down = !mouse_mode && grip_gesture_held(c.role);
    if (!trigger_down && !grip_down && !mouse_down) continue;
    const int slot = ray_drag_slot(c.role);
    if (ray_drags_[slot].active()) continue;
    if ((outline_.dragging && outline_.drag_hand == c.role)) continue;

    // One decision: the nearest hit along the ray takes the press.
    const bool direct_reach = !mouse_mode;  // dashboard hidden
    const LaserHit hit = nearest_laser_hit(c, hmd, trigger_down || mouse_down, true, true,
                                           direct_reach, &occupying_models, occupying_cursor);
    if (hit.kind == LaserHitKind::Outline) {
      begin_outline_drag(hit.surface, c, hit.outline);
      continue;
    }
    if (hit.kind != LaserHitKind::Cursor && hit.kind != LaserHitKind::Model) continue;
    const RayDragState::Target best_kind =
        hit.kind == LaserHitKind::Cursor ? RayDragState::Target::Cursor : RayDragState::Target::Model;
    const std::string& best_id = hit.model_id;
    const Vec3& best_pos = hit.pos;
    const Vec3 dir = normalize(c.direction);
    float distance = dot(best_pos - c.origin, dir);
    if (distance < kRayDragMinDistanceM) distance = kRayDragMinDistanceM;
    const RayDragState::Input input =
        mouse_down ? RayDragState::Input::Mouse
        : (best_kind == RayDragState::Target::Cursor || trigger_down) ? RayDragState::Input::Trigger
                                                                      : RayDragState::Input::Grip;
    begin_ray_drag(slot, c, best_kind, best_id, distance, best_pos, input);
    if (best_kind == RayDragState::Target::Cursor) occupying_cursor = true;
    if (best_kind == RayDragState::Target::Model) occupying_models.push_back(best_id);
    pose_changed = true;
  }

  if (pose_changed) publish_dragged_models();
}

void Scene::tick_physics(float dt, const std::vector<ControllerSample>& controllers) {
  bool any = false;
  for (const auto& m : scenegraph_.models()) {
    if (m.physics && !m.helper && !m.frozen) {
      any = true;
      break;
    }
  }
  if (!any) return;

  PhysicsWorld world;
  world.floor_y = 0.f;
  bool fallback = false;
  world.chaperone = cached_chaperone(&fallback);
  world.surfaces = surfaces_.surfaces();

  std::vector<ControllerKinematic> kin;
  for (const auto& c : controllers) {
    ControllerKinematic k;
    k.connected = c.connected && c.pose.valid;
    k.role = c.role;
    k.position = c.pose.valid ? c.pose.position : c.origin;
    k.direction = c.direction;
    k.orientation = c.pose.orientation;
    const bool gesture = grip_gesture_held(c.role);
    k.grip = gesture;
    k.grip_value = c.grip_value;
    k.grip_held = gesture;
    k.trigger_value = c.trigger_value;
    k.outline_dragging = outline_.dragging && outline_.drag_hand == c.role;
    k.ray_dragging = hand_is_ray_dragging(c.role);
    auto it = prev_controller_pos_.find(c.role);
    if (it != prev_controller_pos_.end() && dt > 1e-5f) {
      k.velocity = (k.position - it->second) * (1.f / dt);
    }
    kin.push_back(k);
    if (c.connected) prev_controller_pos_[c.role] = k.position;
  }

  std::vector<std::string> claimed;
  for (const auto& m : scenegraph_.models()) {
    if (m.helper) continue;
    if (!m.grabbed_by.empty()) claimed.push_back(m.grabbed_by);
  }

  bool pose_changed = false;
  for (auto& model : scenegraph_.mutable_models()) {
    if (!model.physics || model.helper || model.frozen) continue;
    if (model.ray_grabbed) continue;
    PhysicsBody body;
    body.position = model.position;
    body.velocity = model.velocity;
    body.rotation = model.rotation;
    body.half_extents = model.has_bounds ? model.half_extents : (model.scale * 0.5f);
    body.bottom_offset_y = model.has_bounds ? model.bottom_offset_y : body.half_extents.y;
    body.has_bottom_offset = true;
    body.mass = model.mass;
    body.restitution = model.restitution;
    body.friction = model.friction;
    body.enabled = true;
    body.sleeping = model.sleeping;
    body.grabbed_by = model.grabbed_by;
    body.grab_local_pos = model.grab_local_pos;
    body.grab_local_rot = model.grab_local_rot;
    body.grab_vel_smooth = model.grab_vel_smooth;
    const std::string was_grabbed = model.grabbed_by;
    physics_step(&body, dt, world, kin, &claimed);
    model.position = body.position;
    model.velocity = body.velocity;
    model.rotation = body.rotation;
    model.sleeping = body.sleeping;
    model.grabbed_by = body.grabbed_by;
    model.grab_local_pos = body.grab_local_pos;
    model.grab_local_rot = body.grab_local_rot;
    model.grab_vel_smooth = body.grab_vel_smooth;
    if (was_grabbed.empty() && !body.grabbed_by.empty()) {
      backend_->trigger_haptic_pulse(body.grabbed_by, kHapticGrabDurationUs);
      pose_changed = true;
    } else if (!was_grabbed.empty() && body.grabbed_by.empty()) {
      backend_->trigger_haptic_pulse(was_grabbed, kHapticReleaseDurationUs);
      pose_changed = true;
    }
    if (!model.published_pose_valid) {
      pose_changed = true;
    } else {
      const float dp = length(model.position - model.published_position);
      const float da = quat_angle_between(model.rotation, model.published_rotation);
      if (dp > kPhysicsPublishPosEpsM || da > kPhysicsPublishAngEpsRad) pose_changed = true;
    }
  }

  if (!pose_changed) return;
  const auto now = std::chrono::steady_clock::now();
  if (have_physics_publish_) {
    const float since = std::chrono::duration<float>(now - last_physics_publish_).count();
    if (since < kPhysicsPublishMinDt) return;
  }
  std::string err;
  if (scenegraph_.publish_now(&err)) {
    last_physics_publish_ = now;
    have_physics_publish_ = true;
    for (auto& model : scenegraph_.mutable_models()) {
      if (!model.physics || model.helper || model.frozen) continue;
      model.published_position = model.position;
      model.published_rotation = model.rotation;
      model.published_pose_valid = true;
    }
  }
}

PoseSample Scene::controller_pose(const std::vector<ControllerSample>& controllers,
                                  const std::string& role) const {
  for (const auto& c : controllers) {
    if (c.role == role) return c.pose;
  }
  PoseSample empty;
  return empty;
}

void Scene::tick_anchored_models(float dt, const PoseSample& hmd,
                                 const std::vector<ControllerSample>& controllers) {
  scenegraph_.resolve_anchor_world_poses(hmd, controller_pose(controllers, "left"),
                                         controller_pose(controllers, "right"), dt);

  auto controller_for = [&](const std::string& role) -> const ControllerSample* {
    for (const auto& c : controllers) {
      if (c.role == role) return &c;
    }
    return nullptr;
  };

  bool pose_changed = false;
  std::vector<std::string> claimed;
  for (const auto& m : scenegraph_.models()) {
    if (!m.grabbed_by.empty()) claimed.push_back(m.grabbed_by);
  }

  for (auto& model : scenegraph_.mutable_models()) {
    if (model.helper || model.ray_grabbed || model.frozen) continue;
    if (!model.grabbed_by.empty() && !model.physics) {
      const ControllerSample* hand = controller_for(model.grabbed_by);
      ControllerKinematic k;
      if (hand && hand->connected && hand->pose.valid) {
        k.connected = true;
        k.role = hand->role;
        k.position = hand->pose.position;
        k.orientation = hand->pose.orientation;
        k.grip_held = grip_gesture_held(hand->role);
        k.grip = hand->grip;
        k.grip_value = hand->grip_value;
        k.trigger_value = hand->trigger_value;
        auto it = prev_controller_pos_.find(hand->role);
        if (it != prev_controller_pos_.end() && dt > 1e-5f) {
          k.velocity = (k.position - it->second) * (1.f / dt);
        }
      }
      if (k.connected && controller_wants_grab(k)) {
        PhysicsBody body;
        body.position = model.position;
        body.rotation = model.rotation;
        body.grabbed_by = model.grabbed_by;
        body.grab_local_pos = model.grab_local_pos;
        body.grab_local_rot = model.grab_local_rot;
        body.grab_vel_smooth = model.grab_vel_smooth;
        body.enabled = true;
        // Reuse physics grab tracking without simulating gravity.
        std::vector<ControllerKinematic> kin{k};
        std::vector<std::string> local_claimed = claimed;
        physics_step(&body, dt, PhysicsWorld{}, kin, &local_claimed);
        model.position = body.position;
        model.rotation = body.rotation;
        model.grabbed_by = body.grabbed_by;
        model.grab_local_pos = body.grab_local_pos;
        model.grab_local_rot = body.grab_local_rot;
        model.grab_vel_smooth = body.grab_vel_smooth;
        model.world_position = model.position;
        model.world_rotation = model.rotation;
        pose_changed = true;
      } else {
        model.grabbed_by.clear();
        pose_changed = true;
      }
      continue;
    }
    if (anchor_is_world(model.anchor) || model.physics) continue;
    if (!model.world_pose_valid) continue;
    const ModelRayBounds b = model_ray_bounds(model);
    const Vec3 center = model_collider_center(b.position, b.half_extents, b.bottom_offset_y);
    for (const auto& c : controllers) {
      if (!c.connected || !c.pose.valid) continue;
      bool already = false;
      for (const auto& role : claimed) {
        if (role == c.role) {
          already = true;
          break;
        }
      }
      if (already || (outline_.dragging && outline_.drag_hand == c.role) || hand_is_ray_dragging(c.role)) continue;
      ControllerKinematic k;
      k.connected = true;
      k.role = c.role;
      k.position = c.pose.position;
      k.orientation = c.pose.orientation;
      k.grip_held = grip_gesture_held(c.role);
      k.grip = c.grip;
      k.grip_value = c.grip_value;
      k.trigger_value = c.trigger_value;
      if (!controller_wants_grab(k)) continue;
      if (aabb_surface_distance(center, b.half_extents, k.position) > kGrabReachM) continue;
      scenegraph_.detach_model_to_world(&model);
      PhysicsBody body;
      body.position = model.position;
      body.rotation = model.rotation;
      body.enabled = true;
      std::vector<ControllerKinematic> kin{k};
      physics_step(&body, dt, PhysicsWorld{}, kin, &claimed);
      model.position = body.position;
      model.rotation = body.rotation;
      model.grabbed_by = body.grabbed_by;
      model.grab_local_pos = body.grab_local_pos;
      model.grab_local_rot = body.grab_local_rot;
      model.grab_vel_smooth = body.grab_vel_smooth;
      model.world_position = model.position;
      model.world_rotation = model.rotation;
      backend_->trigger_haptic_pulse(c.role, kHapticGrabDurationUs);
      pose_changed = true;
      break;
    }
  }

  bool lazy_fallback_dirty = false;
  if (!elastic_head_transform_enabled()) {
    for (const auto& model : scenegraph_.models()) {
      if (model.helper || model.anchor != kAnchorHmdLazy) continue;
      if (!model.world_pose_valid) continue;
      if (!model.published_pose_valid) {
        lazy_fallback_dirty = true;
        break;
      }
      const float dp = length(model.world_position - model.published_position);
      const float da = quat_angle_between(model.world_rotation, model.published_rotation);
      if (dp > kPhysicsPublishPosEpsM || da > kPhysicsPublishAngEpsRad) {
        lazy_fallback_dirty = true;
        break;
      }
    }
  }

  if (!pose_changed && !lazy_fallback_dirty) return;
  const auto now = std::chrono::steady_clock::now();
  if (have_physics_publish_) {
    const float since = std::chrono::duration<float>(now - last_physics_publish_).count();
    if (since < kPhysicsPublishMinDt) return;
  }
  std::string err;
  if (!scenegraph_.publish_now(&err)) return;
  last_physics_publish_ = now;
  have_physics_publish_ = true;
  for (auto& model : scenegraph_.mutable_models()) {
    if (model.helper) continue;
    if (anchor_is_world(model.anchor) && !model.ray_grabbed && model.grabbed_by.empty() &&
        model.anchor != kAnchorHmdLazy) {
      continue;
    }
    model.published_position = anchor_is_world(model.anchor) ? model.position : model.world_position;
    model.published_rotation = anchor_is_world(model.anchor) ? model.rotation : model.world_rotation;
    model.published_pose_valid = true;
  }
}

void Scene::tick_locked(float dt, const std::chrono::steady_clock::time_point& now) {
  const PoseSample hmd = backend_->hmd_pose();
  // Poses/buttons only. Overlay hit tests used to spawn `vrcmd --overlays` every tick.
  const auto controllers = backend_->controllers(false);
  poll_playspace_reset();
  sync_grip_gestures(controllers);
  // Keep the dashboard-open input overlay current, then read its laser clicks
  // before the shared grab decision.
  if (!surfaces_hidden_ && outline_.visible && !outline_.surface_id.empty()) {
    sync_surface_input_overlay(surfaces_.find(outline_.surface_id));
  } else {
    sync_surface_input_overlay(nullptr);
  }
  poll_surface_input_mouse();
  // Grab before the glide step so a trigger-laser hold cancels an in-flight
  // glide on the same tick instead of fighting the user's hand.
  tick_ray_drag(dt, hmd, controllers);
  if (gliding_ && !cursor_is_ray_held()) {
    const float elapsed = std::chrono::duration<float>(now - glide_start_).count();
    if (elapsed >= glide_duration_s_) {
      cursor_pos_ = glide_to_;
      gliding_ = false;
      last_activity_ = now;
    } else {
      cursor_pos_ = current_cursor_pos();
    }
  }
  apply_cursor_idle(now);
  const bool cursor_active = cursor_visible_ && cursor_alpha_ > 0.01f;
  if (cursor_overlay_ready_ && (cursor_active || overlay_is_shown(kCursorKey))) {
    const CursorPillLayout layout = cursor_pill_layout(320, cursor_status_);
    if (layout.marquee && cursor_active) {
      cursor_marquee_s_ += dt;
      std::string err;
      refresh_cursor_texture(&err);
    }
    apply_cursor_pose(hmd);
  }
  tick_bubbles(dt, now, hmd);
  for (auto& kv : drawings_) {
    OverlayPresentCache& st = overlay_present_[kv.second.overlay_key];
    const float alpha = st.alpha < 0.f ? 1.f : st.alpha;
    if (kv.second.frozen && st.have_transform) {
      present_overlay(kv.second.overlay_key, st.transform, alpha, true);
      continue;
    }
    Mat34 m = billboard_facing_hmd(kv.second.position, hmd.position);
    present_overlay(kv.second.overlay_key, m, alpha, true);
  }
  tick_resting(dt, hmd, controllers);
  tick_outline(dt, controllers);
  tick_anchored_models(dt, hmd, controllers);
  tick_physics(dt, controllers);
  tick_callout_scroll(dt, hmd, controllers);
  tick_laser_beam(controllers);
}

void Scene::bind_scenegraph_mailbox(IVRMailbox* mailbox) {
  SceneLock lock(mu_, scenegraph_);
  scenegraph_.bind_mailbox(mailbox);
}

void Scene::shutdown_scenegraph() {
  SceneLock lock(mu_, scenegraph_);
  scenegraph_.shutdown();
}

void Scene::tick() {
  const auto now = std::chrono::steady_clock::now();
  float dt = 1.f / 60.f;
  if (have_last_tick_) {
    dt = std::chrono::duration<float>(now - last_tick_).count();
  }
  dt = clampf(dt, 0.f, 0.05f);
  SceneLock lock(mu_, scenegraph_);
  last_tick_ = now;
  have_last_tick_ = true;
  tick_locked(dt, now);
}

void Scene::tick(float dt) {
  SceneLock lock(mu_, scenegraph_);
  dt = clampf(dt, 0.f, 0.25f);
  std::chrono::steady_clock::time_point now;
  if (have_last_tick_) {
    now = last_tick_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                           std::chrono::duration<float>(dt));
  } else {
    now = std::chrono::steady_clock::now();
  }
  last_tick_ = now;
  have_last_tick_ = true;
  tick_locked(dt, now);
}

}  // namespace sf
