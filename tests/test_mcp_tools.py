import asyncio
from pathlib import Path

import pytest

from steam_frame_mcp import tools
from steam_frame_mcp.daemon_client import DaemonClient
from steam_frame_mcp.input_ei import input_action
from steam_frame_mcp.server import mcp
from tests.mock_daemon import MockDaemon

EXPECTED_TOOLS = {
    "health_check",
    "get_battery_status",
    "performance_mode",
    "toggle_arcturus_vision",
    "get_spatial_state",
    "list_windows",
    "launch_floating_app",
    "move_floating_window",
    "resize_floating_window",
    "dock_window",
    "toggle_curvature",
    "control_dashboard",
    "close_window",
    "audio_output_volume",
    "mic_input_volume",
    "capture_screen",
    "capture_fov",
    "record_clip",
    "capture_spatial_snapshot",
    "list_spatial_snapshots",
    "delete_spatial_snapshot",
    "project_snapshot_points",
    "project_snapshot_region",
    "set_capture_preferences",
    "get_capture_preferences",
    "input_action",
    "cursor_glide",
    "cursor_hide",
    "cursor_set_label",
    "cursor_bubble",
    "draw_callout",
    "scroll_callout",
    "draw_3d_object",
    "clear_drawings",
    "spawn_3d_model",
    "update_3d_model",
    "show_toast",
    "trigger_haptic",
    "remove_3d_model",
    "apply_impulse",
    "set_object_physics",
    "mark_surface",
    "remove_surface",
    "list_surfaces",
    "show_surface_outline",
    "set_surface_color",
    "toggle_surfaces_hidden",
    "freeze",
    "unfreeze",
    "list_frozen",
}


