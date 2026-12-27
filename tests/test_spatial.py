import pytest

from steam_frame_mcp.spatial import (
    CURSOR_GRAB_PAD_M,
    CURSOR_OVERLAY_WIDTH_M,
    NEIGHBOR_SPACING_M,
    PARENT_DEVICE_HEAD,
    PARENT_DEVICE_RIGHT_HAND,
    RAY_DRAG_MIN_DISTANCE_M,
    WORLD_POSE_OVERLAY_UNSCALED,
    WORLD_POSE_PARENT_CLEARED_ONLY,
    WORLD_POSE_PARENT_TIMES_LOCAL,
    WORLD_POSE_UNCHANGED,
    Chaperone,
    Panel,
    Vec3,
    apply_ray_drag_stick,
    as_mat34,
    chaperone_from_play_area,
    clamp_to_chaperone,
    compose_world_xf,
    compute_staging_point,
    controller_aim_point,
    cursor_first_sequence,
    cursor_overlay_hit_radius,
    hmd_axes,
    mat34_mul,
    mat34_to_xf,
    matrix_from_pose,
    normalize_controllers,
    overlay_world_xf,
    park_beside_panel,
    point_overlaps_panel,
    ray_hits_cursor_overlay,
    unscale_mat34,
    world_xf_for_freeze,
    xf_to_mat34,
)


def test_cursor_laser_hit_radius_and_stick_depth() -> None:
    radius = cursor_overlay_hit_radius()
    assert radius == pytest.approx(CURSOR_OVERLAY_WIDTH_M * 0.5 + CURSOR_GRAB_PAD_M)
    cursor = Vec3(0.0, 1.4, -1.0)
    origin = Vec3(0.0, 1.4, 0.0)
    hit = ray_hits_cursor_overlay(origin, Vec3(0.0, 0.0, -1.0), cursor)
    assert hit is not None
    assert 0.8 < hit < 1.0
    # Padded sphere is large enough to grab the name-pill corner without pixel aim.
    corner = Vec3(-0.078, 1.322, 0.0)
    assert ray_hits_cursor_overlay(corner, Vec3(0.0, 0.0, -1.0), cursor) is not None
    miss = Vec3(0.32, 1.4, 0.0)
    assert ray_hits_cursor_overlay(miss, Vec3(0.0, 0.0, -1.0), cursor) is None
    assert apply_ray_drag_stick(1.0, 0.1, 0.1) == pytest.approx(1.0)
    pushed = apply_ray_drag_stick(1.0, 1.0, 0.2)
    assert 1.2 < pushed < 1.4
    pulled = apply_ray_drag_stick(1.0, -1.0, 0.2)
    assert 0.6 < pulled < 0.8
    assert apply_ray_drag_stick(RAY_DRAG_MIN_DISTANCE_M, -1.0, 1.0) == pytest.approx(
        RAY_DRAG_MIN_DISTANCE_M
    )


def test_panel_avoidance_moves_off_overlapping_panel() -> None:
    hmd = Vec3(0.0, 1.6, 0.0)
    panel = Panel("main", Vec3(0.0, 1.48, -1.0), width_m=1.2)
    chap = chaperone_from_play_area(2.0, 2.0)
    result = compute_staging_point(hmd, [panel], chap)
    assert result.avoided_panels
    assert not point_overlaps_panel(result.point, panel, 0.22)
    assert result.sequence[:2] == ["compute_staging_point", "cursor_glide"]


def test_chaperone_clamping_keeps_point_inside_inset() -> None:
    chap = Chaperone(min_x=-1.0, max_x=1.0, min_z=-1.0, max_z=1.0, valid=True)
    point, clamped = clamp_to_chaperone(Vec3(4.0, 1.5, -4.0), chap, 0.25)
    assert clamped
    assert point.x <= 0.75 + 1e-9
    assert point.z >= -0.75 - 1e-9


def test_hmd_relative_default_is_in_front() -> None:
    hmd = Vec3(0.0, 1.6, 0.0)
    chap = chaperone_from_play_area(3.0, 3.0)
    result = compute_staging_point(hmd, [], chap)
    assert result.point.z < hmd.z
    assert result.point.y < hmd.y


