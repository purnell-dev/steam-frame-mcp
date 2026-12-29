#include "sf_surface.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace sf {
namespace {

Json jnum(float v) { return Json(static_cast<double>(v)); }

}  // namespace

bool resting_candidate(const RestingSample& hand, Vec3 hmd_pos) {
  if (!hand.connected || !hand.valid) return false;
  if (hand.trigger_value >= kRestingTriggerMax) return false;
  if (hand.grip || hand.grip_value >= kRestingGripMax) return false;
  if (hand.position.y < kRestingMinY || hand.position.y > kRestingMaxY) return false;
  const float dx = hand.position.x - hmd_pos.x;
  const float dz = hand.position.z - hmd_pos.z;
  const float xz = std::sqrt(dx * dx + dz * dz);
  return xz >= kRestingMinHmdXZ;
}

namespace {

void resting_rearm(RestingHandState* state) {
  state->fired = false;
  state->still_s = 0.f;
}

}  // namespace

void resting_update(RestingHandState* state, const RestingSample& hand, Vec3 hmd_pos, float dt,
                    bool* should_register) {
  if (should_register) *should_register = false;
  if (!state || dt <= 0.f) return;
  if (state->fired) {
    // Latched: a stationary controller fires exactly once. Tracking jitter, tracking
    // dropouts, or small shifts do not re-arm it. After a dropout the latch is
    // re-evaluated against the fired position once tracking returns.
    if (!hand.connected || !hand.valid) return;
    const bool pressed = hand.trigger_value >= kRestingTriggerMax || hand.grip ||
                         hand.grip_value >= kRestingGripMax;
    if (pressed || length(hand.position - state->fired_position) > kRestingRearmMoveM) {
      resting_rearm(state);
    }
    state->has_pose = true;
    state->position = hand.position;
    state->orientation = hand.orientation;
    return;
  }
  if (!resting_candidate(hand, hmd_pos)) {
    state->still_s = 0.f;
    state->has_pose = hand.valid && hand.connected;
    if (state->has_pose) {
      state->position = hand.position;
      state->orientation = hand.orientation;
    }
    return;
  }
  if (!state->has_pose) {
    state->has_pose = true;
    state->position = hand.position;
    state->orientation = hand.orientation;
    state->still_s = 0.f;
    return;
  }
  const float lin = length(hand.position - state->position) / dt;
  const float ang = quat_angle_between(state->orientation, hand.orientation) / dt;
  state->position = hand.position;
  state->orientation = hand.orientation;
  if (lin < kRestingLinearSpeedMps && ang < kRestingAngularSpeedRad) {
    state->still_s += dt;
    if (state->still_s >= kRestingHoldS) {
      if (should_register) *should_register = true;
      state->fired = true;
      state->fired_position = hand.position;
    }
  } else {
    state->still_s = 0.f;
  }
}

Vec3 surface_center_from_controller(Vec3 controller_pos, float y_offset_m) {
  return {controller_pos.x, controller_pos.y - y_offset_m, controller_pos.z};
}

float surface_yaw_from_sample(const RestingSample& hand) {
  return yaw_from_forward(hand.direction);
}

