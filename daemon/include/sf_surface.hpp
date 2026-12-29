#pragma once

#include "sf_json.hpp"
#include "sf_math.hpp"
#include "sf_vr.hpp"

#include <string>
#include <vector>

namespace sf {

constexpr float kRestingLinearSpeedMps = 0.015f;
constexpr float kRestingAngularSpeedRad = 5.f * kDegToRad;
constexpr float kRestingHoldS = 1.2f;
constexpr float kRestingMinY = 0.35f;
constexpr float kRestingMaxY = 1.45f;
constexpr float kRestingMinHmdXZ = 0.35f;
constexpr float kRestingTriggerMax = 0.25f;
// Once a hand has fired, the latch holds until the controller genuinely leaves:
// displaced from the fired position by more than this, or trigger/grip pressed.
// Per-frame jitter and tracking dropouts (Frame controllers drop to
// Calibrating_InProgress for seconds while lying still) never re-arm it.
constexpr float kRestingRearmMoveM = 0.05f;
constexpr float kRestingGripMax = 0.6f;
constexpr float kControllerShellOffsetM = 0.035f;
constexpr float kDefaultSurfaceWidthM = 0.80f;
constexpr float kDefaultSurfaceDepthM = 0.50f;
constexpr float kSurfaceHeightTolM = 0.08f;
// Newest-wins proximity override: a new surface replaces existing surfaces whose
// footprint comes within this margin of its own footprint (~6 in) at a similar height.
constexpr float kSurfaceOverrideMarginM = 0.15f;
constexpr float kSurfaceOverrideHeightTolM = 0.10f;
constexpr float kCornerHandleRadiusM = 0.045f;
constexpr float kCornerProximityM = 0.07f;
// C3 outline handles: flat square slabs tucked inside each corner and straight
// grab bars mid-span on the near (+Z local) and far (-Z local) edges.
constexpr float kCornerHandleSizeM = 0.04f;
constexpr float kCornerHandleHitSizeM = 0.055f;
constexpr float kBracketLengthM = 0.09f;  // keeps grab bars clear of the corner handles
constexpr float kBracketStrokeM = 0.018f;
constexpr float kGrabBarLengthM = 0.26f;
constexpr float kGrabBarThicknessM = 0.0098f;
// Comfortable hit targets that cover the drawn bracket / bar plus a small margin.
constexpr float kCornerHitRadiusM = 0.075f;
constexpr float kCornerHitProximityM = 0.09f;
constexpr float kBarHitRadiusM = 0.05f;
constexpr float kBarHitProximityM = 0.07f;
// Outline handle ids: 0..3 corners (same order as surface_corners), 4 near bar,
// 5 far bar, 6 translucent fill (move + rotate).
constexpr int kOutlineNearBar = 4;
constexpr int kOutlineFarBar = 5;
constexpr int kOutlineFill = 6;
constexpr float kOutlineFadeUntouchedS = 3.0f;
constexpr float kOutlineFadeAfterDragS = 2.0f;
constexpr float kOutlineFadeExplicitDefaultS = 30.0f;
constexpr float kDefaultSurfaceColorOpacity = 0.28f;
constexpr float kMinSurfaceSizeM = 0.08f;

struct Surface {
  std::string id;
  std::string name;
  Vec3 center{0.f, 0.8f, 0.f};
  float width_m = kDefaultSurfaceWidthM;
  float depth_m = kDefaultSurfaceDepthM;
  float yaw_rad = 0.f;
  std::string source = "manual";  // resting | manual
  // Passive resting surfaces are session-only (never written to surfaces.json).
  bool persistent = true;
  // Opt-in persistent surface fill color ("#rrggbb", empty = none). View-only
  // when the surface outline is not actively shown.
  std::string color;
  float color_opacity = kDefaultSurfaceColorOpacity;
};

constexpr int kMaxPassiveSurfaces = 4;

inline bool surface_is_passive(const Surface& s) {
  return !s.persistent || s.source == "resting" || s.source == "passive";
}

struct RestingSample {
  std::string role;
  bool connected = false;
  bool valid = false;
  Vec3 position;
  Quat orientation{};
  Vec3 direction{0.f, 0.f, -1.f};
  float trigger_value = 0.f;
  float grip_value = 0.f;
  bool grip = false;
};

struct RestingHandState {
  bool has_pose = false;
  Vec3 position;
  Quat orientation{};
  float still_s = 0.f;
  bool fired = false;
  Vec3 fired_position;   // where the hand was when it fired
};

struct SurfaceVisualizer {
  std::string surface_id;
  bool visible = false;
  bool dragging = false;
  bool explicit_show = false;  // shown via show_surface_outline (uses fade_after_s)
  int drag_corner = -1;  // outline handle being dragged (0..3 corner, 4/5 bar, 6 fill)
  int hover_handle = -1;
  Vec3 drag_offset{};  // bar/fill move: surface center minus grab point at start (world)
  float drag_start_yaw = 0.f;
  float drag_start_hand_yaw = 0.f;
  std::string drag_hand;
  float age_s = 0.f;
  float fade_after_s = kOutlineFadeUntouchedS;
  float base_fade_after_s = kOutlineFadeUntouchedS;
  float opacity = 0.55f;
};

bool resting_candidate(const RestingSample& hand, Vec3 hmd_pos);
void resting_update(RestingHandState* state, const RestingSample& hand, Vec3 hmd_pos, float dt,
                    bool* should_register);

Vec3 surface_center_from_controller(Vec3 controller_pos, float y_offset_m = kControllerShellOffsetM);
float surface_yaw_from_sample(const RestingSample& hand);
// True when the two horizontal rectangles are within margin_m of each other in XZ
// (yaw-aware; overlapping counts) and their heights differ by at most height_tol_m.
bool surfaces_near(const Surface& a, const Surface& b, float margin_m = kSurfaceOverrideMarginM,
                   float height_tol_m = kSurfaceOverrideHeightTolM);
// XZ distance between the two yaw-aware footprints (0 when they touch or overlap).
float surface_footprint_distance(const Surface& a, const Surface& b);

struct SurfaceOverrideResult {
  Surface surface;
  std::vector<std::string> replaced_ids;
  bool skipped = false;  // resting surface suppressed by a nearby manual surface
};

bool surface_contains_xz(const Surface& s, Vec3 p, float height_tol_m = kSurfaceHeightTolM);
void surface_corners(const Surface& s, Vec3 out[4]);
// World centers of the 4 corner square handles, tucked inside the rectangle.
void surface_corner_handle_centers(const Surface& s, Vec3 out[4]);
// Normalize "#rgb" or "#rrggbb" (with or without leading '#') to lowercase "#rrggbb".
bool normalize_hex_color(const std::string& in, std::string* out);
Vec3 surface_local_xz(const Surface& s, Vec3 world);
int pick_corner_hit(const Surface& s, Vec3 ray_origin, Vec3 ray_dir, Vec3 controller_pos);
// World centers of the near (out[0]) and far (out[1]) mid-span grab bars.
void surface_bar_centers(const Surface& s, Vec3 out[2]);
// Drawn grab-bar length for this surface (shrinks on narrow surfaces).
float surface_bar_length(const Surface& s);
// Handle under the controller ray or close to the controller: 0..3 corner bracket,
// 4/5 grab bar, -1 none. Corners win ties.
int pick_outline_handle(const Surface& s, Vec3 ray_origin, Vec3 ray_dir, Vec3 controller_pos);
Surface resize_surface_corner(const Surface& s, int corner, Vec3 world_point);
Json surface_json(const Surface& s);
bool parse_surface(const Json& j, Surface* out);

std::string default_config_dir();
std::string surfaces_json_path();

class SurfaceRegistry {
 public:
  bool load(const std::string& path, std::string* error = nullptr);
  bool save(const std::string& path, std::string* error = nullptr) const;
  bool load_default();
  bool save_default() const;

  const std::vector<Surface>& surfaces() const { return surfaces_; }
  Surface* find(const std::string& id);
  const Surface* find(const std::string& id) const;
  bool contains_controller(Vec3 p) const;
  Surface add(Surface s);
  // Newest wins. manual=true: remove every nearby surface (manual or passive), then add.
  // manual=false (passive resting): if a nearby persistent manual surface exists, skip;
  // otherwise remove nearby passive surfaces, then add.
  SurfaceOverrideResult add_overriding(Surface s, bool manual);
  std::vector<std::string> nearby_ids(const Surface& s) const;
  bool remove(const std::string& id);
  Json to_json() const;
  int passive_count() const;
  // Evict oldest passive surfaces until at most max_passive remain. Returns evicted ids.
  std::vector<std::string> cap_passive(int max_passive = kMaxPassiveSurfaces);
  // Drop all passive (session-only) surfaces. Returns removed ids.
  std::vector<std::string> clear_passive();

 private:
  std::string next_id();
  std::vector<Surface> surfaces_;
  int next_id_ = 1;
};

RestingSample sample_from_controller(const ControllerSample& c);

}  // namespace sf
