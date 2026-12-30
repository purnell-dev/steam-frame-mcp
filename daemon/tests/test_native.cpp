#include <fstream>
#include <sstream>
#include "scenegraph.hpp"
#include "sf_json.hpp"
#include "sf_math.hpp"
#include "sf_physics.hpp"
#include "sf_png.hpp"
#include "sf_overlay_tex.hpp"
#include "sf_raster.hpp"
#include "sf_rpc.hpp"
#include "sf_scene.hpp"
#include "sf_type.hpp"
#include "sf_spatial.hpp"
#include "sf_surface.hpp"
#include "sf_type.hpp"
#include "sf_vr.hpp"
#include "sf_xcursor.hpp"

#include "ei_input.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

static int g_fails = 0;

#define CHECK(cond)                                                                          \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      ++g_fails;                                                                             \
    }                                                                                        \
  } while (0)

static void test_json() {
  std::string err;
  sf::Json j = sf::Json::parse("{\"a\":1,\"b\":[true,\"x\"],\"c\":null}", &err);
  CHECK(err.empty());
  CHECK(j.at("a").as_int() == 1);
  CHECK(j.at("b").items().size() == 2);
  CHECK(j.at("b").items()[0].as_bool() == true);
  CHECK(j.dump().find("\"a\":1") != std::string::npos);
}

static void test_spatial() {
  sf::StagingInput in;
  in.hmd_position = {0.f, 1.6f, 0.f};
  in.hmd_pose = sf::identity_at(in.hmd_position);
  in.chaperone = sf::chaperone_from_play_area(2.f, 2.f);
  sf::PanelPose panel;
  panel.key = "panel";
  panel.position = {0.f, 1.48f, -1.0f};
  panel.width_m = 1.2f;
  in.panels.push_back(panel);
  sf::StagingResult r = sf::compute_staging_point(in);
  CHECK(r.avoided_panels);
  CHECK(!sf::point_overlaps_panel(r.point, panel, in.clearance_m));
  CHECK(r.point.x >= in.chaperone.min_x + in.inset_m - 1e-4f);
  CHECK(r.point.x <= in.chaperone.max_x - in.inset_m + 1e-4f);

  // Clamp a point outside the play space.
  bool clamped = false;
  sf::Vec3 out = sf::clamp_to_chaperone({5.f, 1.5f, -5.f}, in.chaperone, 0.25f, &clamped);
  CHECK(clamped);
  CHECK(out.x <= 0.75f + 1e-4f);
  CHECK(out.z >= -0.75f - 1e-4f);

  in.chaperone = sf::chaperone_from_play_area(3.f, 3.f);
  sf::PanelPose dash;
  dash.key = "valve.steam.gamepadui.main";
  dash.position = {0.f, 1.48f, -1.0f};
  dash.width_m = 2.67f;
  in.panels = {dash};
  sf::StagingResult wide = sf::compute_staging_point(in);
  CHECK(wide.avoided_panels);
  CHECK(!sf::point_overlaps_panel(wide.point, dash, in.clearance_m));
  CHECK(std::fabs(wide.point.x - dash.position.x) < 0.70f);

  sf::PanelPose callout;
  callout.key = "steam.frame.mcp.callout-1";
  callout.position = wide.point;
  callout.width_m = 0.45f;
  in.panels = {dash, callout};
  sf::StagingResult second = sf::compute_staging_point(in);
  CHECK(!sf::point_overlaps_panel(second.point, callout, in.clearance_m));
  CHECK(!sf::point_overlaps_panel(second.point, dash, in.clearance_m));
  const float neighbor = sf::length(second.point - callout.position);
  CHECK(neighbor > 0.35f);
  CHECK(neighbor < 1.05f);

  in.panels.clear();
  sf::StagingResult first = sf::compute_staging_point(in);
  sf::PanelPose prior;
  prior.key = "steam.frame.mcp.callout-2";
  prior.position = first.point;
  prior.width_m = 0.45f;
  in.panels = {prior};
  sf::StagingResult next = sf::compute_staging_point(in);
  CHECK(std::fabs(sf::length(next.point - first.point) - sf::kNeighborSpacingM) < 0.08f);
}

static void test_controller_rays_and_overlay_hits() {
  // OpenVR controller forward is local -Z, same as the HMD.
  sf::Mat34 identity = sf::identity_at({0.f, 1.4f, -0.2f});
  sf::Vec3 forward = sf::controller_forward(identity);
  CHECK(std::fabs(forward.x) < 1e-5f);
  CHECK(std::fabs(forward.y) < 1e-5f);
  CHECK(forward.z < -0.9f);

  sf::Vec3 origin{0.3f, 1.5f, -0.2f};
  sf::Mat34 aimed = sf::controller_aim_pose(origin, {1.f, 0.f, 0.f});
  sf::Vec3 aimed_forward = sf::controller_forward(aimed);
  CHECK(aimed_forward.x > 0.9f);
  CHECK(std::fabs(aimed_forward.y) < 1e-4f);
  CHECK(std::fabs(aimed_forward.z) < 1e-4f);

  sf::OverlayQuad dashboard;
  dashboard.key = "valve.steam.gamepadui.main";
  dashboard.name = "Dashboard";
  dashboard.visible = true;
  dashboard.pose = sf::identity_at({0.f, 1.4f, -1.2f});
  dashboard.width_m = 1.4f;
  dashboard.height_m = 0.f;

  sf::OverlayHit hit;
  CHECK(sf::ray_hits_overlay({-0.1f, 1.4f, -0.2f}, {0.f, 0.f, -1.f}, dashboard, &hit));
  CHECK(hit.hit);
  CHECK(hit.overlay_key == "valve.steam.gamepadui.main");
  CHECK(std::fabs(hit.point.x + 0.1f) < 1e-4f);
  CHECK(std::fabs(hit.point.y - 1.4f) < 1e-4f);
  CHECK(std::fabs(hit.point.z + 1.2f) < 1e-4f);
  CHECK(std::fabs(hit.distance_m - 1.0f) < 1e-4f);
  CHECK(std::fabs(hit.uv.x - (0.5f + (-0.1f) / 1.4f)) < 1e-4f);
  CHECK(std::fabs(hit.uv.y - 0.5f) < 1e-4f);

  sf::OverlayHit miss;
  CHECK(!sf::ray_hits_overlay({0.3f, 1.5f, -0.2f}, {1.f, 0.f, 0.f}, dashboard, &miss));
  CHECK(!miss.hit);

  sf::OverlayQuad cursor;
  cursor.key = "steam.frame.mcp.cursor";
  cursor.visible = true;
  cursor.pose = sf::identity_at({-0.1f, 1.4f, -0.6f});
  cursor.width_m = 0.16f;
  cursor.height_m = 0.16f;
  CHECK(sf::is_cursor_overlay_key(cursor.key));
  CHECK(sf::is_cursor_family_overlay_key(cursor.key));
  CHECK(sf::is_cursor_family_overlay_key("steam.frame.mcp.cursor_bubbles"));
  CHECK(!sf::is_cursor_family_overlay_key("steam.frame.mcp.callout-1"));
  CHECK(sf::is_helper_overlay_key("steam.frame.mcp.cursor_bubbles"));
  CHECK(sf::is_helper_overlay_key("steam.frame.mcp.toast"));
  CHECK(!sf::ray_hits_overlay({-0.1f, 1.4f, -0.2f}, {0.f, 0.f, -1.f}, cursor, nullptr));
  CHECK(sf::ray_hits_overlay_quad({-0.1f, 1.4f, -0.2f}, {0.f, 0.f, -1.f}, cursor, nullptr));

  sf::OverlayQuad bubbles;
  bubbles.key = "steam.frame.mcp.cursor_bubbles";
  bubbles.visible = true;
  bubbles.pose = sf::identity_at({0.1f, 1.5f, -0.7f});
  bubbles.width_m = 0.32f;
  bubbles.height_m = 0.40f;
  CHECK(!sf::ray_hits_overlay({0.1f, 1.5f, -0.2f}, {0.f, 0.f, -1.f}, bubbles, nullptr));
  CHECK(sf::ray_hits_overlay_quad({0.1f, 1.5f, -0.2f}, {0.f, 0.f, -1.f}, bubbles, nullptr));

  CHECK(std::fabs(sf::cursor_overlay_hit_radius(sf::kCursorOverlayWidthM) -
                  (sf::kCursorOverlayWidthM * 0.5f + sf::kCursorGrabPadM)) < 1e-5f);
  CHECK(std::fabs(sf::cursor_overlay_grab_width_m() -
                  (sf::kCursorOverlayWidthM + 2.f * sf::kCursorGrabPadM)) < 1e-5f);
  CHECK(std::fabs(sf::apply_ray_drag_stick(1.f, 0.1f, 0.1f) - 1.f) < 1e-5f);
  const float pushed = sf::apply_ray_drag_stick(1.f, 1.f, 0.2f);
  CHECK(pushed > 1.2f && pushed < 1.4f);
  const float pulled = sf::apply_ray_drag_stick(1.f, -1.f, 0.2f);
  CHECK(pulled > 0.6f && pulled < 0.8f);
  CHECK(std::fabs(sf::apply_ray_drag_stick(sf::kRayDragMinDistanceM, -1.f, 1.f) -
                  sf::kRayDragMinDistanceM) < 1e-5f);

  // Grab pad around the orb sphere makes the name/status pill corner effortless.
  sf::OverlayQuad pill = cursor;
  pill.pose = sf::identity_at({0.f, 1.4f, -1.f});
  const sf::Vec3 corner_aim{-0.078f, 1.322f, 0.f};
  CHECK(sf::ray_hits_cursor_overlay(corner_aim, {0.f, 0.f, -1.f}, {0.f, 1.4f, -1.f},
                                    sf::kCursorOverlayWidthM, nullptr));
  CHECK(sf::ray_hits_overlay_quad(corner_aim, {0.f, 0.f, -1.f}, pill, nullptr));
  float t_family = -1.f;
  CHECK(sf::ray_hits_cursor_family(corner_aim, {0.f, 0.f, -1.f}, {0.f, 1.4f, -1.f},
                                   sf::kCursorOverlayWidthM, &pill, nullptr, &t_family));
  CHECK(t_family > 0.7f && t_family < 1.1f);
  const sf::Vec3 far_aim{0.32f, 1.4f, 0.f};
  CHECK(!sf::ray_hits_cursor_overlay(far_aim, {0.f, 0.f, -1.f}, {0.f, 1.4f, -1.f},
                                     sf::kCursorOverlayWidthM, nullptr));

  // Thought bubble is offset from the orb; grabbing it still counts as a cursor hit.
  sf::OverlayQuad bubble_grab = bubbles;
  bubble_grab.pose = sf::identity_at({0.28f, 1.55f, -1.f});
  const sf::Vec3 bubble_aim{0.28f, 1.55f, 0.f};
  CHECK(!sf::ray_hits_cursor_overlay(bubble_aim, {0.f, 0.f, -1.f}, {0.f, 1.4f, -1.f},
                                     sf::kCursorOverlayWidthM, nullptr));
  CHECK(sf::ray_hits_cursor_family(bubble_aim, {0.f, 0.f, -1.f}, {0.f, 1.4f, -1.f},
                                   sf::kCursorOverlayWidthM, &pill, &bubble_grab, &t_family));
  CHECK(t_family > 0.9f && t_family < 1.1f);

  sf::OverlayQuad toast_overlay;
  toast_overlay.key = "steam.frame.mcp.toast";
  toast_overlay.visible = true;
  toast_overlay.pose = sf::identity_at({0.f, 1.4f, -0.8f});
  toast_overlay.width_m = 0.01f;
  CHECK(!sf::ray_hits_overlay({0.f, 1.4f, -0.2f}, {0.f, 0.f, -1.f}, toast_overlay, nullptr));

  std::vector<sf::OverlayQuad> overlays{dashboard, cursor};
  sf::OverlayHit closest =
      sf::closest_overlay_hit({-0.1f, 1.4f, -0.2f}, {0.f, 0.f, -1.f}, overlays);
  CHECK(closest.hit);
  CHECK(closest.overlay_key == "valve.steam.gamepadui.main");

  sf::OverlayHit empty =
      sf::closest_overlay_hit({0.3f, 1.5f, -0.2f}, {1.f, 0.f, 0.f}, overlays);
  CHECK(!empty.hit);

  sf::Vec3 air = sf::open_air_aim_point({0.3f, 1.5f, -0.2f}, {1.f, 0.f, 0.f});
  CHECK(std::fabs(air.x - 1.3f) < 1e-4f);

  CHECK(std::fabs(sf::cursor_idle_alpha(0.5f, 5.f, 0.65f) - 1.f) < 1e-5f);
  CHECK(std::fabs(sf::cursor_idle_alpha(5.f, 5.f, 0.65f) - 1.f) < 1e-5f);
  CHECK(sf::cursor_idle_alpha(5.65f, 5.f, 0.65f) < 0.05f);
  CHECK(sf::cursor_idle_alpha(1.f, 0.f, 0.f) < 0.01f);

  sf::Mat34 ident = sf::identity_at({0.1f, 1.4f, -0.8f});
  CHECK(sf::mat_nearly_equal(ident, ident));
  sf::Mat34 moved = ident;
  moved.m[0][3] += 0.01f;
  CHECK(!sf::mat_nearly_equal(ident, moved));

  float t_aabb = -1.f;
  CHECK(sf::ray_hits_aabb({-1.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, 0.f},
                          {0.1f, 0.1f, 0.1f}, &t_aabb));
  CHECK(std::fabs(t_aabb - 0.9f) < 1e-4f);
  CHECK(!sf::ray_hits_aabb({-1.f, 1.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, 0.f},
                           {0.1f, 0.1f, 0.1f}, nullptr));
  float t_inside = -1.f;
  CHECK(sf::ray_hits_aabb({0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, 0.f},
                          {0.2f, 0.2f, 0.2f}, &t_inside));
  CHECK(std::fabs(t_inside) < 1e-4f);

  sf::Quat yaw90 = sf::quat_from_euler_deg(0.f, 90.f, 0.f);
  float t_obb = -1.f;
  CHECK(sf::ray_hits_obb({0.f, 0.f, -1.f}, {0.f, 0.f, 1.f}, {0.f, 0.f, 0.f},
                         {0.4f, 0.1f, 0.05f}, yaw90, &t_obb));
  CHECK(t_obb > 0.5f);

  float t_cursor = -1.f;
  CHECK(sf::ray_hits_cursor_overlay({0.f, 1.4f, 0.f}, {0.f, 0.f, -1.f}, {0.f, 1.4f, -1.f},
                                    sf::kCursorOverlayWidthM, &t_cursor));
  CHECK(t_cursor > 0.8f && t_cursor < 1.0f);

  sf::ModelRayBounds cube;
  cube.id = "cube";
  cube.position = {0.f, 1.4f, -1.f};
  cube.half_extents = {0.1f, 0.1f, 0.1f};
  cube.bottom_offset_y = 0.1f;
  float t_model = -1.f;
  CHECK(sf::ray_hits_model_bounds({0.f, 1.4f, 0.f}, {0.f, 0.f, -1.f}, cube, &t_model));
  CHECK(t_model > 0.7f && t_model < 1.1f);
  CHECK(!sf::ray_hits_model_bounds({0.f, 1.4f, 0.f}, {1.f, 0.f, 0.f}, cube, nullptr));
}

static void test_tip_component_laser_composition() {
  // Steam Frame controller render-model "tip" (SteamVR 2.19.7, hardware-verified):
  // component_local.origin and rotate_xyz: [-40, 0, 0] (-40 deg pitch about X).
  const sf::Vec3 tip_origin{0.012694f, -0.02522f, 0.020687f};
  const float pitch_deg = -40.f;
  const sf::Mat34 tip_local = sf::mat_from_origin_rotate_xyz(tip_origin, pitch_deg, 0.f, 0.f);

  const sf::Vec3 controller_pos{0.f, 1.4f, -0.2f};
  const sf::Mat34 controller = sf::identity_at(controller_pos);
  const sf::Mat34 world_tip = sf::compose_world_tip_pose(controller, tip_local);
  const sf::LaserRay ray = sf::controller_laser_from_tip(controller, tip_local);

  CHECK(ray.tip_calibrated);
  CHECK(std::fabs(ray.origin.x - (controller_pos.x + tip_origin.x)) < 1e-6f);
  CHECK(std::fabs(ray.origin.y - (controller_pos.y + tip_origin.y)) < 1e-6f);
  CHECK(std::fabs(ray.origin.z - (controller_pos.z + tip_origin.z)) < 1e-6f);
  CHECK(std::fabs(ray.origin.x - sf::mat_translation(world_tip).x) < 1e-6f);
  CHECK(std::fabs(ray.origin.y - sf::mat_translation(world_tip).y) < 1e-6f);
  CHECK(std::fabs(ray.origin.z - sf::mat_translation(world_tip).z) < 1e-6f);

  // Rx(-40) * local -Z = (0, sin(-40), -cos(-40)): 40 deg pitched down from raw -Z.
  const float rad = pitch_deg * 0.017453292519943295f;
  const float c = std::cos(rad);
  const float s = std::sin(rad);
  CHECK(std::fabs(ray.direction.x) < 1e-5f);
  CHECK(std::fabs(ray.direction.y - s) < 1e-5f);
  CHECK(std::fabs(ray.direction.z - (-c)) < 1e-5f);
  const float pitch_from_forward =
      std::atan2(-ray.direction.y, -ray.direction.z) * (180.f / 3.14159265f);
  CHECK(std::fabs(pitch_from_forward - 40.f) < 1e-3f);

  const sf::LaserRay raw = sf::laser_ray_from_world_pose(controller, false);
  CHECK(!raw.tip_calibrated);
  CHECK(std::fabs(raw.origin.x - controller_pos.x) < 1e-6f);
  CHECK(std::fabs(raw.origin.y - controller_pos.y) < 1e-6f);
  CHECK(std::fabs(raw.origin.z - controller_pos.z) < 1e-6f);
  CHECK(std::fabs(raw.direction.x) < 1e-5f);
  CHECK(std::fabs(raw.direction.y) < 1e-5f);
  CHECK(raw.direction.z < -0.9f);
}

static void test_overlay_facing_and_flags() {
  const sf::Vec3 hmd{0.f, 1.6f, 0.f};
  const sf::Vec3 overlay{0.f, 1.48f, -1.0f};
  sf::Mat34 m = sf::billboard_facing_hmd(overlay, hmd);
  CHECK(sf::overlay_front_faces_hmd(m, hmd));
  CHECK(sf::overlay_basis_is_right_handed(m));
  CHECK(sf::dot(sf::cross(sf::mat_axis_x(m), sf::mat_axis_y(m)), sf::mat_axis_z(m)) > 0.9f);
  CHECK(sf::dot(sf::mat_axis_z(m), hmd - overlay) > 0.f);
  CHECK(sf::dot(sf::mat_axis_x(m), sf::hmd_right(sf::identity_at(hmd))) > 0.f);

  sf::Mat34 identity = sf::identity_at(hmd);
  sf::Vec3 forward = sf::hmd_forward(identity);
  CHECK(std::fabs(forward.x) < 1e-5f);
  CHECK(std::fabs(forward.y) < 1e-5f);
  CHECK(forward.z < -0.9f);

  sf::Mat34 yawed = identity;
  // 90 deg yaw: local +Z maps to world +X, so HMD forward (-Z) is world -X.
  yawed.m[0][0] = 0.f;
  yawed.m[2][0] = -1.f;
  yawed.m[0][2] = 1.f;
  yawed.m[2][2] = 0.f;
  sf::Vec3 yaw_forward = sf::hmd_forward(yawed);
  CHECK(yaw_forward.x < -0.9f);

  const sf::Vec3 side_overlay = hmd + yaw_forward * 1.0f;
  sf::Mat34 side = sf::billboard_facing_hmd(side_overlay, hmd);
  CHECK(sf::overlay_front_faces_hmd(side, hmd));
  CHECK(sf::overlay_basis_is_right_handed(side));
  CHECK(sf::dot(sf::mat_axis_z(side), hmd - side_overlay) > 0.f);
  CHECK(sf::dot(sf::mat_axis_x(side), sf::hmd_right(yawed)) > 0.f);

  sf::OverlayPresentConfig callout = sf::mcp_overlay_present_config(false);
  CHECK(callout.flags & sf::kOverlayFlagVisibleInDashboard);
  CHECK(callout.flags & sf::kOverlayFlagHideLaserIntersection);
  CHECK(callout.flags & sf::kOverlayFlagSortWithNonSceneOverlays);
  CHECK((callout.flags & sf::kOverlayFlagNoBackside) == 0);
  CHECK(callout.sort_order == sf::kMcpOverlaySortOrder);
  sf::OverlayPresentConfig cursor = sf::mcp_overlay_present_config(true);
  CHECK(cursor.flags & sf::kOverlayFlagVisibleInDashboard);
  CHECK(cursor.flags & sf::kOverlayFlagSortWithNonSceneOverlays);
  CHECK(cursor.steam_frame_flags & sf::kSteamFrameOverlayNoDepthTest);
  CHECK(cursor.steam_frame_flags & sf::kSteamFrameOverlayNoDepthWrite);
  CHECK(cursor.sort_order == sf::kMcpCursorSortOrder);
  CHECK(cursor.sort_order > callout.sort_order);
  CHECK(sf::mcp_overlay_present_config_for_key("steam.frame.mcp.cursor").sort_order ==
        sf::kMcpCursorSortOrder);
  CHECK(sf::mcp_overlay_present_config_for_key("steam.frame.mcp.cursor_bubbles").sort_order ==
        sf::kMcpCursorSortOrder);
  CHECK(sf::mcp_overlay_present_config_for_key("steam.frame.mcp.callout-1").sort_order ==
        sf::kMcpOverlaySortOrder);
}

static void test_vrchap() {
  const char* text = R"({
    "jsonid": "chaperone_info",
    "universes": [{
      "collision_bounds": [
        [[-1.2, 0, -1.0], [-1.2, 2, -1.0], [-1.2, 2, 1.0], [-1.2, 0, 1.0]],
        [[1.2, 0, -1.0], [1.2, 2, -1.0], [1.2, 2, 1.0], [1.2, 0, 1.0]]
      ],
      "play_area": [2.4, 2.0],
      "standing": {"translation": [0,0,0], "yaw": 0}
    }],
    "version": 5
  })";
  sf::ChaperoneBounds b;
  std::string err;
  CHECK(sf::parse_vrchap(text, &b, &err));
  CHECK(b.valid);
  CHECK(std::fabs(b.min_x + 1.2f) < 1e-4f);
  CHECK(std::fabs(b.max_x - 1.2f) < 1e-4f);
  CHECK(sf::chaperone_looks_like_standby_stub(1.0f, 1.0f));
  CHECK(!sf::chaperone_looks_like_standby_stub(2.4f, 2.0f));

  const char* mixed = R"({
    "jsonid": "chaperone_info",
    "universes": [
      {
        "collision_bounds": [
          [[-0.5, 0, -0.5], [-0.5, 2, -0.5], [-0.5, 2, 0.5], [-0.5, 0, 0.5]]
        ],
        "play_area": [1.0, 1.0],
        "universeID": "standby"
      },
      {
        "collision_bounds": [
          [[-0.72, 0, -0.84], [-0.72, 2, -0.84], [-0.72, 2, 0.84], [-0.72, 0, 0.84]],
          [[0.72, 0, -0.84], [0.72, 2, -0.84], [0.72, 2, 0.84], [0.72, 0, 0.84]],
          [[-0.72, 0, 0.84], [-0.72, 2, 0.84], [0.72, 2, 0.84], [0.72, 0, 0.84]],
          [[-0.72, 0, -0.84], [-0.72, 2, -0.84], [0.72, 2, -0.84], [0.72, 0, -0.84]]
        ],
        "play_area": [1.44, 1.68],
        "universeID": "room"
      }
    ],
    "version": 5
  })";
  sf::ChaperoneBounds room;
  CHECK(sf::parse_vrchap(mixed, &room, &err));
  CHECK(room.valid);
  CHECK(std::fabs(room.play_width - 1.44f) < 1e-4f);
  CHECK(std::fabs(room.play_depth - 1.68f) < 1e-4f);
  CHECK(std::fabs(room.min_x + 0.72f) < 1e-4f);
  CHECK(std::fabs(room.max_x - 0.72f) < 1e-4f);
  CHECK(!sf::chaperone_looks_like_standby_stub(room.play_width, room.play_depth));
}

static void append_u32(std::vector<uint8_t>& out, uint32_t value) {
  out.push_back(static_cast<uint8_t>(value & 0xff));
  out.push_back(static_cast<uint8_t>((value >> 8) & 0xff));
  out.push_back(static_cast<uint8_t>((value >> 16) & 0xff));
  out.push_back(static_cast<uint8_t>((value >> 24) & 0xff));
}

static std::vector<uint8_t> make_synthetic_xcursor() {
  // 2x2 image, largest of two TOC entries. Pixels are premultiplied BGRA.
  const uint32_t ntoc = 2;
  const uint32_t header = 16;
  const uint32_t toc_bytes = ntoc * 12;
  const uint32_t small_pos = header + toc_bytes;
  const uint32_t large_pos = small_pos + 36 + 4;
  std::vector<uint8_t> file;
  file.insert(file.end(), {'X', 'c', 'u', 'r'});
  append_u32(file, header);
  append_u32(file, 0x10000);
  append_u32(file, ntoc);
  append_u32(file, sf::kXcursorImageType);
  append_u32(file, 16);
  append_u32(file, small_pos);
  append_u32(file, sf::kXcursorImageType);
  append_u32(file, 32);
  append_u32(file, large_pos);

  auto write_image = [&](uint32_t nominal, uint32_t width, uint32_t height,
                         const std::vector<uint8_t>& bgra) {
    append_u32(file, 36);
    append_u32(file, sf::kXcursorImageType);
    append_u32(file, nominal);
    append_u32(file, 1);
    append_u32(file, width);
    append_u32(file, height);
    append_u32(file, 0);
    append_u32(file, 0);
    append_u32(file, 0);
    file.insert(file.end(), bgra.begin(), bgra.end());
  };
  write_image(16, 1, 1, {0, 0, 255, 255});  // opaque red
  // 2x2: opaque red, premultiplied 50% green, transparent, opaque white
  write_image(32, 2, 2, {
                            0, 0, 255, 255,
                            0, 128, 0, 128,
                            0, 0, 0, 0,
                            255, 255, 255, 255,
                        });
  return file;
}

static void test_xcursor_parser() {
  const auto bytes = make_synthetic_xcursor();
  sf::XcursorImage image;
  std::string err;
  CHECK(sf::parse_xcursor(bytes.data(), bytes.size(), &image, &err));
  CHECK(image.texture.width == 2);
  CHECK(image.texture.height == 2);
  CHECK(image.nominal_size == 32);
  CHECK(image.texture.rgba[0] == 255);
  CHECK(image.texture.rgba[1] == 0);
  CHECK(image.texture.rgba[2] == 0);
  CHECK(image.texture.rgba[3] == 255);
  CHECK(image.texture.rgba[4] == 0);
  CHECK(image.texture.rgba[5] >= 250);
  CHECK(image.texture.rgba[6] == 0);
  CHECK(image.texture.rgba[7] == 128);
  CHECK(image.texture.rgba[12] == 255);
  CHECK(image.texture.rgba[15] == 255);
}

static void test_raster() {
  test_xcursor_parser();
  unsetenv("SF_CURSOR_LABEL");
  auto cursor = sf::render_cursor_orb(320);
  CHECK(cursor.width == 320);
  CHECK(cursor.rgba.size() == 320u * 320u * 4u);
  bool any = false;
  bool label_bright = false;
  for (int y = 0; y < cursor.height; ++y) {
    for (int x = 0; x < cursor.width; ++x) {
      const size_t i = static_cast<size_t>((y * cursor.width + x) * 4);
      if (cursor.rgba[i + 3] > 0) any = true;
      if (y > cursor.height * 3 / 4 && cursor.rgba[i] > 240 && cursor.rgba[i + 1] > 240 &&
          cursor.rgba[i + 2] > 240 && cursor.rgba[i + 3] > 200) {
        label_bright = true;
      }
    }
  }
  CHECK(any);
  CHECK(label_bright);
  CHECK(sf::cursor_label() == "MCP");
  CHECK(sf::format_cursor_label("") == "MCP");
  // Name pill never appends status text.
  CHECK(sf::format_cursor_label("drawing") == "MCP");
  CHECK(sf::sanitize_cursor_status(" launching!! ") == "launching");
  auto labeled = sf::render_cursor_orb(320, "clicking");
  CHECK(labeled.width == 320);
  CHECK(labeled.rgba.size() == 320u * 320u * 4u);
  auto callout = sf::render_callout("Title", "Body text for the card", "AI", {56, 189, 248, 255});
  CHECK(callout.width == 960);
  CHECK(callout.height >= sf::kCalloutMinH);
  CHECK(callout.height <= sf::kCalloutMaxH);
  bool saw_bright = false;
  bool saw_white_text = false;
  for (size_t i = 0; i + 3 < callout.rgba.size(); i += 4) {
    if (callout.rgba[i + 3] >= 230 && callout.rgba[i] >= 50) saw_bright = true;
    if (callout.rgba[i] >= 230 && callout.rgba[i + 1] >= 230 && callout.rgba[i + 2] >= 230 &&
        callout.rgba[i + 3] >= 200) {
      saw_white_text = true;
    }
  }
  CHECK(saw_bright);
  CHECK(saw_white_text);
  // Bitmap 'F' is not mirrored: the top bar extends to the right of the stem.
  sf::Canvas glyph(32, 16);
  glyph.clear({0, 0, 0, 0});
  glyph.draw_text(2, 2, "F", {255, 255, 255, 255}, 1);
  auto glyph_tex = glyph.texture();
  auto px = [&](int x, int y) { return glyph_tex.rgba[(y * 32 + x) * 4 + 3]; };
  CHECK(px(2, 2) > 0);
  CHECK(px(6, 2) > 0);
  CHECK(px(2, 8) > 0);
  CHECK(px(6, 8) == 0);
  auto cube = sf::render_primitive("cube", {255, 180, 64, 255});
  CHECK(cube.rgba.size() == 384u * 384u * 4u);

  auto wrapped = sf::wrap_bubble_text(
      "one two three four five six seven eight nine ten eleven twelve "
      "thirteen fourteen fifteen sixteen seventeen eighteen",
      36, 4);
  CHECK(wrapped.size() <= 4u);
  CHECK(!wrapped.empty());
  auto long_word = sf::wrap_bubble_text(std::string(160, 'A'), 36, 4);
  CHECK(long_word.size() == 4u);
  CHECK(long_word.back().size() >= 3u);
  CHECK(long_word.back().substr(long_word.back().size() - 3) == "...");

  CHECK(std::fabs(sf::bubble_default_ttl_s("thought") - 5.f) < 1e-5f);
  CHECK(std::fabs(sf::bubble_default_ttl_s("reply") - 12.f) < 1e-5f);
  CHECK(std::fabs(sf::bubble_default_ttl_s("typing") - 15.f) < 1e-5f);
  CHECK(std::fabs(sf::bubble_fade_alpha(2.f) - 1.f) < 1e-5f);
  CHECK(std::fabs(sf::bubble_fade_alpha(0.4f) - 0.5f) < 1e-5f);
  CHECK(sf::bubble_fade_alpha(0.f) < 1e-5f);
  CHECK(std::fabs(sf::bubble_overlay_width_m(0.5f) - 0.55f) < 1e-5f);
  CHECK(std::fabs(sf::bubble_overlay_width_m(1.5f) - 0.90f) < 1e-5f);
  CHECK(std::fabs(sf::bubble_overlay_width_m(4.f) - 1.375f) < 1e-5f);

  std::vector<sf::BubbleDrawItem> items;
  sf::BubbleDrawItem thought;
  thought.text = "checking the desk";
  thought.kind = "thought";
  thought.newest = false;
  thought.dim = 0.7f;
  items.push_back(thought);
  sf::BubbleDrawItem reply;
  reply.text = "Ready when you are";
  reply.kind = "reply";
  reply.newest = true;
  reply.dim = 1.f;
  items.push_back(reply);
  auto bubbles = sf::render_cursor_bubbles(items);
  CHECK(bubbles.width == 1280);
  CHECK(bubbles.height == 640);
  CHECK(bubbles.rgba.size() == 1280u * 640u * 4u);
  bool bubble_px = false;
  for (size_t i = 0; i + 3 < bubbles.rgba.size(); i += 4) {
    if (bubbles.rgba[i + 3] > 80) {
      bubble_px = true;
      break;
    }
  }
  CHECK(bubble_px);
}

