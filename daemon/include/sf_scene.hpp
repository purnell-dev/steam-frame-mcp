#pragma once

#include "scenegraph.hpp"
#include "sf_json.hpp"
#include "sf_physics.hpp"
#include "sf_spatial.hpp"
#include "sf_surface.hpp"
#include "sf_vr.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sf {

class Scene {
 public:
  explicit Scene(VrBackend* backend);

  Json ping() const;
  Json spatial_state();
  Json capture_headset_view(const Json& params);
  Json capture_vr_screenshot(const Json& params);
  Json cursor_state() const;
  Json cursor_glide(const Json& params);
  Json cursor_hide();
  Json cursor_bubble(const Json& params);
  Json cursor_set_label(const Json& params);
  Json draw_callout(const Json& params);
  Json scroll_callout(const Json& params);
  Json draw_3d_object(const Json& params);
  Json clear_drawings(const Json& params);
  Json stage_point(const Json& params);
  Json spawn_3d_model(const Json& params);
  Json update_3d_model(const Json& params);
  Json remove_3d_model(const Json& params);
  Json clear_3d_models(const Json& params);
  Json list_3d_models() const;
  Json trigger_haptic(const Json& params);
  Json show_toast(const Json& params);
  Json mark_surface(const Json& params);
  Json remove_surface(const Json& params);
  Json list_surfaces() const;
  Json set_resting_surface(const Json& params);
  Json show_surface_outline_for(const Json& params);
  Json set_surface_color(const Json& params);
  Json toggle_surfaces_hidden(const Json& params);
  Json apply_impulse(const Json& params);
  Json set_object_physics(const Json& params);
  Json set_frozen(const Json& params);
  Json list_frozen() const;

  void bind_scenegraph_mailbox(IVRMailbox* mailbox);
  void shutdown_scenegraph();
  SceneGraphManager& scenegraph() { return scenegraph_; }
  const SceneGraphManager& scenegraph() const { return scenegraph_; }

  void tick();
  void tick(float dt);

 private:
  struct Drawing {
    std::string id;
    std::string kind;  // callout or object
    std::string overlay_key;
    Vec3 position;
    float width_m = 0.45f;
    std::string title;
    std::string body;
    std::string badge;
    uint8_t accent_r = 56, accent_g = 189, accent_b = 248, accent_a = 255;
    int scroll_offset = 0;
    int max_scroll = 0;
    int canvas_w = 960;
    int canvas_h = 480;
    bool overflowing = false;
    bool frozen = false;
  };

  Vec3 current_cursor_pos() const;
  bool ensure_cursor(std::string* error);
  bool refresh_cursor_texture(std::string* error);
  void apply_cursor_pose(const PoseSample& hmd);
  void wake_cursor();
  void apply_cursor_idle(const std::chrono::steady_clock::time_point& now);
  void set_cursor_status(const std::string& status);
  std::chrono::steady_clock::time_point scene_clock() const;
  Json bubbles_json(const std::chrono::steady_clock::time_point& now) const;
  Json bubbles_result(bool ok, const std::string& error = {}) const;
  void push_bubble(std::string text, std::string kind, float ttl_s);
  // Status text is shown as a thought speech bubble, never in the name pill.
  void route_status_to_bubble(const std::string& status);
  void clear_bubbles();
  void hide_bubbles_overlay();
  bool ensure_bubbles(std::string* error);
  bool refresh_bubbles_texture(std::string* error);
  void apply_bubble_pose(float dt, const PoseSample& hmd);
  void tick_bubbles(float dt, const std::chrono::steady_clock::time_point& now,
                    const PoseSample& hmd);
  bool present_overlay(const std::string& key, const Mat34& transform, float alpha, bool visible);
  bool present_overlay_hmd_relative(const std::string& key, const Mat34& local, float alpha,
                                    bool visible);
  bool present_overlay_width(const std::string& key, float width_m);
  void forget_overlay_present(const std::string& key);
  bool overlay_is_shown(const std::string& key) const;
  StagingInput make_staging_input();
  Vec3 resolve_target(const Json& params, bool* staged, StagingResult* staging);
  Json vec_json(Vec3 v) const;
  Json uv_json(Vec2 uv) const;
  Json pose_json(const PoseSample& p) const;
  Json projection_json(const HmdProjection& p) const;
  Json chaperone_json(const ChaperoneBounds& b, bool fallback) const;
  Json controller_json(const ControllerSample& c) const;
  Json cursor_block_json(bool include_idle) const;
  Json hit_json(const OverlayHit& hit) const;
  Json drawing_json(const Drawing& d) const;
  std::string cursor_drag_hand() const;
  void freeze_model(Model3D* model, bool frozen);
  Json freeze_one_locked(const std::string& id, const std::string& kind, bool frozen);

