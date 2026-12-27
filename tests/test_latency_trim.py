"""Overlay source selection, launch polling, and PNG decode fast path."""

from __future__ import annotations

from pathlib import Path
from types import SimpleNamespace

import pytest

from steam_frame_mcp import capture, tools, windows
from steam_frame_mcp.parsers import OverlayInfo

DAEMON_STATE = {
    "overlays": [
        {"key": "gamescope.gamescope-0.window.52", "name": "Example App", "visible": True},
        {"key": "valve.steam.gamepadui.main", "name": "Steam", "visible": True},
    ]
}
VRCMD_TEXT = (
    "'gamescope.gamescope-0.window.52' -- 'Example App', size=1280x720 visible flags=0x8000\n"
    "'gamescope.gamescope-0.window.99' -- 'Fresh App', size=800x600 visible flags=0x8000\n"
)


@pytest.fixture
def overlay_sources(monkeypatch):
    calls = {"vrcmd": 0, "daemon": 0}
    state = {"daemon": DAEMON_STATE}

    def fake_run(args, timeout_s=5.0, env=None, input_bytes=None):
        calls["vrcmd"] += 1
        return SimpleNamespace(returncode=0, stdout=VRCMD_TEXT, stderr="")

    def fake_state():
        calls["daemon"] += 1
        return state["daemon"]

    monkeypatch.setattr(windows, "vrcmd_path", lambda: "/opt/steamvr/bin/linuxarm64/vrcmd")
    monkeypatch.setattr(windows, "run_cmd", fake_run)
    monkeypatch.setattr(windows, "_spatial_state", fake_state)
    return calls, state


def test_live_overlays_prefers_daemon(overlay_sources) -> None:
    calls, _state = overlay_sources
    keys = [item.key for item in windows.live_overlays()]
    assert keys == ["gamescope.gamescope-0.window.52", "valve.steam.gamepadui.main"]
    assert calls == {"vrcmd": 0, "daemon": 1}


def test_live_overlays_reuses_passed_state(overlay_sources) -> None:
    calls, _state = overlay_sources
    assert len(windows.live_overlays(state=DAEMON_STATE)) == 2
    assert calls == {"vrcmd": 0, "daemon": 0}


def test_live_overlays_falls_back_to_vrcmd_without_daemon(overlay_sources) -> None:
    calls, state = overlay_sources
    state["daemon"] = {}
    keys = [item.key for item in windows.live_overlays()]
    assert "gamescope.gamescope-0.window.99" in keys
    assert calls["vrcmd"] == 1


def test_live_overlays_fresh_mode_uses_vrcmd(overlay_sources) -> None:
    calls, _state = overlay_sources
    keys = [item.key for item in windows.live_overlays(prefer_daemon=False)]
    assert "gamescope.gamescope-0.window.99" in keys
    assert calls["vrcmd"] == 1
    assert calls["daemon"] == 0


def _stub_xprop(monkeypatch) -> None:
    monkeypatch.setattr(
        windows,
        "xprop_root",
        lambda *atoms: {
            "GAMESCOPE_FOCUSABLE_WINDOWS": [67108864, 0, 4242],
            "GAMESCOPE_FOCUSED_WINDOW": 67108864,
        },
    )
    monkeypatch.setattr(windows, "xprop_window", lambda window_id: {"_NET_WM_NAME": "Example App"})


def test_list_windows_matches_daemon_overlays(monkeypatch, overlay_sources) -> None:
    calls, _state = overlay_sources
    _stub_xprop(monkeypatch)
    found = windows.list_windows()
    assert found[0]["overlay_key"] == "gamescope.gamescope-0.window.52"
    assert calls["vrcmd"] == 0


def test_spatial_state_uses_single_daemon_call(monkeypatch, overlay_sources) -> None:
    calls, _state = overlay_sources
    _stub_xprop(monkeypatch)
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: dict(DAEMON_STATE))
    state = tools.get_spatial_state()
    assert calls["vrcmd"] == 0
    assert calls["daemon"] == 0
    assert state["gamescope_windows"][0]["overlay_key"] == "gamescope.gamescope-0.window.52"
    rows = {row["key"]: row for row in state["vrcmd_overlays"]}
    assert rows["gamescope.gamescope-0.window.52"]["width_px"] is None


def test_spatial_state_falls_back_to_vrcmd(monkeypatch, overlay_sources) -> None:
    calls, _state = overlay_sources
    _stub_xprop(monkeypatch)
    monkeypatch.setattr(
        tools, "_daemon_call", lambda *_a, **_k: {"ok": False, "error": "daemon socket error"}
    )
    state = tools.get_spatial_state()
    assert calls["vrcmd"] == 1
    assert state["ok"] is False
    rows = {row["key"]: row for row in state["vrcmd_overlays"]}
    assert rows["gamescope.gamescope-0.window.52"]["width_px"] == 1280