static void test_mock_scene() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json ping = scene.ping();
  CHECK(ping.at("ok").as_bool());
  CHECK(ping.at("backend").as_string() == "mock");

  sf::Json state = scene.spatial_state();
  CHECK(state.at("overlays").items().size() >= 3);
  const sf::Json& proj = state.at("hmd").at("projection");
  CHECK(std::fabs(proj.at("left_eye").at("left").as_number() + 1.670) < 1e-3);
  CHECK(std::fabs(proj.at("left_eye").at("right").as_number() - 1.206) < 1e-3);
  CHECK(std::fabs(proj.at("left_eye").at("top").as_number() + 1.722) < 1e-3);
  CHECK(std::fabs(proj.at("left_eye").at("bottom").as_number() - 1.175) < 1e-3);
  CHECK(std::fabs(proj.at("left_eye").at("eye_to_head_x").as_number() + 0.03478) < 1e-5);
  CHECK(std::fabs(proj.at("right_eye").at("eye_to_head_x").as_number() - 0.03478) < 1e-5);
  CHECK(std::fabs(proj.at("right_eye").at("left").as_number() + 1.206) < 1e-3);
  CHECK(std::fabs(proj.at("screenshot_fov_h_deg").as_number() - 85.0) < 1e-3);
  CHECK(std::fabs(proj.at("screenshot_fov_v_deg").as_number() - 85.0) < 1e-3);
  CHECK(state.at("dashboard_visible").as_bool() == false);
  const sf::Json& left = state.at("controllers").at("left");
  const sf::Json& right = state.at("controllers").at("right");
  CHECK(left.at("connected").as_bool());
  CHECK(left.at("valid").as_bool());
  CHECK(left.at("tracking_result").as_int() == sf::kTrackingResultRunningOk);
  CHECK(left.at("tracking_result_name").as_string() == "Running_OK");
  CHECK(right.at("tracking_result").as_int() == sf::kTrackingResultRunningOk);
  CHECK(right.at("tracking_result_name").as_string() == "Running_OK");
  CHECK(left.at("direction").at("z").as_number() < -0.9);
  CHECK(left.at("tip_calibrated").as_bool() == false);
  CHECK(left.at("hit").is_object());
  CHECK(left.at("hit").at("overlay_key").as_string() == "valve.steam.gamepadui.main");
  CHECK(std::fabs(left.at("hit").at("distance_m").as_number() - 1.0) < 1e-3);
  CHECK(left.at("hit").at("uv").at("u").is_number());
  CHECK(left.at("buttons").at("trigger").as_bool());
  CHECK(left.at("buttons").at("grip").as_bool() == false);
  CHECK(left.at("buttons").at("grip_touched").as_bool() == false);
  CHECK(std::fabs(left.at("buttons").at("grip_value").as_number()) < 1e-6);
  CHECK(left.at("aim_point").is_object());
  CHECK(right.at("connected").as_bool());
  CHECK(right.at("valid").as_bool());
  CHECK(right.at("hit").is_null());
  CHECK(right.at("direction").at("x").as_number() > 0.9);
  CHECK(std::fabs(right.at("aim_point").at("x").as_number() - 1.3) < 1e-3);
  bool saw_dashboard = false;
  for (const auto& o : state.at("overlays").items()) {
    CHECK(o.at("pose_source").as_string() == "GetTransformForOverlayCoordinates");
    if (o.at("key").as_string() == "valve.steam.gamepadui.main") {
      saw_dashboard = true;
      CHECK(o.at("transform_type").as_string() == "DashboardTab");
      CHECK(o.at("pose").at("valid").as_bool());
    }
  }
  CHECK(saw_dashboard);

  sf::Json glide_params = sf::Json::object();
  glide_params.set("auto_stage", sf::Json(true));
  glide_params.set("status", sf::Json("launching"));
  sf::Json glide = scene.cursor_glide(glide_params);
  CHECK(glide.at("ok").as_bool());
  CHECK(glide.at("staged").as_bool());
  CHECK(glide.at("status").as_string() == "launching");
  CHECK(glide.at("label").as_string() == "MCP");
  CHECK(std::fabs(glide.at("alpha").as_number() - 1.0) < 1e-5);

  sf::Json fade_params = sf::Json::object();
  fade_params.set("x", sf::Json(0.2));
  fade_params.set("y", sf::Json(1.4));
  fade_params.set("z", sf::Json(-0.8));
  fade_params.set("duration_s", sf::Json(0.0));
  fade_params.set("idle_timeout_s", sf::Json(0.0));
  fade_params.set("fade_duration_s", sf::Json(0.0));
  fade_params.set("status", sf::Json("clicking"));
  sf::Json faded_glide = scene.cursor_glide(fade_params);
  CHECK(faded_glide.at("ok").as_bool());
  CHECK(faded_glide.at("label").as_string() == "MCP");
  scene.tick();
  sf::Json after_idle = scene.spatial_state();
  // Status text is routed to a speech bubble, and active bubbles keep the cursor
  // awake, so the cursor stays visible while that bubble is showing.
  CHECK(after_idle.at("cursor").at("visible").as_bool() == true);
  CHECK(after_idle.at("cursor_bubbles").at("count").as_int() >= 1);

  sf::Json call = sf::Json::object();
  call.set("title", sf::Json("Hello"));
  call.set("body", sf::Json("Spatial callout"));
  call.set("badge", sf::Json("AI"));
  call.set("cursor_first", sf::Json(true));
  sf::Json drawn = scene.draw_callout(call);
  CHECK(drawn.at("ok").as_bool());
  CHECK(drawn.at("cursor_first").as_bool());
  sf::Json after = scene.spatial_state();
  bool saw_callout_flags = false;
  bool saw_cursor_depth = false;
  for (const auto& o : after.at("overlays").items()) {
    const std::string key = o.at("key").as_string();
    if (key.rfind("steam.frame.mcp.callout-", 0) == 0) {
      saw_callout_flags = true;
      CHECK(o.at("flags").as_int() & sf::kOverlayFlagVisibleInDashboard);
      CHECK(o.at("flags").as_int() & sf::kOverlayFlagSortWithNonSceneOverlays);
      CHECK((o.at("flags").as_int() & sf::kOverlayFlagNoBackside) == 0);
      CHECK(o.at("sort_order").as_int() == static_cast<int>(sf::kMcpOverlaySortOrder));
      const auto& pose = o.at("pose");
      CHECK(pose.at("matrix").is_array());
    }
    if (key == "steam.frame.mcp.cursor") {
      saw_cursor_depth = true;
      CHECK(o.at("flags").as_int() & sf::kOverlayFlagVisibleInDashboard);
      CHECK(o.at("flags").as_int() & sf::kOverlayFlagSortWithNonSceneOverlays);
      CHECK(o.at("sort_order").as_int() == static_cast<int>(sf::kMcpCursorSortOrder));
      CHECK(o.at("steam_frame_flags").as_number() >=
            static_cast<double>(sf::kSteamFrameOverlayNoDepthTest));
    }
  }
  CHECK(saw_callout_flags);
  CHECK(saw_cursor_depth);

  sf::Json first_pos = drawn.at("position");
  sf::Json obj_params = sf::Json::object();
  obj_params.set("kind", sf::Json("cube"));
  obj_params.set("cursor_first", sf::Json(true));
  sf::Json second = scene.draw_3d_object(obj_params);
  CHECK(second.at("ok").as_bool());
  const float dx = static_cast<float>(second.at("position").at("x").as_number() -
                                      first_pos.at("x").as_number());
  const float dy = static_cast<float>(second.at("position").at("y").as_number() -
                                      first_pos.at("y").as_number());
  const float dz = static_cast<float>(second.at("position").at("z").as_number() -
                                      first_pos.at("z").as_number());
  CHECK(std::sqrt(dx * dx + dy * dy + dz * dz) > 0.30f);
  // Cursor-first: cursor parks beside the spawned card, not on top of it.
  const float cdx = static_cast<float>(drawn.at("cursor").at("x").as_number() -
                                       drawn.at("position").at("x").as_number());
  const float cdy = static_cast<float>(drawn.at("cursor").at("y").as_number() -
                                       drawn.at("position").at("y").as_number());
  const float cdz = static_cast<float>(drawn.at("cursor").at("z").as_number() -
                                       drawn.at("position").at("z").as_number());
  CHECK(std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz) > 0.12f);

  sf::Json obj = sf::Json::object();
  obj.set("kind", sf::Json("sphere"));
  obj.set("x", sf::Json(0.2));
  obj.set("y", sf::Json(1.3));
  obj.set("z", sf::Json(-0.8));
  obj.set("cursor_first", sf::Json(true));
  sf::Json drawn_obj = scene.draw_3d_object(obj);
  CHECK(drawn_obj.at("ok").as_bool());
  CHECK(drawn_obj.at("kind").as_string() == "sphere");

  sf::Json clear = scene.clear_drawings(sf::Json::object());
  CHECK(clear.at("ok").as_bool());
  CHECK(clear.at("cleared").items().size() == 3);

  sf::Json hide = scene.cursor_hide();
  CHECK(hide.at("ok").as_bool());

  const std::string png_path =
      std::string("/tmp/sf-mcp-headset-view-") + std::to_string(getpid()) + ".png";
  sf::Json cap_params = sf::Json::object();
  cap_params.set("output_path", sf::Json(png_path));
  sf::Json captured = scene.capture_headset_view(cap_params);
  CHECK(captured.at("ok").as_bool());
  CHECK(captured.at("visible").as_bool());
  CHECK(captured.at("non_blank").as_bool());
  CHECK(captured.at("width").as_int() == sf::kHeadsetViewActiveWidth);
  CHECK(captured.at("height").as_int() == sf::kHeadsetViewActiveHeight);
  CHECK(captured.at("path").as_string() == png_path);
  CHECK(captured.at("latency_ms").as_number() >= 0.0);
  FILE* png = std::fopen(png_path.c_str(), "rb");
  CHECK(png != nullptr);
  if (png) {
    uint8_t sig[8] = {};
    CHECK(std::fread(sig, 1, 8, png) == 8);
    CHECK(sig[0] == 0x89 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G');
    uint8_t ihdr[25] = {};
    CHECK(std::fread(ihdr, 1, 25, png) == 25);
    const int png_w = (ihdr[8] << 24) | (ihdr[9] << 16) | (ihdr[10] << 8) | ihdr[11];
    const int png_h = (ihdr[12] << 24) | (ihdr[13] << 16) | (ihdr[14] << 8) | ihdr[15];
    CHECK(png_w == sf::kHeadsetViewActiveWidth);
    CHECK(png_h == sf::kHeadsetViewActiveHeight);
    std::fclose(png);
  }
  std::remove(png_path.c_str());

  const std::string ss_path =
      std::string("/tmp/sf-mcp-vr-screenshot-") + std::to_string(getpid()) + ".png";
  sf::Json ss_params = sf::Json::object();
  ss_params.set("output_path", sf::Json(ss_path));
  sf::Json shot = scene.capture_vr_screenshot(ss_params);
  CHECK(shot.at("ok").as_bool());
  CHECK(shot.at("source").as_string() == "vr_screenshot");
  CHECK(shot.at("width").as_int() == sf::kVrScreenshotPreviewWidth);
  CHECK(shot.at("height").as_int() == sf::kVrScreenshotPreviewHeight);
  CHECK(shot.at("path").as_string() == ss_path);
  CHECK(shot.at("latency_ms").as_number() >= 0.0);
  int ss_w = 0;
  int ss_h = 0;
  CHECK(sf::png_ihdr_size(ss_path, &ss_w, &ss_h));
  CHECK(ss_w == sf::kVrScreenshotPreviewWidth);
  CHECK(ss_h == sf::kVrScreenshotPreviewHeight);
  std::remove(ss_path.c_str());

  const std::string ss_stereo_preview =
      std::string("/tmp/sf-mcp-vr-screenshot-keep-") + std::to_string(getpid()) + ".png";
  sf::Json ss_keep = sf::Json::object();
  ss_keep.set("output_path", sf::Json(ss_stereo_preview));
  ss_keep.set("keep_stereo", sf::Json(true));
  sf::Json kept = scene.capture_vr_screenshot(ss_keep);
  CHECK(kept.at("ok").as_bool());
  CHECK(kept.at("stereo_path").is_string());
  CHECK(std::filesystem::exists(kept.at("stereo_path").as_string()));
  int st_w = 0;
  int st_h = 0;
  CHECK(sf::png_ihdr_size(kept.at("stereo_path").as_string(), &st_w, &st_h));
  CHECK(st_w == sf::kVrScreenshotStereoWidth);
  CHECK(st_h == sf::kVrScreenshotPreviewHeight);
  std::remove(ss_stereo_preview.c_str());
  std::remove(kept.at("stereo_path").as_string().c_str());

  backend->shutdown();
}

static const sf::Json& sg_child(const sf::Json& payload, size_t index) {
  return payload.at("scene_graph").at("children").items().at(index);
}