  struct RayDragState {
    enum class Target { None, Cursor, Model };
    enum class Input { None, Trigger, Grip, Mouse };
    Target target = Target::None;
    Input input = Input::None;
    std::string hand;
    std::string model_id;
    float distance_m = 0.f;
    Vec3 last_pos{};
    Vec3 vel_smooth{};
    bool active() const { return target != Target::None; }
  };

  void tick_locked(float dt, const std::chrono::steady_clock::time_point& now);
  Json apply_callout_scroll(Drawing* d, int scroll_offset, std::string* error);
  Json callout_scroll_json(const Drawing& d, bool ok = true, const std::string& error = {}) const;
  OverlayQuad callout_overlay_quad(const Drawing& d, const PoseSample& hmd) const;
  bool refresh_callout_texture(Drawing* d, std::string* error);
  void tick_callout_scroll(float dt, const PoseSample& hmd,
                           const std::vector<ControllerSample>& controllers);
  void tick_resting(float dt, const PoseSample& hmd,
                    const std::vector<ControllerSample>& controllers);
  void poll_playspace_reset();
  void promote_surface(Surface* surface);
  void tick_outline(float dt, const std::vector<ControllerSample>& controllers);
  void tick_ray_drag(float dt, const PoseSample& hmd,
                     const std::vector<ControllerSample>& controllers);
  OverlayQuad cursor_overlay_quad(const PoseSample& hmd) const;
  OverlayQuad bubble_overlay_quad(const PoseSample& hmd) const;
  bool ray_hits_mcp_cursor(Vec3 origin, Vec3 direction, const PoseSample& hmd, float* t_hit) const;
  void tick_physics(float dt, const std::vector<ControllerSample>& controllers);
  void tick_anchored_models(float dt, const PoseSample& hmd,
                            const std::vector<ControllerSample>& controllers);
  PoseSample controller_pose(const std::vector<ControllerSample>& controllers,
                             const std::string& role) const;
  void sync_grip_gestures(const std::vector<ControllerSample>& controllers);
  void ensure_cursor_for_bubbles(const PoseSample& hmd);
  bool cursor_is_ray_held() const;
  bool hand_is_ray_dragging(const std::string& role) const;
  void poll_surface_input_mouse();
  bool hand_mouse_pressed(const ControllerSample& c,
                          const std::vector<ControllerSample>& controllers) const;
  bool hand_outline_pressed(const ControllerSample& c,
                            const std::vector<ControllerSample>& controllers) const;
  // Nearest thing along the controller tip ray among the outline (handles, bars,
  // fill), the cursor, and grabbable models. Shared by grab arbitration and the beam.
  enum class LaserHitKind { None, Outline, Cursor, Model, Direct };
  struct LaserHit {
    LaserHitKind kind = LaserHitKind::None;
    int outline = -1;
    Surface* surface = nullptr;
    std::string model_id;
    float t = 1e9f;
    Vec3 pos{};
  };
  LaserHit nearest_laser_hit(const ControllerSample& c, const PoseSample& hmd, bool want_cursor,
                             bool want_models, bool want_outline, bool direct_reach,
                             const std::vector<std::string>* taken_models,
                             bool taken_cursor);
  void begin_outline_drag(Surface* surface, const ControllerSample& c, int hit);
  void sync_surface_input_mask(const Surface& surface);
  void tick_laser_beam(const std::vector<ControllerSample>& controllers);
  bool grip_gesture_held(const std::string& role) const;
  bool hand_in_direct_physics_model_reach(const ControllerSample& c) const;
  bool ray_drag_input_held(const ControllerSample& c, RayDragState::Input input) const;
  ModelRayBounds model_ray_bounds(const Model3D& model) const;
  int ray_drag_slot(const std::string& role) const;
  GripGestureState* grip_state_for(const std::string& role);
  void begin_ray_drag(int slot, const ControllerSample& c, RayDragState::Target target,
                      const std::string& model_id, float distance_m, Vec3 pos,
                      RayDragState::Input input);
  void update_ray_drag(RayDragState* drag, const ControllerSample& c, float dt, bool* pose_changed);
  void release_ray_drag(RayDragState* drag, bool* pose_changed);
  void publish_dragged_models();
  void show_surface_outline(const Surface& surface, float fade_after_s, bool explicit_show = false);
  void hide_surface_outline();
  void upsert_outline_models(const Surface& surface, float opacity);
  void sync_surface_colors();
  void sync_surface_input_overlay(const Surface* surface);
  ControllerSample pick_hand(const std::string& role) const;
  void persist_surfaces();
  ChaperoneBounds cached_chaperone(bool* fallback, bool force = false);

