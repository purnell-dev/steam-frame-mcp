"""Focused tests for dock_window, dashboard re-dock, and still-docked hints."""

from __future__ import annotations

import asyncio
from pathlib import Path

from steam_frame_mcp import tools
from steam_frame_mcp.daemon_client import DaemonClient
from steam_frame_mcp.freeze import mark_window_frozen, reset_window_freezes
from steam_frame_mcp.server import mcp
from tests.mock_daemon import MockDaemon

SPAWNED_KEY = "gamescope.gamescope-0.window.4242"


def _windows() -> list[dict]:
    return [{"window_id": 4242, "overlay_key": SPAWNED_KEY, "title": "Term"}]


def _patch_windows(monkeypatch, listed: list[dict] | None = None) -> list[tuple]:
    seen: list[tuple] = []
    monkeypatch.setattr(tools, "_listed_windows", lambda: list(listed if listed is not None else _windows()))
    monkeypatch.setattr(
        tools,
        "dock_overlay_impl",
        lambda key, loc, allow_dashboard=False: seen.append((key, loc, allow_dashboard))
        or {
            "ok": True,
            "docked": loc != "dashboard",
            "dock_location": loc,
        },
    )
    return seen


def test_dock_window_tool_is_registered() -> None:
    listed = asyncio.run(mcp.list_tools())
    names = {tool.name for tool in listed}
    assert "dock_window" in names


def test_dock_window_by_overlay_key(monkeypatch) -> None:
    reset_window_freezes()
    seen = _patch_windows(monkeypatch)
    out = tools.dock_window(overlay_key=SPAWNED_KEY, status="")
    assert out["ok"] is True
    assert out["overlay_key"] == SPAWNED_KEY
    assert out["window_id"] == 4242
    assert out["dock_location"] == "world"
    assert out["docked"] is True
    assert "status" not in out
    assert seen == [(SPAWNED_KEY, "world", True)]


def test_dock_window_by_window_id(monkeypatch) -> None:
    reset_window_freezes()
    seen = _patch_windows(monkeypatch)
    out = tools.dock_window(window_id=4242, location="lefthand", status="")
    assert out["ok"] is True
    assert out["overlay_key"] == SPAWNED_KEY
    assert out["window_id"] == 4242
    assert out["dock_location"] == "lefthand"
    assert out["docked"] is True
    assert seen == [(SPAWNED_KEY, "lefthand", True)]


def test_dock_window_undock_locations(monkeypatch) -> None:
    reset_window_freezes()
    seen = _patch_windows(monkeypatch)
    for loc in ("world", "lefthand", "righthand"):
        out = tools.dock_window(overlay_key=SPAWNED_KEY, location=loc, status="")
        assert out["ok"] is True
        assert out["dock_location"] == loc
        assert out["docked"] is True
    assert [item[1] for item in seen] == ["world", "lefthand", "righthand"]
    aliased = tools.dock_window(overlay_key=SPAWNED_KEY, location="undock", status="")
    assert aliased["dock_location"] == "world"
    assert seen[-1] == (SPAWNED_KEY, "world", True)


def test_dock_window_redock_dashboard(monkeypatch) -> None:
    reset_window_freezes()
    seen = _patch_windows(monkeypatch)
    out = tools.dock_window(overlay_key=SPAWNED_KEY, location="dashboard", status="")
    assert out["ok"] is True
    assert out["dock_location"] == "dashboard"
    assert out["docked"] is False
    assert seen == [(SPAWNED_KEY, "dashboard", True)]
    aliased = tools.dock_window(overlay_key=SPAWNED_KEY, location="dock", status="")
    assert aliased["dock_location"] == "dashboard"
    assert seen[-1][2] is True


def test_dock_window_invalid_location(monkeypatch) -> None:
    _patch_windows(monkeypatch)
    out = tools.dock_window(overlay_key=SPAWNED_KEY, location="pocket", status="")
    assert out["ok"] is False
    assert "world" in out["error"]
    assert "dashboard" in out["error"]