static void test_scenegraph_manager() {
  sf::SceneGraphManager sg;
  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_cube"));
  spawn.set("x", sf::Json(0.1));
  spawn.set("y", sf::Json(1.2));
  spawn.set("z", sf::Json(-0.8));
  spawn.set("scale", sf::Json(0.25));
  spawn.set("id", sf::Json("cube-a"));
  sf::Json spawned = sg.spawn_3d_model(spawn);
  CHECK(spawned.at("ok").as_bool());
  CHECK(spawned.at("id").as_string() == "cube-a");
  CHECK(!sg.last_payload().empty());

  std::string err;
  sf::Json payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(err.empty());
  CHECK(payload.at("type").as_string() == "update_scene_graph");
  CHECK(payload.at("owning_overlay_key").as_string() == "steam.frame.mcp.scenegraph");
  CHECK(payload.at("scene_graph").at("type").as_string() == "group");
  CHECK(payload.at("scene_graph").at("properties").at("sgid").as_int() == 910001);
  CHECK(payload.at("retired_sgids").items().empty());
  CHECK(payload.at("scene_graph").at("children").items().size() == 1);

  const sf::Json& xf = sg_child(payload, 0);
  CHECK(xf.at("type").as_string() == "transform");
  CHECK(xf.at("properties").at("parent-origin").as_string() == "Standing");
  CHECK(xf.at("properties").at("sgid").as_int() == 910002);
  CHECK(xf.at("properties").at("translation").items().size() == 3);
  CHECK(std::fabs(xf.at("properties").at("translation").items()[0].as_number() - 0.1) < 1e-5);
  CHECK(xf.at("properties").at("rotation").items().size() == 4);
  CHECK(std::fabs(xf.at("properties").at("rotation").items()[0].as_number() - 1.0) < 1e-5);
  CHECK(std::fabs(xf.at("properties").at("rotation").items()[1].as_number()) < 1e-5);
  CHECK(xf.at("properties").at("scale").items().size() == 3);
  CHECK(std::fabs(xf.at("properties").at("scale").items()[0].as_number() - 0.25) < 1e-5);
  CHECK(xf.at("children").items().size() == 1);
  const sf::Json& rm = xf.at("children").items()[0];
  CHECK(rm.at("type").as_string() == "rendermodel");
  CHECK(rm.at("properties").at("sgid").as_int() == 910003);
  CHECK(rm.at("properties").at("source").as_string() == "unit_cube");
  CHECK(rm.at("properties").at("solid").as_bool() == false);
  CHECK(rm.at("properties").at("wireframe").as_bool() == false);
  CHECK(std::fabs(rm.at("properties").at("opacity").as_number() - 1.0) < 1e-5);

  CHECK(sg.mock_mailbox().send_count() >= 1);
  CHECK(sg.mock_mailbox().last_dest() == "vrcompositor_systemlayer");
  CHECK(sg.mock_mailbox().last_payload() == sg.last_payload());

  sf::Json spawn2 = sf::Json::object();
  spawn2.set("source", sf::Json("unit_sphere"));
  spawn2.set("x", sf::Json(-0.2));
  spawn2.set("y", sf::Json(1.4));
  spawn2.set("z", sf::Json(-1.0));
  sf::Json rot = sf::Json::array();
  rot.push(sf::Json(0.707106781));
  rot.push(sf::Json(0.0));
  rot.push(sf::Json(0.707106781));
  rot.push(sf::Json(0.0));
  spawn2.set("rotation", std::move(rot));
  spawn2.set("color", sf::Json("#38BDF8"));
  spawn2.set("solid", sf::Json(true));
  sf::Json second = sg.spawn_3d_model(spawn2);
  CHECK(second.at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(payload.at("scene_graph").at("children").items().size() == 2);
  CHECK(payload.at("retired_sgids").items().empty());
  const sf::Json& xf2 = sg_child(payload, 1);
  CHECK(xf2.at("properties").at("rotation").items().size() == 4);
  CHECK(std::fabs(xf2.at("properties").at("rotation").items()[0].as_number() - 0.707106781) < 1e-5);
  const sf::Json& tint = xf2.at("children").items()[0];
  CHECK(tint.at("type").as_string() == "tint");
  CHECK(tint.at("properties").at("color").as_string() == "#38bdf8");
  CHECK(tint.at("children").items().size() == 1);
  CHECK(tint.at("children").items()[0].at("type").as_string() == "rendermodel");
  CHECK(tint.at("children").items()[0].at("properties").at("solid").as_bool());
  CHECK(!tint.at("children").items()[0].at("properties").has("tint"));
  CHECK(!tint.at("children").items()[0].at("properties").has("color"));

  sf::Json upd = sf::Json::object();
  upd.set("id", sf::Json("cube-a"));
  upd.set("x", sf::Json(0.5));
  upd.set("y", sf::Json(1.1));
  upd.set("z", sf::Json(-0.4));
  sf::Json euler = sf::Json::array();
  euler.push(sf::Json(0.0));
  euler.push(sf::Json(90.0));
  euler.push(sf::Json(0.0));
  upd.set("euler_deg", std::move(euler));
  sf::Json updated = sg.update_3d_model(upd);
  CHECK(updated.at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(payload.at("scene_graph").at("children").items().size() == 2);
  const sf::Json& xf_up = sg_child(payload, 0);
  CHECK(xf_up.at("properties").at("sgid").as_int() == 910002);  // in-place, same sgid
  CHECK(std::fabs(xf_up.at("properties").at("translation").items()[0].as_number() - 0.5) < 1e-5);
  CHECK(xf_up.at("properties").at("rotation").items().size() == 4);
  CHECK(std::fabs(xf_up.at("properties").at("rotation").items()[1].as_number()) < 1e-3);
  CHECK(std::fabs(xf_up.at("properties").at("rotation").items()[2].as_number() - 0.7071) < 1e-3);

  const int sphere_xf = sg_child(payload, 1).at("properties").at("sgid").as_int();
  const sf::Json& sphere_tint = sg_child(payload, 1).at("children").items()[0];
  CHECK(sphere_tint.at("type").as_string() == "tint");
  const int sphere_tint_id = sphere_tint.at("properties").at("sgid").as_int();
  const int sphere_rm = sphere_tint.at("children").items()[0].at("properties").at("sgid").as_int();
  sf::Json removed = sg.remove_3d_model(second.at("id").as_string());
  CHECK(removed.at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(payload.at("scene_graph").at("children").items().size() == 1);
  CHECK(payload.at("retired_sgids").items().size() == 3);
  CHECK(payload.at("retired_sgids").items()[0].as_int() == sphere_xf);
  CHECK(payload.at("retired_sgids").items()[1].as_int() == sphere_tint_id);
  CHECK(payload.at("retired_sgids").items()[2].as_int() == sphere_rm);

  sf::Json spawn3 = sf::Json::object();
  spawn3.set("source", sf::Json("arrow"));
  spawn3.set("x", sf::Json(0.0));
  spawn3.set("y", sf::Json(1.0));
  spawn3.set("z", sf::Json(-1.0));
  CHECK(sg.spawn_3d_model(spawn3).at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(payload.at("retired_sgids").items().empty());  // consumed on previous push
  CHECK(payload.at("scene_graph").at("children").items().size() == 2);

  sf::Json escaped = sf::Json::object();
  escaped.set("id", sf::Json("quoted"));
  escaped.set("source", sf::Json("/tmp/models/foo\"bar\\baz.obj"));
  escaped.set("x", sf::Json(0.0));
  escaped.set("y", sf::Json(1.0));
  escaped.set("z", sf::Json(-1.0));
  CHECK(sg.spawn_3d_model(escaped).at("ok").as_bool());
  CHECK(sg.last_payload().find("foo\\\"bar\\\\baz.obj") != std::string::npos);

  sf::Json listed = sg.list_models();
  CHECK(listed.items().size() == 3);

  sf::Json cleared = sg.clear_3d_models();
  CHECK(cleared.at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(payload.at("scene_graph").at("type").as_string() == "group");
  CHECK(payload.at("scene_graph").at("children").items().empty());
  CHECK(payload.at("retired_sgids").items().size() >= 6);
  CHECK(sg.models().empty());

  sf::Json tinted = sf::Json::object();
  tinted.set("source", sf::Json("unit_sphere"));
  tinted.set("color", sf::Json("#cc3333"));
  CHECK(sg.spawn_3d_model(tinted).at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  const sf::Json& tint_wrap = sg_child(payload, 0).at("children").items()[0];
  CHECK(tint_wrap.at("type").as_string() == "tint");
  CHECK(tint_wrap.at("properties").at("color").as_string() == "#cc3333");
  CHECK(tint_wrap.at("children").items()[0].at("type").as_string() == "rendermodel");
  CHECK(!tint_wrap.at("children").items()[0].at("properties").has("tint"));
  CHECK(!tint_wrap.at("children").items()[0].at("properties").has("color"));
  CHECK(sg.list_models().items()[0].at("grabbed_by").is_null());
  sg.clear_3d_models();

  // Fallback: manager still tracks models when no compositor mailbox is bound.
  sf::SceneGraphManager fallback;
  fallback.bind_mailbox(nullptr);
  sf::Json fb = sf::Json::object();
  fb.set("source", sf::Json("unit_disk"));
  CHECK(fallback.spawn_3d_model(fb).at("ok").as_bool());
  CHECK(!fallback.last_payload().empty());
}

static void test_scenegraph_via_scene() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_cube"));
  spawn.set("x", sf::Json(0.0));
  spawn.set("y", sf::Json(1.3));
  spawn.set("z", sf::Json(-0.9));
  sf::Json scale = sf::Json::array();
  scale.push(sf::Json(0.2));
  scale.push(sf::Json(0.3));
  scale.push(sf::Json(0.4));
  spawn.set("scale", std::move(scale));
  sf::Json spawned = scene.spawn_3d_model(spawn);
  CHECK(spawned.at("ok").as_bool());
  sf::Json state = scene.spatial_state();
  CHECK(state.at("models").items().size() == 1);
  CHECK(state.at("models").items()[0].at("source").as_string() == "unit_cube");
  bool saw_owning = false;
  for (const auto& o : state.at("overlays").items()) {
    if (o.at("key").as_string() == "steam.frame.mcp.scenegraph") {
      saw_owning = true;
      CHECK(o.at("visible").as_bool());
    }
  }
  CHECK(saw_owning);
  CHECK(sf::is_helper_overlay_key("steam.frame.mcp.scenegraph"));

  sf::Json upd = sf::Json::object();
  upd.set("id", spawned.at("id"));
  upd.set("wireframe", sf::Json(true));
  CHECK(scene.update_3d_model(upd).at("ok").as_bool());

  sf::Json rem = sf::Json::object();
  rem.set("id", spawned.at("id"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());
  CHECK(scene.spatial_state().at("models").items().empty());

  scene.spawn_3d_model(spawn);
  sf::Json clear_params = sf::Json::object();
  clear_params.set("include_models", sf::Json(true));
  sf::Json cleared = scene.clear_drawings(clear_params);
  CHECK(cleared.at("ok").as_bool());
  CHECK(scene.spatial_state().at("models").items().empty());
  backend->shutdown();
}

static void test_png_crop_and_uniform() {
  CHECK(sf::is_letterbox_color(0, 0, 0));
  CHECK(sf::is_letterbox_color(8, 16, 48));
  CHECK(!sf::is_letterbox_color(200, 40, 10));

  std::vector<uint8_t> flat(16 * 8 * 4, 0);
  for (size_t i = 0; i < flat.size(); i += 4) {
    flat[i] = 8;
    flat[i + 1] = 16;
    flat[i + 2] = 48;
    flat[i + 3] = 255;
  }
  CHECK(sf::rgba_is_uniform(flat.data(), 16, 8));

  sf::RgbaImage pattern = sf::mock_headset_view_pattern();
  CHECK(pattern.width == sf::kHeadsetViewBufferWidth);
  CHECK(pattern.height == sf::kHeadsetViewBufferHeight);
  CHECK(!sf::rgba_is_uniform(pattern.rgba.data(), pattern.width, pattern.height));
  sf::RgbaImage cropped = sf::crop_letterbox(pattern.rgba.data(), pattern.width, pattern.height);
  CHECK(cropped.width == sf::kHeadsetViewActiveWidth);
  CHECK(cropped.height == sf::kHeadsetViewActiveHeight);
  CHECK(!sf::rgba_is_uniform(cropped.rgba.data(), cropped.width, cropped.height));
  // Active-area top-left landmark is red.
  CHECK(cropped.rgba[0] == 255);
  CHECK(cropped.rgba[1] == 0);
  CHECK(cropped.rgba[2] == 0);

  const std::string path =
      std::string("/tmp/sf-mcp-pattern-") + std::to_string(getpid()) + ".png";
  std::string err;
  CHECK(sf::write_png_rgba(path, cropped.width, cropped.height, cropped.rgba.data(), &err));
  FILE* fp = std::fopen(path.c_str(), "rb");
  CHECK(fp != nullptr);
  if (fp) {
    uint8_t sig[8] = {};
    CHECK(std::fread(sig, 1, 8, fp) == 8);
    CHECK(sig[0] == 0x89 && sig[1] == 'P');
    std::fclose(fp);
  }
  std::remove(path.c_str());
}

static bool wait_until_gone(const std::string& path, int timeout_ms = 2000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  std::error_code ec;
  return !std::filesystem::exists(path, ec);
}

static void test_vr_screenshot_helpers() {
  CHECK(!sf::wait_for_stable_file("/tmp/sf-mcp-missing-file.png", 50, 10));

  const std::string late =
      std::string("/tmp/sf-mcp-late-") + std::to_string(getpid()) + ".png";
  std::thread([late]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    uint8_t px[4] = {10, 20, 30, 255};
    std::string err;
    sf::write_png_rgba(late, 1, 1, px, &err);
  }).detach();
  CHECK(sf::wait_for_stable_file(late, 1000, 20));
  int w = 0;
  int h = 0;
  CHECK(sf::png_ihdr_size(late, &w, &h));
  CHECK(w == 1 && h == 1);
  std::remove(late.c_str());

  std::string dir;
  std::string err;
  CHECK(sf::make_screenshot_temp_dir(&dir, &err));
  CHECK(dir.find("steam-frame-mcp-ss-") != std::string::npos);
  const std::string preview_base = (std::filesystem::path(dir) / "preview").string();
  const std::string vr_base = (std::filesystem::path(dir) / "stereo").string();
  sf::RgbaImage img = sf::mock_vr_screenshot_pattern();
  CHECK(img.width == sf::kVrScreenshotPreviewWidth);
  CHECK(img.height == sf::kVrScreenshotPreviewHeight);
  CHECK(!sf::rgba_is_uniform(img.rgba.data(), img.width, img.height));
  CHECK(sf::write_png_rgba(preview_base + ".png", img.width, img.height, img.rgba.data(), &err));
  std::thread([vr_base]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    uint8_t px[16] = {1, 2, 3, 255, 4, 5, 6, 255, 7, 8, 9, 255, 10, 11, 12, 255};
    sf::write_png_rgba(vr_base + ".png", 2, 2, px, nullptr);
  }).detach();
  const std::string dest =
      std::string("/tmp/sf-mcp-ss-out-") + std::to_string(getpid()) + ".png";
  int ow = 0;
  int oh = 0;
  CHECK(sf::settle_vr_screenshot(preview_base, vr_base, dir, dest, &ow, &oh, &err));
  CHECK(ow == sf::kVrScreenshotPreviewWidth);
  CHECK(oh == sf::kVrScreenshotPreviewHeight);
  CHECK(std::filesystem::exists(dest));
  CHECK(wait_until_gone(dir));
  CHECK(wait_until_gone(vr_base + ".png"));
  CHECK(wait_until_gone(preview_base + ".png"));
  std::remove(dest.c_str());
}

static sf::ControllerSample resting_hand(const char* role, sf::Vec3 pos) {
  sf::ControllerSample c;
  c.role = role;
  c.connected = true;
  c.pose.valid = true;
  c.pose.position = pos;
  c.pose.matrix = sf::identity_at(pos);
  c.pose.orientation = sf::mat_to_quat(c.pose.matrix);
  c.origin = pos;
  c.direction = {0.f, 0.f, -1.f};
  c.tracking_result = sf::kTrackingResultRunningOk;
  c.trigger = false;
  c.trigger_value = 0.f;
  return c;
}

static sf::ControllerSample aiming_hand(const char* role, sf::Vec3 origin, sf::Vec3 target,
                                        float trigger) {
  const sf::Vec3 dir = sf::normalize(target - origin);
  sf::ControllerSample c;
  c.role = role;
  c.connected = true;
  c.pose.valid = true;
  c.pose.position = origin;
  c.pose.matrix = sf::controller_aim_pose(origin, dir);
  c.pose.orientation = sf::mat_to_quat(c.pose.matrix);
  c.origin = origin;
  c.direction = dir;
  c.tracking_result = sf::kTrackingResultRunningOk;
  c.trigger = trigger >= 0.5f;
  c.trigger_value = trigger;
  return c;
}

static void test_resting_surface_detection() {
  sf::Vec3 hmd{0.f, 1.6f, 0.f};
  sf::RestingSample hand;
  hand.role = "right";
  hand.connected = true;
  hand.valid = true;
  hand.position = {0.6f, 0.85f, -0.7f};
  hand.orientation = {1.f, 0.f, 0.f, 0.f};
  hand.direction = {0.f, 0.f, -1.f};
  hand.trigger_value = 0.f;
  CHECK(sf::resting_candidate(hand, hmd));

  sf::RestingSample near_hmd = hand;
  near_hmd.position = {0.05f, 0.9f, -0.05f};
  CHECK(!sf::resting_candidate(near_hmd, hmd));

  sf::RestingSample squeezed = hand;
  squeezed.trigger_value = 1.f;
  CHECK(!sf::resting_candidate(squeezed, hmd));

  sf::RestingHandState state;
  bool should = false;
  sf::resting_update(&state, hand, hmd, 0.2f, &should);
  CHECK(!should);
  for (int i = 0; i < 5; ++i) {
    sf::resting_update(&state, hand, hmd, 0.2f, &should);
    CHECK(!should);
  }
  sf::resting_update(&state, hand, hmd, 0.2f, &should);
  CHECK(should);
  CHECK(state.fired);
  should = false;
  sf::resting_update(&state, hand, hmd, 0.2f, &should);
  CHECK(!should);

  sf::Surface table;
  table.center = sf::surface_center_from_controller(hand.position);
  table.width_m = 0.8f;
  table.depth_m = 0.5f;
  CHECK(std::fabs(table.center.y - (0.85f - 0.035f)) < 1e-5f);
  CHECK(sf::surface_contains_xz(table, table.center));
  CHECK(!sf::surface_contains_xz(table, {2.f, table.center.y, 0.f}));

  const std::string cfg = std::string("/tmp/sf-mcp-native-surfaces-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.trigger_value = 1.f;
  left.trigger = true;
  sf::mock_set_controllers(backend.get(), {left, resting_hand("right", {0.6f, 0.85f, -0.7f})});
  setenv("STEAM_FRAME_MCP_RESTING_SURFACES", "1", 1);  // opt-in detector
  sf::Scene scene(backend.get());
  unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
  for (int i = 0; i < 14; ++i) scene.tick(0.1f);
  sf::Json listed = scene.list_surfaces();
  CHECK(listed.at("ok").as_bool());
  CHECK(listed.at("surfaces").items().size() == 1);
  CHECK(listed.at("surfaces").items()[0].at("source").as_string() == "resting");
  const float sy = static_cast<float>(listed.at("surfaces").items()[0].at("y").as_number());
  CHECK(std::fabs(sy - (0.85f - 0.035f)) < 1e-4f);
  for (int i = 0; i < 10; ++i) scene.tick(0.1f);
  CHECK(scene.list_surfaces().at("surfaces").items().size() == 1);
  sf::Json spatial = scene.spatial_state();
  CHECK(spatial.at("surfaces").items().size() == 1);
  // Passive resting detection must stay silent: no outline / corner handles.
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));
  CHECK(scene.list_surfaces().at("outline_surface_id").as_string("x").empty());
  CHECK(!spatial.at("surface_outline_visible").as_bool(true));
  // Explicit request shows the outline for the silently detected surface.
  const std::string resting_id = listed.at("surfaces").items()[0].at("id").as_string();
  sf::Json show = sf::Json::object();
  show.set("surface_id", sf::Json(resting_id));
  sf::Json shown = scene.show_surface_outline_for(show);
  CHECK(shown.at("ok").as_bool());
  CHECK(shown.at("outline_visible").as_bool());
  CHECK(scene.spatial_state().at("surface_outline_visible").as_bool());
  CHECK(scene.spatial_state().at("surface_outline_id").as_string() == resting_id);
  sf::Json hide = sf::Json::object();
  hide.set("surface_id", sf::Json(resting_id));
  hide.set("visible", sf::Json(false));
  sf::Json hidden = scene.show_surface_outline_for(hide);
  CHECK(hidden.at("ok").as_bool());
  CHECK(!hidden.at("outline_visible").as_bool(true));
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));
  sf::Json missing = sf::Json::object();
  missing.set("surface_id", sf::Json("nope"));
  CHECK(!scene.show_surface_outline_for(missing).at("ok").as_bool(true));
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_mark_surface_outline_flag() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-outline-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json mark = sf::Json::object();
  mark.set("name", sf::Json("desk"));
  mark.set("x", sf::Json(0.0));
  mark.set("y", sf::Json(0.835));
  mark.set("z", sf::Json(0.0));
  sf::Json made = scene.mark_surface(mark);
  CHECK(made.at("ok").as_bool());
  CHECK(made.at("outline_visible").as_bool());
  CHECK(scene.list_surfaces().at("outline_surface_id").as_string() == made.at("id").as_string());

  sf::Json quiet = sf::Json::object();
  quiet.set("name", sf::Json("quiet"));
  quiet.set("x", sf::Json(1.2));
  quiet.set("y", sf::Json(0.835));
  quiet.set("z", sf::Json(0.0));
  quiet.set("show_outline", sf::Json(false));
  sf::Json made_quiet = scene.mark_surface(quiet);
  CHECK(made_quiet.at("ok").as_bool());
  CHECK(!made_quiet.at("outline_visible").as_bool(true));
  CHECK(scene.list_surfaces().at("surfaces").items().size() == 2);
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static std::string read_file_text(const std::string& path) {
  std::ifstream in(path);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

static void test_resting_surface_session_only() {
  // Registry level: save excludes passive surfaces; load ignores legacy passive entries.
  const std::string dir = std::string("/tmp/sf-mcp-native-passive-") + std::to_string(getpid());
  std::filesystem::create_directories(dir);
  const std::string path = dir + "/surfaces.json";
  {
    sf::SurfaceRegistry reg;
    sf::Surface manual;
    manual.name = "desk";
    manual.source = "manual";
    reg.add(manual);
    sf::Surface rest;
    rest.id = "surface-rest";
    rest.name = "resting";
    rest.source = "resting";
    rest.persistent = false;
    reg.add(rest);
    CHECK(reg.find("surface-rest") != nullptr);
    std::string err;
    CHECK(reg.save(path, &err));
    const std::string text = read_file_text(path);
    CHECK(text.find("\"desk\"") != std::string::npos);
    CHECK(text.find("surface-rest") == std::string::npos);
    sf::SurfaceRegistry loaded;
    CHECK(loaded.load(path, &err));
    CHECK(loaded.surfaces().size() == 1);
    CHECK(loaded.surfaces()[0].name == "desk");
    CHECK(reg.clear_resting() == "surface-rest");
    CHECK(reg.surfaces().size() == 1);
    CHECK(reg.clear_resting().empty());
  }
  {
    // Legacy file containing a resting surface: skipped on load.
    std::ofstream out(path);
    out << "{\"surfaces\":[{\"id\":\"surface-1\",\"name\":\"desk\",\"source\":\"manual\"},"
           "{\"id\":\"surface-2\",\"name\":\"resting-right\",\"source\":\"resting\"}]}\n";
  }
  {
    sf::SurfaceRegistry loaded;
    std::string err;
    CHECK(loaded.load(path, &err));
    CHECK(loaded.surfaces().size() == 1);
    CHECK(loaded.surfaces()[0].source == "manual");
  }

  // Scene level: passive detection writes nothing to surfaces.json, explicit mark does.
  const std::string cfg = dir + "/cfg";
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.trigger_value = 1.f;
  left.trigger = true;
  sf::mock_set_controllers(backend.get(), {left, resting_hand("right", {0.6f, 0.85f, -0.7f})});
  {
    setenv("STEAM_FRAME_MCP_RESTING_SURFACES", "1", 1);  // opt-in detector
    sf::Scene scene(backend.get());
    unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
    for (int i = 0; i < 16; ++i) scene.tick(0.1f);
    sf::Json listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    CHECK(listed.at("surfaces").items()[0].at("source").as_string() == "resting");
    CHECK(!listed.at("surfaces").items()[0].at("persistent").as_bool(true));
    CHECK(!listed.at("outline_visible").as_bool(true));
    const std::string on_disk = read_file_text(cfg + "/surfaces.json");
    CHECK(on_disk.find("resting") == std::string::npos);

    // Play-space reset clears passive surfaces.
    CHECK(sf::mock_queue_playspace_reset(backend.get()));
    scene.tick(0.016f);
    CHECK(scene.list_surfaces().at("surfaces").items().size() == 0);
  }
  {
    // Restart: nothing passive comes back.
    setenv("STEAM_FRAME_MCP_RESTING_SURFACES", "1", 1);  // opt-in detector
    sf::Scene scene(backend.get());
    unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
    CHECK(scene.list_surfaces().at("surfaces").items().size() == 0);
    sf::Json mark = sf::Json::object();
    mark.set("name", sf::Json("desk"));
    mark.set("x", sf::Json(0.0));
    mark.set("y", sf::Json(0.835));
    mark.set("z", sf::Json(0.0));
    sf::Json made = scene.mark_surface(mark);
    CHECK(made.at("ok").as_bool());
    CHECK(made.at("surface").at("persistent").as_bool());
  }
  {
    sf::Scene scene(backend.get());
    sf::Json listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    CHECK(listed.at("surfaces").items()[0].at("name").as_string() == "desk");
  }
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

static void test_corner_handle_resize() {
  sf::Surface s;
  s.center = {0.f, 0.8f, 0.f};
  s.width_m = 0.8f;
  s.depth_m = 0.5f;
  s.yaw_rad = 0.f;
  sf::Vec3 corners[4];
  sf::surface_corners(s, corners);
  CHECK(std::fabs(corners[0].x - 0.4f) < 1e-5f);
  CHECK(std::fabs(corners[0].z - 0.25f) < 1e-5f);
  CHECK(std::fabs(corners[2].x + 0.4f) < 1e-5f);

  const int hit = sf::pick_corner_hit(s, {0.4f, 1.2f, 0.25f}, {0.f, -1.f, 0.f}, {0.4f, 0.8f, 0.25f});
  CHECK(hit == 0);

  sf::Surface resized = sf::resize_surface_corner(s, 0, {0.6f, 0.8f, 0.4f});
  CHECK(std::fabs(resized.width_m - 1.0f) < 1e-4f);
  CHECK(std::fabs(resized.depth_m - 0.65f) < 1e-4f);
  CHECK(std::fabs(resized.center.x - 0.1f) < 1e-4f);
  CHECK(std::fabs(resized.center.z - 0.075f) < 1e-4f);

  const std::string cfg = std::string("/tmp/sf-mcp-native-resize-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json mark = sf::Json::object();
  mark.set("name", sf::Json("desk"));
  mark.set("x", sf::Json(0.0));
  mark.set("y", sf::Json(0.835));
  mark.set("z", sf::Json(0.0));
  mark.set("width_m", sf::Json(0.8));
  mark.set("depth_m", sf::Json(0.5));
  mark.set("yaw_rad", sf::Json(0.0));
  sf::Json made = scene.mark_surface(mark);
  CHECK(made.at("ok").as_bool());
  const std::string sid = made.at("id").as_string();

  sf::ControllerSample drag = resting_hand("right", {0.4f, 0.85f, 0.25f});
  drag.trigger_value = 1.f;
  drag.trigger = true;
  drag.origin = {0.4f, 1.2f, 0.25f};
  drag.direction = {0.f, -1.f, 0.f};
  sf::mock_set_controllers(backend.get(), {drag});
  for (int i = 0; i < 4; ++i) scene.tick(0.016f);
  sf::Json after = scene.list_surfaces();
  CHECK(after.at("surfaces").items().size() == 1);
  CHECK(after.at("surfaces").items()[0].at("id").as_string() == sid);
  drag.trigger_value = 0.f;
  drag.trigger = false;
  sf::mock_set_controllers(backend.get(), {drag});
  scene.tick(0.016f);
  scene.tick(2.1f);
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_physics_floor_surface_impulse_sleep() {
  sf::PhysicsWorld world;
  world.floor_y = 0.f;
  world.chaperone = sf::chaperone_from_play_area(2.f, 2.f);

  sf::PhysicsBody falling;
  falling.enabled = true;
  falling.position = {0.f, 1.0f, 0.f};
  falling.half_extents = {0.1f, 0.1f, 0.1f};
  falling.mass = 1.f;
  falling.restitution = 0.45f;
  falling.friction = 0.6f;
  const float dt = 1.f / 60.f;
  for (int i = 0; i < 240; ++i) sf::physics_step(&falling, dt, world, {});
  CHECK(falling.sleeping);
  CHECK(std::fabs(falling.position.y - 0.1f) < 0.02f);
  CHECK(std::fabs(falling.position.y) > 0.05f);

  sf::Surface table;
  table.center = {0.f, 0.8f, 0.f};
  table.width_m = 1.0f;
  table.depth_m = 1.0f;
  world.surfaces = {table};
  sf::PhysicsBody onto_table;
  onto_table.enabled = true;
  onto_table.position = {0.f, 1.2f, 0.f};
  onto_table.half_extents = {0.1f, 0.1f, 0.1f};
  onto_table.restitution = 0.45f;
  onto_table.friction = 0.6f;
  for (int i = 0; i < 240; ++i) sf::physics_step(&onto_table, dt, world, {});
  CHECK(onto_table.sleeping);
  CHECK(std::fabs(onto_table.position.y - 0.9f) < 0.03f);

  sf::apply_impulse(&onto_table, {0.f, 4.f, 0.f});
  CHECK(!onto_table.sleeping);
  CHECK(onto_table.velocity.y > 3.f);
  sf::physics_step(&onto_table, dt, world, {});
  CHECK(onto_table.position.y > 0.9f);

  sf::PhysicsBody wall;
  wall.enabled = true;
  wall.position = {1.3f, 0.3f, 0.f};
  wall.velocity = {1.5f, 0.f, 0.f};
  wall.half_extents = {0.1f, 0.1f, 0.1f};
  wall.restitution = 0.45f;
  for (int i = 0; i < 30; ++i) sf::physics_step(&wall, dt, world, {});
  CHECK(wall.position.x + wall.half_extents.x <= world.chaperone.max_x + 0.02f);
  CHECK(wall.velocity.x <= 0.f);

  const std::string cfg = std::string("/tmp/sf-mcp-native-phys-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_cube"));
  spawn.set("x", sf::Json(0.0));
  spawn.set("y", sf::Json(1.0));
  spawn.set("z", sf::Json(0.0));
  spawn.set("scale", sf::Json(0.2));
  spawn.set("physics", sf::Json(true));
  spawn.set("id", sf::Json("phys-cube"));
  CHECK(scene.spawn_3d_model(spawn).at("ok").as_bool());
  for (int i = 0; i < 240; ++i) scene.tick(dt);
  sf::Json listed = scene.list_3d_models();
  CHECK(listed.at("models").items().size() == 1);
  CHECK(listed.at("models").items()[0].at("physics").as_bool());
  CHECK(listed.at("models").items()[0].at("sleeping").as_bool());
  CHECK(std::fabs(listed.at("models").items()[0].at("y").as_number() - 0.1) < 0.05);

  sf::Json impulse = sf::Json::object();
  impulse.set("object_id", sf::Json("phys-cube"));
  sf::Json imp = sf::Json::array();
  imp.push(sf::Json(0.0));
  imp.push(sf::Json(3.0));
  imp.push(sf::Json(0.0));
  impulse.set("impulse", std::move(imp));
  sf::Json tossed = scene.apply_impulse(impulse);
  CHECK(tossed.at("ok").as_bool());
  CHECK(tossed.at("sleeping").as_bool() == false);
  CHECK(tossed.at("velocity").at("y").as_number() > 2.0);

  sf::Json haptic = sf::Json::object();
  haptic.set("hand", sf::Json("right"));
  haptic.set("duration_us", sf::Json(2500));
  sf::Json pulse = scene.trigger_haptic(haptic);
  CHECK(pulse.at("ok").as_bool());
  CHECK(pulse.at("mock").as_bool());
  CHECK(pulse.at("fired").as_bool());
  CHECK(sf::mock_haptic_count(backend.get()) >= 1);
  CHECK(sf::mock_haptic_duration_us(backend.get()) == 2500);
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_physics_respawn_wakes_sleeping_body() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-phys-wake-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::ControllerSample idle_l = resting_hand("left", {-0.8f, 1.4f, 0.4f});
  sf::ControllerSample idle_r = resting_hand("right", {0.8f, 1.4f, 0.4f});
  CHECK(sf::mock_set_controllers(backend.get(), {idle_l, idle_r}));
  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_cube"));
  spawn.set("x", sf::Json(0.0));
  spawn.set("y", sf::Json(0.1));
  spawn.set("z", sf::Json(0.0));
  spawn.set("scale", sf::Json(0.2));
  spawn.set("physics", sf::Json(true));
  spawn.set("id", sf::Json("wake-cube"));
  CHECK(scene.spawn_3d_model(spawn).at("ok").as_bool());
  bool forced = false;
  for (auto& model : scene.scenegraph().mutable_models()) {
    if (model.id != "wake-cube") continue;
    model.sleeping = true;
    model.velocity = {};
    forced = true;
  }
  CHECK(forced);

  sf::Json respawn = sf::Json::object();
  respawn.set("source", sf::Json("unit_cube"));
  respawn.set("id", sf::Json("wake-cube"));
  respawn.set("x", sf::Json(0.0));
  respawn.set("y", sf::Json(1.4));
  respawn.set("z", sf::Json(0.0));
  respawn.set("physics", sf::Json(true));
  CHECK(scene.spawn_3d_model(respawn).at("ok").as_bool());
  sf::Json listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("sleeping").as_bool() == false);
  const double y0 = listed.at("models").items()[0].at("y").as_number();
  CHECK(std::fabs(y0 - 1.4) < 0.05);

  const float dt = 1.f / 60.f;
  for (int i = 0; i < 12; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("sleeping").as_bool() == false);
  CHECK(listed.at("models").items()[0].at("y").as_number() < y0 - 0.01);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_physics_poke_and_grab() {
  sf::PhysicsWorld world;
  world.floor_y = 0.f;
  world.chaperone = sf::chaperone_from_play_area(4.f, 4.f);
  const float dt = 1.f / 60.f;

  sf::PhysicsBody resting;
  resting.enabled = true;
  resting.position = {0.f, 0.1f, 0.f};
  resting.half_extents = {0.1f, 0.1f, 0.1f};
  resting.sleeping = true;
  resting.velocity = {0.f, 0.f, 0.f};
  sf::ControllerKinematic still;
  still.connected = true;
  still.role = "right";
  still.position = {0.05f, 0.1f, 0.02f};
  still.velocity = {0.f, 0.f, 0.f};
  for (int i = 0; i < 30; ++i) sf::physics_step(&resting, dt, world, {still});
  CHECK(resting.sleeping);
  CHECK(std::fabs(resting.velocity.x) < 1e-4f);
  CHECK(resting.grabbed_by.empty());

  sf::PhysicsBody poked;
  poked.enabled = true;
  poked.position = {0.f, 0.1f, 0.f};
  poked.half_extents = {0.1f, 0.1f, 0.1f};
  poked.sleeping = true;
  sf::ControllerKinematic moving = still;
  moving.velocity = {1.2f, 0.f, 0.f};
  sf::physics_step(&poked, dt, world, {moving});
  CHECK(!poked.sleeping);
  CHECK(poked.velocity.x > 0.5f);

  sf::PhysicsBody held;
  held.enabled = true;
  held.position = {0.f, 1.0f, 0.f};
  held.half_extents = {0.1f, 0.1f, 0.1f};
  held.rotation = {1.f, 0.f, 0.f, 0.f};
  sf::ControllerKinematic gripper;
  gripper.connected = true;
  gripper.role = "left";
  gripper.position = {0.02f, 1.0f, 0.0f};
  gripper.grip = true;
  gripper.orientation = {1.f, 0.f, 0.f, 0.f};
  gripper.velocity = {0.f, 0.f, 0.f};
  CHECK(sf::aabb_surface_distance(held.position, held.half_extents, gripper.position) <= sf::kGrabReachM);
  sf::physics_step(&held, dt, world, {gripper});
  CHECK(held.grabbed_by == "left");
  CHECK(std::fabs(held.position.y - 1.0f) < 0.02f);
  gripper.position = {0.4f, 1.3f, -0.2f};
  gripper.velocity = {0.8f, 0.4f, -0.3f};
  for (int i = 0; i < 8; ++i) sf::physics_step(&held, dt, world, {gripper});
  CHECK(held.grabbed_by == "left");
  CHECK(std::fabs(held.position.x - gripper.position.x) < 0.15f);
  CHECK(std::fabs(held.position.y - gripper.position.y) < 0.15f);

  gripper.grip = false;
  sf::physics_step(&held, dt, world, {gripper});
  CHECK(held.grabbed_by.empty());
  CHECK(!held.sleeping);
  CHECK(held.velocity.x > 0.2f);

  sf::PhysicsBody triggered;
  triggered.enabled = true;
  triggered.position = {0.f, 1.1f, 0.f};
  triggered.half_extents = {0.08f, 0.08f, 0.08f};
  sf::ControllerKinematic trig;
  trig.connected = true;
  trig.role = "right";
  trig.position = {0.0f, 1.1f, 0.0f};
  trig.trigger_value = 0.7f;
  trig.orientation = {1.f, 0.f, 0.f, 0.f};
  sf::physics_step(&triggered, dt, world, {trig});
  CHECK(triggered.grabbed_by == "right");
  trig.outline_dragging = true;
  trig.trigger_value = 0.9f;
  sf::PhysicsBody blocked;
  blocked.enabled = true;
  blocked.position = {0.f, 1.2f, 0.f};
  blocked.half_extents = {0.08f, 0.08f, 0.08f};
  sf::physics_step(&blocked, dt, world, {trig});
  CHECK(blocked.grabbed_by.empty());
  trig.outline_dragging = false;
  trig.ray_dragging = true;
  sf::PhysicsBody ray_busy;
  ray_busy.enabled = true;
  ray_busy.position = {0.f, 1.2f, 0.f};
  ray_busy.half_extents = {0.08f, 0.08f, 0.08f};
  sf::physics_step(&ray_busy, dt, world, {trig});
  CHECK(ray_busy.grabbed_by.empty());

  const std::string cfg = std::string("/tmp/sf-mcp-native-grab-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_cube"));
  spawn.set("x", sf::Json(0.0));
  spawn.set("y", sf::Json(1.0));
  spawn.set("z", sf::Json(0.0));
  spawn.set("scale", sf::Json(0.2));
  spawn.set("physics", sf::Json(true));
  spawn.set("id", sf::Json("grab-cube"));
  CHECK(scene.spawn_3d_model(spawn).at("ok").as_bool());
  const int sends_after_spawn = scene.scenegraph().mock_mailbox().send_count();
  sf::ControllerSample hand = resting_hand("right", {0.0f, 1.0f, 0.0f});
  hand.grip = true;
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 6; ++i) scene.tick(dt);
  sf::Json listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").as_string() == "right");
  CHECK(sf::mock_haptic_count(backend.get()) >= 1);
  hand.pose.position = {0.25f, 1.15f, 0.0f};
  hand.pose.matrix = sf::identity_at(hand.pose.position);
  hand.origin = hand.pose.position;
  hand.grip = true;
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("x").as_number() > 0.05);
  hand.grip = false;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").is_null());
  CHECK(listed.at("models").items()[0].at("sleeping").as_bool() == false);
  sf::Json rem = sf::Json::object();
  rem.set("id", sf::Json("grab-cube"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  sf::Json floor_spawn = sf::Json::object();
  floor_spawn.set("source", sf::Json("unit_cube"));
  floor_spawn.set("x", sf::Json(0.5));
  floor_spawn.set("y", sf::Json(0.1));
  floor_spawn.set("z", sf::Json(0.5));
  floor_spawn.set("scale", sf::Json(0.2));
  floor_spawn.set("physics", sf::Json(true));
  floor_spawn.set("id", sf::Json("sleep-cube"));
  CHECK(scene.spawn_3d_model(floor_spawn).at("ok").as_bool());
  sf::ControllerSample rest = resting_hand("left", {0.5f, 0.1f, 0.5f});
  rest.grip = false;
  rest.trigger_value = 0.f;
  rest.trigger = false;
  sf::mock_set_controllers(backend.get(), {rest});
  for (int i = 0; i < 90; ++i) scene.tick(dt);
  const int sends_resting = scene.scenegraph().mock_mailbox().send_count();
  for (int i = 0; i < 45; ++i) scene.tick(dt);
  CHECK(scene.scenegraph().mock_mailbox().send_count() == sends_resting);
  (void)sends_after_spawn;
  backend->shutdown();
  std::error_code grab_ec;
  std::filesystem::remove_all(cfg, grab_ec);
}

static void test_obj_aabb_pivot_and_surface_spawn() {
  auto near = [](float a, float b, float tol) { return std::fabs(a - b) <= tol; };
  const std::string dir = std::string("/tmp/sf-mcp-obj-test-") + std::to_string(getpid());
  std::filesystem::create_directories(dir + "/stock_widget");

  // 1. Center-pivoted real-size sphere (radius 0.0335 m, scale 1.0)
  const std::string ball_obj = dir + "/ball.obj";
  {
    std::ofstream out(ball_obj);
    out << "# centered mesh\n"
        << "v -0.0335 -0.0335 -0.0335\n"
        << "v  0.0335  0.0335  0.0335\n"
        << "vn 0 1 0\n"
        << "vt 0.5 0.5\n";
  }
  sf::MeshBounds bb = sf::compute_obj_bounds(ball_obj);
  CHECK(bb.valid);
  CHECK(near(bb.min.y, -0.0335f, 1e-4f));
  CHECK(near(bb.max.y, 0.0335f, 1e-4f));
  sf::Vec3 half{};
  float bottom_off = 0.f;
  sf::compute_model_collider(ball_obj, {1.f, 1.f, 1.f}, &half, &bottom_off);
  CHECK(near(half.x, 0.0335f, 1e-4f));
  CHECK(near(half.y, 0.0335f, 1e-4f));
  CHECK(near(bottom_off, 0.0335f, 1e-4f));

  // 2. Bottom-pivoted mesh (min_y = 0, max_y = 0.24, scale 0.5 -> height 0.12, bottom_offset_y = 0)
  const std::string mug_obj = dir + "/mug.obj";
  {
    std::ofstream out(mug_obj);
    out << "v -0.05 0.00 -0.05\n"
        << "v  0.05 0.24  0.05\n";
  }
  sf::compute_model_collider(mug_obj, {0.5f, 0.5f, 0.5f}, &half, &bottom_off);
  CHECK(near(half.x, 0.025f, 1e-4f));
  CHECK(near(half.y, 0.06f, 1e-4f));
  CHECK(near(bottom_off, 0.0f, 1e-5f));

  // 3. Stock rendermodel directory resolution (<stock_dir>/<name>/<name>.obj)
  const std::string stock_obj = dir + "/stock_widget/stock_widget.obj";
  {
    std::ofstream out(stock_obj);
    out << "v -1.0 -1.0 -1.0\nv 1.0 1.0 1.0\n";
  }
  CHECK(sf::resolve_obj_path("stock_widget", dir) == stock_obj);
  sf::compute_model_collider("stock_widget", {0.0335f, 0.0335f, 0.0335f}, &half, &bottom_off, dir);
  CHECK(near(half.y, 0.0335f, 1e-4f));
  CHECK(near(bottom_off, 0.0335f, 1e-4f));

  // 4. Fallback when file is unreadable
  sf::compute_model_collider(dir + "/missing.obj", {0.2f, 0.4f, 0.2f}, &half, &bottom_off);
  CHECK(near(half.x, 0.1f, 1e-4f));
  CHECK(near(half.y, 0.2f, 1e-4f));
  CHECK(near(bottom_off, 0.2f, 1e-4f));

  // 5. Pivot-aware physics landing on surface (both center-pivoted ball and bottom-pivoted mug)
  sf::PhysicsWorld world;
  world.floor_y = 0.f;
  sf::Surface desk;
  desk.id = "desk";
  desk.center = {0.f, 0.75f, -0.5f};
  desk.width_m = 1.2f;
  desk.depth_m = 0.8f;
  world.surfaces.push_back(desk);

  sf::PhysicsBody ball_body;
  ball_body.enabled = true;
  ball_body.position = {0.f, 0.95f, -0.5f};
  ball_body.half_extents = {0.0335f, 0.0335f, 0.0335f};
  ball_body.bottom_offset_y = 0.0335f;
  ball_body.has_bottom_offset = true;
  ball_body.restitution = 0.1f;
  for (int i = 0; i < 180; ++i) sf::physics_step(&ball_body, 1.f / 60.f, world, {});
  CHECK(ball_body.sleeping);
  CHECK(near(ball_body.position.y, 0.75f + 0.0335f, 0.005f));

  sf::PhysicsBody mug_body;
  mug_body.enabled = true;
  mug_body.position = {0.1f, 0.95f, -0.5f};
  mug_body.half_extents = {0.025f, 0.06f, 0.025f};
  mug_body.bottom_offset_y = 0.0f;
  mug_body.has_bottom_offset = true;
  mug_body.restitution = 0.1f;
  for (int i = 0; i < 180; ++i) sf::physics_step(&mug_body, 1.f / 60.f, world, {});
  CHECK(mug_body.sleeping);
  CHECK(near(mug_body.position.y, 0.75f, 0.005f));

  // 6. Scene::spawn_3d_model with surface_id (explicit, "nearest", and missing error)
  const std::string cfg = dir + "/cfg";
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  CHECK(backend->init(nullptr));
  sf::Scene scene(backend.get());

  // Missing surface_id returns error
  sf::Json bad_req = sf::Json::object();
  bad_req.set("source", sf::Json(ball_obj));
  bad_req.set("surface_id", sf::Json("nearest"));
  CHECK(!scene.spawn_3d_model(bad_req).at("ok").as_bool());

  // Register two surfaces (y_offset_m = 0 so surface.center.y == exact y)
  sf::Json s1 = sf::Json::object();
  s1.set("name", sf::Json("desk-near"));
  s1.set("x", sf::Json(0.0));
  s1.set("y", sf::Json(0.75));
  s1.set("z", sf::Json(-0.5));
  s1.set("y_offset_m", sf::Json(0.0));
  s1.set("width_m", sf::Json(1.0));
  s1.set("depth_m", sf::Json(0.6));
  s1.set("show_outline", sf::Json(false));
  sf::Json r_s1 = scene.mark_surface(s1);
  CHECK(r_s1.at("ok").as_bool());
  const std::string near_id = r_s1.at("id").as_string();

  sf::Json s2 = sf::Json::object();
  s2.set("name", sf::Json("desk-far"));
  s2.set("x", sf::Json(2.5));
  s2.set("y", sf::Json(0.90));
  s2.set("z", sf::Json(-2.5));
  s2.set("y_offset_m", sf::Json(0.0));
  s2.set("width_m", sf::Json(1.0));
  s2.set("depth_m", sf::Json(0.6));
  s2.set("show_outline", sf::Json(false));
  sf::Json r_s2 = scene.mark_surface(s2);
  CHECK(r_s2.at("ok").as_bool());
  const std::string far_id = r_s2.at("id").as_string();

  // Spawn center-pivoted ball on "nearest" -> lands at y = 0.75 + 0.0335
  sf::Json sp_ball = sf::Json::object();
  sp_ball.set("id", sf::Json("surf-ball"));
  sp_ball.set("source", sf::Json(ball_obj));
  sp_ball.set("scale", sf::Json(1.0));
  sp_ball.set("surface_id", sf::Json("nearest"));
  sf::Json r_ball = scene.spawn_3d_model(sp_ball);
  CHECK(r_ball.at("ok").as_bool());
  CHECK(r_ball.at("surface_id").as_string() == near_id);
  CHECK(near(static_cast<float>(r_ball.at("model").at("y").as_number()), 0.75f + 0.0335f, 1e-3f));
  CHECK(near(static_cast<float>(r_ball.at("model").at("bottom_offset_y").as_number()), 0.0335f, 1e-4f));

  // Spawn bottom-pivoted mug on explicit far surface with explicit x override -> y = 0.90 + 0.0
  sf::Json sp_mug = sf::Json::object();
  sp_mug.set("id", sf::Json("surf-mug"));
  sp_mug.set("source", sf::Json(mug_obj));
  sp_mug.set("scale", sf::Json(0.5));
  sp_mug.set("x", sf::Json(2.6));
  sp_mug.set("surface_id", sf::Json(far_id));
  sf::Json r_mug = scene.spawn_3d_model(sp_mug);
  CHECK(r_mug.at("ok").as_bool());
  CHECK(r_mug.at("surface_id").as_string() == far_id);
  CHECK(near(static_cast<float>(r_mug.at("model").at("x").as_number()), 2.6f, 1e-4f));
  CHECK(near(static_cast<float>(r_mug.at("model").at("y").as_number()), 0.90f, 1e-3f));
  CHECK(near(static_cast<float>(r_mug.at("model").at("bottom_offset_y").as_number()), 0.0f, 1e-4f));

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}


static void test_primary_bubble_scale_and_stack() {
  std::vector<sf::BubbleDrawItem> items;
  sf::BubbleDrawItem oldest;
  oldest.text = "Drawing callout...";
  oldest.kind = "thought";
  oldest.dim = 0.62f;
  items.push_back(oldest);
  sf::BubbleDrawItem mid;
  mid.text = "Placing lamp...";
  mid.kind = "reply";
  mid.dim = 0.81f;
  items.push_back(mid);
  sf::BubbleDrawItem newest;
  newest.text = "Hey!!";
  newest.kind = "thought";
  newest.newest = true;
  newest.dim = 1.f;
  items.push_back(newest);

  auto laid = sf::layout_cursor_bubbles(items);
  CHECK(laid.size() == 3u);
  // laid[0] is the newest (bottom-most) bubble.
  CHECK(laid[0].newest);
  CHECK(!laid[1].newest);
  CHECK(!laid[2].newest);
  // Primary bubble is larger than the older stacked bubbles.
  CHECK(laid[0].h > laid[1].h);
  CHECK(laid[0].h > laid[2].h);
  CHECK(laid[0].font_px > laid[1].font_px);
  CHECK(laid[0].font_px > laid[2].font_px);
  CHECK(laid[0].pad_x > laid[1].pad_x);
  CHECK(laid[0].pad_y > laid[1].pad_y);
  // Older bubbles keep the compact style.
  CHECK(laid[1].font_px <= 30);
  CHECK(laid[2].font_px <= 30);
  // Left-aligned with the primary bubble body.
  CHECK(laid[1].x == laid[0].x);
  CHECK(laid[2].x == laid[0].x);
  // Tight stack gaps.
  CHECK(laid[0].y - (laid[1].y + laid[1].h) == sf::kBubbleStackGapPx);
  CHECK(laid[1].y - (laid[2].y + laid[2].h) == sf::kBubbleStackGapPx);
  CHECK(sf::kBubbleStackGapPx <= 10);
  // Stack order: older bubbles sit above the primary, no overlap.
  CHECK(laid[1].y + laid[1].h <= laid[0].y);
  CHECK(laid[2].y + laid[2].h <= laid[1].y);
  CHECK(laid[2].y >= 0);
  // Short primary phrase stays a single plump line.
  CHECK(laid[0].lines.size() == 1u);
  CHECK(laid[0].w >= laid[0].h);
  // Tail room on the left of the primary bubble.
  CHECK(laid[0].x >= sf::kBubblePrimaryTailPx);

  // Primary bubble height relative to the cursor arrow (~0.65x-0.85x) at a
  // typical 1.4 m viewing distance, in world meters.
  const float dist = 1.4f;
  const float bubble_w_m = sf::bubble_overlay_width_m(dist);
  const float m_per_px = bubble_w_m / static_cast<float>(sf::kBubbleCanvasW);
  const float primary_h_m = static_cast<float>(laid[0].h) * m_per_px;
  auto cursor = sf::render_cursor_orb(320, "", 0.f);
  int top = cursor.height, bottom = -1;
  for (int y = 0; y < cursor.height; ++y) {
    for (int x = 0; x < cursor.width; ++x) {
      if (cursor.rgba[(static_cast<size_t>(y) * cursor.width + x) * 4 + 3] > 40) {
        top = std::min(top, y);
        bottom = std::max(bottom, y);
        break;
      }
    }
  }
  // Arrow body ends above the label band; measure the arrow only (rows < 275).
  int arrow_bottom = -1;
  for (int y = 0; y < std::min(cursor.height, 275); ++y) {
    for (int x = 0; x < cursor.width; ++x) {
      if (cursor.rgba[(static_cast<size_t>(y) * cursor.width + x) * 4 + 3] > 40) {
        arrow_bottom = y;
        break;
      }
    }
  }
  const float arrow_h_m =
      static_cast<float>(arrow_bottom - top + 1) / 320.f * sf::kCursorOverlayWidthM;
  const float ratio = primary_h_m / arrow_h_m;
  CHECK(ratio >= 0.40f);
  CHECK(ratio <= 0.90f);
  (void)bottom;

  auto tex = sf::render_cursor_bubbles(items);
  CHECK(tex.width == sf::kBubbleCanvasW);
  CHECK(tex.height == sf::kBubbleCanvasH);
  int opaque = 0;
  for (size_t i = 3; i < tex.rgba.size(); i += 4) {
    if (tex.rgba[i] > 80) ++opaque;
  }
  CHECK(opaque > 0);
  // Tail pixels exist left of the primary bubble body.
  int tail_px = 0;
  const int tail_row = laid[0].y + laid[0].h / 2;
  for (int x = 0; x < laid[0].x - 4; ++x) {
    if (tex.rgba[(static_cast<size_t>(tail_row) * tex.width + x) * 4 + 3] > 40) ++tail_px;
  }
  CHECK(tail_px > 4);
}

static void test_overlay_texture_unique_paths() {
  const long pid = 4242;
  sf::OverlayTextureFiles files;
  std::vector<std::string> paths;
  std::set<std::string> seen;
  std::set<std::string> live;
  for (int i = 0; i < 12; ++i) {
    const std::string path =
        sf::overlay_texture_png_path("steam.frame.mcp.cursor_bubbles", pid, files.next_seq());
    CHECK(seen.insert(path).second);  // never reused, unlike the old 2-slot flip
    CHECK(path.find("4242_") != std::string::npos);
    CHECK(path.size() > 4 && path.substr(path.size() - 4) == ".png");
    paths.push_back(path);
    live.insert(path);
    for (const std::string& stale : files.commit(path)) live.erase(stale);
    // At most the current upload plus one previous upload stay on disk.
    CHECK(live.size() <= 2u);
    CHECK(live.count(path) == 1u);
    if (i >= 1) CHECK(live.count(paths[static_cast<size_t>(i - 1)]) == 1u);
    if (i >= 2) CHECK(live.count(paths[static_cast<size_t>(i - 2)]) == 0u);
  }
  CHECK(files.current() == paths.back());
  CHECK(files.previous() == paths[paths.size() - 2]);
  auto remaining = files.release_all();
  CHECK(remaining.size() == 2u);
  CHECK(files.current().empty());
  // Sequence keeps increasing after release, so paths are never reused.
  const std::string after =
      sf::overlay_texture_png_path("steam.frame.mcp.cursor_bubbles", pid, files.next_seq());
  CHECK(seen.insert(after).second);
  // Different overlays get different paths for the same sequence.
  CHECK(sf::overlay_texture_png_path("a.b", pid, 3) != sf::overlay_texture_png_path("a/b", pid, 4));
  CHECK(sf::overlay_texture_png_path("k", pid, 1) != sf::overlay_texture_png_path("k", pid, 2));
}

static void test_cursor_bubbles() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  scene.tick(0.01f);

  sf::Json typing = sf::Json::object();
  typing.set("kind", sf::Json("typing"));
  sf::Json typed = scene.cursor_bubble(typing);
  CHECK(typed.at("ok").as_bool());
  CHECK(typed.at("active_count").as_int() == 1);
  CHECK(typed.at("bubbles").items()[0].at("kind").as_string() == "typing");
  CHECK(std::fabs(typed.at("bubbles").items()[0].at("ttl_s").as_number() - 15.0) < 1e-5);

  sf::Json thought = sf::Json::object();
  thought.set("kind", sf::Json("thought"));
  thought.set("text", sf::Json("looking around"));
  sf::Json thought_r = scene.cursor_bubble(thought);
  CHECK(thought_r.at("ok").as_bool());
  CHECK(thought_r.at("active_count").as_int() == 1);
  CHECK(thought_r.at("bubbles").items()[0].at("kind").as_string() == "thought");
  CHECK(std::fabs(thought_r.at("bubbles").items()[0].at("ttl_s").as_number() - 5.0) < 1e-5);

  sf::Json reply = sf::Json::object();
  reply.set("kind", sf::Json("reply"));
  reply.set("text", sf::Json("here is the answer"));
  sf::Json reply_r = scene.cursor_bubble(reply);
  CHECK(reply_r.at("ok").as_bool());
  CHECK(reply_r.at("active_count").as_int() == 2);
  CHECK(reply_r.at("bubbles").items()[0].at("kind").as_string() == "thought");
  CHECK(reply_r.at("bubbles").items()[1].at("kind").as_string() == "reply");
  CHECK(std::fabs(reply_r.at("bubbles").items()[1].at("ttl_s").as_number() - 12.0) < 1e-5);

  for (int i = 0; i < 4; ++i) {
    sf::Json extra = sf::Json::object();
    extra.set("text", sf::Json(std::string("stack ") + std::to_string(i)));
    extra.set("kind", sf::Json("reply"));
    scene.cursor_bubble(extra);
  }
  sf::Json stacked = scene.spatial_state();
  CHECK(stacked.at("cursor_bubbles").at("count").as_int() == 3);
  CHECK(stacked.at("cursor").at("bubble_count").as_int() == 3);
  const auto& stack_items = stacked.at("cursor_bubbles").at("bubbles").items();
  CHECK(stack_items.size() == 3u);
  CHECK(stack_items[0].at("text").as_string() == "stack 1");
  CHECK(stack_items[2].at("text").as_string() == "stack 3");

  scene.tick(0.016f);  // bubble overlay is created on the tick after cursor_bubble
  stacked = scene.spatial_state();
  bool saw_bubble_overlay = false;
  for (const auto& o : stacked.at("overlays").items()) {
    if (o.at("key").as_string() == "steam.frame.mcp.cursor_bubbles") {
      saw_bubble_overlay = true;
      CHECK(o.at("visible").as_bool());
    }
  }
  CHECK(saw_bubble_overlay);

  sf::Json fade_clear = sf::Json::object();
  fade_clear.set("clear", sf::Json(true));
  CHECK(scene.cursor_bubble(fade_clear).at("active_count").as_int() == 0);

  sf::Json fade = sf::Json::object();
  fade.set("text", sf::Json("fading"));
  fade.set("kind", sf::Json("reply"));
  fade.set("ttl_s", sf::Json(0.9));
  CHECK(scene.cursor_bubble(fade).at("ok").as_bool());
  scene.tick(0.01f);
  sf::Json full = scene.spatial_state();
  CHECK(full.at("cursor_bubbles").at("alpha").as_number() > 0.95);
  scene.tick(0.25f);
  sf::Json fading = scene.spatial_state();
  CHECK(fading.at("cursor_bubbles").at("count").as_int() == 1);
  CHECK(fading.at("cursor_bubbles").at("alpha").as_number() < 0.95);
  CHECK(fading.at("cursor_bubbles").at("alpha").as_number() > 0.5);

  sf::Json short_ttl = sf::Json::object();
  short_ttl.set("clear", sf::Json(true));
  scene.cursor_bubble(short_ttl);
  sf::Json brief = sf::Json::object();
  brief.set("text", sf::Json("bye"));
  brief.set("ttl_s", sf::Json(0.2));
  CHECK(scene.cursor_bubble(brief).at("active_count").as_int() == 1);
  scene.tick(0.05f);
  CHECK(scene.spatial_state().at("cursor_bubbles").at("count").as_int() == 1);
  scene.tick(0.3f);
  sf::Json gone = scene.spatial_state();
  CHECK(gone.at("cursor_bubbles").at("count").as_int() == 0);
  CHECK(gone.at("cursor_bubbles").at("visible").as_bool() == false);

  sf::Json glide = sf::Json::object();
  glide.set("x", sf::Json(0.2));
  glide.set("y", sf::Json(1.4));
  glide.set("z", sf::Json(-0.8));
  glide.set("duration_s", sf::Json(0.0));
  glide.set("thought", sf::Json("on the way"));
  glide.set("thought_ttl_s", sf::Json(4.0));
  sf::Json glided = scene.cursor_glide(glide);
  CHECK(glided.at("ok").as_bool());
  CHECK(glided.at("active_count").as_int() == 1);
  CHECK(glided.at("bubbles").items()[0].at("kind").as_string() == "thought");
  CHECK(glided.at("bubbles").items()[0].at("text").as_string() == "on the way");
  CHECK(std::fabs(glided.at("bubbles").items()[0].at("ttl_s").as_number() - 4.0) < 1e-5);

  sf::Json hidden = scene.cursor_hide();
  CHECK(hidden.at("ok").as_bool());
  CHECK(hidden.at("active_count").as_int() == 0);
  CHECK(scene.spatial_state().at("cursor_bubbles").at("count").as_int() == 0);

  backend->shutdown();
}


static void test_idle_ticks_skip_shm_allocating_calls() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  // The mock's default left hand holds the trigger, which now draws the laser
  // beam; idle means no trigger held.
  sf::ControllerSample idle_left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  sf::ControllerSample idle_right = resting_hand("right", {0.3f, 1.5f, -0.2f});
  sf::mock_set_controllers(backend.get(), {idle_left, idle_right});
  CHECK(sf::mock_reset_vr_stats(backend.get()));

  for (int i = 0; i < 120; ++i) scene.tick(0.016f);

  sf::MockVrStats stats;
  CHECK(sf::mock_vr_stats(backend.get(), &stats));
  CHECK(stats.overlay_texture_uploads == 0);
  CHECK(stats.overlay_creates == 0);
  CHECK(stats.overlay_destroys == 0);
  CHECK(stats.overlay_list_calls == 0);
  CHECK(stats.controller_hit_scans == 0);
  CHECK(stats.overlay_transform_sets == 0);
  CHECK(stats.overlay_show_calls == 0);
  CHECK(stats.overlay_alpha_sets == 0);
  CHECK(stats.overlay_width_sets == 0);
  CHECK(stats.chaperone_calls == 0);
  CHECK(stats.controller_calls == 120);
  CHECK(scene.scenegraph().mock_mailbox().send_count() == 0);
  CHECK(!scene.scenegraph().mock_mailbox().registered());

  sf::Json state = scene.spatial_state();
  CHECK(state.at("controllers").at("left").at("hit").is_object());
  CHECK(state.at("controllers").at("left").at("hit").at("overlay_key").as_string() ==
        "valve.steam.gamepadui.main");
  CHECK(sf::mock_vr_stats(backend.get(), &stats));
  CHECK(stats.overlay_list_calls >= 1);
  CHECK(stats.controller_hit_scans >= 1);
  backend->shutdown();
}

static void test_overlay_dirty_flags() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  // Idle checks below assume no trigger held (a held trigger draws the laser beam).
  sf::mock_set_controllers(backend.get(), {resting_hand("left", {-0.1f, 1.4f, -0.2f}),
                                          resting_hand("right", {0.3f, 1.5f, -0.2f})});

  sf::Json glide = sf::Json::object();
  glide.set("x", sf::Json(0.2));
  glide.set("y", sf::Json(1.4));
  glide.set("z", sf::Json(-0.8));
  glide.set("duration_s", sf::Json(0.0));
  CHECK(scene.cursor_glide(glide).at("ok").as_bool());

  sf::MockVrStats after_glide;
  CHECK(sf::mock_vr_stats(backend.get(), &after_glide));
  CHECK(after_glide.overlay_creates == 1);
  CHECK(after_glide.overlay_texture_uploads == 1);

  CHECK(sf::mock_reset_vr_stats(backend.get()));
  for (int i = 0; i < 30; ++i) scene.tick(0.016f);
  sf::MockVrStats idle;
  CHECK(sf::mock_vr_stats(backend.get(), &idle));
  CHECK(idle.overlay_texture_uploads == 0);
  CHECK(idle.overlay_creates == 0);
  CHECK(idle.overlay_transform_sets == 0);
  CHECK(idle.overlay_show_calls == 0);
  CHECK(idle.overlay_alpha_sets == 0);
  CHECK(idle.overlay_list_calls == 0);
  CHECK(idle.controller_hit_scans == 0);

  CHECK(sf::mock_reset_vr_stats(backend.get()));
  sf::Json status = sf::Json::object();
  status.set("x", sf::Json(0.2));
  status.set("y", sf::Json(1.4));
  status.set("z", sf::Json(-0.8));
  status.set("duration_s", sf::Json(0.0));
  status.set("status", sf::Json("thinking"));
  CHECK(scene.cursor_glide(status).at("ok").as_bool());
  sf::MockVrStats rebake;
  CHECK(sf::mock_vr_stats(backend.get(), &rebake));
  CHECK(rebake.overlay_texture_uploads == 1);
  CHECK(rebake.overlay_creates == 0);

  CHECK(sf::mock_reset_vr_stats(backend.get()));
  sf::Json same = sf::Json::object();
  same.set("x", sf::Json(0.2));
  same.set("y", sf::Json(1.4));
  same.set("z", sf::Json(-0.8));
  same.set("duration_s", sf::Json(0.0));
  same.set("status", sf::Json("thinking"));
  CHECK(scene.cursor_glide(same).at("ok").as_bool());
  sf::MockVrStats same_status;
  CHECK(sf::mock_vr_stats(backend.get(), &same_status));
  CHECK(same_status.overlay_texture_uploads == 0);
  CHECK(same_status.overlay_creates == 0);

  CHECK(sf::mock_reset_vr_stats(backend.get()));
  sf::PoseSample moved;
  moved.valid = true;
  moved.position = {0.4f, 1.6f, 0.2f};
  moved.matrix = sf::identity_at(moved.position);
  moved.orientation = sf::mat_to_quat(moved.matrix);
  CHECK(sf::mock_set_hmd(backend.get(), moved));
  scene.tick(0.016f);
  sf::MockVrStats moved_stats;
  CHECK(sf::mock_vr_stats(backend.get(), &moved_stats));
  CHECK(moved_stats.overlay_transform_sets >= 1);
  // The "thinking" status was routed to a speech bubble, whose overlay is
  // created on a tick after the glide.
  CHECK(moved_stats.overlay_creates <= 1);

  CHECK(sf::mock_reset_vr_stats(backend.get()));
  sf::Json bubble = sf::Json::object();
  bubble.set("kind", sf::Json("reply"));
  bubble.set("text", sf::Json("hello"));
  CHECK(scene.cursor_bubble(bubble).at("ok").as_bool());
  sf::MockVrStats bubbled;
  CHECK(sf::mock_vr_stats(backend.get(), &bubbled));
  // cursor_bubble only enqueues; raster + upload happen on the next tick.
  CHECK(bubbled.overlay_texture_uploads == 0);
  CHECK(bubbled.overlay_creates == 0);
  scene.tick(0.016f);
  CHECK(sf::mock_vr_stats(backend.get(), &bubbled));
  CHECK(bubbled.overlay_texture_uploads == 1);
  // Bubble overlay already exists because the earlier status became a bubble.
  CHECK(bubbled.overlay_creates == 0);

  CHECK(sf::mock_reset_vr_stats(backend.get()));
  for (int i = 0; i < 20; ++i) scene.tick(0.016f);
  sf::MockVrStats bubble_idle;
  CHECK(sf::mock_vr_stats(backend.get(), &bubble_idle));
  CHECK(bubble_idle.overlay_texture_uploads == 0);
  CHECK(bubble_idle.overlay_creates == 0);
  CHECK(bubble_idle.overlay_list_calls == 0);
  CHECK(bubble_idle.controller_hit_scans == 0);
  CHECK(scene.scenegraph().mock_mailbox().send_count() == 0);

  backend->shutdown();
}

static void test_ray_trigger_model_and_cursor_drag() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-raydrag-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const float dt = 1.f / 60.f;

  // Idle hands so default mock trigger does not steal the grab.
  sf::ControllerSample idle = resting_hand("left", {-0.4f, 1.4f, 0.2f});
  sf::mock_set_controllers(backend.get(), {idle});

  sf::Json spawn_static = sf::Json::object();
  spawn_static.set("source", sf::Json("unit_cube"));
  spawn_static.set("id", sf::Json("static-cube"));
  spawn_static.set("x", sf::Json(0.0));
  spawn_static.set("y", sf::Json(1.4));
  spawn_static.set("z", sf::Json(-1.0));
  spawn_static.set("scale", sf::Json(0.2));
  spawn_static.set("physics", sf::Json(false));
  CHECK(scene.spawn_3d_model(spawn_static).at("ok").as_bool());

  sf::Vec3 cube_pos{0.f, 1.4f, -1.f};
  sf::ControllerSample ray = aiming_hand("right", {0.f, 1.4f, 0.f}, cube_pos, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  sf::Json listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").as_string() == "right");

  const sf::Vec3 moved_origin{0.3f, 1.5f, 0.1f};
  const sf::Vec3 moved_aim = moved_origin + sf::Vec3{0.f, 0.f, -1.f};
  ray = aiming_hand("right", moved_origin, moved_aim, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("x").as_number() > 0.15);
  CHECK(listed.at("models").items()[0].at("grabbed_by").as_string() == "right");
  const double held_x = listed.at("models").items()[0].at("x").as_number();
  const double held_y = listed.at("models").items()[0].at("y").as_number();
  const double held_z = listed.at("models").items()[0].at("z").as_number();

  ray.trigger_value = 0.f;
  ray.trigger = false;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 12; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").is_null());
  CHECK(std::fabs(listed.at("models").items()[0].at("x").as_number() - held_x) < 0.02);
  CHECK(std::fabs(listed.at("models").items()[0].at("y").as_number() - held_y) < 0.02);
  CHECK(std::fabs(listed.at("models").items()[0].at("z").as_number() - held_z) < 0.02);

  sf::Json rem = sf::Json::object();
  rem.set("id", sf::Json("static-cube"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  sf::Json spawn_phys = sf::Json::object();
  spawn_phys.set("source", sf::Json("unit_cube"));
  spawn_phys.set("id", sf::Json("phys-ray"));
  spawn_phys.set("x", sf::Json(0.0));
  spawn_phys.set("y", sf::Json(1.2));
  spawn_phys.set("z", sf::Json(-0.8));
  spawn_phys.set("scale", sf::Json(0.2));
  spawn_phys.set("physics", sf::Json(true));
  CHECK(scene.spawn_3d_model(spawn_phys).at("ok").as_bool());

  sf::Vec3 phys_pos{0.f, 1.2f, -0.8f};
  ray = aiming_hand("right", {0.f, 1.2f, 0.2f}, phys_pos, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").as_string() == "right");
  const double grab_y = listed.at("models").items()[0].at("y").as_number();
  // Gravity is paused while the trigger holds the body.
  for (int i = 0; i < 30; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").as_string() == "right");
  CHECK(std::fabs(listed.at("models").items()[0].at("y").as_number() - grab_y) < 0.03);

  sf::Vec3 toss_origin = ray.origin;
  for (int i = 0; i < 6; ++i) {
    toss_origin = toss_origin + sf::Vec3{0.04f, 0.03f, 0.f};
    ray = aiming_hand("right", toss_origin, toss_origin + sf::Vec3{0.f, 0.f, -1.f}, 1.f);
    sf::mock_set_controllers(backend.get(), {idle, ray});
    scene.tick(dt);
  }
  ray.trigger_value = 0.f;
  ray.trigger = false;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").is_null());
  CHECK(listed.at("models").items()[0].at("sleeping").as_bool() == false);
  CHECK(listed.at("models").items()[0].at("velocity").items()[0].as_number() > 0.2);
  CHECK(listed.at("models").items()[0].at("velocity").items()[1].as_number() > 0.1);

  rem.set("id", sf::Json("phys-ray"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  // Cursor overlay: grab cancels an in-flight glide and parks the orb.
  sf::Json place = sf::Json::object();
  place.set("x", sf::Json(0.0));
  place.set("y", sf::Json(1.4));
  place.set("z", sf::Json(-0.7));
  place.set("duration_s", sf::Json(0.0));
  CHECK(scene.cursor_glide(place).at("ok").as_bool());
  sf::Json glide = sf::Json::object();
  glide.set("x", sf::Json(0.5));
  glide.set("y", sf::Json(1.4));
  glide.set("z", sf::Json(-0.7));
  glide.set("duration_s", sf::Json(2.0));
  CHECK(scene.cursor_glide(glide).at("ok").as_bool());
  CHECK(scene.cursor_state().at("gliding").as_bool());
  CHECK(scene.cursor_state().at("visible").as_bool());

  const sf::Json cursor_json = scene.cursor_state();
  const sf::Json& live = cursor_json.at("position");
  const sf::Vec3 cursor_now{static_cast<float>(live.at("x").as_number()),
                            static_cast<float>(live.at("y").as_number()),
                            static_cast<float>(live.at("z").as_number())};
  ray = aiming_hand("right", cursor_now + sf::Vec3{0.f, 0.f, 0.9f}, cursor_now, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  CHECK(scene.cursor_state().at("gliding").as_bool() == false);
  CHECK(scene.cursor_state().at("dragging").as_bool());
  CHECK(scene.cursor_state().at("dragged_by").as_string() == "right");
  CHECK(scene.cursor_state().at("visible").as_bool());
  CHECK(scene.cursor_state().at("alpha").as_number() > 0.9);

  const sf::Vec3 park_origin{0.35f, 1.55f, 0.0f};
  ray = aiming_hand("right", park_origin, park_origin + sf::Vec3{0.f, 0.f, -1.f}, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  const double parked_x = scene.cursor_state().at("position").at("x").as_number();
  CHECK(parked_x > 0.2);
  CHECK(scene.cursor_state().at("visible").as_bool());

  ray.trigger_value = 0.f;
  ray.trigger = false;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  scene.tick(dt);
  CHECK(scene.cursor_state().at("visible").as_bool());
  CHECK(scene.cursor_state().at("dragging").as_bool() == false);
  CHECK(scene.cursor_state().at("dragged_by").is_null());
  CHECK(std::fabs(scene.cursor_state().at("position").at("x").as_number() - parked_x) < 0.05);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static const sf::Json* overlay_by_key(const sf::Json& spatial, const char* key) {
  for (const auto& o : spatial.at("overlays").items()) {
    if (o.at("key").as_string() == key) return &o;
  }
  return nullptr;
}

static void test_cursor_always_on_top_and_laser_drag() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-cursor-top-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const float dt = 1.f / 60.f;
  sf::ControllerSample idle = resting_hand("left", {-0.4f, 1.4f, 0.2f});
  sf::mock_set_controllers(backend.get(), {idle});

  sf::Json place = sf::Json::object();
  place.set("x", sf::Json(0.0));
  place.set("y", sf::Json(1.4));
  place.set("z", sf::Json(-0.7));
  place.set("duration_s", sf::Json(0.0));
  CHECK(scene.cursor_glide(place).at("ok").as_bool());

  sf::Json call = sf::Json::object();
  call.set("id", sf::Json("callout-top"));
  call.set("title", sf::Json("Card"));
  call.set("body", sf::Json("in the way"));
  call.set("x", sf::Json(0.55));
  call.set("y", sf::Json(1.4));
  call.set("z", sf::Json(-1.05));
  call.set("move_cursor", sf::Json(false));
  CHECK(scene.draw_callout(call).at("ok").as_bool());

  sf::Json thought = sf::Json::object();
  thought.set("kind", sf::Json("thought"));
  thought.set("text", sf::Json("parking here"));
  thought.set("ttl_s", sf::Json(30.0));
  CHECK(scene.cursor_bubble(thought).at("ok").as_bool());
  scene.tick(dt);

  sf::Json spatial = scene.spatial_state();
  const sf::Json* cursor_ov = overlay_by_key(spatial, "steam.frame.mcp.cursor");
  const sf::Json* bubble_ov = overlay_by_key(spatial, "steam.frame.mcp.cursor_bubbles");
  const sf::Json* callout_ov = overlay_by_key(spatial, "steam.frame.mcp.callout-top");
  CHECK(cursor_ov != nullptr);
  CHECK(bubble_ov != nullptr);
  CHECK(callout_ov != nullptr);
  if (cursor_ov && bubble_ov && callout_ov) {
    CHECK(cursor_ov->at("sort_order").as_int() == static_cast<int>(sf::kMcpCursorSortOrder));
    CHECK(bubble_ov->at("sort_order").as_int() == static_cast<int>(sf::kMcpCursorSortOrder));
    CHECK(callout_ov->at("sort_order").as_int() == static_cast<int>(sf::kMcpOverlaySortOrder));
    CHECK(cursor_ov->at("sort_order").as_int() > callout_ov->at("sort_order").as_int());
    CHECK(cursor_ov->at("flags").as_int() & sf::kOverlayFlagSortWithNonSceneOverlays);
    CHECK(bubble_ov->at("flags").as_int() & sf::kOverlayFlagSortWithNonSceneOverlays);
    CHECK(callout_ov->at("flags").as_int() & sf::kOverlayFlagSortWithNonSceneOverlays);
    CHECK(cursor_ov->at("steam_frame_flags").as_number() >=
          static_cast<double>(sf::kSteamFrameOverlayNoDepthTest));
    CHECK(bubble_ov->at("steam_frame_flags").as_number() >=
          static_cast<double>(sf::kSteamFrameOverlayNoDepthTest));
    CHECK(bubble_ov->at("visible").as_bool());
  }

  sf::Json glide = sf::Json::object();
  glide.set("x", sf::Json(0.85));
  glide.set("y", sf::Json(1.4));
  glide.set("z", sf::Json(-0.7));
  glide.set("duration_s", sf::Json(2.0));
  CHECK(scene.cursor_glide(glide).at("ok").as_bool());
  CHECK(scene.cursor_state().at("gliding").as_bool());
  scene.tick(dt);

  spatial = scene.spatial_state();
  bubble_ov = overlay_by_key(spatial, "steam.frame.mcp.cursor_bubbles");
  CHECK(bubble_ov != nullptr);
  sf::Vec3 bubble_pos{0.f, 1.5f, -0.7f};
  if (bubble_ov) {
    const auto& p = bubble_ov->at("pose").at("position");
    bubble_pos.x = static_cast<float>(p.at("x").as_number());
    bubble_pos.y = static_cast<float>(p.at("y").as_number());
    bubble_pos.z = static_cast<float>(p.at("z").as_number());
  }
  const sf::Json cursor_before = scene.cursor_state();
  const sf::Vec3 cursor_now{
      static_cast<float>(cursor_before.at("position").at("x").as_number()),
      static_cast<float>(cursor_before.at("position").at("y").as_number()),
      static_cast<float>(cursor_before.at("position").at("z").as_number())};
  // Aim at the thought bubble, not the orb center.
  CHECK(sf::length(bubble_pos - cursor_now) > sf::cursor_overlay_hit_radius(sf::kCursorOverlayWidthM));

  sf::ControllerSample ray =
      aiming_hand("right", bubble_pos + sf::Vec3{0.f, 0.f, 0.9f}, bubble_pos, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  CHECK(scene.cursor_state().at("gliding").as_bool() == false);
  CHECK(scene.cursor_state().at("dragging").as_bool());
  CHECK(scene.cursor_state().at("dragged_by").as_string() == "right");
  CHECK(scene.spatial_state().at("cursor").at("dragging").as_bool());
  CHECK(scene.spatial_state().at("cursor").at("dragged_by").as_string() == "right");
  CHECK(scene.cursor_state().at("visible").as_bool());
  CHECK(scene.cursor_state().at("alpha").as_number() > 0.9);

  const sf::Vec3 park_origin{0.4f, 1.55f, 0.1f};
  ray = aiming_hand("right", park_origin, park_origin + sf::Vec3{0.f, 0.f, -1.f}, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  const double parked_x = scene.cursor_state().at("position").at("x").as_number();
  CHECK(parked_x > 0.2);
  spatial = scene.spatial_state();
  bubble_ov = overlay_by_key(spatial, "steam.frame.mcp.cursor_bubbles");
  CHECK(bubble_ov != nullptr);
  if (bubble_ov) {
    CHECK(bubble_ov->at("pose").at("position").at("x").as_number() > 0.2);
  }

  ray.trigger_value = 0.f;
  ray.trigger = false;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  scene.tick(dt);
  CHECK(scene.cursor_state().at("visible").as_bool());
  CHECK(std::fabs(scene.cursor_state().at("position").at("x").as_number() - parked_x) < 0.05);
  CHECK(scene.cursor_state().at("gliding").as_bool() == false);
  CHECK(scene.cursor_state().at("dragging").as_bool() == false);
  CHECK(scene.cursor_state().at("dragged_by").is_null());

  backend->shutdown();
  std::error_code ec2;
  std::filesystem::remove_all(cfg, ec2);
}

static sf::Json spawn_cube(sf::Scene* scene, const char* id, sf::Vec3 pos, bool physics) {
  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_cube"));
  spawn.set("id", sf::Json(id));
  spawn.set("x", sf::Json(pos.x));
  spawn.set("y", sf::Json(pos.y));
  spawn.set("z", sf::Json(pos.z));
  spawn.set("scale", sf::Json(0.2));
  spawn.set("physics", sf::Json(physics));
  return scene->spawn_3d_model(spawn);
}

static const sf::Json& model_by_id(const sf::Json& listed, const char* id) {
  for (const auto& m : listed.at("models").items()) {
    if (m.at("id").as_string() == id) return m;
  }
  return listed.at("models").items()[0];
}

static void test_cursor_laser_grab_stick_and_priority() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-cursor-grab-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const float dt = 1.f / 60.f;
  sf::ControllerSample idle = resting_hand("left", {-0.5f, 1.4f, 0.3f});

  sf::Json place = sf::Json::object();
  place.set("x", sf::Json(0.0));
  place.set("y", sf::Json(1.4));
  place.set("z", sf::Json(-0.8));
  place.set("duration_s", sf::Json(0.0));
  place.set("idle_timeout_s", sf::Json(0.15));
  place.set("fade_duration_s", sf::Json(0.05));
  CHECK(scene.cursor_glide(place).at("ok").as_bool());
  CHECK(scene.cursor_state().at("dragging").as_bool() == false);
  CHECK(scene.cursor_state().at("dragged_by").is_null());

  sf::Json thought = sf::Json::object();
  thought.set("kind", sf::Json("thought"));
  thought.set("text", sf::Json("hold this"));
  thought.set("ttl_s", sf::Json(30.0));
  CHECK(scene.cursor_bubble(thought).at("ok").as_bool());
  scene.tick(dt);

  // Off-center aim still grabs thanks to the padded hit sphere/quad.
  const sf::Vec3 cursor0{0.f, 1.4f, -0.8f};
  sf::ControllerSample ray =
      aiming_hand("right", cursor0 + sf::Vec3{0.12f, 0.f, 0.9f}, cursor0 + sf::Vec3{0.12f, 0.f, 0.f},
                  1.f);
  const int haptics_before = sf::mock_haptic_count(backend.get());
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  CHECK(scene.cursor_state().at("dragging").as_bool());
  CHECK(scene.cursor_state().at("dragged_by").as_string() == "right");
  CHECK(sf::mock_haptic_count(backend.get()) > haptics_before);

  // Concurrent cursor_glide must not yank the orb off the laser.
  sf::Json fight = sf::Json::object();
  fight.set("x", sf::Json(-0.8));
  fight.set("y", sf::Json(1.4));
  fight.set("z", sf::Json(-0.8));
  fight.set("duration_s", sf::Json(2.0));
  CHECK(scene.cursor_glide(fight).at("ok").as_bool());
  CHECK(scene.cursor_state().at("gliding").as_bool() == false);
  CHECK(scene.cursor_state().at("dragging").as_bool());

  // Stick Y pushes the grabbed cursor farther along the ray.
  const double dist0 = scene.cursor_state().at("position").at("z").as_number();
  ray.stick_y = 1.f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 30; ++i) scene.tick(dt);
  const double dist_far = scene.cursor_state().at("position").at("z").as_number();
  CHECK(dist_far < dist0 - 0.15);

  sf::Json spatial = scene.spatial_state();
  const sf::Json* bubble_ov = overlay_by_key(spatial, "steam.frame.mcp.cursor_bubbles");
  CHECK(bubble_ov != nullptr);
  if (bubble_ov) {
    CHECK(bubble_ov->at("pose").at("position").at("z").as_number() < dist0 - 0.10);
  }

  sf::Json clear_bubbles = sf::Json::object();
  clear_bubbles.set("clear", sf::Json(true));
  CHECK(scene.cursor_bubble(clear_bubbles).at("ok").as_bool());

  // Idle auto-hide stays paused while the trigger is held.
  for (int i = 0; i < 40; ++i) scene.tick(dt);
  CHECK(scene.cursor_state().at("visible").as_bool());
  CHECK(scene.cursor_state().at("alpha").as_number() > 0.9);

  const sf::Vec3 park_origin{0.45f, 1.5f, 0.1f};
  ray = aiming_hand("right", park_origin, park_origin + sf::Vec3{0.f, 0.f, -1.f}, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  const double parked_x = scene.cursor_state().at("position").at("x").as_number();
  CHECK(parked_x > 0.25);

  ray.trigger_value = 0.f;
  ray.trigger = false;
  ray.stick_y = 0.f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  CHECK(scene.cursor_state().at("dragging").as_bool() == false);
  CHECK(scene.cursor_state().at("dragged_by").is_null());
  CHECK(std::fabs(scene.cursor_state().at("position").at("x").as_number() - parked_x) < 0.05);

  // After release, an explicit glide works again.
  sf::Json after = sf::Json::object();
  after.set("x", sf::Json(-0.3));
  after.set("y", sf::Json(1.4));
  after.set("z", sf::Json(-0.9));
  after.set("duration_s", sf::Json(0.0));
  CHECK(scene.cursor_glide(after).at("ok").as_bool());
  CHECK(std::fabs(scene.cursor_state().at("position").at("x").as_number() + 0.3) < 0.02);

  CHECK(scene.cursor_hide().at("ok").as_bool());

  // Closer model wins; a closer cursor overlay wins over a farther model.
  CHECK(spawn_cube(&scene, "near-cube", {0.f, 1.4f, -0.5f}, false).at("ok").as_bool());
  place.set("x", sf::Json(0.0));
  place.set("y", sf::Json(1.4));
  place.set("z", sf::Json(-1.2));
  place.set("duration_s", sf::Json(0.0));
  CHECK(scene.cursor_glide(place).at("ok").as_bool());
  sf::Vec3 aim_from{0.f, 1.4f, 0.2f};
  ray = aiming_hand("right", aim_from, {0.f, 1.4f, -1.2f}, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  sf::Json listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "near-cube").at("grabbed_by").as_string() == "right");
  CHECK(scene.cursor_state().at("dragging").as_bool() == false);

  ray.trigger_value = 0.f;
  ray.trigger = false;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);

  sf::Json rem = sf::Json::object();
  rem.set("id", sf::Json("near-cube"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  CHECK(spawn_cube(&scene, "far-cube", {0.f, 1.4f, -1.5f}, false).at("ok").as_bool());
  place.set("z", sf::Json(-0.55));
  CHECK(scene.cursor_glide(place).at("ok").as_bool());
  ray = aiming_hand("right", aim_from, {0.f, 1.4f, -1.5f}, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "far-cube").at("grabbed_by").is_null());
  CHECK(scene.cursor_state().at("dragging").as_bool());
  CHECK(scene.cursor_state().at("dragged_by").as_string() == "right");

  ray.trigger_value = 0.f;
  ray.trigger = false;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_analog_grip_gesture_grab() {
  const float dt = 1.f / 60.f;

  // Helper: analog engage/release hysteresis with no chatter in the dead band.
  sf::GripGestureState analog;
  CHECK(!sf::update_grip_gesture(&analog, 0.5f, false));
  CHECK(!analog.held);
  CHECK(sf::update_grip_gesture(&analog, 0.6f, false));
  CHECK(analog.held);
  CHECK(!analog.used_binary_fallback);
  CHECK(analog.saw_analog);
  CHECK(sf::update_grip_gesture(&analog, 0.45f, true));
  CHECK(analog.held);
  CHECK(sf::update_grip_gesture(&analog, 0.41f, true));
  CHECK(analog.held);
  CHECK(!sf::update_grip_gesture(&analog, 0.4f, true));
  CHECK(!analog.held);
  CHECK(!sf::update_grip_gesture(&analog, 0.55f, true));
  CHECK(!analog.held);
  CHECK(sf::update_grip_gesture(&analog, 0.6f, true));
  CHECK(analog.held);
  CHECK(!sf::update_grip_gesture(&analog, 0.2f, true));
  CHECK(!analog.held);
  // Click remaining after analog squeeze must not re-engage binary fallback.
  CHECK(!sf::update_grip_gesture(&analog, 0.0f, true));
  CHECK(!analog.held);

  // Helper: per-hand state does not cross-talk.
  sf::GripGestureState left_g;
  sf::GripGestureState right_g;
  CHECK(sf::update_grip_gesture(&left_g, 0.7f, false));
  CHECK(sf::update_grip_gesture(&left_g, 0.5f, false));
  CHECK(!sf::update_grip_gesture(&right_g, 0.5f, false));
  CHECK(left_g.held);
  CHECK(!right_g.held);
  CHECK(!sf::update_grip_gesture(&right_g, 0.3f, false));
  CHECK(sf::update_grip_gesture(&left_g, 0.5f, false));

  // Helper: binary click fallback for mocks / non-analog controllers.
  sf::GripGestureState binary;
  CHECK(!sf::update_grip_gesture(&binary, 0.0f, false));
  CHECK(sf::update_grip_gesture(&binary, 0.0f, true));
  CHECK(binary.held);
  CHECK(binary.used_binary_fallback);
  CHECK(!binary.saw_analog);
  CHECK(sf::update_grip_gesture(&binary, 0.0f, true));
  CHECK(binary.held);
  CHECK(!sf::update_grip_gesture(&binary, 0.0f, false));
  CHECK(!binary.held);

  // physics_step: analog squeeze grabs, binary click still works, analog below
  // engage does not.
  sf::PhysicsWorld world;
  world.floor_y = 0.f;
  world.chaperone = sf::chaperone_from_play_area(4.f, 4.f);
  auto make_body = []() {
    sf::PhysicsBody b;
    b.enabled = true;
    b.position = {0.f, 1.0f, 0.f};
    b.half_extents = {0.1f, 0.1f, 0.1f};
    b.rotation = {1.f, 0.f, 0.f, 0.f};
    return b;
  };
  auto make_hand = []() {
    sf::ControllerKinematic h;
    h.connected = true;
    h.role = "right";
    h.position = {0.02f, 1.0f, 0.0f};
    h.orientation = {1.f, 0.f, 0.f, 0.f};
    return h;
  };

  sf::PhysicsBody analog_body = make_body();
  sf::ControllerKinematic analog_hand = make_hand();
  analog_hand.grip_value = 0.7f;
  analog_hand.grip = false;
  CHECK(sf::controller_wants_grab(analog_hand));
  sf::physics_step(&analog_body, dt, world, {analog_hand});
  CHECK(analog_body.grabbed_by == "right");
  analog_hand.grip_value = 0.5f;
  analog_hand.grip_held = true;
  sf::physics_step(&analog_body, dt, world, {analog_hand});
  CHECK(analog_body.grabbed_by == "right");
  analog_hand.grip_value = 0.3f;
  analog_hand.grip_held = false;
  analog_hand.grip = true;  // Frame click stays down past analog release.
  CHECK(!sf::controller_wants_grab(analog_hand));
  sf::physics_step(&analog_body, dt, world, {analog_hand});
  CHECK(analog_body.grabbed_by.empty());

  sf::PhysicsBody mid = make_body();
  sf::ControllerKinematic mid_hand = make_hand();
  mid_hand.grip_value = 0.5f;
  mid_hand.grip = true;
  CHECK(!sf::controller_wants_grab(mid_hand));
  sf::physics_step(&mid, dt, world, {mid_hand});
  CHECK(mid.grabbed_by.empty());

  sf::PhysicsBody click_body = make_body();
  sf::ControllerKinematic click_hand = make_hand();
  click_hand.grip = true;
  click_hand.grip_value = 0.f;
  CHECK(sf::controller_wants_grab(click_hand));
  sf::physics_step(&click_body, dt, world, {click_hand});
  CHECK(click_body.grabbed_by == "right");
  click_hand.grip = false;
  sf::physics_step(&click_body, dt, world, {click_hand});
  CHECK(click_body.grabbed_by.empty());

  const std::string cfg = std::string("/tmp/sf-mcp-native-grip-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::ControllerSample idle = resting_hand("left", {-0.5f, 1.4f, 0.3f});

  // Analog proximity grab + throw, and hysteresis through Scene ticks.
  CHECK(spawn_cube(&scene, "grip-near", {0.f, 1.0f, 0.f}, true).at("ok").as_bool());
  sf::ControllerSample hand = resting_hand("right", {0.0f, 1.0f, 0.0f});
  hand.grip_value = 0.5f;
  hand.grip = true;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  sf::Json listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "grip-near").at("grabbed_by").is_null());

  hand.grip_value = 0.75f;
  hand.grip = true;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "grip-near").at("grabbed_by").as_string() == "right");
  CHECK(model_by_id(listed, "grip-near").at("ray_grabbed").as_bool() == false);
  CHECK(sf::mock_haptic_count(backend.get()) >= 1);

  hand.grip_value = 0.5f;
  hand.grip = true;
  hand.pose.position = {0.2f, 1.1f, 0.0f};
  hand.pose.matrix = sf::identity_at(hand.pose.position);
  hand.origin = hand.pose.position;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "grip-near").at("grabbed_by").as_string() == "right");
  CHECK(model_by_id(listed, "grip-near").at("x").as_number() > 0.08);

  hand.grip_value = 0.25f;
  hand.grip = true;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "grip-near").at("grabbed_by").is_null());
  CHECK(model_by_id(listed, "grip-near").at("sleeping").as_bool() == false);

  sf::Json rem = sf::Json::object();
  rem.set("id", sf::Json("grip-near"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  // Analog grip ray-grabs a distant spawned model; cursor stays trigger-only.
  CHECK(spawn_cube(&scene, "grip-far", {0.f, 1.4f, -1.0f}, false).at("ok").as_bool());
  sf::Json place = sf::Json::object();
  place.set("x", sf::Json(0.6));
  place.set("y", sf::Json(1.4));
  place.set("z", sf::Json(-0.7));
  place.set("duration_s", sf::Json(0.0));
  CHECK(scene.cursor_glide(place).at("ok").as_bool());
  const double cursor_x0 = scene.cursor_state().at("position").at("x").as_number();

  sf::Vec3 cube_pos{0.f, 1.4f, -1.f};
  sf::ControllerSample ray = aiming_hand("right", {0.f, 1.4f, 0.f}, cube_pos, 0.f);
  ray.grip_value = 0.8f;
  ray.grip = false;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "grip-far").at("grabbed_by").as_string() == "right");
  CHECK(model_by_id(listed, "grip-far").at("ray_grabbed").as_bool());
  CHECK(std::fabs(scene.cursor_state().at("position").at("x").as_number() - cursor_x0) < 0.02);

  const sf::Vec3 moved_origin{0.3f, 1.5f, 0.1f};
  ray = aiming_hand("right", moved_origin, moved_origin + sf::Vec3{0.f, 0.f, -1.f}, 0.f);
  ray.grip_value = 0.8f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "grip-far").at("x").as_number() > 0.15);
  CHECK(model_by_id(listed, "grip-far").at("grabbed_by").as_string() == "right");

  ray.grip_value = 0.2f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "grip-far").at("grabbed_by").is_null());
  CHECK(model_by_id(listed, "grip-far").at("ray_grabbed").as_bool() == false);

  // Grip aimed at the cursor overlay must not start a cursor drag.
  const sf::Json cursor_json = scene.cursor_state();
  const sf::Json& live = cursor_json.at("position");
  const sf::Vec3 cursor_now{static_cast<float>(live.at("x").as_number()),
                            static_cast<float>(live.at("y").as_number()),
                            static_cast<float>(live.at("z").as_number())};
  ray = aiming_hand("right", cursor_now + sf::Vec3{0.f, 0.f, 0.9f}, cursor_now, 0.f);
  ray.grip_value = 0.85f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  CHECK(std::fabs(scene.cursor_state().at("position").at("x").as_number() - cursor_now.x) < 0.03);

  rem.set("id", sf::Json("grip-far"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  // Input-matched release: trigger-started drag ignores later grip, and vice versa.
  CHECK(spawn_cube(&scene, "match-cube", {0.f, 1.3f, -0.9f}, false).at("ok").as_bool());
  sf::Vec3 match_pos{0.f, 1.3f, -0.9f};
  ray = aiming_hand("right", {0.f, 1.3f, 0.2f}, match_pos, 1.f);
  ray.grip_value = 0.f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "match-cube").at("grabbed_by").as_string() == "right");
  CHECK(model_by_id(listed, "match-cube").at("ray_grabbed").as_bool());

  ray.grip_value = 0.9f;
  ray.trigger_value = 1.f;
  ray.trigger = true;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  // Release the initiating trigger while grip stays squeezed, but aim away so
  // the remaining grip cannot immediately start a new drag.
  ray = aiming_hand("right", {0.f, 1.3f, 0.2f}, {0.f, 1.3f, 2.f}, 0.f);
  ray.grip_value = 0.9f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "match-cube").at("grabbed_by").is_null());

  ray = aiming_hand("right", {0.f, 1.3f, 0.2f}, match_pos, 0.f);
  ray.grip_value = 0.85f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "match-cube").at("grabbed_by").as_string() == "right");

  ray.trigger_value = 1.f;
  ray.trigger = true;
  ray.grip_value = 0.85f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  ray = aiming_hand("right", {0.f, 1.3f, 0.2f}, {0.f, 1.3f, 2.f}, 1.f);
  ray.grip_value = 0.15f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "match-cube").at("grabbed_by").is_null());

  rem.set("id", sf::Json("match-cube"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  // Direct proximity grab wins over ray grab when the hand is inside reach.
  CHECK(spawn_cube(&scene, "near-phys", {0.f, 1.0f, 0.f}, true).at("ok").as_bool());
  CHECK(spawn_cube(&scene, "far-ray", {0.f, 1.0f, -1.0f}, false).at("ok").as_bool());
  hand = resting_hand("right", {0.0f, 1.0f, 0.0f});
  hand.direction = {0.f, 0.f, -1.f};
  hand.grip_value = 0.8f;
  hand.grip = false;
  hand.trigger_value = 0.f;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  for (int i = 0; i < 6; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "near-phys").at("grabbed_by").as_string() == "right");
  CHECK(model_by_id(listed, "near-phys").at("ray_grabbed").as_bool() == false);
  CHECK(model_by_id(listed, "far-ray").at("grabbed_by").is_null());

  hand.direction = {1.f, 0.f, 0.f};
  hand.pose.matrix = sf::controller_aim_pose(hand.origin, hand.direction);
  hand.pose.orientation = sf::mat_to_quat(hand.pose.matrix);
  sf::mock_set_controllers(backend.get(), {idle, hand});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "near-phys").at("grabbed_by").as_string() == "right");
  CHECK(std::fabs(model_by_id(listed, "near-phys").at("x").as_number()) < 0.05);
  CHECK(model_by_id(listed, "far-ray").at("grabbed_by").is_null());

  rem.set("id", sf::Json("near-phys"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());
  rem.set("id", sf::Json("far-ray"));
  CHECK(scene.remove_3d_model(rem).at("ok").as_bool());

  // Binary c.grip fallback still grabs through Scene when analog is idle.
  // Disconnect first so per-hand analog history from earlier cases cannot
  // suppress the click fallback.
  hand = resting_hand("right", {0.0f, 1.0f, 0.0f});
  hand.connected = false;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  scene.tick(dt);
  CHECK(spawn_cube(&scene, "binary-cube", {0.f, 1.0f, 0.f}, true).at("ok").as_bool());
  hand = resting_hand("right", {0.0f, 1.0f, 0.0f});
  hand.grip = true;
  hand.grip_value = 0.f;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  for (int i = 0; i < 4; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "binary-cube").at("grabbed_by").as_string() == "right");
  hand.grip = false;
  sf::mock_set_controllers(backend.get(), {idle, hand});
  scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "binary-cube").at("grabbed_by").is_null());

  backend->shutdown();
  std::error_code grip_ec;
  std::filesystem::remove_all(cfg, grip_ec);
}