def test_cursor_first_sequence_explicit_xyz() -> None:
    chap = chaperone_from_play_area(2.0, 2.0)
    result = cursor_first_sequence(Vec3(0.2, 1.3, -0.7), Vec3(0, 1.6, 0), [], chap)
    assert result.reason == "explicit XYZ"
    assert result.sequence == ["cursor_glide", "spawn"]
    assert result.point.x == 0.2


def test_cursor_first_sequence_auto_stages() -> None:
    chap = chaperone_from_play_area(2.0, 2.0)
    result = cursor_first_sequence(None, Vec3(0, 1.6, 0), [], chap)
    assert "cursor_glide" in result.sequence
    assert result.sequence[-1] == "spawn"


def test_large_dashboard_keeps_neighbor_spacing() -> None:
    hmd = Vec3(0.0, 1.6, 0.0)
    panel = Panel("valve.steam.gamepadui.main", Vec3(0.0, 1.48, -1.0), width_m=2.67)
    chap = chaperone_from_play_area(3.0, 3.0)
    result = compute_staging_point(hmd, [panel], chap)
    assert result.avoided_panels
    assert not point_overlaps_panel(result.point, panel, 0.22)
    offset = (result.point - panel.position).length()
    assert offset < 0.70
    assert abs(abs(result.point.x - panel.position.x) - NEIGHBOR_SPACING_M) < 0.08


def test_second_drawing_does_not_overlap_callout() -> None:
    hmd = Vec3(0.0, 1.6, 0.0)
    chap = chaperone_from_play_area(3.0, 3.0)
    first = compute_staging_point(hmd, [], chap)
    callout = Panel("steam.frame.mcp.callout-1", first.point, width_m=0.45)
    second = compute_staging_point(hmd, [callout], chap)
    assert not point_overlaps_panel(second.point, callout, 0.22)
    spacing = (second.point - first.point).length()
    assert spacing > 0.35
    assert abs(spacing - NEIGHBOR_SPACING_M) < 0.08


def test_hmd_fallback_avoids_existing_callout_beside_wide_panel() -> None:
    hmd = Vec3(0.0, 1.6, 0.0)
    chap = chaperone_from_play_area(3.0, 3.0)
    dash = Panel("main", Vec3(0.0, 1.48, -1.0), width_m=2.67)
    first = compute_staging_point(hmd, [dash], chap)
    callout = Panel("steam.frame.mcp.callout-1", first.point, width_m=0.45)
    second = compute_staging_point(hmd, [dash, callout], chap)
    assert not point_overlaps_panel(second.point, callout, 0.22)
    assert not point_overlaps_panel(second.point, dash, 0.22)
    spacing = (second.point - first.point).length()
    assert 0.35 < spacing < 1.05


def test_hmd_forward_is_negative_z_of_pose_matrix() -> None:
    identity = [
        [1.0, 0.0, 0.0, 0.0],
        [0.0, 1.0, 0.0, 1.6],
        [0.0, 0.0, 1.0, 0.0],
    ]
    _right, _up, forward = hmd_axes(identity)
    assert forward.z < -0.9
    pose = {
        "position": {"x": 0.0, "y": 1.6, "z": 0.0},
        "orientation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
    }
    matrix = matrix_from_pose(pose)
    _right, _up, rebuilt = hmd_axes(matrix)
    assert rebuilt.z < -0.9


def test_consecutive_drawings_stage_side_by_side() -> None:
    hmd = Vec3(0.0, 1.6, 0.0)
    chap = chaperone_from_play_area(4.0, 4.0)
    first = compute_staging_point(hmd, [], chap)
    obstacle = Panel("steam.frame.mcp.callout-1", first.point, width_m=0.45)
    second = compute_staging_point(hmd, [obstacle], chap)
    assert (second.point - first.point).length() >= 0.40
    assert abs(second.point.x - first.point.x) >= 0.35