namespace {

struct Obb2 {
  float cx, cz, hx, hz;
  float xx, xz;  // local +X axis in world XZ
  float zx, zz;  // local +Z axis in world XZ
};

Obb2 obb_of(const Surface& s) {
  const float c = std::cos(s.yaw_rad);
  const float sn = std::sin(s.yaw_rad);
  return {s.center.x, s.center.z, s.width_m * 0.5f, s.depth_m * 0.5f, c, sn, -sn, c};
}

bool obb_intersects(const Obb2& a, const Obb2& b) {
  const float dx = b.cx - a.cx;
  const float dz = b.cz - a.cz;
  const float axes[4][2] = {{a.xx, a.xz}, {a.zx, a.zz}, {b.xx, b.xz}, {b.zx, b.zz}};
  for (const auto& ax : axes) {
    const float ra = a.hx * std::fabs(a.xx * ax[0] + a.xz * ax[1]) +
                     a.hz * std::fabs(a.zx * ax[0] + a.zz * ax[1]);
    const float rb = b.hx * std::fabs(b.xx * ax[0] + b.xz * ax[1]) +
                     b.hz * std::fabs(b.zx * ax[0] + b.zz * ax[1]);
    if (std::fabs(dx * ax[0] + dz * ax[1]) > ra + rb + 1e-5f) return false;
  }
  return true;
}

float point_rect_distance(float px, float pz, float ax, float az, float bx, float bz) {
  const float vx = bx - ax, vz = bz - az;
  const float len2 = vx * vx + vz * vz;
  float t = len2 > 1e-12f ? ((px - ax) * vx + (pz - az) * vz) / len2 : 0.f;
  t = std::max(0.f, std::min(1.f, t));
  const float qx = ax + vx * t, qz = az + vz * t;
  return std::sqrt((px - qx) * (px - qx) + (pz - qz) * (pz - qz));
}

float corners_to_edges(const Vec3 ca[4], const Vec3 cb[4]) {
  float best = 1e9f;
  for (int i = 0; i < 4; ++i) {
    for (int e = 0; e < 4; ++e) {
      const Vec3& p = cb[e];
      const Vec3& q = cb[(e + 1) % 4];
      best = std::min(best, point_rect_distance(ca[i].x, ca[i].z, p.x, p.z, q.x, q.z));
    }
  }
  return best;
}

}  // namespace

float surface_footprint_distance(const Surface& a, const Surface& b) {
  if (obb_intersects(obb_of(a), obb_of(b))) return 0.f;
  Vec3 ca[4];
  Vec3 cb[4];
  surface_corners(a, ca);
  surface_corners(b, cb);
  return std::min(corners_to_edges(ca, cb), corners_to_edges(cb, ca));
}

bool surfaces_near(const Surface& a, const Surface& b, float margin_m, float height_tol_m) {
  if (std::fabs(a.center.y - b.center.y) > height_tol_m) return false;
  return surface_footprint_distance(a, b) <= margin_m + 1e-5f;
}

Vec3 surface_local_xz(const Surface& s, Vec3 world) {
  return rotate_yaw(world - s.center, -s.yaw_rad);
}

bool surface_contains_xz(const Surface& s, Vec3 p, float height_tol_m) {
  if (std::fabs(p.y - s.center.y) > height_tol_m) return false;
  const Vec3 local = surface_local_xz(s, p);
  return std::fabs(local.x) <= s.width_m * 0.5f + 1e-5f &&
         std::fabs(local.z) <= s.depth_m * 0.5f + 1e-5f;
}

void surface_corners(const Surface& s, Vec3 out[4]) {
  const float hx = s.width_m * 0.5f;
  const float hz = s.depth_m * 0.5f;
  const Vec3 local[4] = {{hx, 0.f, hz}, {hx, 0.f, -hz}, {-hx, 0.f, -hz}, {-hx, 0.f, hz}};
  for (int i = 0; i < 4; ++i) {
    Vec3 w = rotate_yaw(local[i], s.yaw_rad);
    w.y = 0.f;
    out[i] = s.center + w;
    out[i].y = s.center.y;
  }
}

void surface_corner_handle_centers(const Surface& s, Vec3 out[4]) {
  const float hx = s.width_m * 0.5f;
  const float hz = s.depth_m * 0.5f;
  const float ix = std::min(kCornerHandleSizeM * 0.5f, hx);
  const float iz = std::min(kCornerHandleSizeM * 0.5f, hz);
  const float px = hx - ix;
  const float pz = hz - iz;
  const Vec3 local[4] = {{px, 0.f, pz}, {px, 0.f, -pz}, {-px, 0.f, -pz}, {-px, 0.f, pz}};
  for (int i = 0; i < 4; ++i) {
    Vec3 w = rotate_yaw(local[i], s.yaw_rad);
    w.y = 0.f;
    out[i] = s.center + w;
    out[i].y = s.center.y;
  }
}