static void test_cursor_bubble_defers_raster_to_tick() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  scene.tick(0.016f);

  CHECK(sf::mock_reset_vr_stats(backend.get()));
  sf::Json bubble = sf::Json::object();
  bubble.set("kind", sf::Json("thought"));
  bubble.set("text", sf::Json("in flight"));
  sf::Json queued = scene.cursor_bubble(bubble);
  CHECK(queued.at("ok").as_bool());
  CHECK(queued.at("active_count").as_int() == 1);
  sf::MockVrStats before_tick;
  CHECK(sf::mock_vr_stats(backend.get(), &before_tick));
  CHECK(before_tick.overlay_texture_uploads == 0);
  CHECK(before_tick.overlay_creates == 0);
  CHECK(overlay_by_key(scene.spatial_state(), "steam.frame.mcp.cursor_bubbles") == nullptr);

  scene.tick(0.016f);
  sf::MockVrStats after_tick;
  CHECK(sf::mock_vr_stats(backend.get(), &after_tick));
  // Bubble texture + the woken cursor texture.
  CHECK(after_tick.overlay_texture_uploads >= 1);
  CHECK(after_tick.overlay_creates >= 1);
  sf::Json state = scene.spatial_state();
  const sf::Json* ov = overlay_by_key(state, "steam.frame.mcp.cursor_bubbles");
  CHECK(ov != nullptr);
  if (ov) CHECK(ov->at("visible").as_bool());
  CHECK(state.at("cursor").at("visible").as_bool());
  CHECK(state.at("cursor_bubbles").at("visible").as_bool());
  CHECK(state.at("cursor_bubbles").at("count").as_int() == 1);

  backend->shutdown();
}