def test_park_beside_panel_offset_from_center() -> None:
    hmd = Vec3(0.0, 1.6, 0.0)
    panel = Vec3(0.0, 1.4, -1.2)
    parked = park_beside_panel(panel, 1.4, hmd)
    assert parked.x > panel.x + 0.2
    assert (parked - panel).length() > 0.2


def test_normalize_controllers_object_and_legacy_array() -> None:
    structured = normalize_controllers(
        {
            "left": {
                "connected": True,
                "valid": True,
                "origin": {"x": 0.0, "y": 1.4, "z": 0.0},
                "direction": {"x": 0.0, "y": 0.0, "z": -1.0},
                "hit": {
                    "overlay_key": "valve.steam.gamepadui.main",
                    "point": {"x": 0.0, "y": 1.4, "z": -1.2},
                },
            }
        }
    )
    assert structured["left"]["connected"] is True
    assert structured["left"]["hit"]["overlay_key"] == "valve.steam.gamepadui.main"
    assert structured["left"]["buttons"]["grip_value"] == 0.0
    assert structured["left"]["buttons"]["grip_touched"] is False
    assert structured["left"]["tracking_result"] == 200
    assert structured["left"]["tracking_result_name"] == "Running_OK"
    assert structured["right"]["connected"] is False
    assert structured["right"]["hit"] is None
    assert structured["right"]["tracking_result"] == 1
    assert structured["right"]["tracking_result_name"] == "Uninitialized"

    analog = normalize_controllers(
        {
            "right": {
                "connected": True,
                "valid": True,
                "tracking_result": 201,
                "tracking_result_name": "Running_OutOfRange",
                "buttons": {"grip_value": 0.7, "grip_touched": True, "grip": True},
            }
        }
    )
    assert analog["right"]["buttons"]["grip_value"] == 0.7
    assert analog["right"]["buttons"]["grip_touched"] is True
    assert analog["right"]["buttons"]["grip"] is True
    assert analog["right"]["tracking_result"] == 201
    assert analog["right"]["tracking_result_name"] == "Running_OutOfRange"

    legacy = normalize_controllers(
        [
            {
                "role": "right",
                "connected": True,
                "valid": True,
                "origin": {"x": 0.3, "y": 1.5, "z": -0.2},
                "direction": {"x": 1.0, "y": 0.0, "z": 0.0},
                "hit": None,
            }
        ]
    )
    assert legacy["left"]["connected"] is False
    assert legacy["right"]["connected"] is True
    assert legacy["right"]["aim_point"]["x"] == 1.3


def test_controller_aim_point_hit_and_open_air() -> None:
    hit_point = controller_aim_point(
        {
            "connected": True,
            "valid": True,
            "hit": {"point": {"x": 0.1, "y": 1.4, "z": -1.2}},
        }
    )
    assert hit_point == Vec3(0.1, 1.4, -1.2)

    open_air = controller_aim_point(
        {
            "connected": True,
            "valid": True,
            "origin": {"x": 0.3, "y": 1.5, "z": -0.2},
            "direction": {"x": 1.0, "y": 0.0, "z": 0.0},
            "hit": None,
        }
    )
    assert open_air == Vec3(1.3, 1.5, -0.2)
    assert controller_aim_point({"connected": False, "valid": False}) is None


def test_staging_follows_hmd_look_direction() -> None:
    # 90 degree yaw: local +Z is world +X, so forward (-Z) is world -X.
    yawed = [
        [0.0, 0.0, 1.0, 0.0],
        [0.0, 1.0, 0.0, 1.6],
        [-1.0, 0.0, 0.0, 0.0],
    ]
    chap = chaperone_from_play_area(4.0, 4.0)
    result = compute_staging_point(Vec3(0.0, 1.6, 0.0), [], chap, hmd_matrix=yawed)
    assert result.point.x < -0.5
    assert abs(result.point.z) < 0.5


# 90° yaw: local +Z is world +X, so forward (-Z) is world -X.
_YAWED_HMD = [
    [0.0, 0.0, 1.0, 0.0],
    [0.0, 1.0, 0.0, 1.6],
    [-1.0, 0.0, 0.0, 0.0],
]