bool normalize_hex_color(const std::string& in, std::string* out) {
  std::string s = in;
  if (!s.empty() && s[0] == '#') s.erase(0, 1);
  if (s.size() != 3 && s.size() != 6) return false;
  for (char& ch : s) {
    const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                    (ch >= 'A' && ch <= 'F');
    if (!ok) return false;
    if (ch >= 'A' && ch <= 'F') ch = static_cast<char>(ch - 'A' + 'a');
  }
  if (s.size() == 3) {
    std::string expanded;
    expanded.reserve(6);
    for (char ch : s) {
      expanded.push_back(ch);
      expanded.push_back(ch);
    }
    s = std::move(expanded);
  }
  if (out) *out = "#" + s;
  return true;
}

int pick_corner_hit(const Surface& s, Vec3 ray_origin, Vec3 ray_dir, Vec3 controller_pos) {
  Vec3 corners[4];
  surface_corners(s, corners);
  int best = -1;
  float best_t = 1e9f;
  for (int i = 0; i < 4; ++i) {
    float t = 0.f;
    if (ray_hits_sphere(ray_origin, ray_dir, corners[i], kCornerHandleRadiusM, &t) && t < best_t) {
      best_t = t;
      best = i;
    }
  }
  if (best >= 0) return best;
  float best_d = kCornerProximityM;
  for (int i = 0; i < 4; ++i) {
    const float d = length(controller_pos - corners[i]);
    if (d <= best_d) {
      best_d = d;
      best = i;
    }
  }
  return best;
}

void surface_bar_centers(const Surface& s, Vec3 out[2]) {
  const float hz = s.depth_m * 0.5f;
  const Vec3 local[2] = {{0.f, 0.f, hz}, {0.f, 0.f, -hz}};
  for (int i = 0; i < 2; ++i) {
    out[i] = s.center + rotate_yaw(local[i], s.yaw_rad);
    out[i].y = s.center.y;
  }
}

float surface_bar_length(const Surface& s) {
  // Keep the bar clear of the corner brackets on narrow surfaces.
  const float room = s.width_m - 2.f * kBracketLengthM - 0.02f;
  return std::max(0.04f, std::min(kGrabBarLengthM, room));
}

namespace {

// Distance in the surface plane (XZ) from a world point to a handle.
float xz_distance(Vec3 a, Vec3 b) {
  const float dx = a.x - b.x;
  const float dz = a.z - b.z;
  return std::sqrt(dx * dx + dz * dz);
}

// True when p lies inside the tucked-in corner hit square (kCornerHandleHitSizeM).
bool in_corner_slab(const Surface& s, Vec3 handle_center, Vec3 p) {
  const Vec3 local = rotate_yaw(p - handle_center, -s.yaw_rad);
  const float half = kCornerHandleHitSizeM * 0.5f;
  return std::fabs(local.x) <= half && std::fabs(local.z) <= half;
}

float bar_distance(const Surface& s, int bar, Vec3 p) {
  Vec3 bars[2];
  surface_bar_centers(s, bars);
  const Vec3 c = bars[bar];
  const Vec3 local = rotate_yaw(p - c, -s.yaw_rad);
  const float half = surface_bar_length(s) * 0.5f;
  const float dx = std::max(0.f, std::fabs(local.x) - half);
  return std::sqrt(dx * dx + local.z * local.z);
}

}  // namespace