def test_dock_window_missing_window(monkeypatch) -> None:
    reset_window_freezes()
    _patch_windows(monkeypatch, listed=[])
    out = tools.dock_window(window_id=99, status="")
    assert out["ok"] is False
    assert "not found" in out["error"]
    assert out["window_id"] == 99
    missing_args = tools.dock_window(status="")
    assert missing_args["ok"] is False
    assert "overlay_key" in missing_args["error"]


def test_dock_window_frozen_dashboard_keeps_flag(monkeypatch) -> None:
    reset_window_freezes()
    mark_window_frozen(SPAWNED_KEY, window_id=4242)
    _patch_windows(monkeypatch)
    out = tools.dock_window(overlay_key=SPAWNED_KEY, location="dashboard", status="")
    assert out["ok"] is True
    assert out["frozen"] is True
    assert any("freeze" in note.lower() for note in out["notes"])


def test_dock_window_status_and_auto_bubble(tmp_path: Path, monkeypatch) -> None:
    monkeypatch.setenv("STEAM_FRAME_MCP_CONFIG_DIR", str(tmp_path))
    monkeypatch.delenv("STEAM_FRAME_MCP_AUTO_BUBBLE", raising=False)
    reset_window_freezes()
    _patch_windows(monkeypatch)
    sock = str(tmp_path / "dock-bubble.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        floated = tools.dock_window(overlay_key=SPAWNED_KEY, location="world")
        assert floated["ok"] is True
        assert floated["status"] == "Floating window"
        assert any(item["text"] == "Floating window" for item in daemon.bubbles)

        docked = tools.dock_window(overlay_key=SPAWNED_KEY, location="dashboard")
        assert docked["status"] == "Docking window"
        assert any(item["text"] == "Docking window" for item in daemon.bubbles)

        custom = tools.dock_window(
            overlay_key=SPAWNED_KEY, location="righthand", status="Parking on hand"
        )
        assert custom["status"] == "Parking on hand"
        assert any(item["text"] == "Parking on hand" for item in daemon.bubbles)

        quiet = tools.dock_window(overlay_key=SPAWNED_KEY, location="world", status="")
        assert "status" not in quiet
        assert quiet.get("bubbles") is None

        tools.set_capture_preferences(auto_bubble=False)
        off = tools.dock_window(overlay_key=SPAWNED_KEY, location="world")
        assert "status" not in off
        assert off.get("bubbles") is None
    finally:
        tools.set_client(None)
        daemon.stop()
        reset_window_freezes()


def test_move_floating_window_hints_when_still_docked(monkeypatch) -> None:
    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)
    monkeypatch.setattr(tools, "_listed_windows", lambda: _windows())
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: {"overlays": []})
    monkeypatch.setattr(
        tools,
        "place_floated_window",
        lambda *_a, **_k: {"ok": False, "error": "floating component not found"},
    )
    # Auto-undock to World did not float the window, so it is still docked.
    monkeypatch.setattr(
        tools,
        "ensure_world_floating",
        lambda *_a, **_k: {"ok": False, "undocked": True, "error": "floating component not found"},
    )
    out = tools.move_floating_window(SPAWNED_KEY, x=0.0, y=1.2, z=-0.8, status="")
    assert out["ok"] is False
    assert out["error"] == "floating component not found"
    assert "dock_window" in out["hint"]
    assert "world" in out["hint"]


def test_freeze_hints_when_still_docked(monkeypatch) -> None:
    reset_window_freezes()
    monkeypatch.setattr(tools, "_listed_windows", lambda: _windows())
    monkeypatch.setattr(
        tools,
        "apply_window_follow",
        lambda *_a, **_k: {"ok": False, "error": "floating component not found"},
    )
    out = tools.freeze(SPAWNED_KEY, kind="window", status="")
    assert out["ok"] is True
    assert "floating component not found" in out["detach_warning"]
    assert "dock_window" in out["hint"]
    reset_window_freezes()