static void test_bubble_never_shows_without_cursor() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::ControllerSample idle = resting_hand("left", {-0.5f, 1.4f, 0.3f});
  idle.trigger_value = 0.f;
  sf::mock_set_controllers(backend.get(), {idle});
  scene.tick(0.01f);

  sf::Json before = scene.spatial_state();
  CHECK(before.at("cursor").at("visible").as_bool() == false);
  CHECK(before.at("cursor_bubbles").at("visible").as_bool() == false);
  CHECK(before.at("cursor_bubbles").at("count").as_int() == 0);

  sf::Json bubble = sf::Json::object();
  bubble.set("kind", sf::Json("reply"));
  bubble.set("text", sf::Json("hello there"));
  sf::Json shown = scene.cursor_bubble(bubble);
  CHECK(shown.at("ok").as_bool());
  CHECK(shown.at("active_count").as_int() == 1);
  scene.tick(0.016f);  // deferred bubble presentation + cursor wake

  sf::Json after = scene.spatial_state();
  CHECK(after.at("cursor").at("visible").as_bool());
  CHECK(after.at("cursor").at("alpha").as_number() > 0.9);
  CHECK(after.at("cursor_bubbles").at("visible").as_bool());
  CHECK(after.at("cursor_bubbles").at("count").as_int() == 1);
  bool saw_cursor_overlay = false;
  bool saw_bubble_overlay = false;
  for (const auto& o : after.at("overlays").items()) {
    if (o.at("key").as_string() == "steam.frame.mcp.cursor") {
      saw_cursor_overlay = true;
      CHECK(o.at("visible").as_bool());
    }
    if (o.at("key").as_string() == "steam.frame.mcp.cursor_bubbles") {
      saw_bubble_overlay = true;
      CHECK(o.at("visible").as_bool());
    }
  }
  CHECK(saw_cursor_overlay);
  CHECK(saw_bubble_overlay);

  sf::Json clear = sf::Json::object();
  clear.set("clear", sf::Json(true));
  CHECK(scene.cursor_bubble(clear).at("active_count").as_int() == 0);

  // Idle fade must not hide the cursor while a bubble is still up.
  sf::Json keep = sf::Json::object();
  keep.set("x", sf::Json(0.1));
  keep.set("y", sf::Json(1.4));
  keep.set("z", sf::Json(-0.8));
  keep.set("duration_s", sf::Json(0.0));
  keep.set("idle_timeout_s", sf::Json(0.0));
  keep.set("fade_duration_s", sf::Json(0.0));
  CHECK(scene.cursor_glide(keep).at("ok").as_bool());
  sf::Json thought = sf::Json::object();
  thought.set("kind", sf::Json("thought"));
  thought.set("text", sf::Json("still here"));
  thought.set("ttl_s", sf::Json(0.2));
  CHECK(scene.cursor_bubble(thought).at("ok").as_bool());
  scene.tick(0.05f);
  sf::Json held = scene.spatial_state();
  CHECK(held.at("cursor").at("visible").as_bool());
  CHECK(held.at("cursor_bubbles").at("visible").as_bool());
  CHECK(held.at("cursor_bubbles").at("count").as_int() == 1);

  scene.tick(0.25f);
  sf::Json expired = scene.spatial_state();
  CHECK(expired.at("cursor_bubbles").at("count").as_int() == 0);
  CHECK(expired.at("cursor_bubbles").at("visible").as_bool() == false);
  // With idle_timeout 0 the cursor may now fade, but never with a leftover bubble.
  if (!expired.at("cursor").at("visible").as_bool()) {
    CHECK(expired.at("cursor_bubbles").at("visible").as_bool() == false);
  }

  sf::Json hidden = scene.cursor_hide();
  CHECK(hidden.at("ok").as_bool());
  CHECK(scene.spatial_state().at("cursor").at("visible").as_bool() == false);
  sf::Json again = sf::Json::object();
  again.set("kind", sf::Json("typing"));
  CHECK(scene.cursor_bubble(again).at("ok").as_bool());
  scene.tick(0.016f);
  sf::Json revived = scene.spatial_state();
  CHECK(revived.at("cursor").at("visible").as_bool());
  CHECK(revived.at("cursor_bubbles").at("visible").as_bool());
  CHECK(revived.at("cursor_bubbles").at("count").as_int() == 1);

  backend->shutdown();
}


static void test_controller_tracking_diagnostics() {
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json state = scene.spatial_state();
  CHECK(state.at("dashboard_visible").as_bool() == false);
  CHECK(state.at("controllers").at("left").at("tracking_result").as_int() ==
        sf::kTrackingResultRunningOk);
  CHECK(state.at("controllers").at("left").at("tracking_result_name").as_string() == "Running_OK");

  CHECK(sf::mock_set_dashboard_visible(backend.get(), true));
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.pose.valid = false;
  left.tracking_result = sf::kTrackingResultRunningOutOfRange;
  sf::ControllerSample right = resting_hand("right", {0.3f, 1.5f, -0.2f});
  CHECK(sf::mock_set_controllers(backend.get(), {left, right}));
  state = scene.spatial_state();
  CHECK(state.at("dashboard_visible").as_bool());
  CHECK(state.at("controllers").at("left").at("valid").as_bool() == false);
  CHECK(state.at("controllers").at("left").at("tracking_result").as_int() ==
        sf::kTrackingResultRunningOutOfRange);
  CHECK(state.at("controllers").at("left").at("tracking_result_name").as_string() ==
        "Running_OutOfRange");
  CHECK(state.at("controllers").at("left").at("aim_point").is_null());
  CHECK(state.at("controllers").at("right").at("valid").as_bool());
  CHECK(state.at("controllers").at("right").at("tracking_result").as_int() ==
        sf::kTrackingResultRunningOk);
  CHECK(state.at("controllers").at("right").at("tracking_result_name").as_string() == "Running_OK");
  backend->shutdown();
}

static void test_ei_dry_run() {
  sf::EiRequest req;
  req.action = "click";
  req.dry_run = true;
  sf::EiResult r = sf::perform_ei_action(req);
  CHECK(r.ok);
  CHECK(r.backend == "dry-run");
  CHECK(r.disconnected);
  CHECK(!r.connected);
  CHECK(sf::linux_key_code("enter") > 0);
  CHECK(sf::linux_button_code(1) > 0);
}

static const sf::Json* find_sg_node(const sf::Json& node, const char* type) {
  if (node.at("type").as_string() == type) return &node;
  if (!node.at("children").is_array()) return nullptr;
  for (const auto& child : node.at("children").items()) {
    const sf::Json* found = find_sg_node(child, type);
    if (found) return found;
  }
  return nullptr;
}

