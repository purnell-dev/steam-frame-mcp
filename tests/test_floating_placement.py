"""Auto-undock to World, live OpenVR plane placement, and live pose verification."""

from __future__ import annotations

import math
from typing import Any

import pytest

from steam_frame_mcp import dashboard_cdp as cdp
from steam_frame_mcp import tools, windows

DESKTOP_KEY = "gamescope.gamescope-0.window.44"
SPAWNED_KEY = "gamescope.gamescope-0.window.4242"

# Docked desktop yawed 90 degrees about +Y: its right axis points along -Z.
YAW_90 = {"w": math.sqrt(0.5), "x": 0.0, "y": math.sqrt(0.5), "z": 0.0}


def _desktop(orientation: dict[str, float] | None = None, width: float = 1.0) -> dict[str, Any]:
    return {
        "key": DESKTOP_KEY,
        "visible": True,
        "width_m": width,
        "transform_type": "DashboardTab",
        "pose": {
            "valid": True,
            "position": {"x": 0.0, "y": 1.4, "z": -1.2},
            "orientation": dict(orientation or {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}),
        },
    }


def _docked_then_world(monkeypatch, dock_calls: list[tuple[str, str]], *, mounts: bool = True):
    state = {"floating": False}

    def fake_inspect(key: str, port: int | None = None) -> dict[str, Any]:
        if state["floating"]:
            return {"ok": True, "dock_location": 4}
        return {"ok": False, "error": "floating component not found"}

    def fake_dock(key: str, location: str = "world", **_kw: Any) -> dict[str, Any]:
        dock_calls.append((key, location))
        state["floating"] = mounts
        return {"ok": True, "docked": True, "dock_location": location}

    monkeypatch.setattr(windows, "inspect_floating_window", fake_inspect)
    monkeypatch.setattr(windows, "dock_overlay", fake_dock)
    return state


def test_ensure_world_floating_undocks_docked_window(monkeypatch) -> None:
    calls: list[tuple[str, str]] = []
    _docked_then_world(monkeypatch, calls)
    out = windows.ensure_world_floating(SPAWNED_KEY, wait_s=0.5, poll_s=0.01)
    assert out == {"ok": True, "already_floating": False, "undocked": True}
    assert calls == [(SPAWNED_KEY, "world")]


def test_ensure_world_floating_noop_when_already_world(monkeypatch) -> None:
    calls: list[tuple[str, str]] = []
    monkeypatch.setattr(
        windows, "dock_overlay", lambda *a, **k: calls.append(a) or {"ok": True}
    )
    out = windows.ensure_world_floating(SPAWNED_KEY)
    assert out["ok"] is True and out["already_floating"] is True
    assert calls == []


def test_ensure_world_floating_reports_never_mounted(monkeypatch) -> None:
    calls: list[tuple[str, str]] = []
    _docked_then_world(monkeypatch, calls, mounts=False)
    out = windows.ensure_world_floating(SPAWNED_KEY, wait_s=0.05, poll_s=0.01)
    assert out["ok"] is False
    assert out["undocked"] is True
    assert "floating component not found" in out["error"]


def test_ensure_world_floating_treats_non_world_dock_enum_as_docked(monkeypatch) -> None:
    calls: list[tuple[str, str]] = []
    seen = {"n": 0}

    def fake_inspect(key: str, port: int | None = None) -> dict[str, Any]:
        seen["n"] += 1
        return {"ok": True, "dock_location": 0 if seen["n"] == 1 else 4}

    monkeypatch.setattr(windows, "inspect_floating_window", fake_inspect)
    monkeypatch.setattr(
        windows,
        "dock_overlay",
        lambda key, location="world", **k: calls.append((key, location)) or {"ok": True},
    )
    out = windows.ensure_world_floating(SPAWNED_KEY, wait_s=0.5, poll_s=0.01)
    assert out["undocked"] is True
    assert calls == [(SPAWNED_KEY, "world")]