def test_as_mat34_accepts_3x4_and_4x4() -> None:
    mat3 = [
        [1.0, 0.0, 0.0, 0.2],
        [0.0, 1.0, 0.0, 1.6],
        [0.0, 0.0, 1.0, -0.4],
    ]
    copied = as_mat34(mat3)
    assert copied == mat3
    assert copied is not mat3
    mat4 = mat3 + [[0.0, 0.0, 0.0, 1.0]]
    assert as_mat34(mat4) == mat3
    assert as_mat34([[1.0, 0.0, 0.0]]) is None


def test_mat34_mul_applies_local_then_parent() -> None:
    parent = [
        [1.0, 0.0, 0.0, 1.0],
        [0.0, 1.0, 0.0, 2.0],
        [0.0, 0.0, 1.0, 3.0],
    ]
    local = [
        [1.0, 0.0, 0.0, 0.5],
        [0.0, 1.0, 0.0, -0.1],
        [0.0, 0.0, 1.0, -1.2],
    ]
    world = mat34_mul(parent, local)
    assert world[0][3] == 1.5
    assert world[1][3] == 1.9
    assert world[2][3] == 1.8


def test_compose_world_xf_hmd_times_local() -> None:
    local = {
        "translation": {"x": 0.1, "y": -0.2, "z": -0.9},
        "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "scale": {"x": 1.0, "y": 1.0, "z": 1.0},
    }
    world = compose_world_xf(_YAWED_HMD, local)
    # R * (0.1, -0.2, -0.9) + (0, 1.6, 0) = (-0.9, 1.4, -0.1)
    assert world["translation"]["x"] == pytest.approx(-0.9)
    assert world["translation"]["y"] == pytest.approx(1.4)
    assert world["translation"]["z"] == pytest.approx(-0.1)
    assert world["scale"] == {"x": 1.0, "y": 1.0, "z": 1.0}


def test_unscale_overlay_matrix_drops_width() -> None:
    width = 1.4
    scaled = [
        [width, 0.0, 0.0, 0.2],
        [0.0, width, 0.0, 1.4],
        [0.0, 0.0, width, -1.0],
    ]
    unscaled, axis_scale = unscale_mat34(scaled)
    assert axis_scale == pytest.approx(width)
    xf = mat34_to_xf(scaled, scale={"x": 1.0, "y": 1.0, "z": 1.0})
    assert xf["translation"] == {"x": 0.2, "y": 1.4, "z": -1.0}
    assert xf["scale"] == {"x": 1.0, "y": 1.0, "z": 1.0}
    assert xf["rotation"]["w"] == pytest.approx(1.0)
    assert unscaled[0][0] == pytest.approx(1.0)
    overlay_xf = overlay_world_xf(
        {
            "width_m": width,
            "pose": {
                "valid": True,
                "position": {"x": 0.2, "y": 1.4, "z": -1.0},
                "matrix": scaled,
            },
        }
    )
    assert overlay_xf is not None
    assert overlay_xf["scale"]["x"] == pytest.approx(1.0)
    assert overlay_xf["translation"]["z"] == pytest.approx(-1.0)


def test_xf_to_mat34_roundtrip_identity() -> None:
    xf = {
        "translation": {"x": 0.2, "y": 1.2, "z": -0.8},
        "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "scale": {"x": 2.0, "y": 2.0, "z": 2.0},
    }
    mat = xf_to_mat34(xf)
    assert mat[0][0] == pytest.approx(2.0)
    assert mat[0][3] == pytest.approx(0.2)
    back = mat34_to_xf(mat, xf["scale"])
    assert back["translation"] == xf["translation"]
    assert back["scale"] == xf["scale"]
    assert back["rotation"]["w"] == pytest.approx(1.0)


def test_world_xf_for_freeze_already_world_does_not_write() -> None:
    local = {
        "translation": {"x": 0.2, "y": 1.2, "z": -0.8},
        "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "scale": {"x": 1.0, "y": 1.0, "z": 1.0},
    }
    plan = world_xf_for_freeze(
        parent_device="",
        local_xf=local,
        spatial_state={"hmd": {"valid": True, "matrix": _YAWED_HMD}},
        overlay_key="gamescope.gamescope-0.window.3",
    )
    assert plan["needs_write"] is False
    assert plan["world_pose_snapshotted"] is False
    assert plan["world_pose_source"] == WORLD_POSE_UNCHANGED
    assert plan["xfTransform"]["translation"] == local["translation"]
    assert plan["previous_parent_device"] == ""