static void test_hmd_welding() {
  unsetenv("SF_ELASTIC_HEAD_TRANSFORM");

  // Anchor validation + physics rejection.
  sf::SceneGraphManager sg;
  sf::Json bad_anchor = sf::Json::object();
  bad_anchor.set("source", sf::Json("unit_cube"));
  bad_anchor.set("anchor", sf::Json("belt"));
  sf::Json bad = sg.spawn_3d_model(bad_anchor);
  CHECK(!bad.at("ok").as_bool());
  CHECK(bad.at("error").as_string().find("anchor") != std::string::npos);

  sf::Json phys = sf::Json::object();
  phys.set("source", sf::Json("unit_cube"));
  phys.set("anchor", sf::Json("hmd"));
  phys.set("physics", sf::Json(true));
  sf::Json phys_r = sg.spawn_3d_model(phys);
  CHECK(!phys_r.at("ok").as_bool());
  CHECK(phys_r.at("error").as_string().find("physics") != std::string::npos);

  // parent-path for rigid HMD / controllers; Standing for world.
  sf::Json hmd_spawn = sf::Json::object();
  hmd_spawn.set("source", sf::Json("unit_cube"));
  hmd_spawn.set("id", sf::Json("hud"));
  hmd_spawn.set("anchor", sf::Json("hmd"));
  hmd_spawn.set("x", sf::Json(0.0));
  hmd_spawn.set("y", sf::Json(-0.1));
  hmd_spawn.set("z", sf::Json(-0.5));
  CHECK(sg.spawn_3d_model(hmd_spawn).at("ok").as_bool());
  CHECK(sg.list_models().items()[0].at("anchor").as_string() == "hmd");
  std::string err;
  sf::Json payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(err.empty());
  const sf::Json& xf = payload.at("scene_graph").at("children").items()[0];
  CHECK(xf.at("type").as_string() == "transform");
  CHECK(xf.at("properties").at("parent-path").as_string() == "/user/head");
  CHECK(!xf.at("properties").has("parent-origin"));
  CHECK(std::fabs(xf.at("properties").at("translation").items()[2].as_number() + 0.5) < 1e-5);

  sf::Json left_sp = sf::Json::object();
  left_sp.set("source", sf::Json("unit_sphere"));
  left_sp.set("id", sf::Json("left-hud"));
  left_sp.set("anchor", sf::Json("left_controller"));
  CHECK(sg.spawn_3d_model(left_sp).at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  const sf::Json* left_xf = nullptr;
  for (const auto& child : payload.at("scene_graph").at("children").items()) {
    if (child.at("properties").at("parent-path").as_string() == "/user/hand/left") left_xf = &child;
  }
  CHECK(left_xf != nullptr);

  sf::Json right_sp = sf::Json::object();
  right_sp.set("source", sf::Json("arrow"));
  right_sp.set("id", sf::Json("right-hud"));
  right_sp.set("anchor", sf::Json("right_controller"));
  CHECK(sg.spawn_3d_model(right_sp).at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  bool saw_right = false;
  for (const auto& child : payload.at("scene_graph").at("children").items()) {
    if (child.at("properties").at("parent-path").as_string() == "/user/hand/right") saw_right = true;
  }
  CHECK(saw_right);

  // Default HUD offset when position is omitted.
  sf::Json def = sf::Json::object();
  def.set("source", sf::Json("unit_disk"));
  def.set("id", sf::Json("hud-default"));
  def.set("anchor", sf::Json("hmd"));
  CHECK(sg.spawn_3d_model(def).at("ok").as_bool());
  const sf::Json listed_def = sg.list_models();
  const sf::Json* def_m = nullptr;
  for (const auto& m : listed_def.items()) {
    if (m.at("id").as_string() == "hud-default") def_m = &m;
  }
  CHECK(def_m != nullptr);
  CHECK(std::fabs(def_m->at("z").as_number() - sf::kDefaultHmdHudOffset.z) < 1e-5);
  CHECK(std::fabs(def_m->at("y").as_number() - sf::kDefaultHmdHudOffset.y) < 1e-5);

  // Default hmd_lazy: daemon-driven fallback under parent-origin Standing.
  sg.clear_3d_models();
  sf::Json lazy_sp = sf::Json::object();
  lazy_sp.set("source", sf::Json("unit_cube"));
  lazy_sp.set("id", sf::Json("lazy-hud"));
  lazy_sp.set("anchor", sf::Json("hmd_lazy"));
  lazy_sp.set("x", sf::Json(0.0));
  lazy_sp.set("y", sf::Json(-0.12));
  lazy_sp.set("z", sf::Json(-0.55));
  CHECK(sg.spawn_3d_model(lazy_sp).at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  CHECK(find_sg_node(payload.at("scene_graph"), "elasticheadtransform") == nullptr);
  const sf::Json& lazy_xf = payload.at("scene_graph").at("children").items()[0];
  CHECK(lazy_xf.at("type").as_string() == "transform");
  CHECK(lazy_xf.at("properties").at("parent-origin").as_string() == "Standing");
  CHECK(!lazy_xf.at("properties").has("parent-path"));

  auto backend = sf::make_mock_backend();
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json fb = sf::Json::object();
  fb.set("source", sf::Json("unit_cube"));
  fb.set("id", sf::Json("lazy-fb"));
  fb.set("anchor", sf::Json("hmd_lazy"));
  fb.set("x", sf::Json(0.0));
  fb.set("y", sf::Json(-0.12));
  fb.set("z", sf::Json(-0.55));
  CHECK(scene.spawn_3d_model(fb).at("ok").as_bool());
  scene.tick(1.f / 60.f);
  payload = sf::Json::parse(scene.scenegraph().last_payload(), &err);
  CHECK(find_sg_node(payload.at("scene_graph"), "elasticheadtransform") == nullptr);
  const sf::Json& fb_xf = payload.at("scene_graph").at("children").items()[0];
  CHECK(fb_xf.at("type").as_string() == "transform");
  CHECK(fb_xf.at("properties").at("parent-origin").as_string() == "Standing");
  // Identity HMD at (0,1.6,0) * offset (0,-0.12,-0.55) => (0, 1.48, -0.55)
  CHECK(std::fabs(fb_xf.at("properties").at("translation").items()[1].as_number() - 1.48) < 0.02);
  CHECK(std::fabs(fb_xf.at("properties").at("translation").items()[2].as_number() + 0.55) < 0.02);

  // Opt-in compositor elasticheadtransform (SteamVR rotation-* property names).
  setenv("SF_ELASTIC_HEAD_TRANSFORM", "1", 1);
  sg.clear_3d_models();
  CHECK(sg.spawn_3d_model(lazy_sp).at("ok").as_bool());
  payload = sf::Json::parse(sg.last_payload(), &err);
  const sf::Json* elastic = find_sg_node(payload.at("scene_graph"), "elasticheadtransform");
  CHECK(elastic != nullptr);
  CHECK(elastic->at("properties").at("parent-path").as_string() == "/user/head");
  CHECK(elastic->at("properties").at("lock-to-horizon").as_bool());
  CHECK(std::fabs(elastic->at("properties").at("rotation-start-angle-threshold").as_number() - 30.0) <
        1e-4);
  CHECK(std::fabs(elastic->at("properties").at("rotation-stop-angle-threshold").as_number() - 10.0) <
        1e-4);
  CHECK(!elastic->at("properties").has("start-angle"));
  CHECK(!elastic->at("properties").has("stop-angle"));
  CHECK(!elastic->at("properties").has("parent-origin"));
  const sf::Json* nested_xf = find_sg_node(*elastic, "transform");
  CHECK(nested_xf != nullptr);
  CHECK(!nested_xf->at("properties").has("parent-path"));
  CHECK(!nested_xf->at("properties").has("parent-origin"));
  unsetenv("SF_ELASTIC_HEAD_TRANSFORM");

  // Scene-level physics rejection and set_object_physics.
  sf::Json hud = sf::Json::object();
  hud.set("source", sf::Json("unit_cube"));
  hud.set("id", sf::Json("scene-hud"));
  hud.set("anchor", sf::Json("hmd"));
  hud.set("x", sf::Json(0.0));
  hud.set("y", sf::Json(-0.1));
  hud.set("z", sf::Json(-0.4));
  CHECK(scene.spawn_3d_model(hud).at("ok").as_bool());
  sf::Json enable = sf::Json::object();
  enable.set("object_id", sf::Json("scene-hud"));
  enable.set("physics", sf::Json(true));
  sf::Json enabled = scene.set_object_physics(enable);
  CHECK(!enabled.at("ok").as_bool());
  CHECK(enabled.at("error").as_string().find("physics") != std::string::npos);

  // spatial_state / list_3d_models report anchor.
  sf::Json listed = scene.list_3d_models();
  CHECK(model_by_id(listed, "scene-hud").at("anchor").as_string() == "hmd");
  sf::Json state = scene.spatial_state();
  bool saw_anchor = false;
  for (const auto& m : state.at("models").items()) {
    if (m.at("id").as_string() == "scene-hud") {
      CHECK(m.at("anchor").as_string() == "hmd");
      saw_anchor = true;
    }
  }
  CHECK(saw_anchor);

  // Detach to world on analog proximity grab, preserving world pose.
  sf::PoseSample hmd;
  hmd.valid = true;
  hmd.position = {0.f, 1.6f, 0.f};
  hmd.matrix = sf::identity_at(hmd.position);
  hmd.orientation = sf::mat_to_quat(hmd.matrix);
  CHECK(sf::mock_set_hmd(backend.get(), hmd));
  scene.tick(1.f / 60.f);
  listed = scene.list_3d_models();
  const sf::Json& before = model_by_id(listed, "scene-hud");
  const double world_x = before.has("world_x") ? before.at("world_x").as_number() : 0.0;
  const double world_y = before.has("world_y") ? before.at("world_y").as_number() : 1.5;
  const double world_z = before.has("world_z") ? before.at("world_z").as_number() : -0.4;
  sf::ControllerSample idle = resting_hand("left", {-0.8f, 1.4f, 0.4f});
  sf::ControllerSample grab = resting_hand("right", {static_cast<float>(world_x),
                                                    static_cast<float>(world_y),
                                                    static_cast<float>(world_z)});
  grab.grip_value = 0.75f;
  sf::mock_set_controllers(backend.get(), {idle, grab});
  for (int i = 0; i < 4; ++i) scene.tick(1.f / 60.f);
  listed = scene.list_3d_models();
  const sf::Json& held = model_by_id(listed, "scene-hud");
  CHECK(held.at("anchor").as_string() == "world");
  CHECK(held.at("grabbed_by").as_string() == "right");
  CHECK(std::fabs(held.at("x").as_number() - world_x) < 0.15);
  CHECK(std::fabs(held.at("z").as_number() - world_z) < 0.15);

  grab.grip_value = 0.f;
  sf::mock_set_controllers(backend.get(), {idle, grab});
  for (int i = 0; i < 3; ++i) scene.tick(1.f / 60.f);

  // Ray grab (analog grip) also detaches.
  sf::Json ray_sp = sf::Json::object();
  ray_sp.set("source", sf::Json("unit_cube"));
  ray_sp.set("id", sf::Json("ray-hud"));
  ray_sp.set("anchor", sf::Json("hmd"));
  ray_sp.set("x", sf::Json(0.0));
  ray_sp.set("y", sf::Json(0.0));
  ray_sp.set("z", sf::Json(-0.8));
  CHECK(scene.spawn_3d_model(ray_sp).at("ok").as_bool());
  scene.tick(1.f / 60.f);
  listed = scene.list_3d_models();
  const sf::Json& ray_m = model_by_id(listed, "ray-hud");
  const double rx = ray_m.has("world_x") ? ray_m.at("world_x").as_number() : 0.0;
  const double ry = ray_m.has("world_y") ? ray_m.at("world_y").as_number() : 1.6;
  const double rz = ray_m.has("world_z") ? ray_m.at("world_z").as_number() : -0.8;
  sf::ControllerSample far = resting_hand("left", {-1.f, 1.2f, 0.5f});
  sf::ControllerSample ray = aiming_hand("right", {static_cast<float>(rx), static_cast<float>(ry), 0.2f},
                                         {static_cast<float>(rx), static_cast<float>(ry), static_cast<float>(rz)},
                                         0.f);
  ray.grip_value = 0.8f;
  sf::mock_set_controllers(backend.get(), {far, ray});
  for (int i = 0; i < 4; ++i) scene.tick(1.f / 60.f);
  listed = scene.list_3d_models();
  const sf::Json& ray_held = model_by_id(listed, "ray-hud");
  CHECK(ray_held.at("anchor").as_string() == "world");
  CHECK(ray_held.at("ray_grabbed").as_bool() || ray_held.at("grabbed_by").as_string() == "right");

  // Play-space reset republishes anchored models.
  sf::Json stay = sf::Json::object();
  stay.set("source", sf::Json("unit_sphere"));
  stay.set("id", sf::Json("stay-hud"));
  stay.set("anchor", sf::Json("hmd"));
  CHECK(scene.spawn_3d_model(stay).at("ok").as_bool());
  const int sends_before = scene.scenegraph().mock_mailbox().send_count();
  CHECK(sf::mock_queue_playspace_reset(backend.get()));
  scene.tick(1.f / 60.f);
  CHECK(scene.scenegraph().mock_mailbox().send_count() > sends_before);

  // SetOverlayTransformTrackedDeviceRelative mock coverage (HMD index 0).
  std::string oerr;
  CHECK(backend->create_overlay("steam.frame.mcp.hud", "HUD", 0.3f, &oerr));
  sf::Mat34 local = sf::identity_at({0.f, -0.15f, -0.6f});
  CHECK(backend->set_overlay_transform_tracked_device_relative("steam.frame.mcp.hud", 0, local, &oerr));
  uint32_t device = 99;
  sf::Mat34 got{};
  CHECK(sf::mock_overlay_tracked_relative(backend.get(), "steam.frame.mcp.hud", &device, &got));
  CHECK(device == 0);
  CHECK(std::fabs(got.m[1][3] + 0.15f) < 1e-5);
  CHECK(std::fabs(got.m[2][3] + 0.6f) < 1e-5);
  sf::MockVrStats stats;
  CHECK(sf::mock_vr_stats(backend.get(), &stats));
  CHECK(stats.overlay_tracked_relative_sets >= 1);
  bool saw_rel = false;
  for (const auto& o : backend->overlays()) {
    if (o.key == "steam.frame.mcp.hud") {
      CHECK(o.transform_type == "TrackedDeviceRelative");
      saw_rel = true;
    }
  }
  CHECK(saw_rel);

  backend->shutdown();
}

static bool overlay_text_like(const sf::OverlayTexture& tex, int x, int y) {
  if (x < 0 || y < 0 || x >= tex.width || y >= tex.height) return false;
  const size_t i = static_cast<size_t>((y * tex.width + x) * 4);
  const uint8_t r = tex.rgba[i], g = tex.rgba[i + 1], b = tex.rgba[i + 2], a = tex.rgba[i + 3];
  if (a < 80) return false;
  const int lum = (static_cast<int>(r) * 3 + static_cast<int>(g) * 6 + static_cast<int>(b)) / 10;
  if (lum < 170) return false;
  if (b > r + 40 && b > 180) return false;
  return true;
}

static void test_cursor_pill_tuck() {
  unsetenv("SF_CURSOR_LABEL");
  sf::set_cursor_label("");
  // Approved tuck on the 320 px canvas: arrow bottom-left tip (52, 214),
  // pill top on that row, pill left anchored 14 px right of the tip (x = 66).
  const char* names[] = {"MCP", "Grok", "Gen AI Dev", "Steam Frame MCP",
                         "Primary Developer Agent 0123456"};
  int prev_w = 0;
  for (const char* name : names) {
    sf::set_cursor_label(name);
    const auto pill = sf::cursor_pill_layout(320, "drawing");
    CHECK(pill.prefix == name);
    CHECK(pill.status.empty());
    CHECK(pill.pill_x == 66);
    CHECK(pill.pill_y == 214);
    // Left-anchored just right of the tip: never starts left of it.
    CHECK(pill.pill_x > 52);
    // Grows to the right with longer names, same anchor.
    CHECK(pill.pill_w >= prev_w);
    prev_w = pill.pill_w;
    // Whole name fits inside the pill (no clipping) and the pill plus its
    // 1 px outline stays inside the texture with the 8 px right margin.
    CHECK(pill.prefix_w + pill.pad_x * 2 <= pill.pill_w);
    CHECK(pill.pill_x + pill.pill_w + 1 <= 320 - 8);
    CHECK(pill.pill_y + pill.pill_h + 1 <= 320);
    CHECK(!pill.marquee);

    // Rendered pill: outline top row is pill_y - 1, nothing of the pill is
    // drawn left of pill_x - 1 or past the right margin.
    const auto tex = sf::render_cursor_orb(320, "", 0.f);
    int pill_left = tex.width;
    int pill_right = -1;
    for (int y = pill.pill_y - 1; y < pill.pill_y + pill.pill_h + 1; ++y) {
      for (int x = 64; x < tex.width; ++x) {
        const size_t i = static_cast<size_t>((y * tex.width + x) * 4);
        const bool outline = tex.rgba[i] == 84 && tex.rgba[i + 1] == 105 && tex.rgba[i + 2] == 130;
        if (!outline) continue;
        pill_left = std::min(pill_left, x);
        pill_right = std::max(pill_right, x);
      }
    }
    CHECK(pill_right > 0);
    CHECK(pill_left >= pill.pill_x - 1);
    CHECK(pill_right <= 320 - 8);
  }
  // Short and medium names keep the full 32 px text.
  sf::set_cursor_label("Gen AI Dev");
  CHECK(sf::cursor_pill_layout(320, "").text_px == 32);
  // Scaled canvases keep the same proportions.
  sf::set_cursor_label("Grok");
  const auto half = sf::cursor_pill_layout(160, "");
  CHECK(half.pill_x == (66 * 160 + 160) / 320);
  CHECK(half.pill_y == (214 * 160 + 160) / 320);

  // Thought bubbles stay referential to the cursor overlay, not the pill:
  // their anchor constants are unchanged by the tuck.
  CHECK(std::fabs(sf::kBubbleTailAnchorXM - 0.020f) < 1e-6f);
  CHECK(std::fabs(sf::kBubblePrimaryCenterYM - 0.0f) < 1e-6f);
  sf::set_cursor_label("");
}

static void test_overlay_ascii_marquee_and_bubbles() {
  CHECK(sf::sanitize_overlay_text("Grok \xC2\xB7 drawing") == "Grok - drawing");
  CHECK(sf::sanitize_overlay_text("hello\xE2\x80\x94world") == "hello-world");
  CHECK(sf::sanitize_overlay_text("en\xE2\x80\x93" "dash") == "en-dash");
  CHECK(sf::sanitize_overlay_text("wait\xE2\x80\xA6") == "wait...");
  CHECK(sf::sanitize_overlay_text("\xE2\x80\x9Cit\xE2\x80\x99s\xE2\x80\x9D") == "\"it's\"");
  CHECK(sf::sanitize_overlay_text("\xE2\x80\xA2 \xE2\x80\xA2 \xE2\x80\xA2") == "* * *");
  CHECK(sf::format_cursor_label("drawing").find('\xC2') == std::string::npos);
  CHECK(sf::format_cursor_label("drawing").find('\xB7') == std::string::npos);
  CHECK(sf::sanitize_cursor_status("Inspecting soccer ball") == "Inspecting soccer ball");
  CHECK(sf::sanitize_cursor_status("Inspecting soccer ball").size() > 16u);

  CHECK(std::fabs(sf::cursor_marquee_offset_px(0.f, 0)) < 1e-5f);
  CHECK(std::fabs(sf::cursor_marquee_offset_px(0.f, 100)) < 1e-5f);
  CHECK(std::fabs(sf::cursor_marquee_offset_px(sf::kCursorMarqueePauseS * 0.5f, 100)) < 1e-5f);
  const float mid = sf::cursor_marquee_offset_px(sf::kCursorMarqueePauseS + 0.5f, 100);
  CHECK(mid > 1.f);
  CHECK(mid < 99.f);
  const float travel = 100.f / sf::kCursorMarqueePxPerS;
  const float at_end = sf::cursor_marquee_offset_px(sf::kCursorMarqueePauseS + travel, 100);
  CHECK(std::fabs(at_end - 100.f) < 1.f);
  const float held = sf::cursor_marquee_offset_px(sf::kCursorMarqueePauseS + travel + 0.2f, 100);
  CHECK(std::fabs(held - 100.f) < 1.f);
  const float back = sf::cursor_marquee_offset_px(
      sf::kCursorMarqueePauseS + travel + sf::kCursorMarqueePauseS + 0.5f, 100);
  CHECK(back < 99.f);
  CHECK(back >= 0.f);

  const std::string long_status = "Inspecting the soccer ball closely";
  // The name pill shows only the agent name, so status never triggers a marquee.
  auto layout0 = sf::cursor_pill_layout(320, long_status);
  auto name_layout = sf::cursor_pill_layout(320, "");
  CHECK(!layout0.marquee);
  CHECK(layout0.overflow_px == 0);
  CHECK(layout0.status.empty());
  CHECK(layout0.prefix == sf::cursor_label());
  CHECK(layout0.pill_w == name_layout.pill_w);
  CHECK(layout0.pill_h == name_layout.pill_h);
  auto short_layout = sf::cursor_pill_layout(320, "drawing");
  CHECK(!short_layout.marquee);
  CHECK(short_layout.overflow_px == 0);
  CHECK(short_layout.pill_w == name_layout.pill_w);
  // Rendering with a status is pixel-identical to rendering the bare name.
  auto with_status = sf::render_cursor_orb(320, long_status, 0.f);
  auto without_status = sf::render_cursor_orb(320, "", 0.f);
  CHECK(with_status.rgba == without_status.rgba);

  auto assert_pill_clips = [&](const sf::OverlayTexture& tex, const sf::CursorPillLayout& pill) {
    int outside = 0;
    for (int y = pill.pill_y; y < pill.pill_y + pill.pill_h; ++y) {
      for (int x = 0; x < tex.width; ++x) {
        if (!overlay_text_like(tex, x, y)) continue;
        if (x < pill.pill_x || x >= pill.pill_x + pill.pill_w) ++outside;
      }
    }
    CHECK(outside == 0);
  };
  auto start_tex = sf::render_cursor_orb(320, long_status, 0.f);
  assert_pill_clips(start_tex, layout0);
  const float scroll_t = sf::kCursorMarqueePauseS + 0.8f;
  auto mid_tex = sf::render_cursor_orb(320, long_status, scroll_t);
  assert_pill_clips(mid_tex, layout0);
  auto end_tex =
      sf::render_cursor_orb(320, long_status, sf::kCursorMarqueePauseS + travel + 0.05f);
  assert_pill_clips(end_tex, layout0);

  const std::string live =
      "Testing the 3D cursor + thought bubble right above the soccer ball!";
  sf::BubbleDrawItem thought;
  thought.text = live;
  thought.kind = "thought";
  thought.newest = true;
  thought.dim = 1.f;
  std::vector<sf::BubbleDrawItem> live_items{thought};
  auto live_layout = sf::layout_cursor_bubbles(live_items);
  CHECK(!live_layout.empty());
  CHECK(live_layout[0].lines.size() >= 2u);
  for (const auto& line : live_layout[0].lines) {
    CHECK(line.find('\xC2') == std::string::npos);
    CHECK(sf::type_text_width(line, live_layout[0].font_px, live_layout[0].bold) <=
          live_layout[0].w - live_layout[0].pad_x * 2 + 1);
  }
  auto live_tex = sf::render_cursor_bubbles(live_items);
  int live_outside = 0;
  int live_inside = 0;
  const auto& box = live_layout[0];
  for (int y = 0; y < live_tex.height; ++y) {
    for (int x = 0; x < live_tex.width; ++x) {
      if (!overlay_text_like(live_tex, x, y)) continue;
      if (x >= box.x && x < box.x + box.w && y >= box.y && y < box.y + box.h) {
        ++live_inside;
      } else if (x < box.x && x >= box.x - sf::kBubblePrimaryTailPx - 2 &&
                 std::abs(y - (box.y + box.h / 2)) <= box.h / 4) {
        // White pointer tail lives left of the body.
      } else {
        ++live_outside;
      }
    }
  }
  CHECK(live_inside > 0);
  CHECK(live_outside == 0);

  sf::BubbleDrawItem unbroken;
  unbroken.text = std::string(80, 'W');
  unbroken.kind = "reply";
  unbroken.newest = true;
  unbroken.dim = 1.f;
  std::vector<sf::BubbleDrawItem> token_items{unbroken};
  auto token_layout = sf::layout_cursor_bubbles(token_items);
  CHECK(!token_layout.empty());
  CHECK(token_layout[0].lines.size() >= 2u);
  for (const auto& line : token_layout[0].lines) {
    CHECK(sf::type_text_width(line, token_layout[0].font_px, token_layout[0].bold) <=
          token_layout[0].w - token_layout[0].pad_x * 2 + 1);
  }
  auto token_tex = sf::render_cursor_bubbles(token_items);
  int token_outside = 0;
  int token_inside = 0;
  const auto& tbox = token_layout[0];
  for (int y = 0; y < token_tex.height; ++y) {
    for (int x = 0; x < token_tex.width; ++x) {
      if (!overlay_text_like(token_tex, x, y)) continue;
      if (x >= tbox.x && x < tbox.x + tbox.w && y >= tbox.y && y < tbox.y + tbox.h) {
        ++token_inside;
      } else if (x < tbox.x && x >= tbox.x - sf::kBubblePrimaryTailPx - 2 &&
                 std::abs(y - (tbox.y + tbox.h / 2)) <= tbox.h / 4) {
        // White pointer tail lives left of the body.
      } else {
        ++token_outside;
      }
    }
  }
  CHECK(token_inside > 0);
  CHECK(token_outside == 0);

  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json glide_params = sf::Json::object();
  glide_params.set("x", sf::Json(0.1));
  glide_params.set("y", sf::Json(1.4));
  glide_params.set("z", sf::Json(-0.8));
  glide_params.set("status", sf::Json(long_status));
  sf::Json glided = scene.cursor_glide(glide_params);
  CHECK(glided.at("ok").as_bool());
  CHECK(glided.at("status").as_string() == long_status);
  CHECK(glided.at("label").as_string() == sf::format_cursor_label(long_status));
  scene.tick(0.05f);
  scene.tick(sf::kCursorMarqueePauseS + 0.4f);
  sf::Json state = scene.spatial_state();
  CHECK(state.at("cursor").at("status").as_string() == long_status);
  backend->shutdown();
}

static void test_show_toast() {
  CHECK(sf::truncate_toast_text(std::string(10, 'a')).size() == 10);
  CHECK(sf::truncate_toast_text(std::string(255, 'x')).size() == 255);
  CHECK(sf::truncate_toast_text(std::string(300, 'x')).size() == 255);
  // 254 ASCII + 2-byte UTF-8 would split; drop the incomplete character.
  const std::string utf = std::string(254, 'a') + "\xC3\xA9";
  CHECK(utf.size() == 256);
  const std::string clipped = sf::truncate_toast_text(utf);
  CHECK(clipped.size() == 254);
  CHECK(clipped == std::string(254, 'a'));

  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());

  sf::Json missing = sf::Json::object();
  sf::Json bad = scene.show_toast(missing);
  CHECK(bad.at("ok").as_bool() == false);
  CHECK(bad.at("notification_id").as_int() == 0);
  CHECK(bad.at("error").as_string() == "text is required");
  CHECK(sf::mock_toast_count(backend.get()) == 0);

  sf::Json first = sf::Json::object();
  first.set("text", sf::Json("Screenshot captured"));
  sf::Json toast = scene.show_toast(first);
  CHECK(toast.at("ok").as_bool());
  CHECK(toast.at("error").as_string().empty());
  CHECK(toast.at("notification_id").as_int() == 1);
  CHECK(sf::mock_toast_count(backend.get()) == 1);
  CHECK(sf::mock_toast_text(backend.get()) == "Screenshot captured");
  CHECK(sf::mock_toast_overlay_key(backend.get()) == "steam.frame.mcp.toast");
  CHECK(sf::mock_toast_notification_id(backend.get()) == 1);

  bool saw_hidden_toast = false;
  for (const auto& o : backend->overlays()) {
    if (o.key == "steam.frame.mcp.toast") {
      CHECK(o.visible == false);
      saw_hidden_toast = true;
    }
  }
  CHECK(saw_hidden_toast);

  sf::MockVrStats stats{};
  CHECK(sf::mock_vr_stats(backend.get(), &stats));
  const int creates_after_fallback = stats.overlay_creates;
  sf::Json again = sf::Json::object();
  again.set("text", sf::Json("Spatial snapshot captured\nsnap-1"));
  sf::Json toast2 = scene.show_toast(again);
  CHECK(toast2.at("ok").as_bool());
  CHECK(toast2.at("notification_id").as_int() == 2);
  CHECK(sf::mock_toast_text(backend.get()) == "Spatial snapshot captured\nsnap-1");
  CHECK(sf::mock_toast_overlay_key(backend.get()) == "steam.frame.mcp.toast");
  CHECK(sf::mock_vr_stats(backend.get(), &stats));
  CHECK(stats.overlay_creates == creates_after_fallback);

  CHECK(backend->create_overlay("steam.frame.mcp.scenegraph", "Frame MCP SceneGraph", 0.001f, &err));
  sf::Json preferred = sf::Json::object();
  preferred.set("text", sf::Json("Screenshot captured"));
  sf::Json toast3 = scene.show_toast(preferred);
  CHECK(toast3.at("ok").as_bool());
  CHECK(sf::mock_toast_overlay_key(backend.get()) == "steam.frame.mcp.scenegraph");

  CHECK(backend->create_overlay("custom.overlay", "Custom", 0.1f, &err));
  sf::Json custom = sf::Json::object();
  custom.set("text", sf::Json(std::string(300, 'z')));
  custom.set("overlay_key", sf::Json("custom.overlay"));
  sf::Json toast4 = scene.show_toast(custom);
  CHECK(toast4.at("ok").as_bool());
  CHECK(sf::mock_toast_overlay_key(backend.get()) == "custom.overlay");
  CHECK(sf::mock_toast_text(backend.get()).size() == 255);
  CHECK(sf::mock_toast_text(backend.get()) == std::string(255, 'z'));

  sf::Json rpc_req = sf::Json::object();
  rpc_req.set("jsonrpc", sf::Json("2.0"));
  rpc_req.set("id", sf::Json(1));
  rpc_req.set("method", sf::Json("show_toast"));
  sf::Json rpc_params = sf::Json::object();
  rpc_params.set("text", sf::Json("rpc toast"));
  rpc_req.set("params", std::move(rpc_params));
  const std::string rpc_sock =
      std::string("/tmp/sf-mcp-toast-rpc-") + std::to_string(getpid()) + ".sock";
  sf::RpcServer server(&scene, rpc_sock);
  sf::Json rpc_resp = server.dispatch(rpc_req);
  CHECK(rpc_resp.at("result").at("ok").as_bool());
  CHECK(sf::mock_toast_text(backend.get()) == "rpc toast");

  backend->shutdown();
}

static std::string recipe_body(int steps) {
  std::string body = "Ingredients\n- 2 eggs\n- 120g flour\n- 180ml milk\n\nSteps\n";
  for (int i = 1; i <= steps; ++i) {
    body += std::to_string(i) + ". Mix the batter and wait.\n";
  }
  body += "Finish with butter.";
  return body;
}

static int count_accent_pixels(const sf::OverlayTexture& tex, int x0, int y0, int w, int h) {
  int n = 0;
  for (int y = y0; y < y0 + h; ++y) {
    if (y < 0 || y >= tex.height) continue;
    for (int x = x0; x < x0 + w; ++x) {
      if (x < 0 || x >= tex.width) continue;
      const size_t i = static_cast<size_t>((y * tex.width + x) * 4);
      if (tex.rgba[i + 3] > 80 && tex.rgba[i] < 160 && tex.rgba[i + 1] > 150 &&
          tex.rgba[i + 2] > 200) {
        ++n;
      }
    }
  }
  return n;
}

static bool region_identical(const sf::OverlayTexture& a, const sf::OverlayTexture& b, int y0,
                             int y1) {
  if (a.width != b.width || a.height != b.height) return false;
  y0 = std::max(0, y0);
  y1 = std::min(a.height, y1);
  const int w = a.width;
  for (int y = y0; y < y1; ++y) {
    const size_t row = static_cast<size_t>(y * w * 4);
    if (std::memcmp(a.rgba.data() + row, b.rgba.data() + row, static_cast<size_t>(w * 4)) != 0) {
      return false;
    }
  }
  return true;
}

static void test_callout_cards() {
  const std::string punct = "Mix \xC2\xB7 salt \xE2\x80\x94 then wait\xE2\x80\xA6 \xE2\x80\x9Cnice\xE2\x80\x9D \xE2\x80\x98ok\xE2\x80\x99 \xE2\x80\x93 dash";
  const std::string clean = sf::sanitize_callout_text(punct);
  CHECK(clean.find("Mix . salt -- then wait... \"nice\" 'ok' - dash") != std::string::npos);
  for (unsigned char c : clean) CHECK(c < 128);

  auto wrapped = sf::wrap_callout_text("one\ntwo\n\nfour", 800, 28);
  CHECK(wrapped.size() == 4u);
  CHECK(wrapped[0] == "one");
  CHECK(wrapped[1] == "two");
  CHECK(wrapped[2] == "");
  CHECK(wrapped[3] == "four");
  auto long_word = sf::wrap_callout_text(std::string(80, 'W'), 120, 28);
  CHECK(long_word.size() >= 2u);
  for (const std::string& line : long_word) {
    CHECK(sf::type_text_width(line, 28, false) <= 120 + 2);
  }

  CHECK(sf::clamp_callout_scroll(-12, 80) == 0);
  CHECK(sf::clamp_callout_scroll(120, 80) == 80);
  CHECK(sf::clamp_callout_scroll(40, 80) == 40);
  CHECK(sf::clamp_callout_scroll(10, -4) == 0);

  const std::string short_body = "Body text for the card";
  const std::string long_body = recipe_body(28);
  auto short_m = sf::measure_callout("Title", short_body, "AI", 0);
  auto long_m = sf::measure_callout("Pancakes", long_body, "AI", 0);
  CHECK(short_m.canvas_w == 960);
  CHECK(short_m.canvas_h >= sf::kCalloutMinH);
  CHECK(short_m.canvas_h <= sf::kCalloutMaxH);
  CHECK(!short_m.overflowing);
  CHECK(short_m.max_scroll == 0);
  CHECK(long_m.canvas_h > short_m.canvas_h);
  CHECK(long_m.canvas_h <= sf::kCalloutMaxH);
  CHECK(long_m.overflowing);
  CHECK(long_m.max_scroll > 0);
  CHECK(static_cast<int>(long_m.lines.size()) > sf::kCalloutMaxVisibleLines);
  CHECK(long_m.thumb_frac > 0.05f);
  CHECK(long_m.thumb_frac < 0.95f);
  const float expected_frac =
      static_cast<float>(long_m.body_h) / static_cast<float>(std::max(1, long_m.content_h));
  CHECK(std::fabs(long_m.thumb_frac - expected_frac) < 0.08f);

  auto clamped = sf::measure_callout("Pancakes", long_body, "AI", 99999);
  CHECK(clamped.scroll_offset == clamped.max_scroll);
  auto neg = sf::measure_callout("Pancakes", long_body, "AI", -50);
  CHECK(neg.scroll_offset == 0);

  sf::Color accent{56, 189, 248, 255};
  auto short_tex = sf::render_callout("Title", short_body, "AI", accent, 0);
  CHECK(short_tex.width == short_m.canvas_w);
  CHECK(short_tex.height == short_m.canvas_h);
  CHECK(count_accent_pixels(short_tex, short_m.track_x, short_m.track_y, short_m.track_w,
                            short_m.track_h) == 0);

  auto top_tex = sf::render_callout("Pancakes", long_body, "AI", accent, 0);
  auto bot_tex = sf::render_callout("Pancakes", long_body, "AI", accent, long_m.max_scroll);
  CHECK(top_tex.height == long_m.canvas_h);
  const int top_pill = count_accent_pixels(top_tex, long_m.track_x, long_m.track_y, long_m.track_w,
                                           std::max(8, long_m.thumb_h));
  const int top_bottom = count_accent_pixels(
      top_tex, long_m.track_x, long_m.track_y + long_m.track_h - long_m.thumb_h, long_m.track_w,
      std::max(8, long_m.thumb_h));
  CHECK(top_pill > 0);
  CHECK(top_pill > top_bottom);
  auto bot_m = sf::measure_callout("Pancakes", long_body, "AI", long_m.max_scroll);
  const int bot_pill = count_accent_pixels(bot_tex, bot_m.track_x, bot_m.thumb_y, bot_m.track_w,
                                           bot_m.thumb_h);
  const int bot_top = count_accent_pixels(bot_tex, bot_m.track_x, bot_m.track_y, bot_m.track_w,
                                          std::max(8, bot_m.thumb_h));
  CHECK(bot_pill > 0);
  CHECK(bot_pill > bot_top);

  auto mid_tex = sf::render_callout("Pancakes", long_body, "AI", accent, long_m.line_h / 2);
  CHECK(region_identical(top_tex, mid_tex, 0, long_m.body_y));
  CHECK(region_identical(top_tex, mid_tex, long_m.body_y + long_m.body_h, top_tex.height));

  const std::string cfg = std::string("/tmp/sf-mcp-native-callout-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());

  sf::Json call = sf::Json::object();
  call.set("title", sf::Json("Pancakes"));
  call.set("body", sf::Json(long_body));
  call.set("badge", sf::Json("AI"));
  call.set("x", sf::Json(0.0));
  call.set("y", sf::Json(1.4));
  call.set("z", sf::Json(-1.0));
  call.set("cursor_first", sf::Json(false));
  sf::Json drawn = scene.draw_callout(call);
  CHECK(drawn.at("ok").as_bool());
  CHECK(drawn.at("overflowing").as_bool());
  CHECK(drawn.at("max_scroll").as_int() > 0);
  CHECK(drawn.at("scroll_offset").as_int() == 0);
  const std::string id = drawn.at("id").as_string();

  sf::Json too_high = sf::Json::object();
  too_high.set("id", sf::Json(id));
  too_high.set("scroll_offset", sf::Json(99999));
  sf::Json high = scene.scroll_callout(too_high);
  CHECK(high.at("ok").as_bool());
  CHECK(high.at("scroll_offset").as_int() == high.at("max_scroll").as_int());

  sf::Json too_low = sf::Json::object();
  too_low.set("id", sf::Json(id));
  too_low.set("scroll_offset", sf::Json(-40));
  sf::Json low = scene.scroll_callout(too_low);
  CHECK(low.at("scroll_offset").as_int() == 0);

  sf::Json delta = sf::Json::object();
  delta.set("id", sf::Json(id));
  delta.set("delta", sf::Json(50));
  sf::Json nudged = scene.scroll_callout(delta);
  CHECK(nudged.at("scroll_offset").as_int() == 50);

  sf::Json missing = scene.scroll_callout(sf::Json::object());
  CHECK(missing.at("ok").as_bool() == false);

  sf::ControllerSample idle = resting_hand("left", {-0.8f, 1.4f, 0.4f});
  sf::ControllerSample ray = aiming_hand("right", {0.f, 1.4f, 0.f}, {0.f, 1.4f, -1.f}, 0.f);
  ray.stick_y = -1.f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(0.05f);
  sf::Json state = scene.spatial_state();
  bool saw = false;
  for (const auto& d : state.at("drawings").items()) {
    if (d.at("id").as_string() != id) continue;
    saw = true;
    CHECK(d.at("overflowing").as_bool());
    CHECK(d.at("scroll_offset").as_int() > 50);
    CHECK(d.at("scroll_offset").as_int() <= d.at("max_scroll").as_int());
  }
  CHECK(saw);

  const int after_stick = [&]() {
    sf::Json st = scene.spatial_state();
    for (const auto& d : st.at("drawings").items()) {
      if (d.at("id").as_string() == id) return d.at("scroll_offset").as_int();
    }
    return -1;
  }();
  ray = aiming_hand("right", {1.2f, 1.4f, 0.f}, {1.2f, 1.4f, -1.f}, 0.f);
  ray.stick_y = -1.f;
  sf::mock_set_controllers(backend.get(), {idle, ray});
  scene.tick(0.05f);
  int missed = -1;
  sf::Json miss_state = scene.spatial_state();
  for (const auto& d : miss_state.at("drawings").items()) {
    if (d.at("id").as_string() == id) missed = d.at("scroll_offset").as_int();
  }
  CHECK(missed == after_stick);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_freeze_lock_models_and_callouts() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-freeze-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const float dt = 1.f / 60.f;

  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_cube"));
  spawn.set("id", sf::Json("freeze-cube"));
  spawn.set("x", sf::Json(0.0));
  spawn.set("y", sf::Json(1.2));
  spawn.set("z", sf::Json(-0.8));
  spawn.set("scale", sf::Json(0.2));
  spawn.set("physics", sf::Json(true));
  CHECK(scene.spawn_3d_model(spawn).at("ok").as_bool());
  for (int i = 0; i < 12; ++i) scene.tick(dt);
  sf::Json listed = scene.list_3d_models();
  const double y_before = listed.at("models").items()[0].at("y").as_number();
  CHECK(y_before < 1.2);

  sf::Json freeze = sf::Json::object();
  freeze.set("id", sf::Json("freeze-cube"));
  freeze.set("kind", sf::Json("model"));
  freeze.set("frozen", sf::Json(true));
  sf::Json froze = scene.set_frozen(freeze);
  CHECK(froze.at("ok").as_bool());
  CHECK(froze.at("frozen").as_bool());
  CHECK(froze.at("model").at("frozen").as_bool());
  CHECK(std::fabs(froze.at("model").at("velocity").items()[1].as_number()) < 1e-6);

  const double y_frozen = scene.list_3d_models().at("models").items()[0].at("y").as_number();
  for (int i = 0; i < 60; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("frozen").as_bool());
  CHECK(std::fabs(listed.at("models").items()[0].at("y").as_number() - y_frozen) < 1e-4);

  sf::Json impulse = sf::Json::object();
  impulse.set("object_id", sf::Json("freeze-cube"));
  sf::Json imp = sf::Json::array();
  imp.push(sf::Json(0.0));
  imp.push(sf::Json(4.0));
  imp.push(sf::Json(0.0));
  impulse.set("impulse", std::move(imp));
  CHECK(!scene.apply_impulse(impulse).at("ok").as_bool());

  sf::ControllerSample idle = resting_hand("left", {-0.4f, 1.4f, 0.2f});
  sf::Vec3 cube_pos{0.f, static_cast<float>(y_frozen), -0.8f};
  sf::ControllerSample ray = aiming_hand("right", {0.f, static_cast<float>(y_frozen), 0.f}, cube_pos, 1.f);
  sf::mock_set_controllers(backend.get(), {idle, ray});
  for (int i = 0; i < 8; ++i) scene.tick(dt);
  listed = scene.list_3d_models();
  CHECK(listed.at("models").items()[0].at("grabbed_by").is_null());
  CHECK(std::fabs(listed.at("models").items()[0].at("y").as_number() - y_frozen) < 1e-4);

  sf::Json thaw = sf::Json::object();
  thaw.set("id", sf::Json("freeze-cube"));
  thaw.set("frozen", sf::Json(false));
  CHECK(scene.set_frozen(thaw).at("ok").as_bool());
  CHECK(!scene.list_3d_models().at("models").items()[0].at("frozen").as_bool());
  CHECK(scene.apply_impulse(impulse).at("ok").as_bool());

  sf::Json call = sf::Json::object();
  call.set("title", sf::Json("Pinned"));
  call.set("body", sf::Json("Stay"));
  call.set("cursor_first", sf::Json(false));
  call.set("x", sf::Json(0.2));
  call.set("y", sf::Json(1.3));
  call.set("z", sf::Json(-0.9));
  sf::Json drawn = scene.draw_callout(call);
  CHECK(drawn.at("ok").as_bool());
  const std::string callout_id = drawn.at("id").as_string();
  CHECK(!drawn.at("frozen").as_bool());
  sf::Json freeze_call = sf::Json::object();
  freeze_call.set("id", sf::Json(callout_id));
  freeze_call.set("kind", sf::Json("callout"));
  freeze_call.set("frozen", sf::Json(true));
  CHECK(scene.set_frozen(freeze_call).at("ok").as_bool());
  sf::Json frozen_list = scene.list_frozen();
  CHECK(frozen_list.at("ok").as_bool());
  CHECK(frozen_list.at("count").as_int() >= 1);
  bool saw_callout = false;
  sf::Json state = scene.spatial_state();
  for (const auto& d : state.at("drawings").items()) {
    if (d.at("id").as_string() == callout_id) {
      CHECK(d.at("frozen").as_bool());
      saw_callout = true;
    }
  }
  CHECK(saw_callout);

  backend->shutdown();
  std::error_code ec2;
  std::filesystem::remove_all(cfg, ec2);
}

static void test_style_c_bubbles_and_name_pill() {
  unsetenv("SF_CURSOR_LABEL");
  sf::set_cursor_label("");
  std::vector<sf::BubbleDrawItem> items;
  sf::BubbleDrawItem oldest;
  oldest.text = "Scanned desk surface";
  oldest.kind = "thought";
  oldest.dim = 0.62f;
  items.push_back(oldest);
  sf::BubbleDrawItem mid;
  mid.text = "Checking clearance...";
  mid.kind = "reply";
  mid.dim = 0.81f;
  items.push_back(mid);
  sf::BubbleDrawItem newest;
  newest.text = "Placing banker's lamp on your desk";
  newest.kind = "reply";
  newest.newest = true;
  newest.dim = 1.f;
  items.push_back(newest);
  auto laid = sf::layout_cursor_bubbles(items);
  CHECK(laid.size() == 3u);
  // Style C speech bubble text is regular weight.
  CHECK(!laid[0].bold);
  CHECK(!laid[1].bold);
  CHECK(!laid[2].bold);
  // Style C colors: crisp white primary, translucent white older pills, dark ink.
  CHECK(laid[0].fill.r == 255 && laid[0].fill.g == 255 && laid[0].fill.b == 255);
  CHECK(laid[0].fill.a == 252);
  CHECK(laid[0].text.r == 20 && laid[0].text.g == 24 && laid[0].text.b == 32);
  CHECK(laid[1].fill.r == 255 && laid[1].fill.g == 255 && laid[1].fill.b == 255);
  CHECK(laid[1].fill.a >= 195 && laid[1].fill.a <= 215);
  CHECK(laid[1].text.r == 24 && laid[1].text.g == 28 && laid[1].text.b == 36);
  CHECK(laid[2].fill.r == 255 && laid[2].fill.g == 255 && laid[2].fill.b == 255);
  CHECK(laid[2].fill.a >= 145 && laid[2].fill.a <= 165);
  CHECK(laid[2].fill.a < laid[1].fill.a);
  // Tight padding.
  CHECK(laid[0].pad_x <= 30);
  CHECK(laid[0].pad_y <= 20);
  CHECK(laid[1].pad_y <= 10);
  // Rendered pixels: primary interior is white, text pixels are dark.
  auto tex = sf::render_cursor_bubbles(items);
  auto at = [&](int x, int y, int c) {
    return tex.rgba[(static_cast<size_t>(y) * tex.width + x) * 4 + c];
  };
  const auto& P = laid[0];
  // Sample just inside the primary's top edge, away from text and corners.
  const int sx = P.x + P.w / 2;
  const int sy = P.y + 4;
  CHECK(at(sx, sy, 0) >= 250 && at(sx, sy, 1) >= 250 && at(sx, sy, 2) >= 250);
  CHECK(at(sx, sy, 3) >= 245);
  int dark_text = 0;
  for (int y = P.y; y < P.y + P.h; ++y) {
    for (int x = P.x; x < P.x + P.w; ++x) {
      if (at(x, y, 3) > 200 && at(x, y, 0) < 60 && at(x, y, 2) < 70) ++dark_text;
    }
  }
  CHECK(dark_text > 50);
  // Older pill interior is translucent white (not dark).
  const auto& O = laid[1];
  const int ox = O.x + O.w - 6;
  const int oy = O.y + O.h / 2;
  CHECK(at(ox, oy, 0) >= 245);
  CHECK(at(ox, oy, 3) >= 150 && at(ox, oy, 3) < 250);
  // Primary is a rounded rect, not a capsule: corner radius well under half height.
  CHECK(sf::kBubblePrimaryRadiusPx >= 24 && sf::kBubblePrimaryRadiusPx <= 28);
  CHECK(P.h > sf::kBubblePrimaryRadiusPx * 2);
  // Tail tip sits close to the body (short tucked pointer).
  CHECK(sf::kBubblePrimaryTailPx <= 24);
  CHECK(sf::kBubbleLeftPadPx - sf::kBubblePrimaryTailPx >= 2);

  // Name pill: default "MCP", configurable, never includes status.
  CHECK(sf::cursor_label() == "MCP");
  sf::set_cursor_label("Atlas");
  CHECK(sf::cursor_label() == "Atlas");
  CHECK(sf::format_cursor_label("drawing") == "Atlas");
  auto named = sf::render_cursor_orb(320, "some status", 0.f);
  auto named_plain = sf::render_cursor_orb(320, "", 0.f);
  CHECK(named.rgba == named_plain.rgba);
  sf::set_cursor_label("Atlas - drawing");
  CHECK(sf::cursor_label() == "Atlas");
  sf::set_cursor_label("");
  CHECK(sf::cursor_label() == "MCP");

  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  sf::Json lp = sf::Json::object();
  lp.set("label", sf::Json("Nova"));
  sf::Json lr = scene.cursor_set_label(lp);
  CHECK(lr.at("ok").as_bool());
  CHECK(lr.at("cursor_label").as_string() == "Nova");
  sf::Json gp = sf::Json::object();
  gp.set("x", sf::Json(0.2));
  gp.set("y", sf::Json(1.4));
  gp.set("z", sf::Json(-0.8));
  gp.set("status", sf::Json("Scanning desk"));
  sf::Json g = scene.cursor_glide(gp);
  CHECK(g.at("label").as_string() == "Nova");
  CHECK(g.at("status").as_string() == "Scanning desk");
  // Status was routed into a speech bubble.
  bool found = false;
  for (const auto& b : g.at("bubbles").items()) {
    if (b.at("text").as_string() == "Scanning desk") found = true;
  }
  CHECK(found);
  const int count_before = static_cast<int>(g.at("bubbles").items().size());
  sf::Json g2 = scene.cursor_glide(gp);
  CHECK(static_cast<int>(g2.at("bubbles").items().size()) == count_before);  // no duplicate
  lp.set("label", sf::Json(""));
  CHECK(scene.cursor_set_label(lp).at("cursor_label").as_string() == "MCP");
  backend->shutdown();
}


static sf::Surface mk_surface(const std::string& name, float x, float y, float z, float yaw = 0.f,
                              bool passive = false, float w = 0.8f, float d = 0.5f) {
  sf::Surface s;
  s.name = name;
  s.center = {x, y, z};
  s.yaw_rad = yaw;
  s.width_m = w;
  s.depth_m = d;
  s.source = passive ? "resting" : "manual";
  s.persistent = !passive;
  return s;
}

static void test_surface_proximity_override() {
  // Footprint distance: identical -> 0; side gap along X; yaw-aware.
  sf::Surface a = mk_surface("a", 0.f, 0.8f, 0.f);
  CHECK(sf::surface_footprint_distance(a, a) == 0.f);
  sf::Surface gap10 = mk_surface("g", 0.9f, 0.8f, 0.f);  // edges at 0.4 and 0.5 -> 0.10 gap
  CHECK(std::fabs(sf::surface_footprint_distance(a, gap10) - 0.10f) < 1e-4f);
  sf::Surface gap20 = mk_surface("g", 1.0f, 0.8f, 0.f);  // 0.20 gap
  CHECK(std::fabs(sf::surface_footprint_distance(a, gap20) - 0.20f) < 1e-4f);
  CHECK(sf::surfaces_near(a, gap10));
  CHECK(!sf::surfaces_near(a, gap20));
  // Slight move (5 cm) of the same desk footprint overlaps heavily.
  CHECK(sf::surfaces_near(a, mk_surface("m", 0.05f, 0.8f, 0.f)));
  // Height tolerance (0.10 m).
  CHECK(sf::surfaces_near(a, mk_surface("h", 0.05f, 0.89f, 0.f)));
  CHECK(!sf::surfaces_near(a, mk_surface("h", 0.05f, 0.95f, 0.f)));
  // Yaw: b rotated 90 deg centered 0.5 m along +Z. a depth half 0.25, b width half 0.4 -> overlap.
  sf::Surface rot = mk_surface("r", 0.f, 0.8f, 0.5f, 1.5707963f);
  CHECK(sf::surface_footprint_distance(a, rot) == 0.f);
  // Same center offset along +Z without rotation: b depth half 0.25 -> gap 0.
  // Move to z=0.75: unrotated gap = 0.75-0.25-0.25 = 0.25; rotated, b extends 0.4 along z -> gap 0.10.
  sf::Surface rot2 = mk_surface("r", 0.f, 0.8f, 0.75f, 1.5707963f);
  CHECK(std::fabs(sf::surface_footprint_distance(a, rot2) - 0.10f) < 1e-4f);
  sf::Surface unrot2 = mk_surface("u", 0.f, 0.8f, 0.75f);
  CHECK(std::fabs(sf::surface_footprint_distance(a, unrot2) - 0.25f) < 1e-4f);
  // Corner-to-corner diagonal gap: offset (0.4+0.4+0.06, 0.25+0.25+0.08) -> dist 0.10.
  sf::Surface diag = mk_surface("d", 0.86f, 0.8f, 0.58f);
  CHECK(std::fabs(sf::surface_footprint_distance(a, diag) - 0.10f) < 1e-4f);

  // Registry: manual newest wins over manual + passive.
  {
    sf::SurfaceRegistry reg;
    sf::Surface first = reg.add(mk_surface("first", 0.f, 0.8f, 0.f));
    sf::Surface passive = reg.add(mk_surface("passive", 0.3f, 0.8f, 0.1f, 0.f, true));
    sf::Surface far = reg.add(mk_surface("far", 3.f, 0.8f, 0.f));
    sf::Surface high = reg.add(mk_surface("shelf", 0.f, 1.1f, 0.f));
    sf::SurfaceOverrideResult res = reg.add_overriding(mk_surface("newest", 0.05f, 0.8f, 0.f));
    CHECK(res.replaced_ids.size() == 1);
    CHECK(reg.find(first.id) == nullptr);
    CHECK(reg.find(passive.id) != nullptr);  // resting surface is separate
    CHECK(reg.find(far.id) != nullptr);
    CHECK(reg.find(high.id) != nullptr);
    CHECK(reg.find(res.surface.id) != nullptr);
    CHECK(reg.surfaces().size() == 4);
  }
  // Registry: a manual mark never replaces the separate resting surface.
  {
    sf::SurfaceRegistry reg;
    sf::Surface rest = mk_surface("resting", 0.f, 0.8f, 0.f, 0.f, true);
    rest.id = "surface-rest";
    reg.add(rest);
    sf::SurfaceOverrideResult res = reg.add_overriding(mk_surface("desk", 0.05f, 0.8f, 0.f));
    CHECK(res.replaced_ids.empty());
    CHECK(reg.find("surface-rest") != nullptr);
    CHECK(reg.surfaces().size() == 2);
  }

  // Scene: two manual marks 5 cm apart -> only the newest remains, replaced_ids reported,
  // and the removal is persisted.
  const std::string cfg = std::string("/tmp/sf-mcp-native-override-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  {
    sf::Scene scene(backend.get());
    sf::Json m1 = sf::Json::object();
    m1.set("name", sf::Json("desk"));
    m1.set("x", sf::Json(0.0));
    m1.set("y", sf::Json(0.835));
    m1.set("z", sf::Json(-0.6));
    sf::Json r1 = scene.mark_surface(m1);
    CHECK(r1.at("replaced_ids").items().empty());
    sf::Json m2 = m1;
    m2.set("x", sf::Json(0.05));
    sf::Json r2 = scene.mark_surface(m2);
    CHECK(r2.at("replaced_ids").items().size() == 1);
    CHECK(r2.at("replaced_ids").items()[0].as_string() == r1.at("id").as_string());
    sf::Json listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    CHECK(listed.at("surfaces").items()[0].at("id").as_string() == r2.at("id").as_string());
    CHECK(listed.at("outline_surface_id").as_string() == r2.at("id").as_string());
    const std::string disk = read_file_text(cfg + "/surfaces.json");
    CHECK(disk.find("\"" + r1.at("id").as_string() + "\"") == std::string::npos);
    CHECK(disk.find("\"" + r2.at("id").as_string() + "\"") != std::string::npos);
    // Far-away mark keeps both.
    sf::Json m3 = m1;
    m3.set("x", sf::Json(2.5));
    sf::Json r3 = scene.mark_surface(m3);
    CHECK(r3.at("replaced_ids").items().empty());
    CHECK(scene.list_surfaces().at("surfaces").items().size() == 2);
  }
  // Scene: resting controller moved slightly replaces its earlier passive surface; a resting
  // controller near a manual surface creates nothing.
  {
    std::filesystem::remove_all(cfg);
    auto backend2 = sf::make_mock_backend();
    CHECK(backend2->init(&err));
    sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
    left.trigger_value = 1.f;
    left.trigger = true;
    sf::mock_set_controllers(backend2.get(), {left, resting_hand("right", {0.6f, 0.85f, -0.7f})});
    setenv("STEAM_FRAME_MCP_RESTING_SURFACES", "1", 1);  // opt-in detector
    sf::Scene scene(backend2.get());
    unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
    for (int i = 0; i < 16; ++i) scene.tick(0.1f);
    sf::Json listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    const std::string first_id = listed.at("surfaces").items()[0].at("id").as_string();
    // Lift, move 5 cm (outside nothing: still overlapping), set down again.
    sf::mock_set_controllers(backend2.get(), {left, resting_hand("right", {0.65f, 1.3f, -0.7f})});
    for (int i = 0; i < 3; ++i) scene.tick(0.1f);
    sf::mock_set_controllers(backend2.get(), {left, resting_hand("right", {0.65f, 0.85f, -0.7f})});
    for (int i = 0; i < 16; ++i) scene.tick(0.1f);
    listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    CHECK(listed.at("surfaces").items()[0].at("id").as_string() == first_id);
    CHECK(first_id == "surface-rest");
    CHECK(std::fabs(listed.at("surfaces").items()[0].at("x").as_number() - 0.65) < 1e-3);

    // Second controller rests on the same desk -> replaces, not duplicates.
    sf::ControllerSample right_up = resting_hand("right", {0.65f, 1.3f, -0.7f});
    right_up.trigger_value = 1.f;  // squeezed: not a resting candidate
    sf::mock_set_controllers(backend2.get(), {resting_hand("left", {0.3f, 0.85f, -0.7f}), right_up});
    for (int i = 0; i < 16; ++i) scene.tick(0.1f);
    listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    CHECK(listed.at("surfaces").items()[0].at("id").as_string() == "surface-rest");

    // Manual surface elsewhere; resting next to it is suppressed and manual survives.
    sf::Json mm = sf::Json::object();
    mm.set("name", sf::Json("manual"));
    mm.set("x", sf::Json(-0.6));
    mm.set("y", sf::Json(0.835));
    mm.set("z", sf::Json(-0.3));
    mm.set("show_outline", sf::Json(false));
    sf::Json manual = scene.mark_surface(mm);
    const size_t before = scene.list_surfaces().at("surfaces").items().size();
    sf::ControllerSample left_up = resting_hand("left", {0.3f, 1.3f, -0.7f});
    left_up.trigger_value = 1.f;  // squeezed: not a resting candidate
    sf::mock_set_controllers(backend2.get(), {left_up,
                                              resting_hand("right", {-0.55f, 0.85f, -0.3f})});
    for (int i = 0; i < 16; ++i) scene.tick(0.1f);
    listed = scene.list_surfaces();
    // Separate: the resting surface moves next to the manual one without touching it.
    CHECK(listed.at("surfaces").items().size() == before);
    CHECK(listed.at("surfaces").items().size() == 2);
    bool manual_present = false;
    for (const auto& s : listed.at("surfaces").items()) {
      if (s.at("id").as_string() == manual.at("id").as_string()) manual_present = true;
    }
    CHECK(manual_present);
    backend2->shutdown();
  }
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_surface_outline_persist() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-sticky-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.trigger_value = 1.f;
  left.trigger = true;
  sf::mock_set_controllers(backend.get(), {left, resting_hand("right", {0.6f, 1.3f, -0.7f})});
  sf::Scene scene(backend.get());
  sf::Json m = sf::Json::object();
  m.set("name", sf::Json("desk"));
  m.set("x", sf::Json(0.0));
  m.set("y", sf::Json(0.835));
  m.set("z", sf::Json(-0.6));
  sf::Json made = scene.mark_surface(m);
  const std::string id = made.at("id").as_string();
  // Default: fades away after a few seconds.
  for (int i = 0; i < 60; ++i) scene.tick(0.1f);
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));
  // Explicit show (including legacy persist=true) uses fade_after_s (default 30s)
  // and still auto-fades rather than staying forever.
  sf::Json show = sf::Json::object();
  show.set("surface_id", sf::Json(id));
  show.set("persist", sf::Json(true));
  sf::Json shown = scene.show_surface_outline_for(show);
  CHECK(shown.at("ok").as_bool());
  CHECK(shown.at("outline_visible").as_bool());
  CHECK(std::fabs(shown.at("fade_after_s").as_number() - sf::kOutlineFadeExplicitDefaultS) < 1e-3);
  for (int i = 0; i < 100; ++i) scene.tick(0.1f);  // 10s < 30s: still visible
  CHECK(scene.list_surfaces().at("outline_visible").as_bool());
  for (int i = 0; i < 220; ++i) scene.tick(0.1f);  // 32s > 30s + 0.4s fade: auto-faded
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));
  // Custom short fade_after_s fades on schedule.
  sf::Json custom = sf::Json::object();
  custom.set("surface_id", sf::Json(id));
  custom.set("fade_after_s", sf::Json(1.0));
  sf::Json again = scene.show_surface_outline_for(custom);
  CHECK(again.at("outline_visible").as_bool());
  for (int i = 0; i < 20; ++i) scene.tick(0.1f);
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));
  // visible=false hides immediately.
  scene.show_surface_outline_for(show);
  sf::Json hide = sf::Json::object();
  hide.set("surface_id", sf::Json(id));
  hide.set("visible", sf::Json(false));
  CHECK(!scene.show_surface_outline_for(hide).at("outline_visible").as_bool(true));
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}