@pytest.fixture
def mock_client(tmp_path: Path):
    sock = str(tmp_path / "tools.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    client = DaemonClient(socket_path=sock)
    tools.set_client(client)
    try:
        yield client
    finally:
        tools.set_client(None)
        daemon.stop()


def test_tool_surface_registered() -> None:
    listed = asyncio.run(mcp.list_tools())
    names = {tool.name for tool in listed}
    assert EXPECTED_TOOLS <= names


def test_health_check_schema(mock_client: DaemonClient) -> None:
    result = tools.health_check()
    assert "daemon" in result
    assert "steamvr" in result
    assert "gamescope" in result
    assert "ei" in result
    assert "x11" in result
    assert result["daemon"]["ok"] is True


def test_spatial_and_cursor_tools(mock_client: DaemonClient) -> None:
    state = tools.get_spatial_state()
    assert "gamescope_windows" in state
    assert "hmd" in state
    assert "overlays" in state
    assert "surfaces" in state
    proj = state["hmd"]["projection"]
    assert proj["left_eye"]["left"] == -1.670
    assert proj["screenshot_fov_h_deg"] == 85.0
    cursor = state["cursor"]
    assert cursor["dragging"] is False
    assert cursor["dragged_by"] is None
    glide = tools.cursor_glide(auto_stage=True)
    assert glide["ok"] is True
    hidden = tools.cursor_hide()
    assert hidden["ok"] is True
    hidden_state = tools.get_spatial_state()
    assert hidden_state["cursor"]["dragging"] is False
    assert hidden_state["cursor"]["dragged_by"] is None


def test_spatial_state_controller_laser_hits(mock_client: DaemonClient) -> None:
    state = tools.get_spatial_state()
    assert state["dashboard_visible"] is False
    controllers = state["controllers"]
    left = controllers["left"]
    right = controllers["right"]
    assert left["connected"] is True
    assert left["valid"] is True
    assert left["tracking_result"] == 200
    assert left["tracking_result_name"] == "Running_OK"
    assert left["direction"]["z"] == -1.0
    assert left["hit"]["overlay_key"] == "valve.steam.gamepadui.main"
    assert left["hit"]["point"]["z"] == -1.2
    assert left["hit"]["distance_m"] == 1.0
    assert "u" in left["hit"]["uv"]
    assert left["aim_point"]["z"] == -1.2
    assert right["connected"] is True
    assert right["hit"] is None
    assert right["aim_point"]["x"] == 1.3
    assert right["direction"]["x"] == 1.0


def test_draw_tools_cursor_first(mock_client: DaemonClient) -> None:
    callout = tools.draw_callout("Title", "Body", badge="AI")
    assert callout["ok"] is True
    assert callout["sequence"][0] == "cursor_glide"
    obj = tools.draw_3d_object("sphere", x=0.2, y=1.3, z=-0.8)
    assert obj["ok"] is True
    cleared = tools.clear_drawings()
    assert cleared["ok"] is True


def test_scroll_callout_clamps_offset(mock_client: DaemonClient) -> None:
    body = "\n".join(f"line {i}" for i in range(24))
    callout = tools.draw_callout("Recipe", body, move_cursor=False)
    assert callout["ok"] is True
    assert callout["overflowing"] is True
    assert callout["max_scroll"] > 0
    high = tools.scroll_callout(callout["id"], scroll_offset=callout["max_scroll"] + 500)
    assert high["ok"] is True
    assert high["scroll_offset"] == callout["max_scroll"]
    low = tools.scroll_callout(callout["id"], scroll_offset=-40)
    assert low["scroll_offset"] == 0
    nudged = tools.scroll_callout(callout["id"], delta=80)
    assert nudged["scroll_offset"] == 80


def test_consecutive_auto_staged_drawings_do_not_overlap(mock_client: DaemonClient) -> None:
    callout = tools.draw_callout("Title", "Body", badge="AI")
    obj = tools.draw_3d_object("cube")
    assert callout["ok"] is True
    assert obj["ok"] is True
    dx = obj["position"]["x"] - callout["position"]["x"]
    dy = obj["position"]["y"] - callout["position"]["y"]
    dz = obj["position"]["z"] - callout["position"]["z"]
    assert (dx * dx + dy * dy + dz * dz) ** 0.5 >= 0.35
    tools.clear_drawings()


def test_input_action_dry_run() -> None:
    result = input_action("click", dry_run=True)
    assert result["ok"] is True
    assert result["disconnected"] is True


def test_list_windows_handler() -> None:
    result = tools.list_windows()
    assert result["ok"] is True
    assert "windows" in result


def test_spawn_and_remove_3d_model(mock_client: DaemonClient) -> None:
    spawned = tools.spawn_3d_model("unit_cube", scale=0.2)
    assert spawned["ok"] is True
    assert spawned["converted"] is False
    assert spawned["source"] == "unit_cube"
    assert spawned["sequence"][0] == "cursor_glide"
    assert spawned["id"]
    state = tools.get_spatial_state()
    assert any(item["id"] == spawned["id"] for item in state.get("models", []))
    removed = tools.remove_3d_model(spawned["id"])
    assert removed["ok"] is True
    state = tools.get_spatial_state()
    assert state.get("models") == []


def test_spawn_3d_model_hmd_anchor(mock_client: DaemonClient) -> None:
    spawned = tools.spawn_3d_model(
        "unit_cube",
        anchor="hmd",
        x=0.0,
        y=-0.12,
        z=-0.5,
        move_cursor=False,
        physics=False,
    )
    assert spawned["ok"] is True
    assert spawned["model"]["anchor"] == "hmd"
    blocked = tools.spawn_3d_model(
        "unit_cube",
        anchor="hmd",
        physics=True,
        move_cursor=False,
    )
    assert blocked["ok"] is False
    assert "physics" in blocked["error"]
    invalid = tools.spawn_3d_model("unit_cube", anchor="belt", move_cursor=False)
    assert invalid["ok"] is False
    assert "anchor" in invalid["error"]


def test_spawn_3d_model_explicit_xyz(mock_client: DaemonClient) -> None:
    spawned = tools.spawn_3d_model(
        "unit_sphere",
        x=0.2,
        y=1.3,
        z=-0.8,
        rotation=[1.0, 0.0, 0.0, 0.0],
        color="#38bdf8",
        move_cursor=False,
    )
    assert spawned["ok"] is True
    assert spawned["move_cursor"] is False
    assert spawned["model"]["x"] == 0.2
    assert spawned["model"]["source"] == "unit_sphere"


def test_clear_drawings_also_clears_models(mock_client: DaemonClient) -> None:
    tools.spawn_3d_model("arrow", x=0.0, y=1.2, z=-0.7, move_cursor=False)
    tools.draw_callout("Title", move_cursor=False)
    cleared = tools.clear_drawings()
    assert cleared["ok"] is True
    assert cleared["include_models"] is True
    state = tools.get_spatial_state()
    assert state.get("models") == []
    assert state.get("drawings") == []
    tools.spawn_3d_model("unit_disk", x=0.1, y=1.1, z=-0.6, move_cursor=False)
    kept = tools.clear_drawings(include_models=False)
    assert kept["include_models"] is False
    state = tools.get_spatial_state()
    assert len(state.get("models") or []) == 1


def test_close_window_requires_target() -> None:
    result = tools.close_window()
    assert result["ok"] is False


def test_control_dashboard_invalid_action() -> None:
    result = tools.control_dashboard("spin")
    assert result["ok"] is False
    assert result["action"] == "spin"
    assert "open" in result["error"]
    assert result["visible_before"] is None
    assert result["visible_after"] is None
    assert result["visibility_state"] is None
    assert result["diminished"] is None


def test_avatar_cursor_status_and_opt_out(tmp_path: Path) -> None:
    sock = str(tmp_path / "avatar.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    client = DaemonClient(socket_path=sock)
    tools.set_client(client)
    try:
        tools.health_check()
        tools.list_windows()
        tools.get_spatial_state()
        assert daemon.glides == []

        glide = tools.cursor_glide(x=0.1, y=1.3, z=-0.9, status="drawing")
        assert glide["ok"] is True
        assert glide["status"] == "drawing"
        # Name pill label is the agent name only; status is reported separately.
        assert glide["label"] == "MCP"
        assert " - " not in glide["label"]

        tools.draw_callout("Hi")
        tools.spawn_3d_model("unit_cube")
        assert any(item.get("status") == "Spawning unit_cube" for item in daemon.glides)
        assert any(item.get("text") == "Spawning unit_cube" for item in daemon.bubbles)
        tools.clear_drawings()
        assert any(item.get("status") == "Clearing" for item in daemon.glides)

        before = len(daemon.glides)
        skipped = tools.draw_callout("Quiet", move_cursor=False)
        assert skipped["move_cursor"] is False
        assert skipped["sequence"] == ["spawn"]
        tools.clear_drawings(move_cursor=False)
        assert len(daemon.glides) == before
    finally:
        tools.set_client(None)
        daemon.stop()


def test_auto_cursor_preference_default_on_and_configured_off(
    tmp_path: Path, monkeypatch
) -> None:
    monkeypatch.setenv("STEAM_FRAME_MCP_CONFIG_DIR", str(tmp_path))
    monkeypatch.delenv("STEAM_FRAME_MCP_AUTO_CURSOR", raising=False)
    sock = str(tmp_path / "auto-cursor.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    client = DaemonClient(socket_path=sock)
    tools.set_client(client)
    try:
        spawned = tools.spawn_3d_model("soccer_ball", x=0.1, y=1.2, z=-0.7)
        assert spawned["ok"] is True
        assert spawned["move_cursor"] is True
        assert any(item.get("status") == "Spawning soccer_ball" for item in daemon.glides)
        assert any(item.get("text") == "Spawning soccer_ball" for item in daemon.bubbles)
        callout = tools.draw_callout("Hello")
        assert callout["move_cursor"] is True
        assert callout.get("active_count", 0) >= 1
        removed = tools.remove_3d_model(spawned["id"])
        assert removed["move_cursor"] is True

        tools.set_capture_preferences(auto_cursor=False)
        before = len(daemon.glides)
        quiet = tools.spawn_3d_model("unit_cube", x=0.2, y=1.3, z=-0.8)
        assert quiet["move_cursor"] is False
        assert quiet["sequence"] == ["spawn"]
        muted = tools.draw_callout("Silent")
        assert muted["move_cursor"] is False
        tools.remove_3d_model(quiet["id"])
        tools.clear_drawings()
        assert len(daemon.glides) == before

        forced = tools.spawn_3d_model("unit_sphere", x=0.0, y=1.1, z=-0.6, move_cursor=True)
        assert forced["move_cursor"] is True
        assert len(daemon.glides) == before + 1
        assert daemon.glides[-1].get("status") == "Spawning unit_sphere"
    finally:
        tools.set_client(None)
        daemon.stop()