int pick_outline_handle(const Surface& s, Vec3 ray_origin, Vec3 ray_dir, Vec3 controller_pos) {
  Vec3 corners[4];
  surface_corner_handle_centers(s, corners);
  Vec3 bars[2];
  surface_bar_centers(s, bars);
  // Prefer where the pointing ray meets the surface plane; fall back to the
  // controller position (direct touch) when the ray misses the plane.
  Vec3 probe;
  const bool ray_plane = ray_hit_plane_y(ray_origin, ray_dir, s.center.y, &probe);
  if (ray_plane) {
    int best = -1;
    float best_score = 1e9f;
    for (int i = 0; i < 4; ++i) {
      const float d = xz_distance(probe, corners[i]);
      if (in_corner_slab(s, corners[i], probe) && d < best_score) {
        best_score = d;
        best = i;
      }
    }
    if (best >= 0) return best;
    for (int b = 0; b < 2; ++b) {
      const float d = bar_distance(s, b, probe);
      if (d <= kBarHitRadiusM && d < best_score) {
        best_score = d;
        best = kOutlineNearBar + b;
      }
    }
    if (best >= 0) return best;
    if (surface_contains_xz(s, probe, 1.f)) return kOutlineFill;
  }
  // The ray met the plane but landed outside the surface and handles.
  if (ray_plane) return -1;
  // Direct touch only when the ray misses the plane entirely.
  int best = -1;
  float best_score = 1e9f;
  for (int i = 0; i < 4; ++i) {
    Vec3 q = controller_pos;
    q.y = s.center.y;
    const float d = xz_distance(q, corners[i]);
    if (in_corner_slab(s, corners[i], q) && std::fabs(controller_pos.y - s.center.y) <= kCornerHitProximityM &&
        d < best_score) {
      best_score = d;
      best = i;
    }
  }
  if (best >= 0) return best;
  for (int b = 0; b < 2; ++b) {
    Vec3 q = controller_pos;
    q.y = s.center.y;
    const float d = bar_distance(s, b, q) / kBarHitProximityM;
    const float dy = std::fabs(controller_pos.y - s.center.y);
    if (d <= 1.f && dy <= kBarHitProximityM && d < best_score) {
      best_score = d;
      best = kOutlineNearBar + b;
    }
  }
  if (best >= 0) return best;
  if (surface_contains_xz(s, controller_pos, kBarHitProximityM)) return kOutlineFill;
  return -1;
}

Surface resize_surface_corner(const Surface& s, int corner, Vec3 world_point) {
  Surface out = s;
  if (corner < 0 || corner > 3) return out;
  Vec3 corners[4];
  surface_corners(s, corners);
  const Vec3 fixed = corners[(corner + 2) % 4];
  Vec3 dragged = world_point;
  dragged.y = s.center.y;
  Vec3 center = (fixed + dragged) * 0.5f;
  center.y = s.center.y;
  out.center = center;
  const Vec3 local_drag = rotate_yaw(dragged - center, -s.yaw_rad);
  out.width_m = std::max(kMinSurfaceSizeM, std::fabs(local_drag.x) * 2.f);
  out.depth_m = std::max(kMinSurfaceSizeM, std::fabs(local_drag.z) * 2.f);
  return out;
}

Json surface_json(const Surface& s) {
  Json o = Json::object();
  o.set("id", Json(s.id));
  o.set("name", Json(s.name));
  o.set("x", jnum(s.center.x));
  o.set("y", jnum(s.center.y));
  o.set("z", jnum(s.center.z));
  o.set("width_m", jnum(s.width_m));
  o.set("depth_m", jnum(s.depth_m));
  o.set("yaw_rad", jnum(s.yaw_rad));
  o.set("source", Json(s.source));
  o.set("persistent", Json(!surface_is_passive(s)));
  o.set("color", s.color.empty() ? Json(nullptr) : Json(s.color));
  o.set("color_opacity", jnum(s.color_opacity));
  return o;
}