def test_launch_polls_fresh_overlays_before_sleeping(monkeypatch) -> None:
    events: list[str] = []
    spawned = "gamescope.gamescope-0.window.4242"
    listed: list[dict] = []

    class FakeProc:
        pid = 5555

    def fake_overlays(*_a, prefer_daemon=True, **_k):
        events.append(f"overlays:{prefer_daemon}")
        if listed:
            return [OverlayInfo(key=spawned)]
        return []

    def fake_list(*_a, **_k):
        return list(listed)

    def fake_popen(*_a, **_k):
        listed.append({"window_id": 4242, "pid": 5555, "overlay_key": spawned})
        return FakeProc()

    monkeypatch.setattr(windows, "live_overlays", fake_overlays)
    monkeypatch.setattr(windows, "list_windows", fake_list)
    monkeypatch.setattr(windows.subprocess, "Popen", fake_popen)
    monkeypatch.setattr(windows.time, "sleep", lambda _s: events.append("sleep"))
    monkeypatch.setattr(
        windows, "dock_overlay", lambda key, location="world": {"ok": True, "docked": True}
    )
    monkeypatch.setattr(windows, "resolve_launch_command", lambda command, listing=None: list(command))
    monkeypatch.setattr(
        windows,
        "ensure_world_floating",
        lambda key, **kwargs: events.append(f"float:dock={kwargs.get('dock')}")
        or {"ok": True, "already_floating": True, "undocked": False},
    )
    result = windows.launch_floating_app(["konsole"], timeout_s=1.0, dock_location="dashboard")
    assert result.overlay_key == spawned
    assert "sleep" not in events
    assert events[0] == "overlays:False"
    assert all(event != "overlays:True" for event in events)


def test_launch_world_placement_skips_second_undock(monkeypatch) -> None:
    seen: list[bool] = []
    spawned = "gamescope.gamescope-0.window.4242"
    listed: list[dict] = []

    class FakeProc:
        pid = 5555

    def fake_popen(*_a, **_k):
        listed.append({"window_id": 4242, "pid": 5555, "overlay_key": spawned})
        return FakeProc()

    monkeypatch.setattr(windows, "live_overlays", lambda *_a, **_k: [OverlayInfo(key=spawned)] if listed else [])
    monkeypatch.setattr(windows, "list_windows", lambda *_a, **_k: list(listed))
    monkeypatch.setattr(windows.subprocess, "Popen", fake_popen)
    monkeypatch.setattr(
        windows, "dock_overlay", lambda key, location="world": {"ok": True, "docked": True}
    )
    monkeypatch.setattr(windows, "resolve_launch_command", lambda command, listing=None: list(command))
    monkeypatch.setattr(
        windows,
        "resolve_placement_pose",
        lambda **_k: {"translation": {"x": 0.0, "y": 1.0, "z": -1.0}, "rotation": None},
    )

    def fake_float(key, **kwargs):
        seen.append(kwargs.get("dock", True))
        return {"ok": True, "already_floating": True, "undocked": False}

    monkeypatch.setattr(windows, "ensure_world_floating", fake_float)
    monkeypatch.setattr(windows, "place_floated_window", lambda *_a, **_k: {"ok": True})
    monkeypatch.setattr(windows, "verify_live_placement", lambda *_a, **_k: {})
    windows.launch_floating_app(["konsole"], timeout_s=1.0)
    assert seen == [False]


def _force_python_decoder(monkeypatch) -> None:
    monkeypatch.setattr(capture, "_LIBPNG", None)


@pytest.mark.parametrize("flat", [True, False])
def test_libpng_decode_matches_python_decoder(monkeypatch, tmp_path: Path, flat: bool) -> None:
    if capture._LIBPNG is None:
        pytest.skip("system libpng not available")
    width, height = 37, 11
    if flat:
        rgba = bytes((4, 8, 15, 255)) * (width * height)
    else:
        rgba = bytes((i * 7) % 256 for i in range(width * height * 4))
    path = tmp_path / "img.png"
    capture.write_png_rgba(path, width, height, rgba)
    fast = capture.read_png_rgba(path)
    _force_python_decoder(monkeypatch)
    slow = capture.read_png_rgba(path)
    assert fast == slow == (width, height, rgba)
    fast_blank = None
    monkeypatch.undo()
    fast_blank = capture.png_is_blank(path)
    _force_python_decoder(monkeypatch)
    assert fast_blank is capture.png_is_blank(path) is flat


def test_png_is_blank_threshold_semantics(tmp_path: Path) -> None:
    width, height = 8, 4
    pixels = bytearray(bytes((100, 100, 100, 255)) * (width * height))
    pixels[-4] = 110  # range 10 -> still blank at threshold 10
    path = tmp_path / "near.png"
    capture.write_png_rgba(path, width, height, bytes(pixels))
    assert capture.png_is_blank(path) is True
    pixels[-3] = 111  # green range 11 -> not blank
    capture.write_png_rgba(path, width, height, bytes(pixels))
    assert capture.png_is_blank(path) is False
    assert capture.png_is_blank(tmp_path / "missing.png") is True