static std::vector<const sf::Model3D*> outline_pieces(sf::Scene& scene) {
  std::vector<const sf::Model3D*> out;
  for (const auto& m : scene.scenegraph().models()) {
    if (m.helper && m.id.rfind("__sf_outline_", 0) == 0) out.push_back(&m);
  }
  return out;
}

static const sf::Model3D* outline_piece(sf::Scene& scene, const std::string& suffix_id) {
  for (const auto* m : outline_pieces(scene)) {
    if (m->id == suffix_id) return m;
  }
  return nullptr;
}

static void test_corner_slab_hit_matches_drawn_square() {
  sf::Surface s;
  s.center = {0.1f, 0.8f, -0.2f};
  s.width_m = 0.8f;
  s.depth_m = 0.5f;
  s.yaw_rad = 0.6f;
  sf::Vec3 handles[4];
  sf::surface_corner_handle_centers(s, handles);
  const sf::Vec3 down{0.f, -1.f, 0.f};
  const float half_vis = sf::kCornerHandleSizeM * 0.5f;
  const float half_hit = sf::kCornerHandleHitSizeM * 0.5f;
  for (int i = 0; i < 4; ++i) {
    // Each 4x4 cm corner square must sit strictly INSIDE the rectangle, flush with both edges.
    const sf::Vec3 loc = sf::surface_local_xz(s, handles[i]);
    CHECK(std::fabs(std::fabs(loc.x) + half_vis - s.width_m * 0.5f) < 1e-4f);
    CHECK(std::fabs(std::fabs(loc.z) + half_vis - s.depth_m * 0.5f) < 1e-4f);
    sf::Vec3 above = handles[i];
    above.y += 0.4f;
    CHECK(sf::pick_outline_handle(s, above, down, above) == i);
    // Inside the drawn 4x4 cm square.
    const sf::Vec3 in = sf::rotate_yaw({half_vis - 0.004f, 0.f, 0.f}, s.yaw_rad);
    sf::Vec3 pin = above + in;
    CHECK(sf::pick_outline_handle(s, pin, down, pin) == i);
    // Outside the hit target: not a corner hit.
    const sf::Vec3 out = sf::rotate_yaw({half_hit + 0.015f, 0.f, half_hit + 0.015f}, s.yaw_rad);
    sf::Vec3 pout = above + out;
    CHECK(sf::pick_outline_handle(s, pout, down, pout) != i);
  }
  // Center of the surface hits the translucent fill handle (kOutlineFill).
  sf::Vec3 mid = s.center;
  mid.y += 0.4f;
  CHECK(sf::pick_outline_handle(s, mid, down, mid) == sf::kOutlineFill);
}

static void test_c3_outline_yaw_consistency() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-c3-yaw-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const float yaw = 0.6f;
  sf::Json mark = sf::Json::object();
  mark.set("name", sf::Json("desk"));
  mark.set("x", sf::Json(0.1));
  mark.set("y", sf::Json(0.835));
  mark.set("z", sf::Json(-0.2));
  mark.set("width_m", sf::Json(0.8));
  mark.set("depth_m", sf::Json(0.5));
  mark.set("yaw_rad", sf::Json(yaw));
  sf::Json made = scene.mark_surface(mark);
  CHECK(made.at("ok").as_bool());
  const std::string sid = made.at("id").as_string();
  sf::Surface s;
  s.center = {0.1f, 0.8f, -0.2f};
  s.width_m = 0.8f;
  s.depth_m = 0.5f;
  s.yaw_rad = yaw;
  const std::string pre = "__sf_outline_" + sid + "_";
  const bool c3 = outline_piece(scene, pre + "fill") != nullptr;
  if (c3) {
    // Corner bracket arm caps sit at the arm tips; the bracket elbow is the corner.
    // Near/far bars sit exactly mid-span on the +/-Z local edges.
    sf::Vec3 bars[2];
    sf::surface_bar_centers(s, bars);
    const sf::Model3D* bn = outline_piece(scene, pre + "bn");
    const sf::Model3D* bf = outline_piece(scene, pre + "bf");
    CHECK(bn && bf);
    if (bn) {
      CHECK(std::fabs(bn->position.x - bars[0].x) < 1e-4f);
      CHECK(std::fabs(bn->position.z - bars[0].z) < 1e-4f);
      // Bar runs along the surface's local X axis.
      const sf::Vec3 ax = sf::quat_rotate(bn->rotation, {1.f, 0.f, 0.f});
      const sf::Vec3 want = sf::rotate_yaw({1.f, 0.f, 0.f}, yaw);
      CHECK(std::fabs(ax.x - want.x) < 1e-4f && std::fabs(ax.z - want.z) < 1e-4f);
    }
    if (bf) {
      CHECK(std::fabs(bf->position.x - bars[1].x) < 1e-4f);
      CHECK(std::fabs(bf->position.z - bars[1].z) < 1e-4f);
    }
    // Fill lies flat: its normal (+/-Z of the square) points up.
    const sf::Model3D* fill = outline_piece(scene, pre + "fill");
    const sf::Vec3 n = sf::quat_rotate(fill->rotation, {0.f, 0.f, -1.f});
    CHECK(n.y > 0.99f);
    // Bars are straight cubes with no round end-cap cylinders.
    CHECK(outline_piece(scene, pre + "bna") == nullptr);
    CHECK(outline_piece(scene, pre + "bnb") == nullptr);
    CHECK(outline_piece(scene, pre + "bfa") == nullptr);
    CHECK(outline_piece(scene, pre + "bfb") == nullptr);
    // One flat 4x4 cm square slab tucked inside each corner, flush with both edges.
    sf::Vec3 corners[4];
    sf::surface_corner_handle_centers(s, corners);
    for (int i = 0; i < 4; ++i) {
      const sf::Model3D* k = outline_piece(scene, pre + "k" + std::to_string(i));
      CHECK(k);
      CHECK(outline_piece(scene, pre + "k" + std::to_string(i) + "ax") == nullptr);
      if (!k) continue;
      CHECK(std::fabs(k->position.x - corners[i].x) < 1e-4f);
      CHECK(std::fabs(k->position.z - corners[i].z) < 1e-4f);
      CHECK(std::fabs(k->position.y - s.center.y) < 0.01f);
      CHECK(std::fabs(k->scale.x - sf::kCornerHandleSizeM) < 1e-5f);
      CHECK(std::fabs(k->scale.z - sf::kCornerHandleSizeM) < 1e-5f);
    }
  } else {
    // Legacy fallback: edge pieces align with the corner-derived edge midpoints.
    sf::Vec3 corners[4];
    sf::surface_corners(s, corners);
    const sf::Model3D* e0 = outline_piece(scene, pre + "e0");
    CHECK(e0);
    if (e0) {
      const sf::Vec3 mid = (corners[0] + corners[1]) * 0.5f;
      CHECK(std::fabs(e0->position.x - mid.x) < 1e-4f);
      CHECK(std::fabs(e0->position.z - mid.z) < 1e-4f);
      const sf::Vec3 ax = sf::quat_rotate(e0->rotation, {0.f, 0.f, 1.f});
      const sf::Vec3 want = sf::rotate_yaw({0.f, 0.f, 1.f}, yaw);
      CHECK(std::fabs(std::fabs(ax.x) - std::fabs(want.x)) < 1e-4f);
      CHECK(std::fabs(ax.z - want.z) < 1e-4f || std::fabs(ax.z + want.z) < 1e-4f);
    }
  }
  std::printf("c3 outline style: %s\n", c3 ? "stock C3" : "legacy fallback");
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static sf::Json c3_mark(sf::Scene& scene, double x, double z, double yaw = 0.0) {
  sf::Json mark = sf::Json::object();
  mark.set("name", sf::Json("desk"));
  mark.set("x", sf::Json(x));
  mark.set("y", sf::Json(0.835));
  mark.set("z", sf::Json(z));
  mark.set("width_m", sf::Json(0.8));
  mark.set("depth_m", sf::Json(0.5));
  mark.set("yaw_rad", sf::Json(yaw));
  mark.set("show_outline", sf::Json(false));
  return scene.mark_surface(mark);
}

static void c3_show(sf::Scene& scene, const std::string& id) {
  sf::Json show = sf::Json::object();
  show.set("surface_id", sf::Json(id));
  show.set("persist", sf::Json(true));
  CHECK(scene.show_surface_outline_for(show).at("outline_visible").as_bool());
}


static void test_resting_latch_jitter_no_churn() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-latch-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.trigger_value = 1.f;
  left.trigger = true;
  sf::mock_set_controllers(backend.get(), {left, resting_hand("right", {0.6f, 0.85f, -0.7f})});
  setenv("STEAM_FRAME_MCP_RESTING_SURFACES", "1", 1);  // opt-in detector
  sf::Scene scene(backend.get());
  unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
  for (int i = 0; i < 16; ++i) scene.tick(0.1f);
  sf::Json listed = scene.list_surfaces();
  CHECK(listed.at("surfaces").items().size() == 1);
  const std::string id = listed.at("surfaces").items()[0].at("id").as_string();

  // Stationary controller with tracking jitter (position, orientation) and brief
  // dropouts for ~10 s: the id must not churn.
  for (int i = 0; i < 100; ++i) {
    sf::ControllerSample r = resting_hand("right", {0.6f, 0.85f, -0.7f});
    const float j = (i % 2) ? 0.004f : -0.004f;
    r.pose.position.x += j;
    r.pose.position.z -= j;
    r.origin = r.pose.position;
    r.pose.orientation = sf::quat_from_euler_deg(0.f, (i % 3) ? 3.f : -3.f, 0.f);
    if (i % 17 == 5) {
      r.pose.valid = false;  // one-tick dropout (0.1 s)
      r.connected = (i % 34) != 5;
    }
    sf::mock_set_controllers(backend.get(), {left, r});
    scene.tick(0.1f);
    listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    CHECK(listed.at("surfaces").items()[0].at("id").as_string() == id);
  }

  // Genuine move: lift, shift 8 cm, set down -> newest wins, new id.
  sf::mock_set_controllers(backend.get(), {left, resting_hand("right", {0.68f, 1.3f, -0.7f})});
  for (int i = 0; i < 3; ++i) scene.tick(0.1f);
  sf::mock_set_controllers(backend.get(), {left, resting_hand("right", {0.68f, 0.85f, -0.7f})});
  for (int i = 0; i < 16; ++i) scene.tick(0.1f);
  listed = scene.list_surfaces();
  CHECK(listed.at("surfaces").items().size() == 1);
  CHECK(listed.at("surfaces").items()[0].at("id").as_string() == id);
  CHECK(id == "surface-rest");

  // Latch unit checks: grip press re-arms; tracking lost > 0.5 s re-arms.
  sf::RestingHandState st;
  sf::RestingSample h;
  h.role = "right";
  h.connected = true;
  h.valid = true;
  h.position = {0.6f, 0.85f, -0.7f};
  h.direction = {0.f, 0.f, -1.f};
  const sf::Vec3 hmd{0.f, 1.6f, 0.f};
  bool should = false;
  for (int i = 0; i < 10; ++i) sf::resting_update(&st, h, hmd, 0.2f, &should);
  CHECK(st.fired);
  h.grip_value = 0.9f;
  sf::resting_update(&st, h, hmd, 0.1f, &should);
  CHECK(!st.fired);
  h.grip_value = 0.f;
  for (int i = 0; i < 10; ++i) sf::resting_update(&st, h, hmd, 0.2f, &should);
  CHECK(st.fired);
  h.valid = false;
  for (int i = 0; i < 30; ++i) sf::resting_update(&st, h, hmd, 0.1f, &should);
  CHECK(st.fired);  // a 3 s dropout keeps the latch
  h.valid = true;
  for (int i = 0; i < 20; ++i) {
    sf::resting_update(&st, h, hmd, 0.1f, &should);
    CHECK(!should);  // back in the same spot: no re-fire
  }
  CHECK(st.fired);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_resting_replacement_suppressed_during_drag() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-dragguard-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.trigger_value = 1.f;
  left.trigger = true;
  sf::ControllerSample right = resting_hand("right", {0.6f, 0.87f, -0.7f});
  sf::mock_set_controllers(backend.get(), {left, right});
  setenv("STEAM_FRAME_MCP_RESTING_SURFACES", "1", 1);  // opt-in detector
  sf::Scene scene(backend.get());
  unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
  for (int i = 0; i < 16; ++i) scene.tick(0.1f);
  sf::Json listed = scene.list_surfaces();
  CHECK(listed.at("surfaces").items().size() == 1);
  const std::string id = listed.at("surfaces").items()[0].at("id").as_string();
  c3_show(scene, id);
  const float sy = static_cast<float>(listed.at("surfaces").items()[0].at("y").as_number());
  sf::Vec3 corners[4];
  {
    sf::Surface s;
    s.center = {static_cast<float>(listed.at("surfaces").items()[0].at("x").as_number()), sy,
                static_cast<float>(listed.at("surfaces").items()[0].at("z").as_number())};
    s.width_m = 0.8f;
    s.depth_m = 0.5f;
    s.yaw_rad = static_cast<float>(listed.at("surfaces").items()[0].at("yaw_rad").as_number());
    sf::surface_corners(s, corners);
  }
  // Left hand grabs corner 0 with the trigger and holds.
  sf::ControllerSample l = resting_hand("left", {corners[0].x, sy + 0.3f, corners[0].z});
  l.origin = {corners[0].x, sy + 0.35f, corners[0].z};
  l.direction = {0.f, -1.f, 0.f};
  l.trigger_value = 1.f;
  l.trigger = true;
  sf::mock_set_controllers(backend.get(), {l, right});
  for (int i = 0; i < 2; ++i) scene.tick(0.05f);

  // Right controller is picked up, moved 8 cm and set down again while the drag is held.
  sf::ControllerSample rup = resting_hand("right", {0.68f, 1.3f, -0.7f});
  for (int i = 0; i < 3; ++i) {
    sf::mock_set_controllers(backend.get(), {l, rup});
    scene.tick(0.1f);
  }
  sf::ControllerSample rnew = resting_hand("right", {0.68f, 0.87f, -0.7f});
  for (int i = 0; i < 20; ++i) {
    sf::mock_set_controllers(backend.get(), {l, rnew});
    scene.tick(0.1f);
  }
  listed = scene.list_surfaces();
  CHECK(listed.at("surfaces").items().size() == 1);
  CHECK(listed.at("surfaces").items()[0].at("id").as_string() == id);
  CHECK(listed.at("outline_surface_id").as_string() == id);

  // Drag still live: moving the left hand outward resizes the surface.
  l.origin = {corners[0].x + 0.1f, sy + 0.35f, corners[0].z + 0.1f};
  for (int i = 0; i < 2; ++i) {
    sf::mock_set_controllers(backend.get(), {l, rnew});
    scene.tick(0.05f);
  }
  listed = scene.list_surfaces();
  CHECK(listed.at("surfaces").items()[0].at("width_m").as_number() > 0.85);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_persisted_outline_grab_trigger_and_grip() {
  for (int mode = 0; mode < 2; ++mode) {
    const bool use_grip = mode == 1;
    const std::string cfg = std::string("/tmp/sf-mcp-native-persist-grab-") + std::to_string(getpid());
    setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
    auto backend = sf::make_mock_backend();
    std::string err;
    CHECK(backend->init(&err));
    sf::Scene scene(backend.get());
    const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
    c3_show(scene, sid);
    sf::Json listed = scene.list_surfaces();
    CHECK(listed.at("outline_visible").as_bool());
    sf::Surface s;
    s.center = {0.f, 0.835f, -0.6f};
    s.width_m = 0.8f;
    s.depth_m = 0.5f;
    sf::Vec3 corners[4];
    sf::surface_corners(s, corners);
    sf::Vec3 bars[2];
    sf::surface_bar_centers(s, bars);

    auto set_grab = [&](sf::ControllerSample& c, bool on) {
      if (use_grip) {
        c.grip_value = on ? 0.9f : 0.f;
        c.grip = on;
      } else {
        c.trigger_value = on ? 1.f : 0.f;
        c.trigger = on;
      }
    };
    // Corner 2: grab and drag outward.
    sf::ControllerSample hand = resting_hand("right", {corners[2].x, 1.0f, corners[2].z});
    hand.origin = {corners[2].x, 1.2f, corners[2].z};
    hand.direction = {0.f, -1.f, 0.f};
    set_grab(hand, true);
    sf::mock_set_controllers(backend.get(), {hand});
    for (int i = 0; i < 3; ++i) scene.tick(0.016f);
    hand.origin.x -= 0.1f;
    hand.origin.z -= 0.1f;
    sf::mock_set_controllers(backend.get(), {hand});
    for (int i = 0; i < 3; ++i) scene.tick(0.016f);
    listed = scene.list_surfaces();
    CHECK(std::fabs(listed.at("surfaces").items()[0].at("width_m").as_number() - 0.9) < 1e-3);
    CHECK(std::fabs(listed.at("surfaces").items()[0].at("depth_m").as_number() - 0.6) < 1e-3);
    set_grab(hand, false);
    sf::mock_set_controllers(backend.get(), {hand});
    scene.tick(0.016f);

    // Near bar: grab and move.
    listed = scene.list_surfaces();
    const sf::Json& s1 = listed.at("surfaces").items()[0];
    sf::Surface cur;
    cur.center = {static_cast<float>(s1.at("x").as_number()),
                  static_cast<float>(s1.at("y").as_number()),
                  static_cast<float>(s1.at("z").as_number())};
    cur.width_m = static_cast<float>(s1.at("width_m").as_number());
    cur.depth_m = static_cast<float>(s1.at("depth_m").as_number());
    sf::surface_bar_centers(cur, bars);
    hand.origin = {bars[0].x, 1.2f, bars[0].z};
    set_grab(hand, true);
    sf::mock_set_controllers(backend.get(), {hand});
    for (int i = 0; i < 3; ++i) scene.tick(0.016f);
    hand.origin.x += 0.15f;
    sf::mock_set_controllers(backend.get(), {hand});
    for (int i = 0; i < 3; ++i) scene.tick(0.016f);
    listed = scene.list_surfaces();
    CHECK(std::fabs(listed.at("surfaces").items()[0].at("x").as_number() - (cur.center.x + 0.15f)) < 1e-3);
    CHECK(std::fabs(listed.at("surfaces").items()[0].at("width_m").as_number() - cur.width_m) < 1e-3);
    CHECK(listed.at("outline_visible").as_bool());
    CHECK(listed.at("outline_fade_after_s").as_number() >= sf::kOutlineFadeExplicitDefaultS - 1e-3);
    backend->shutdown();
    std::error_code ec;
    std::filesystem::remove_all(cfg, ec);
  }
}

static void test_opacity_node_wraps_translucent_model() {
  sf::SceneGraphManager sg;
  sf::Json spawn = sf::Json::object();
  spawn.set("source", sf::Json("unit_square"));
  spawn.set("id", sf::Json("fill"));
  spawn.set("color", sf::Json("#1f83e0"));
  spawn.set("opacity", sf::Json(0.18));
  CHECK(sg.spawn_3d_model(spawn).at("ok").as_bool());
  std::string err;
  sf::Json payload = sf::Json::parse(sg.last_payload(), &err);
  const sf::Json& xf = sg_child(payload, 0);
  const sf::Json& op = xf.at("children").items()[0];
  CHECK(op.at("type").as_string() == "opacity");
  CHECK(std::fabs(op.at("properties").at("opacity").as_number() - 0.18) < 1e-5);
  CHECK(op.at("children").items()[0].at("type").as_string() == "tint");
}