def test_world_xf_for_freeze_parent_times_local() -> None:
    local = {
        "translation": {"x": 0.1, "y": -0.2, "z": -0.9},
        "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "scale": {"x": 1.0, "y": 1.0, "z": 1.0},
    }
    plan = world_xf_for_freeze(
        parent_device=PARENT_DEVICE_HEAD,
        local_xf=local,
        spatial_state={
            "hmd": {
                "valid": True,
                "position": {"x": 0.0, "y": 1.6, "z": 0.0},
                "matrix": _YAWED_HMD,
            }
        },
        overlay_key="gamescope.gamescope-0.window.3",
    )
    assert plan["needs_write"] is True
    assert plan["world_pose_snapshotted"] is True
    assert plan["world_pose_source"] == WORLD_POSE_PARENT_TIMES_LOCAL
    assert plan["world_position"]["x"] == pytest.approx(-0.9)
    assert plan["world_position"]["y"] == pytest.approx(1.4)
    assert plan["world_position"]["z"] == pytest.approx(-0.1)


def test_world_xf_for_freeze_hand_and_overlay_fallback() -> None:
    local = {
        "translation": {"x": 0.0, "y": 0.0, "z": -0.3},
        "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "scale": {"x": 1.0, "y": 1.0, "z": 1.0},
    }
    hand_mat = [
        [1.0, 0.0, 0.0, 0.3],
        [0.0, 1.0, 0.0, 1.5],
        [0.0, 0.0, 1.0, -0.2],
    ]
    plan = world_xf_for_freeze(
        parent_device=PARENT_DEVICE_RIGHT_HAND,
        local_xf=local,
        spatial_state={
            "hmd": {"valid": False},
            "controllers": {
                "right": {
                    "connected": True,
                    "valid": True,
                    "pose": {
                        "valid": True,
                        "position": {"x": 0.3, "y": 1.5, "z": -0.2},
                        "matrix": hand_mat,
                    },
                }
            },
        },
    )
    assert plan["world_pose_source"] == WORLD_POSE_PARENT_TIMES_LOCAL
    assert plan["world_position"]["x"] == pytest.approx(0.3)
    assert plan["world_position"]["y"] == pytest.approx(1.5)
    assert plan["world_position"]["z"] == pytest.approx(-0.5)

    fallback = world_xf_for_freeze(
        parent_device=PARENT_DEVICE_HEAD,
        local_xf=local,
        spatial_state={
            "hmd": {"valid": False},
            "overlays": [
                {
                    "key": "gamescope.gamescope-0.window.3",
                    "pose": {
                        "valid": True,
                        "position": {"x": 0.4, "y": 1.3, "z": -0.7},
                        "matrix": [
                            [1.4, 0.0, 0.0, 0.4],
                            [0.0, 1.4, 0.0, 1.3],
                            [0.0, 0.0, 1.4, -0.7],
                        ],
                    },
                }
            ],
        },
        overlay_key="gamescope.gamescope-0.window.3",
    )
    assert fallback["world_pose_source"] == WORLD_POSE_OVERLAY_UNSCALED
    assert fallback["world_pose_snapshotted"] is True
    assert fallback["world_position"]["x"] == pytest.approx(0.4)
    assert fallback["xfTransform"]["scale"]["x"] == pytest.approx(1.0)
    assert fallback["warning"]

    missing = world_xf_for_freeze(
        parent_device=PARENT_DEVICE_HEAD,
        local_xf=local,
        spatial_state={"hmd": {"valid": False}, "overlays": []},
        overlay_key="gamescope.gamescope-0.window.3",
    )
    assert missing["world_pose_snapshotted"] is False
    assert missing["world_pose_source"] == WORLD_POSE_PARENT_CLEARED_ONLY
    assert missing["needs_write"] is True
    assert missing["warning"]