def test_move_auto_undocks_before_writing_transform(monkeypatch) -> None:
    order: list[str] = []
    calls: list[tuple[str, str]] = []
    _docked_then_world(monkeypatch, calls)
    real_dock = windows.dock_overlay

    def dock(key: str, location: str = "world", **kw: Any) -> dict[str, Any]:
        order.append("undock")
        return real_dock(key, location, **kw)

    monkeypatch.setattr(windows, "dock_overlay", dock)
    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)
    monkeypatch.setattr(tools, "_listed_windows", lambda: [])
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: {"overlays": [_desktop()]})

    def fake_place(key: str, **kwargs: Any) -> dict[str, Any]:
        order.append("move")
        return {"ok": True, "new_xf": {"translation": kwargs.get("translation")}, **kwargs}

    monkeypatch.setattr(tools, "place_floated_window", fake_place)
    out = tools.move_floating_window(
        SPAWNED_KEY, position="right", relative_to=DESKTOP_KEY, move_cursor=False, status=""
    )
    assert out["ok"] is True
    assert out["auto_undocked"] is True
    assert order == ["undock", "move"]
    assert out["restore_overlay_key"] == DESKTOP_KEY


def test_relative_right_uses_reference_live_plane_and_right_vector() -> None:
    ref = _desktop(YAW_90, width=1.0)
    target = {"key": SPAWNED_KEY, "width_m": 0.6, "pose": {}}
    pose = cdp.resolve_placement_pose(
        state={"overlays": [ref, target]},
        position="right",
        relative_to=DESKTOP_KEY,
        gap_m=0.2,
        target_overlay_key=SPAWNED_KEY,
    )
    # (dw + nw) / 2 + gap = 0.8 + 0.2 = 1.0, raised to the 1.15 docked-desktop floor,
    # along the desktop's live right axis (-Z for this yaw).
    t = pose["translation"]
    assert t["x"] == pytest.approx(0.0, abs=1e-9)
    assert t["y"] == pytest.approx(1.4)
    assert t["z"] == pytest.approx(-1.2 - 1.15)
    rot = pose["rotation"]
    assert rot["w"] == pytest.approx(math.sqrt(0.5))
    assert rot["y"] == pytest.approx(math.sqrt(0.5))


def test_relative_left_and_above_follow_reference_axes() -> None:
    ref = _desktop(YAW_90, width=0.4)
    left = cdp.compute_relative_translation(ref, "left", gap_m=0.1)
    above = cdp.compute_relative_translation(ref, "above", gap_m=0.1)
    # left is the opposite of the right axis (+Z); docked floor 1.15 applies.
    assert left["z"] == pytest.approx(-1.2 + 1.15)
    assert left["x"] == pytest.approx(0.0, abs=1e-9)
    assert above["y"] == pytest.approx(1.4 + 0.4 * 9.0 / 16.0 + 0.1)


def test_orientation_falls_back_to_pose_matrix() -> None:
    ref = _desktop(width=0.4)
    pose = ref["pose"]
    del pose["orientation"]
    # 90 degree yaw about +Y, X axis scaled by width 0.4.
    pose["matrix"] = [
        [0.0, 0.0, 0.4, 0.0],
        [0.0, 1.0, 0.0, 1.4],
        [-0.4, 0.0, 0.0, -1.2],
    ]
    rot = cdp.overlay_rotation(ref)
    assert abs(rot["w"]) == pytest.approx(math.sqrt(0.5), abs=1e-6)
    assert abs(rot["y"]) == pytest.approx(math.sqrt(0.5), abs=1e-6)
    right = cdp.compute_relative_translation(ref, "right", gap_m=0.1)
    assert right["z"] == pytest.approx(-1.2 - 1.15)
    assert right["x"] == pytest.approx(0.0, abs=1e-9)


def test_quaternion_normalization() -> None:
    ref = _desktop({"w": 2.0 * math.sqrt(0.5), "x": 0.0, "y": 2.0 * math.sqrt(0.5), "z": 0.0})
    rot = cdp.overlay_rotation(ref)
    assert math.sqrt(sum(v * v for v in rot.values())) == pytest.approx(1.0)
    assert rot["y"] == pytest.approx(math.sqrt(0.5))
    expr = cdp._build_move_expression(SPAWNED_KEY, rotation={"w": 0.0, "x": 0.0, "y": 3.0, "z": 0.0})
    assert '"rotation":{"w":0.0,"x":0.0,"y":1.0,"z":0.0}' in expr
    zero = cdp.overlay_rotation(_desktop({"w": 0.0, "x": 0.0, "y": 0.0, "z": 0.0}))
    assert zero == {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}