static void test_outline_grip_grab_and_bar_move() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-c3-grab-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const std::string sid = c3_mark(scene, 0.0, 0.0)["id"].as_string();
  c3_show(scene, sid);

  // Grip-grab corner 0 (+0.4, +0.25) and drag it outward.
  sf::ControllerSample hand = resting_hand("right", {0.4f, 0.85f, 0.25f});
  hand.origin = {0.4f, 1.2f, 0.25f};
  hand.direction = {0.f, -1.f, 0.f};
  hand.grip_value = 0.9f;
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);
  hand.origin = {0.5f, 1.2f, 0.35f};
  hand.pose.position = {0.5f, 0.85f, 0.35f};
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);
  sf::Json listed = scene.list_surfaces();
  const sf::Json& s0 = listed.at("surfaces").items()[0];
  CHECK(std::fabs(s0.at("width_m").as_number() - 0.9) < 1e-3);
  CHECK(std::fabs(s0.at("depth_m").as_number() - 0.6) < 1e-3);
  hand.grip_value = 0.f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);

  // Grip-grab the near bar (mid-span of +Z edge) and move the surface.
  listed = scene.list_surfaces();
  const sf::Json& s1 = listed.at("surfaces").items()[0];
  const float cx = static_cast<float>(s1.at("x").as_number());
  const float cz = static_cast<float>(s1.at("z").as_number());
  const float w1 = static_cast<float>(s1.at("width_m").as_number());
  const float d1 = static_cast<float>(s1.at("depth_m").as_number());
  const float yaw1 = static_cast<float>(s1.at("yaw_rad").as_number());
  const float bar_z = cz + d1 * 0.5f;
  hand.origin = {cx, 1.2f, bar_z};
  hand.pose.position = {cx, 0.85f, bar_z};
  hand.grip_value = 0.9f;
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);
  hand.origin = {cx + 0.2f, 1.2f, bar_z - 0.1f};
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);
  listed = scene.list_surfaces();
  const sf::Json& s2 = listed.at("surfaces").items()[0];
  CHECK(std::fabs(s2.at("x").as_number() - (cx + 0.2)) < 1e-3);
  CHECK(std::fabs(s2.at("z").as_number() - (cz - 0.1)) < 1e-3);
  CHECK(std::fabs(s2.at("width_m").as_number() - w1) < 1e-4);
  CHECK(std::fabs(s2.at("depth_m").as_number() - d1) < 1e-4);
  CHECK(std::fabs(s2.at("yaw_rad").as_number() - yaw1) < 1e-5);
  CHECK(std::fabs(s2.at("y").as_number() - 0.8) < 1e-4);
  hand.grip_value = 0.f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);
  // persist outline stays after release.
  CHECK(scene.list_surfaces().at("outline_visible").as_bool());

  // Trigger still works on the far bar.
  listed = scene.list_surfaces();
  const sf::Json& s3 = listed.at("surfaces").items()[0];
  const float cx3 = static_cast<float>(s3.at("x").as_number());
  const float cz3 = static_cast<float>(s3.at("z").as_number());
  hand.origin = {cx3, 1.2f, cz3 - d1 * 0.5f};
  hand.trigger_value = 1.f;
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);
  hand.origin = {cx3 - 0.1f, 1.2f, cz3 - d1 * 0.5f};
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);
  listed = scene.list_surfaces();
  CHECK(std::fabs(listed.at("surfaces").items()[0].at("x").as_number() - (cx3 - 0.1)) < 1e-3);
  hand.trigger_value = 0.f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_outline_handoff_despawns_previous() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-c3-handoff-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const std::string a = c3_mark(scene, 0.0, 0.0)["id"].as_string();
  // Far away so the proximity override does not replace the first surface.
  const std::string b = c3_mark(scene, 3.0, 0.0)["id"].as_string();
  CHECK(a != b);
  CHECK(scene.list_surfaces().at("surfaces").items().size() == 2);
  c3_show(scene, a);
  const size_t count_a = outline_pieces(scene).size();
  CHECK(count_a > 0);
  c3_show(scene, b);
  auto pieces = outline_pieces(scene);
  CHECK(pieces.size() == count_a);
  for (const auto* m : pieces) {
    CHECK(m->id.rfind("__sf_outline_" + b + "_", 0) == 0);
  }
  CHECK(scene.list_surfaces().at("outline_surface_id").as_string() == b);
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_fill_grab_moves_and_rotates() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-fill-rot-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const std::string sid = c3_mark(scene, 0.0, -0.5)["id"].as_string();
  c3_show(scene, sid);

  // Aim at the center fill with a slanted forward direction so yaw is well-defined.
  sf::ControllerSample hand = resting_hand("right", {0.0f, 1.2f, -0.1f});
  hand.origin = {0.0f, 1.2f, -0.1f};
  hand.direction = sf::normalize({0.0f, -0.8f, -0.6f});
  hand.grip_value = 0.9f;
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);

  // Move right by +0.2m and rotate hand yaw by +0.5 rad.
  const float delta_yaw = 0.5f;
  hand.origin = {0.2f, 1.2f, -0.1f};
  hand.direction = sf::rotate_yaw(sf::normalize({0.0f, -0.8f, -0.6f}), delta_yaw);
  sf::mock_set_controllers(backend.get(), {hand});
  for (int i = 0; i < 3; ++i) scene.tick(0.016f);

  sf::Json listed = scene.list_surfaces();
  const sf::Json& s0 = listed.at("surfaces").items()[0];
  CHECK(std::fabs(s0.at("yaw_rad").as_number() - delta_yaw) < 0.02);
  CHECK(s0.at("x").as_number() > 0.1);

  // Release and verify yaw persisted to surfaces.json.
  hand.grip_value = 0.f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);

  sf::SurfaceRegistry reloaded;
  CHECK(reloaded.load(cfg + "/surfaces.json"));
  CHECK(reloaded.surfaces().size() == 1);
  CHECK(std::fabs(reloaded.surfaces()[0].yaw_rad - delta_yaw) < 0.02);

  // Also verify grab bars have no round cylinder end-caps when C3 is active.
  for (const auto* m : outline_pieces(scene)) {
    CHECK(m->source != "unit_cylinder");
  }

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_dashboard_open_overlay_mouse_grab() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-dash-grab-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::mock_set_dashboard_visible(backend.get(), true);
  sf::Scene scene(backend.get());
  const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
  c3_show(scene, sid);

  // Controller has NO trigger/grip (dashboard owns input), only pose + overlay mouse click.
  sf::ControllerSample hand = resting_hand("right", {0.0f, 1.2f, -0.35f});
  hand.origin = {0.0f, 1.2f, -0.35f};  // directly over near bar (z = -0.6 + 0.25 = -0.35)
  hand.direction = {0.f, -1.f, 0.f};
  hand.trigger_value = 0.f;
  hand.grip_value = 0.f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);  // spawns & shows steam.frame.mcp.surface.input

  sf::OverlayMouseEvent down;
  down.down = true;
  down.role = "right";
  CHECK(sf::mock_push_overlay_mouse(backend.get(), "steam.frame.mcp.surface.input", down));
  scene.tick(0.016f);

  hand.origin.x += 0.25f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);

  sf::Json listed = scene.list_surfaces();
  CHECK(std::fabs(listed.at("surfaces").items()[0].at("x").as_number() - 0.25) < 1e-3);

  sf::OverlayMouseEvent up;
  up.up = true;
  up.role = "right";
  CHECK(sf::mock_push_overlay_mouse(backend.get(), "steam.frame.mcp.surface.input", up));
  scene.tick(0.016f);

  // Moving after mouse up must not drag the surface further.
  hand.origin.x += 0.30f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);
  listed = scene.list_surfaces();
  CHECK(std::fabs(listed.at("surfaces").items()[0].at("x").as_number() - 0.25) < 1e-3);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_persistent_color_view_only_and_hover_timer() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-color-vo-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();

  // Color the surface persistently.
  sf::Json col = sf::Json::object();
  col.set("surface_id", sf::Json(sid));
  col.set("color", sf::Json("#22C55E"));
  col.set("opacity", sf::Json(0.35));
  sf::Json cres = scene.set_surface_color(col);
  CHECK(cres.at("ok").as_bool());
  CHECK(cres.at("color").as_string() == "#22c55e");
  CHECK(cres.at("rendered").as_bool());

  // Invalid color rejected.
  sf::Json bad = sf::Json::object();
  bad.set("surface_id", sf::Json(sid));
  bad.set("color", sf::Json("not-a-color"));
  CHECK(!scene.set_surface_color(bad).at("ok").as_bool(true));

  // Show outline with 1.0s fade, hover resets timer so it doesn't fade while hovered.
  sf::Json show = sf::Json::object();
  show.set("surface_id", sf::Json(sid));
  show.set("fade_after_s", sf::Json(1.0));
  scene.show_surface_outline_for(show);
  sf::ControllerSample hover_hand = resting_hand("right", {0.0f, 1.2f, -0.6f});
  hover_hand.origin = {0.0f, 1.2f, -0.6f};
  hover_hand.direction = {0.f, -1.f, 0.f};
  sf::mock_set_controllers(backend.get(), {hover_hand});
  for (int i = 0; i < 20; ++i) scene.tick(0.1f);  // 2.0s while hovering fill
  CHECK(scene.list_surfaces().at("outline_visible").as_bool());

  // Point away: outline auto-fades, but persistent color stays rendered.
  hover_hand.direction = {0.f, 1.f, 0.f};
  sf::mock_set_controllers(backend.get(), {hover_hand});
  for (int i = 0; i < 20; ++i) scene.tick(0.1f);
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));
  auto has_color_model = [&](sf::Scene& sc) {
    for (const auto& m : sc.scenegraph().models()) {
      if (m.id == "__sf_scolor_" + sid) return true;
    }
    return false;
  };
  CHECK(has_color_model(scene));

  // View-only check: colored surface WITHOUT outline showing MUST NOT be grabbable!
  hover_hand.origin = {0.0f, 1.2f, -0.6f};
  hover_hand.direction = {0.f, -1.f, 0.f};
  hover_hand.trigger_value = 1.f;
  sf::mock_set_controllers(backend.get(), {hover_hand});
  scene.tick(0.016f);
  hover_hand.origin.x += 0.4f;
  sf::mock_set_controllers(backend.get(), {hover_hand});
  scene.tick(0.016f);
  CHECK(std::fabs(scene.list_surfaces().at("surfaces").items()[0].at("x").as_number()) < 1e-4);

  // Persists across daemon restart.
  {
    sf::Scene restarted(backend.get());
    CHECK(has_color_model(restarted));
    CHECK(restarted.list_surfaces().at("surfaces").items()[0].at("color").as_string() == "#22c55e");
  }

  // Clearing color removes the persistent color model.
  sf::Json clr = sf::Json::object();
  clr.set("surface_id", sf::Json(sid));
  clr.set("color", sf::Json(nullptr));
  CHECK(scene.set_surface_color(clr).at("ok").as_bool());
  CHECK(!has_color_model(scene));

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_toggle_surfaces_hidden_inert() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-hide-all-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
  sf::Json col = sf::Json::object();
  col.set("surface_id", sf::Json(sid));
  col.set("color", sf::Json("#38bdf8"));
  scene.set_surface_color(col);
  c3_show(scene, sid);
  CHECK(scene.list_surfaces().at("outline_visible").as_bool());

  auto has_color_model = [&]() {
    for (const auto& m : scene.scenegraph().models()) {
      if (m.id == "__sf_scolor_" + sid) return true;
    }
    return false;
  };
  CHECK(has_color_model());

  // Toggle hide all ON (no arg toggles false -> true).
  sf::Json t1 = scene.toggle_surfaces_hidden(sf::Json::object());
  CHECK(t1.at("ok").as_bool());
  CHECK(t1.at("surfaces_hidden").as_bool());
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));
  CHECK(outline_pieces(scene).empty());
  CHECK(!has_color_model());

  // show_surface_outline does not pop up while hidden.
  sf::Json show = sf::Json::object();
  show.set("surface_id", sf::Json(sid));
  CHECK(!scene.show_surface_outline_for(show).at("outline_visible").as_bool(true));

  // Handles are completely inert while hidden (no grab/move).
  sf::ControllerSample hand = resting_hand("right", {0.0f, 1.2f, -0.6f});
  hand.origin = {0.0f, 1.2f, -0.6f};
  hand.direction = {0.f, -1.f, 0.f};
  hand.trigger_value = 1.f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);
  hand.origin.x += 0.3f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);
  CHECK(std::fabs(scene.list_surfaces().at("surfaces").items()[0].at("x").as_number()) < 1e-4);

  // Toggle hide all OFF: persistent color returns, surface intact.
  sf::Json t2 = scene.toggle_surfaces_hidden(sf::Json::object());
  CHECK(t2.at("ok").as_bool());
  CHECK(!t2.at("surfaces_hidden").as_bool(true));
  CHECK(has_color_model());
  CHECK(scene.list_surfaces().at("surfaces").items().size() == 1);
  CHECK(scene.list_surfaces().at("surfaces").items()[0].at("color").as_string() == "#38bdf8");

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static const sf::Model3D* beam_model(sf::Scene& scene, const char* role) {
  const std::string id = std::string("__sf_beam_") + role;
  for (const auto& m : scene.scenegraph().models()) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

static void test_nearest_hit_grab_arbitration() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-nearest-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  const float dt = 0.016f;

  // 1) Object resting on the surface, in front of the fill along the ray: object wins.
  {
    auto backend = sf::make_mock_backend();
    std::string err;
    CHECK(backend->init(&err));
    sf::Scene scene(backend.get());
    const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
    c3_show(scene, sid);
    CHECK(spawn_cube(&scene, "on-desk", {0.f, 0.935f, -0.6f}, false).at("ok").as_bool());
    sf::ControllerSample hand = aiming_hand("right", {0.f, 1.6f, -0.6f}, {0.f, 0.935f, -0.6f}, 1.f);
    sf::mock_set_controllers(backend.get(), {hand});
    for (int i = 0; i < 3; ++i) scene.tick(dt);
    sf::Json listed = scene.list_3d_models();
    CHECK(model_by_id(listed, "on-desk").at("ray_grabbed").as_bool());
    hand.origin.x += 0.2f;
    hand.pose.position.x += 0.2f;
    sf::mock_set_controllers(backend.get(), {hand});
    scene.tick(dt);
    sf::Json s = scene.list_surfaces();
    CHECK(std::fabs(s.at("surfaces").items()[0].at("x").as_number()) < 1e-4);
    backend->shutdown();
  }

  // 2) Fill wins when nothing is nearer.
  {
    auto backend = sf::make_mock_backend();
    std::string err;
    CHECK(backend->init(&err));
    sf::Scene scene(backend.get());
    const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
    c3_show(scene, sid);
    sf::ControllerSample hand = resting_hand("right", {0.1f, 1.2f, -0.6f});
    hand.origin = {0.1f, 1.2f, -0.6f};
    hand.direction = {0.f, -1.f, 0.f};
    hand.trigger_value = 1.f;
    sf::mock_set_controllers(backend.get(), {hand});
    scene.tick(dt);
    hand.origin.x += 0.2f;
    sf::mock_set_controllers(backend.get(), {hand});
    scene.tick(dt);
    sf::Json s = scene.list_surfaces();
    CHECK(std::fabs(s.at("surfaces").items()[0].at("x").as_number() - 0.2) < 1e-3);
    backend->shutdown();
  }

  // 3) A handle wins when it is the nearest hit (object behind the surface).
  {
    auto backend = sf::make_mock_backend();
    std::string err;
    CHECK(backend->init(&err));
    sf::Scene scene(backend.get());
    const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
    c3_show(scene, sid);
    sf::Surface s;
    s.center = {0.f, 0.835f, -0.6f};
    s.width_m = 0.8f;
    s.depth_m = 0.5f;
    sf::Vec3 bars[2];
    sf::surface_bar_centers(s, bars);
    CHECK(spawn_cube(&scene, "below", {bars[0].x, 0.5f, bars[0].z}, false).at("ok").as_bool());
    sf::ControllerSample hand = resting_hand("right", {bars[0].x, 1.2f, bars[0].z});
    hand.origin = {bars[0].x, 1.2f, bars[0].z};
    hand.direction = {0.f, -1.f, 0.f};
    hand.trigger_value = 1.f;
    sf::mock_set_controllers(backend.get(), {hand});
    scene.tick(dt);
    hand.origin.x += 0.15f;
    sf::mock_set_controllers(backend.get(), {hand});
    scene.tick(dt);
    sf::Json listed = scene.list_surfaces();
    CHECK(std::fabs(listed.at("surfaces").items()[0].at("x").as_number() - 0.15) < 1e-3);
    CHECK(!model_by_id(scene.list_3d_models(), "below").at("ray_grabbed").as_bool());
    backend->shutdown();
  }
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_dashboard_overlay_click_grabs_model() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-dash-model-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::mock_set_dashboard_visible(backend.get(), true);
  sf::Scene scene(backend.get());
  const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
  c3_show(scene, sid);
  CHECK(spawn_cube(&scene, "ball", {0.f, 0.935f, -0.6f}, true).at("ok").as_bool());
  // Dashboard owns controller input: no trigger reaches the daemon.
  sf::ControllerSample hand = resting_hand("right", {0.f, 1.6f, -0.6f});
  hand.origin = {0.f, 1.6f, -0.6f};
  hand.direction = {0.f, -1.f, 0.f};
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);
  CHECK(sf::mock_overlay_visible(backend.get(), "steam.frame.mcp.surface.input"));

  sf::OverlayMouseEvent down;
  down.down = true;
  down.role = "right";
  CHECK(sf::mock_push_overlay_mouse(backend.get(), "steam.frame.mcp.surface.input", down));
  scene.tick(0.016f);
  CHECK(model_by_id(scene.list_3d_models(), "ball").at("ray_grabbed").as_bool());

  hand.origin.x += 0.2f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);
  sf::Json listed = scene.list_3d_models();
  CHECK(std::fabs(model_by_id(listed, "ball").at("x").as_number() - 0.2) < 0.05);
  CHECK(std::fabs(scene.list_surfaces().at("surfaces").items()[0].at("x").as_number()) < 1e-4);

  sf::OverlayMouseEvent up;
  up.up = true;
  up.role = "right";
  CHECK(sf::mock_push_overlay_mouse(backend.get(), "steam.frame.mcp.surface.input", up));
  scene.tick(0.016f);
  CHECK(!model_by_id(scene.list_3d_models(), "ball").at("ray_grabbed").as_bool());

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_laser_beam_only_while_mcp_grab_held_dashboard_hidden() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-beam-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  const sf::Vec3 origin{0.3f, 1.5f, -0.2f};
  const sf::Vec3 target{0.3f, 1.5f, -1.2f};
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.direction = {0.f, 1.f, 0.f};
  auto tick = [&](sf::ControllerSample hand) {
    sf::mock_set_controllers(backend.get(), {left, hand});
    scene.tick(0.016f);
  };
  sf::ControllerSample miss = resting_hand("right", origin);
  miss.direction = {0.f, 1.f, 0.f};
  tick(miss);
  CHECK(beam_model(scene, "right") == nullptr);

  // A plain trigger hold that hits nothing draws nothing.
  miss.trigger_value = 1.f;
  for (int i = 0; i < 3; ++i) {
    tick(miss);
    CHECK(beam_model(scene, "right") == nullptr);
  }
  miss.trigger_value = 0.f;
  tick(miss);

  // Hitting a frozen model does not start a grab, so there is still no beam.
  CHECK(spawn_cube(&scene, "ball", target, false).at("ok").as_bool());
  sf::Json freeze = sf::Json::object();
  freeze.set("id", sf::Json("ball"));
  freeze.set("kind", sf::Json("model"));
  freeze.set("frozen", sf::Json(true));
  CHECK(scene.set_frozen(freeze).at("ok").as_bool());
  tick(aiming_hand("right", origin, target, 1.f));
  CHECK(!model_by_id(scene.list_3d_models(), "ball").at("ray_grabbed").as_bool());
  CHECK(beam_model(scene, "right") == nullptr);
  tick(miss);
  freeze.set("frozen", sf::Json(false));
  CHECK(scene.set_frozen(freeze).at("ok").as_bool());

  // Hovering without pressing draws nothing; grabbing shows the beam for the whole hold.
  tick(aiming_hand("right", origin, target, 0.f));
  CHECK(beam_model(scene, "right") == nullptr);
  for (int i = 0; i < 3; ++i) {
    tick(aiming_hand("right", origin, target, 1.f));
    CHECK(model_by_id(scene.list_3d_models(), "ball").at("ray_grabbed").as_bool());
    const sf::Model3D* beam = beam_model(scene, "right");
    CHECK(beam != nullptr);
    if (beam) {
      CHECK(beam->helper);
      CHECK(beam->color == "#ffffff");
      CHECK(!beam->physics);
    }
    CHECK(beam_model(scene, "left") == nullptr);
  }
  tick(aiming_hand("right", origin, target, 0.f));
  CHECK(beam_model(scene, "right") == nullptr);

  // Close-range grab of a model.
  {
    sf::Json listed = scene.list_3d_models();
    const sf::Json& m = model_by_id(listed, "ball");
    const sf::Vec3 near{static_cast<float>(m.at("x").as_number()),
                        static_cast<float>(m.at("y").as_number()),
                        static_cast<float>(m.at("z").as_number())};
    tick(aiming_hand("right", near, {near.x, near.y, near.z - 1.f}, 1.f));
    CHECK(beam_model(scene, "right") != nullptr);
    tick(aiming_hand("right", near, {near.x, near.y, near.z - 1.f}, 0.f));
    CHECK(beam_model(scene, "right") == nullptr);
  }

  // Surface outline drag.
  const std::string sid = c3_mark(scene, -0.8, -0.6)["id"].as_string();
  c3_show(scene, sid);
  sf::ControllerSample down = resting_hand("right", {-0.8f, 1.4f, -0.6f});
  down.direction = {0.f, -1.f, 0.f};
  down.trigger_value = 1.f;
  tick(down);
  CHECK(beam_model(scene, "right") != nullptr);
  down.origin.x += 0.1f;
  tick(down);
  CHECK(beam_model(scene, "right") != nullptr);
  down.trigger_value = 0.f;
  tick(down);
  CHECK(beam_model(scene, "right") == nullptr);

  // Dashboard visible: SteamVR draws its own laser, so no beam.
  sf::mock_set_dashboard_visible(backend.get(), true);
  down.trigger_value = 1.f;
  tick(down);
  CHECK(beam_model(scene, "right") == nullptr);
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

static void test_surface_input_mask_and_no_drag_growth() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-mask-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::mock_set_dashboard_visible(backend.get(), true);
  sf::Scene scene(backend.get());
  const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
  c3_show(scene, sid);
  scene.tick(0.016f);
  std::vector<sf::OverlayMaskRect> mask;
  CHECK(sf::mock_overlay_mask(backend.get(), "steam.frame.mcp.surface.input", &mask));
  CHECK(!mask.empty());
  const float width = sf::mock_overlay_width(backend.get(), "steam.frame.mcp.surface.input");
  CHECK(std::fabs(width - 0.96f) < 1e-3);
  // Mask covers less than the whole quad: the outer margin is see-through.
  float area = 0.f;
  for (const auto& r : mask) area += r.w * r.h;
  CHECK(area > 0.f);

  // Dragging the fill must not grow the overlay to 4x4 m.
  sf::ControllerSample hand = resting_hand("right", {0.1f, 1.2f, -0.6f});
  hand.origin = {0.1f, 1.2f, -0.6f};
  hand.direction = {0.f, -1.f, 0.f};
  sf::mock_set_controllers(backend.get(), {hand});
  sf::OverlayMouseEvent down;
  down.down = true;
  down.role = "right";
  CHECK(sf::mock_push_overlay_mouse(backend.get(), "steam.frame.mcp.surface.input", down));
  scene.tick(0.016f);
  hand.origin.x += 0.1f;
  sf::mock_set_controllers(backend.get(), {hand});
  scene.tick(0.016f);
  CHECK(std::fabs(sf::mock_overlay_width(backend.get(), "steam.frame.mcp.surface.input") - width) <
        1e-3);
  CHECK(std::fabs(scene.list_surfaces().at("surfaces").items()[0].at("x").as_number() - 0.1) < 1e-3);

  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}


static std::map<std::string, int> outline_piece_sgids(sf::Scene& scene) {
  std::map<std::string, int> out;
  for (const auto& m : scene.scenegraph().models()) {
    if (m.helper && m.id.rfind("__sf_outline_", 0) == 0) out[m.id] = m.rendermodel_sgid;
  }
  return out;
}

// Surfaces are on demand: with the default config a resting controller creates none.
static void test_resting_detection_off_by_default() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-restoff-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.trigger_value = 1.f;
  left.trigger = true;
  sf::mock_set_controllers(backend.get(), {left, resting_hand("right", {0.6f, 0.85f, -0.7f})});
  sf::Scene scene(backend.get());
  const int before = scene.scenegraph().mock_mailbox().send_count();
  for (int i = 0; i < 40; ++i) scene.tick(0.1f);
  CHECK(scene.list_surfaces().at("surfaces").items().empty());
  CHECK(scene.scenegraph().mock_mailbox().send_count() == before);
  CHECK(scene.scenegraph().models().empty());
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}

// An outline show is one scene-graph publish; the fade updates the same pieces in
// place (stable ids and sgids) with one publish per fading tick, and idle ticks
// publish nothing.
static void test_outline_publish_batched_and_fade_in_place() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-pubbatch-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  auto backend = sf::make_mock_backend();
  std::string err;
  CHECK(backend->init(&err));
  sf::Scene scene(backend.get());
  auto sends = [&]() { return scene.scenegraph().mock_mailbox().send_count(); };
  const std::string sid = c3_mark(scene, 0.0, -0.6)["id"].as_string();
  int before = sends();
  c3_show(scene, sid);
  CHECK(sends() - before == 1);
  const auto ids = outline_piece_sgids(scene);
  CHECK(ids.size() >= 7);

  before = sends();
  for (int i = 0; i < 50; ++i) scene.tick(0.1f);  // well before the 30 s fade
  CHECK(sends() == before);
  CHECK(outline_piece_sgids(scene) == ids);

  int fade_publishes = 0;
  int max_per_tick = 0;
  for (int i = 0; i < 400 && scene.list_surfaces().at("outline_visible").as_bool(); ++i) {
    before = sends();
    scene.tick(0.1f);
    const int d = sends() - before;
    fade_publishes += d;
    max_per_tick = std::max(max_per_tick, d);
    if (scene.list_surfaces().at("outline_visible").as_bool()) {
      CHECK(outline_piece_sgids(scene) == ids);
    }
  }
  CHECK(!scene.list_surfaces().at("outline_visible").as_bool());
  CHECK(max_per_tick <= 1);
  CHECK(fade_publishes <= 6);
  CHECK(outline_piece_sgids(scene).empty());
  backend->shutdown();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
}


static const sf::Json* surface_json_by_id(const sf::Json& listed, const char* id) {
  for (const auto& s : listed.at("surfaces").items()) {
    if (s.at("id").as_string() == id) return &s;
  }
  return nullptr;
}

static std::map<std::string, int> rest_outline_sgids(sf::Scene& scene) {
  std::map<std::string, int> out;
  for (const auto& m : scene.scenegraph().models()) {
    if (m.helper && m.id.rfind("__sf_outline_surface-rest_", 0) == 0) out[m.id] = m.rendermodel_sgid;
  }
  return out;
}

static void rest_for(sf::Scene& scene, sf::VrBackend* backend, sf::Vec3 right_pos, int ticks = 20) {
  sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
  left.trigger_value = 1.f;
  left.trigger = true;
  sf::mock_set_controllers(backend, {left, resting_hand("right", right_pos)});
  for (int i = 0; i < ticks; ++i) scene.tick(0.1f);
}

static void test_single_resting_surface() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-onerest-") + std::to_string(getpid());
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");

  // Off by default: resting creates nothing, and the toggle turns it on and persists.
  {
    auto backend = sf::make_mock_backend();
    std::string err;
    CHECK(backend->init(&err));
    sf::Scene scene(backend.get());
    rest_for(scene, backend.get(), {0.6f, 0.85f, -0.7f});
    CHECK(scene.list_surfaces().at("surfaces").items().empty());
    CHECK(!scene.list_surfaces().at("resting_surface").as_bool(true));
    sf::Json on = sf::Json::object();
    on.set("enabled", sf::Json(true));
    sf::Json res = scene.set_resting_surface(on);
    CHECK(res.at("ok").as_bool());
    CHECK(res.at("resting_surface").as_bool());
    rest_for(scene, backend.get(), {0.6f, 0.85f, -0.7f});
    CHECK(surface_json_by_id(scene.list_surfaces(), "surface-rest") != nullptr);
    backend->shutdown();
  }
  {
    // Persisted on: a new scene enables the detector without the env var.
    auto backend = sf::make_mock_backend();
    std::string err;
    CHECK(backend->init(&err));
    sf::Scene scene(backend.get());
    CHECK(scene.list_surfaces().at("resting_surface").as_bool());
    rest_for(scene, backend.get(), {0.6f, 0.85f, -0.7f});
    sf::Json listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    CHECK(surface_json_by_id(listed, "surface-rest") != nullptr);
    CHECK(!listed.at("outline_visible").as_bool(true));  // never auto-shows

    auto sends = [&]() { return scene.scenegraph().mock_mailbox().send_count(); };
    // Show the outline explicitly so a real move has something to publish.
    c3_show(scene, "surface-rest");
    const auto sgids = rest_outline_sgids(scene);
    CHECK(sgids.size() >= 7);

    // Jitter and a shift inside the dead zone (2 cm): no change, no publish.
    int before = sends();
    for (int i = 0; i < 60; ++i) {
      const float j = (i % 2) ? 0.004f : -0.004f;
      rest_for(scene, backend.get(), {0.6f + j, 0.85f, -0.7f - j}, 1);
    }
    rest_for(scene, backend.get(), {0.62f, 0.85f, -0.7f});
    CHECK(sends() == before);
    listed = scene.list_surfaces();
    const sf::Json* rest = surface_json_by_id(listed, "surface-rest");
    CHECK(rest && std::fabs(rest->at("x").as_number() - 0.6) < 1e-4);

    // Real move (10 cm): same id, one publish, same outline pieces.
    rest_for(scene, backend.get(), {0.7f, 1.3f, -0.7f}, 3);
    before = sends();
    rest_for(scene, backend.get(), {0.7f, 0.85f, -0.7f});
    listed = scene.list_surfaces();
    CHECK(listed.at("surfaces").items().size() == 1);
    rest = surface_json_by_id(listed, "surface-rest");
    CHECK(rest && std::fabs(rest->at("x").as_number() - 0.7) < 1e-3);
    CHECK(sends() - before == 1);
    CHECK(rest_outline_sgids(scene) == sgids);
    CHECK(listed.at("outline_surface_id").as_string() == "surface-rest");

    // Yaw-only turn past 5 degrees, in place: same id, one publish.
    {
      auto turned = [&](float deg, int ticks) {
        sf::ControllerSample left = resting_hand("left", {-0.1f, 1.4f, -0.2f});
        left.trigger_value = 1.f;
        left.trigger = true;
        sf::ControllerSample right = resting_hand("right", {0.7f, 0.85f, -0.7f});
        const float a = deg * 3.14159265f / 180.f;
        right.direction = {std::sin(a), 0.f, -std::cos(a)};
        right.pose.orientation = sf::quat_from_euler_deg(0.f, deg, 0.f);
        sf::mock_set_controllers(backend.get(), {left, right});
        for (int i = 0; i < ticks; ++i) scene.tick(0.1f);
      };
      turned(2.f, 20);  // inside the yaw dead zone
      listed = scene.list_surfaces();
      rest = surface_json_by_id(listed, "surface-rest");
      CHECK(rest && std::fabs(rest->at("yaw_rad").as_number()) < 1e-3);
      before = sends();
      turned(20.f, 25);
      listed = scene.list_surfaces();
      CHECK(listed.at("surfaces").items().size() == 1);
      rest = surface_json_by_id(listed, "surface-rest");
      CHECK(rest && std::fabs(std::fabs(rest->at("yaw_rad").as_number()) - 20.0 * 3.14159265 / 180.0) < 0.02);
      CHECK(sends() - before == 1);
      CHECK(rest_outline_sgids(scene) == sgids);
      turned(0.f, 25);  // back, so later position checks are unaffected
    }

    // mark_surface nearby leaves the resting surface alone.
    sf::Json m = sf::Json::object();
    m.set("name", sf::Json("desk"));
    m.set("x", sf::Json(0.72));
    m.set("y", sf::Json(0.815));
    m.set("z", sf::Json(-0.7));
    m.set("show_outline", sf::Json(false));
    sf::Json marked = scene.mark_surface(m);
    CHECK(marked.at("replaced_ids").items().empty());
    CHECK(surface_json_by_id(listed, "surface-rest") != nullptr);

    // remove_surface works; the next rest recreates the same id, silently.
    sf::Json rm = sf::Json::object();
    rm.set("surface_id", sf::Json("surface-rest"));
    CHECK(scene.remove_surface(rm).at("removed").as_bool());
    listed = scene.list_surfaces();
    CHECK(surface_json_by_id(listed, "surface-rest") == nullptr);
    rest_for(scene, backend.get(), {0.7f, 0.85f, -0.7f});
    listed = scene.list_surfaces();
    CHECK(surface_json_by_id(listed, "surface-rest") != nullptr);
    CHECK(!scene.list_surfaces().at("outline_visible").as_bool(true));

    // Hide-all: resting neither moves nor recreates while hidden.
    sf::Json hide = sf::Json::object();
    hide.set("hidden", sf::Json(true));
    scene.toggle_surfaces_hidden(hide);
    rest_for(scene, backend.get(), {0.95f, 1.3f, -0.7f}, 3);
    rest_for(scene, backend.get(), {0.95f, 0.85f, -0.7f});
    listed = scene.list_surfaces();
    rest = surface_json_by_id(listed, "surface-rest");
    CHECK(rest && std::fabs(rest->at("x").as_number() - 0.7) < 1e-3);
    hide.set("hidden", sf::Json(false));
    scene.toggle_surfaces_hidden(hide);

    // Turning it off removes the resting surface and persists off.
    sf::Json off = sf::Json::object();
    off.set("enabled", sf::Json(false));
    CHECK(scene.set_resting_surface(off).at("ok").as_bool());
    listed = scene.list_surfaces();
    CHECK(surface_json_by_id(listed, "surface-rest") == nullptr);
    backend->shutdown();
  }
  {
    setenv("STEAM_FRAME_MCP_RESTING_SURFACES", "1", 1);  // persisted off wins over env
    auto backend = sf::make_mock_backend();
    std::string err;
    CHECK(backend->init(&err));
    sf::Scene scene(backend.get());
    unsetenv("STEAM_FRAME_MCP_RESTING_SURFACES");
    CHECK(!scene.list_surfaces().at("resting_surface").as_bool(true));
    rest_for(scene, backend.get(), {0.6f, 0.85f, -0.7f});
    CHECK(surface_json_by_id(scene.list_surfaces(), "surface-rest") == nullptr);
    backend->shutdown();
  }
  std::filesystem::remove_all(cfg, ec);
}

int main() {
  const std::string cfg = std::string("/tmp/sf-mcp-native-cfg-") + std::to_string(getpid());
  setenv("STEAM_FRAME_MCP_CONFIG_DIR", cfg.c_str(), 1);
  test_json();
  test_spatial();
  test_callout_cards();
  test_controller_rays_and_overlay_hits();
  test_tip_component_laser_composition();
  test_overlay_facing_and_flags();
  test_vrchap();
  test_raster();
  test_cursor_pill_tuck();
  test_overlay_ascii_marquee_and_bubbles();
  test_mock_scene();
  test_cursor_bubbles();
  test_primary_bubble_scale_and_stack();
  test_overlay_texture_unique_paths();
  test_style_c_bubbles_and_name_pill();
  test_idle_ticks_skip_shm_allocating_calls();
  test_overlay_dirty_flags();
  test_cursor_bubble_defers_raster_to_tick();
  test_bubble_never_shows_without_cursor();
  test_ray_trigger_model_and_cursor_drag();
  test_cursor_always_on_top_and_laser_drag();
  test_cursor_laser_grab_stick_and_priority();
  test_analog_grip_gesture_grab();
  test_hmd_welding();
  test_scenegraph_manager();
  test_scenegraph_via_scene();
  test_png_crop_and_uniform();
  test_vr_screenshot_helpers();
  test_ei_dry_run();
  test_single_resting_surface();
  test_resting_detection_off_by_default();
  test_outline_publish_batched_and_fade_in_place();
  test_resting_surface_detection();
  test_mark_surface_outline_flag();
  test_resting_surface_session_only();
  test_surface_proximity_override();
  test_surface_outline_persist();
  test_corner_handle_resize();
  test_c3_outline_yaw_consistency();
  test_outline_grip_grab_and_bar_move();
  test_resting_latch_jitter_no_churn();
  test_resting_replacement_suppressed_during_drag();
  test_corner_slab_hit_matches_drawn_square();
  test_persisted_outline_grab_trigger_and_grip();
  test_opacity_node_wraps_translucent_model();
  test_outline_handoff_despawns_previous();
  test_fill_grab_moves_and_rotates();
  test_dashboard_open_overlay_mouse_grab();
  test_persistent_color_view_only_and_hover_timer();
  test_toggle_surfaces_hidden_inert();
  test_nearest_hit_grab_arbitration();
  test_dashboard_overlay_click_grabs_model();
  test_laser_beam_only_while_mcp_grab_held_dashboard_hidden();
  test_surface_input_mask_and_no_drag_growth();
  test_physics_floor_surface_impulse_sleep();
  test_physics_respawn_wakes_sleeping_body();
  test_physics_poke_and_grab();
  test_show_toast();
  test_obj_aabb_pivot_and_surface_spawn();
  test_controller_tracking_diagnostics();
  test_freeze_lock_models_and_callouts();
  std::error_code ec;
  std::filesystem::remove_all(cfg, ec);
  if (g_fails) {
    std::fprintf(stderr, "%d checks failed\n", g_fails);
    return 1;
  }
  std::printf("all native checks passed\n");
  return 0;
}