bool parse_surface(const Json& j, Surface* out) {
  if (!out || !j.is_object()) return false;
  Surface s;
  s.id = j.at("id").as_string();
  s.name = j.at("name").as_string(s.id);
  s.center.x = static_cast<float>(j.at("x").as_number(0.0));
  s.center.y = static_cast<float>(j.at("y").as_number(0.8));
  s.center.z = static_cast<float>(j.at("z").as_number(0.0));
  if (j.at("center").is_object()) {
    const Json& c = j.at("center");
    s.center.x = static_cast<float>(c.at("x").as_number(s.center.x));
    s.center.y = static_cast<float>(c.at("y").as_number(s.center.y));
    s.center.z = static_cast<float>(c.at("z").as_number(s.center.z));
  }
  s.width_m = static_cast<float>(j.at("width_m").as_number(kDefaultSurfaceWidthM));
  s.depth_m = static_cast<float>(j.at("depth_m").as_number(kDefaultSurfaceDepthM));
  s.yaw_rad = static_cast<float>(j.at("yaw_rad").as_number(0.0));
  s.source = j.at("source").as_string("manual");
  s.persistent = j.at("persistent").as_bool(true);
  if (j.at("color").is_string()) {
    std::string norm;
    if (normalize_hex_color(j.at("color").as_string(), &norm)) s.color = norm;
  }
  if (j.at("color_opacity").is_number()) {
    s.color_opacity =
        clampf(static_cast<float>(j.at("color_opacity").as_number(kDefaultSurfaceColorOpacity)),
               0.05f, 1.0f);
  }
  if (s.width_m < kMinSurfaceSizeM) s.width_m = kMinSurfaceSizeM;
  if (s.depth_m < kMinSurfaceSizeM) s.depth_m = kMinSurfaceSizeM;
  *out = s;
  return true;
}

std::string default_config_dir() {
  if (const char* env = std::getenv("STEAM_FRAME_MCP_CONFIG_DIR")) {
    if (env[0] != '\0') return env;
  }
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) {
    if (xdg[0] != '\0') return std::string(xdg) + "/steam-frame-mcp";
  }
  if (const char* home = std::getenv("HOME")) {
    if (home[0] != '\0') return std::string(home) + "/.config/steam-frame-mcp";
  }
  return "/tmp/steam-frame-mcp";
}

std::string surfaces_json_path() { return default_config_dir() + "/surfaces.json"; }

std::string SurfaceRegistry::next_id() { return "surface-" + std::to_string(next_id_++); }