def test_verify_live_placement_uses_live_openvr_pose() -> None:
    state = {
        "overlays": [
            _desktop(),
            {
                "key": SPAWNED_KEY,
                "transform_type": "DashboardTab",
                "pose": {"position": {"x": 1.15, "y": 1.4, "z": -1.2}},
            },
        ]
    }
    out = cdp.verify_live_placement(state, SPAWNED_KEY, DESKTOP_KEY)
    assert out["live_position"] == {"x": 1.15, "y": 1.4, "z": -1.2}
    assert out["separation_from_reference_m"] == pytest.approx(1.15)
    assert cdp.verify_live_placement({"overlays": []}, SPAWNED_KEY, DESKTOP_KEY) == {}


def test_move_returns_live_position_not_stored_xf(monkeypatch) -> None:
    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)
    monkeypatch.setattr(tools, "_listed_windows", lambda: [])
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: {"overlays": [_desktop()]})
    monkeypatch.setattr(
        tools,
        "place_floated_window",
        lambda key, **kw: {"ok": True, "new_xf": {"translation": {"x": 1.64, "y": 1.4, "z": -1.2}}},
    )
    monkeypatch.setattr(
        tools,
        "_spatial_state",
        lambda: {
            "overlays": [
                _desktop(),
                {"key": SPAWNED_KEY, "pose": {"position": {"x": 1.15, "y": 1.4, "z": -1.2}}},
            ]
        },
    )
    out = tools.move_floating_window(
        SPAWNED_KEY, position="right", relative_to=DESKTOP_KEY, move_cursor=False, status=""
    )
    assert out["ok"] is True
    assert "auto_undocked" not in out
    assert out["live_position"]["x"] == pytest.approx(1.15)
    assert out["separation_from_reference_m"] == pytest.approx(1.15)


# Live Frame capture: docked desktop pose matrix carries dashboard scale 0.369.
DASHBOARD_SCALE = 0.369
DESKTOP_YAW_DEG = -46.1139
SKEWED_ORIENTATION = {
    "w": 0.685675085,
    "x": -9.95767113e-09,
    "y": -0.193929657,
    "z": -4.23846735e-09,
}


def _yaw_matrix(yaw_deg: float, scale: float, pos: tuple[float, float, float]) -> list[list[float]]:
    c, s = math.cos(math.radians(yaw_deg)), math.sin(math.radians(yaw_deg))
    return [
        [scale * c, 0.0, scale * s, pos[0]],
        [0.0, scale, 0.0, pos[1]],
        [-scale * s, 0.0, scale * c, pos[2]],
    ]


def _scaled_desktop() -> dict[str, Any]:
    pos = (0.417183667, 1.39601767, -0.985652208)
    ref = _desktop(dict(SKEWED_ORIENTATION), width=2.67)
    ref["pose"]["position"] = {"x": pos[0], "y": pos[1], "z": pos[2]}
    ref["pose"]["matrix"] = _yaw_matrix(DESKTOP_YAW_DEG, DASHBOARD_SCALE, pos)
    return ref


def _floated_target(scale: float | None) -> dict[str, Any]:
    pose: dict[str, Any] = {
        "valid": True,
        "position": {"x": -1.33430469, "y": -0.750242174, "z": 0.0},
        "orientation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
    }
    if scale is not None:
        pose["matrix"] = [
            [scale, 0.0, 0.0, -1.33430469],
            [0.0, scale, 0.0, -0.750242174],
            [0.0, 0.0, scale, 0.0],
        ]
    return {"key": SPAWNED_KEY, "width_m": 2.67, "transform_type": "DashboardTab", "pose": pose}


def _place_right(ref: dict[str, Any], target: dict[str, Any]) -> dict[str, Any]:
    return cdp.resolve_placement_pose(
        state={"overlays": [ref, target]},
        position="right",
        relative_to=DESKTOP_KEY,
        gap_m=0.2,
        target_overlay_key=SPAWNED_KEY,
    )


