#pragma once

#include "sf_math.hpp"

#include <cmath>
#include <string>
#include <vector>

namespace sf {

constexpr float kNeighborSpacingM = 0.45f;
constexpr float kMaxKeepoutRadiusM = 0.40f;

struct PanelPose {
  std::string key;
  Vec3 position;
  float width_m = 1.f;
};

struct ChaperoneBounds {
  float min_x = -1.f;
  float max_x = 1.f;
  float min_z = -1.f;
  float max_z = 1.f;
  float floor_y = 0.f;
  float play_width = 2.f;
  float play_depth = 2.f;
  bool valid = false;
  // Standing-space play-area quad from IVRChaperone::GetPlayAreaRect when live.
  Vec3 play_rect[4]{};
  bool has_play_rect = false;
};

struct StagingInput {
  Vec3 hmd_position;
  Mat34 hmd_pose;
  std::vector<PanelPose> panels;
  ChaperoneBounds chaperone;
  float preferred_distance_m = 1.0f;
  float height_offset_m = -0.12f;
  float clearance_m = 0.22f;
  float inset_m = 0.25f;
};

struct StagingResult {
  Vec3 point;
  bool avoided_panels = false;
  bool clamped = false;
  std::string reason;
};

// World-space hit of a controller laser on a visible overlay rectangle.
struct OverlayHit {
  bool hit = false;
  std::string overlay_key;
  std::string overlay_name;
  Vec3 point;
  Vec3 normal;
  Vec2 uv;
  float distance_m = 0.f;
};

struct OverlayQuad {
  std::string key;
  std::string name;
  bool visible = true;
  Mat34 pose;
  float width_m = 1.f;
  float height_m = 0.f;  // 0 means 16:9 from width_m
};

constexpr float kOpenAirAimDistanceM = 1.0f;
constexpr float kDefaultOverlayAspectW = 16.f;
constexpr float kDefaultOverlayAspectH = 9.f;

ChaperoneBounds chaperone_from_play_area(float width, float depth);
float panel_keepout_radius(const PanelPose& panel, float clearance_m);
bool point_overlaps_panel(Vec3 point, const PanelPose& panel, float clearance_m);
Vec3 clamp_to_chaperone(Vec3 point, const ChaperoneBounds& bounds, float inset_m, bool* clamped);
StagingResult compute_staging_point(const StagingInput& in);

bool is_cursor_overlay_key(const std::string& key);
bool is_cursor_family_overlay_key(const std::string& key);
bool is_helper_overlay_key(const std::string& key);
float overlay_height_m(float width_m, float height_m);
bool ray_hits_overlay(Vec3 origin, Vec3 direction, const OverlayQuad& overlay, OverlayHit* out);
// Plane/quad intersection. Unlike ray_hits_overlay this does not skip helper
// keys, so the MCP cursor pill and thought/reply bubble can be laser-grabbed.
bool ray_hits_overlay_quad(Vec3 origin, Vec3 direction, const OverlayQuad& overlay, OverlayHit* out);
OverlayHit closest_overlay_hit(Vec3 origin, Vec3 direction, const std::vector<OverlayQuad>& overlays);
// Trigger-laser grab of the MCP cursor: orb sphere, full cursor overlay quad
// (name/status pill), and optional attached thought/reply bubble overlay.
bool ray_hits_cursor_family(Vec3 origin, Vec3 direction, Vec3 cursor_pos, float cursor_width_m,
                            const OverlayQuad* cursor_quad, const OverlayQuad* bubble_quad,
                            float* t_hit);
Vec3 open_air_aim_point(Vec3 origin, Vec3 direction, float distance_m = kOpenAirAimDistanceM);

// Standing-space laser from a world pose (origin + local -Z). Used for both the
// raw controller pose and the OpenVR render-model "tip" component pose.
struct LaserRay {
  Vec3 origin;
  Vec3 direction{0.f, 0.f, -1.f};
  bool tip_calibrated = false;
};

// world_tip_pose = controller_world_pose * tracking_to_component_local (3x4 rigid).
Mat34 compose_world_tip_pose(const Mat34& controller_world_pose,
                             const Mat34& tracking_to_component_local);
LaserRay laser_ray_from_world_pose(const Mat34& world_pose, bool tip_calibrated = false);
LaserRay controller_laser_from_tip(const Mat34& controller_world_pose,
                                   const Mat34& tracking_to_component_local);

constexpr float kCursorIdleTimeoutS = 5.0f;
constexpr float kCursorFadeDurationS = 0.65f;
constexpr float kCursorOverlayWidthM = 0.16f;
// Extra grab slack around the visible cursor overlay so a SteamVR laser can
// pick it up without pixel-perfect aim. Applied to the orb sphere and the
// hit-test quad (visual overlay width is unchanged).
constexpr float kCursorGrabPadM = 0.08f;
// Trigger threshold shared with tabletop corner-handle drag.
constexpr float kRayGrabTrigger = 0.5f;
// Thumbstick Y while a trigger/grip ray-drag is held: push the grabbed
// cursor or model farther (+) or closer (-) along the laser.
constexpr float kRayDragStickDeadzone = 0.20f;
constexpr float kRayDragStickSpeedMps = 1.5f;
constexpr float kRayDragMinDistanceM = 0.05f;
constexpr float kRayDragMaxDistanceM = 8.0f;
float cursor_idle_alpha(float idle_s, float idle_timeout_s, float fade_duration_s);

// World-space collider center for a SceneGraph model (matches physics AABB).
inline Vec3 model_collider_center(Vec3 position, Vec3 half_extents, float bottom_offset_y) {
  return {position.x, position.y - bottom_offset_y + half_extents.y, position.z};
}

// Bounding sphere radius from overlay width plus grab pad (square cursor orb).
inline float cursor_overlay_hit_radius(float width_m) {
  const float r = width_m * 0.5f + kCursorGrabPadM;
  return r > 0.04f ? r : 0.04f;
}

inline float cursor_overlay_grab_width_m(float width_m = kCursorOverlayWidthM) {
  return width_m + 2.f * kCursorGrabPadM;
}

// Positive stick_y pushes the grab farther along the ray. Deadzone is applied
// before scaling so |stick_y|==1 still reaches full kRayDragStickSpeedMps.
inline float apply_ray_drag_stick(float distance_m, float stick_y, float dt) {
  if (dt <= 0.f || std::fabs(stick_y) <= kRayDragStickDeadzone) return distance_m;
  const float span = 1.f - kRayDragStickDeadzone;
  const float mag = span > 1e-4f ? (std::fabs(stick_y) - kRayDragStickDeadzone) / span : 0.f;
  const float sign = stick_y > 0.f ? 1.f : -1.f;
  return clampf(distance_m + sign * mag * kRayDragStickSpeedMps * dt, kRayDragMinDistanceM,
                kRayDragMaxDistanceM);
}

bool ray_hits_cursor_overlay(Vec3 origin, Vec3 direction, Vec3 cursor_pos, float width_m,
                             float* t_hit);

struct ModelRayBounds {
  std::string id;
  Vec3 position;
  Vec3 half_extents{0.1f, 0.1f, 0.1f};
  float bottom_offset_y = 0.1f;
  Quat rotation{};
};

bool ray_hits_model_bounds(Vec3 origin, Vec3 direction, const ModelRayBounds& model, float* t_hit);

}  // namespace sf