  VrBackend* backend_;
  mutable std::mutex mu_;
  bool cursor_visible_ = false;
  Vec3 cursor_pos_{0.f, 1.4f, -1.f};
  Vec3 glide_from_{};
  Vec3 glide_to_{};
  bool gliding_ = false;
  std::chrono::steady_clock::time_point glide_start_{};
  float glide_duration_s_ = 0.45f;
  std::string cursor_status_;
  std::string rendered_status_{"\x1"};  // sentinel so the first bake always runs
  float cursor_marquee_s_ = 0.f;
  int rendered_marquee_px_ = -1;
  bool cursor_overlay_ready_ = false;
  float cursor_alpha_ = 1.f;
  float idle_timeout_s_ = kCursorIdleTimeoutS;
  float fade_duration_s_ = kCursorFadeDurationS;
  float status_hold_s_ = 0.8f;
  std::chrono::steady_clock::time_point last_activity_{};
  std::map<std::string, Drawing> drawings_;
  int next_id_ = 1;
  SceneGraphManager scenegraph_;
  SurfaceRegistry surfaces_;
  bool resting_detection_ = false;
  RestingHandState rest_left_;
  RestingHandState rest_right_;
  SurfaceVisualizer outline_;
  bool surfaces_hidden_ = false;
  bool surface_input_overlay_ready_ = false;
  bool surface_input_overlay_visible_ = false;
  int surface_input_tex_w_ = 0;
  int surface_input_tex_h_ = 0;
  float surface_input_width_m_ = 0.f;
  Vec3 surface_input_center_{};
  float surface_input_yaw_ = 0.f;
  bool surface_input_have_pose_ = false;
  bool surface_mouse_down_ = false;
  std::string surface_mouse_role_;
  bool surface_mouse_has_uv_ = false;
  float surface_mouse_u_ = 0.f;
  float surface_mouse_v_ = 0.f;
  std::vector<OverlayMaskRect> surface_input_mask_;
  bool surface_input_mask_valid_ = false;
  struct BeamCache {
    bool shown = false;
    Vec3 from_{};
    Vec3 to_{};
  };
  BeamCache beam_[2];
  std::chrono::steady_clock::time_point last_tick_{};
  bool have_last_tick_ = false;
  std::map<std::string, Vec3> prev_controller_pos_;
  ChaperoneBounds chaperone_cache_{};
  bool chaperone_cache_ok_ = false;
  bool chaperone_cache_fallback_ = false;
  std::chrono::steady_clock::time_point chaperone_refreshed_{};
  std::chrono::steady_clock::time_point last_physics_publish_{};
  bool have_physics_publish_ = false;

  struct CursorBubble {
    std::string id;
    std::string text;
    std::string kind;
    std::chrono::steady_clock::time_point created_at{};
    float ttl_s = 12.f;
  };
  std::vector<CursorBubble> bubbles_;
  Vec3 bubble_pos_{};
  bool bubble_pose_valid_ = false;
  bool bubbles_overlay_ready_ = false;
  bool bubbles_visible_ = false;
  bool bubbles_dirty_ = false;
  float bubble_alpha_ = 0.f;
  float bubble_width_m_ = 0.32f;
  bool cursor_ever_shown_ = false;
  RayDragState ray_drags_[2];
  GripGestureState grip_left_;
  GripGestureState grip_right_;

  struct OverlayPresentCache {
    Mat34 transform{};
    float alpha = -1.f;
    float width_m = -1.f;
    int visible = -1;
    bool have_transform = false;
    int tracked_relative = 0;  // 0 unknown, 1 device-relative, 2 absolute
  };
  std::map<std::string, OverlayPresentCache> overlay_present_;
};

}  // namespace sf