Surface* SurfaceRegistry::find(const std::string& id) {
  for (auto& s : surfaces_) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

const Surface* SurfaceRegistry::find(const std::string& id) const {
  for (const auto& s : surfaces_) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

bool SurfaceRegistry::contains_controller(Vec3 p) const {
  for (const auto& s : surfaces_) {
    if (surface_contains_xz(s, p, kSurfaceHeightTolM)) return true;
  }
  return false;
}

Surface SurfaceRegistry::add(Surface s) {
  if (s.id.empty() || find(s.id)) s.id = next_id();
  // Keep next_id_ ahead of any numeric suffix already present.
  if (s.id.rfind("surface-", 0) == 0) {
    const int n = std::atoi(s.id.c_str() + 8);
    if (n >= next_id_) next_id_ = n + 1;
  }
  surfaces_.push_back(s);
  return surfaces_.back();
}

std::vector<std::string> SurfaceRegistry::nearby_ids(const Surface& s) const {
  std::vector<std::string> ids;
  for (const auto& other : surfaces_) {
    if (!s.id.empty() && other.id == s.id) continue;
    if (surfaces_near(s, other)) ids.push_back(other.id);
  }
  return ids;
}

SurfaceOverrideResult SurfaceRegistry::add_overriding(Surface s, bool manual) {
  SurfaceOverrideResult out;
  const auto near = nearby_ids(s);
  if (!manual) {
    for (const auto& id : near) {
      const Surface* other = find(id);
      if (other && !surface_is_passive(*other)) {
        out.skipped = true;
        return out;
      }
    }
  }
  for (const auto& id : near) {
    if (remove(id)) out.replaced_ids.push_back(id);
  }
  out.surface = add(std::move(s));
  return out;
}

bool SurfaceRegistry::remove(const std::string& id) {
  auto it = std::find_if(surfaces_.begin(), surfaces_.end(),
                         [&](const Surface& s) { return s.id == id; });
  if (it == surfaces_.end()) return false;
  surfaces_.erase(it);
  return true;
}

Json SurfaceRegistry::to_json() const {
  Json arr = Json::array();
  for (const auto& s : surfaces_) arr.push(surface_json(s));
  return arr;
}

int SurfaceRegistry::passive_count() const {
  int n = 0;
  for (const auto& s : surfaces_) {
    if (surface_is_passive(s)) ++n;
  }
  return n;
}

std::vector<std::string> SurfaceRegistry::cap_passive(int max_passive) {
  std::vector<std::string> evicted;
  while (passive_count() > max_passive) {
    auto it = std::find_if(surfaces_.begin(), surfaces_.end(),
                           [](const Surface& s) { return surface_is_passive(s); });
    if (it == surfaces_.end()) break;
    evicted.push_back(it->id);
    surfaces_.erase(it);
  }
  return evicted;
}

std::vector<std::string> SurfaceRegistry::clear_passive() {
  std::vector<std::string> removed;
  for (const auto& s : surfaces_) {
    if (surface_is_passive(s)) removed.push_back(s.id);
  }
  surfaces_.erase(std::remove_if(surfaces_.begin(), surfaces_.end(),
                                 [](const Surface& s) { return surface_is_passive(s); }),
                  surfaces_.end());
  return removed;
}

bool SurfaceRegistry::load(const std::string& path, std::string* error) {
  std::ifstream in(path);
  if (!in) {
    if (error) *error = "missing";
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  std::string err;
  Json root = Json::parse(ss.str(), &err);
  if (!err.empty()) {
    if (error) *error = err;
    return false;
  }
  const Json& arr = root.is_array() ? root : root.at("surfaces");
  if (!arr.is_array()) {
    if (error) *error = "surfaces array missing";
    return false;
  }
  surfaces_.clear();
  next_id_ = 1;
  for (const auto& item : arr.items()) {
    Surface s;
    if (!parse_surface(item, &s)) continue;
    // Passive resting surfaces are session-only; ignore any left on disk by older builds.
    if (surface_is_passive(s)) continue;
    add(s);
  }
  return true;
}

bool SurfaceRegistry::save(const std::string& path, std::string* error) const {
  std::filesystem::path p(path);
  std::error_code ec;
  if (!p.parent_path().empty()) std::filesystem::create_directories(p.parent_path(), ec);
  Json root = Json::object();
  Json persisted = Json::array();
  for (const auto& s : surfaces_) {
    if (surface_is_passive(s)) continue;  // session-only
    persisted.push(surface_json(s));
  }
  root.set("surfaces", std::move(persisted));
  const std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp);
    if (!out) {
      if (error) *error = "write failed";
      return false;
    }
    out << root.dump() << "\n";
  }
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    if (error) *error = ec.message();
    return false;
  }
  return true;
}

bool SurfaceRegistry::load_default() {
  std::string err;
  return load(surfaces_json_path(), &err);
}

bool SurfaceRegistry::save_default() const {
  std::string err;
  return save(surfaces_json_path(), &err);
}

RestingSample sample_from_controller(const ControllerSample& c) {
  RestingSample s;
  s.role = c.role;
  s.connected = c.connected;
  s.valid = c.pose.valid;
  s.position = c.pose.valid ? c.pose.position : c.origin;
  s.orientation = c.pose.orientation;
  s.direction = c.direction;
  s.trigger_value = c.trigger_value;
  s.grip_value = c.grip_value;
  s.grip = c.grip;
  return s;
}

}  // namespace sf