def _plane_offsets(ref: dict[str, Any], t: dict[str, float]) -> tuple[float, float]:
    """(along reference right axis, along reference normal) of translation - origin."""
    yaw = math.radians(DESKTOP_YAW_DEG)
    right = (math.cos(yaw), -math.sin(yaw))
    normal = (math.sin(yaw), math.cos(yaw))
    p = ref["pose"]["position"]
    dx, dz = t["x"] - p["x"], t["z"] - p["z"]
    return dx * right[0] + dz * right[1], dx * normal[0] + dz * normal[1]


def _yaw_deg(q: dict[str, float]) -> float:
    return math.degrees(2.0 * math.atan2(q["y"], q["w"]))


def test_scaled_pose_matrix_beats_skewed_orientation_quaternion() -> None:
    ref = _scaled_desktop()
    rot = cdp.overlay_rotation(ref)
    assert _yaw_deg(rot) == pytest.approx(DESKTOP_YAW_DEG, abs=1e-3)
    # The daemon's orientation alone is the skewed -31.6 degree yaw.
    assert _yaw_deg(SKEWED_ORIENTATION) == pytest.approx(-31.585, abs=1e-2)

    pose = _place_right(ref, _floated_target(DASHBOARD_SCALE))
    along, off_plane = _plane_offsets(ref, pose["translation"])
    assert along == pytest.approx(1.185, abs=1e-3)
    assert off_plane == pytest.approx(0.0, abs=1e-6)
    assert _yaw_deg(pose["rotation"]) == pytest.approx(DESKTOP_YAW_DEG, abs=1e-3)


def test_orientation_fallback_when_matrix_missing_or_degenerate() -> None:
    ref = _desktop(YAW_90)
    assert _yaw_deg(cdp.overlay_rotation(ref)) == pytest.approx(90.0)
    ref["pose"]["matrix"] = [[0.0, 0.0, 0.0, 0.0], [0.0, 0.0, 0.0, 1.4], [0.0, 0.0, 0.0, -1.2]]
    assert _yaw_deg(cdp.overlay_rotation(ref)) == pytest.approx(90.0)


def test_mat34_to_quat_normalizes_scaled_columns() -> None:
    from steam_frame_mcp.spatial import mat34_to_quat

    q = mat34_to_quat(_yaw_matrix(DESKTOP_YAW_DEG, DASHBOARD_SCALE, (0.0, 0.0, 0.0)))
    assert _yaw_deg(q) == pytest.approx(DESKTOP_YAW_DEG, abs=1e-3)


def test_move_newly_floated_identity_matrix_matches_launch_spacing(monkeypatch) -> None:
    ref = _scaled_desktop()
    launch_like = _place_right(ref, _floated_target(DASHBOARD_SCALE))
    stale = _floated_target(1.0)
    moved = _place_right(ref, stale)
    no_matrix = _place_right(ref, _floated_target(None))

    launch_along, _ = _plane_offsets(ref, launch_like["translation"])
    assert launch_along == pytest.approx(1.185, abs=1e-3)
    for pose in (moved, no_matrix):
        along, off_plane = _plane_offsets(ref, pose["translation"])
        assert along == pytest.approx(launch_along, abs=1e-6)
        assert along == pytest.approx(1.185, abs=1e-3)
        assert off_plane == pytest.approx(0.0, abs=1e-6)

    captured: dict[str, Any] = {}
    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)
    monkeypatch.setattr(tools, "_listed_windows", lambda: [])
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: {"overlays": [ref, stale]})
    monkeypatch.setattr(tools, "_spatial_state", lambda: {"overlays": [ref, stale]})
    monkeypatch.setattr(
        windows, "inspect_floating_window", lambda *_a, **_k: {"ok": True, "dock_location": 4}
    )

    def fake_place(key: str, **kwargs: Any) -> dict[str, Any]:
        captured.update(kwargs)
        return {"ok": True, "new_xf": {"translation": kwargs.get("translation")}}

    monkeypatch.setattr(tools, "place_floated_window", fake_place)
    out = tools.move_floating_window(
        SPAWNED_KEY, position="right", relative_to=DESKTOP_KEY, move_cursor=False, status=""
    )
    assert out["ok"] is True
    along, off_plane = _plane_offsets(ref, captured["translation"])
    assert along == pytest.approx(1.185, abs=1e-3)
    assert off_plane == pytest.approx(0.0, abs=1e-6)
