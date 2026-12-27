"""Immediate in-flight cursor bubble at the MCP dispatch boundary."""

from __future__ import annotations

import asyncio
import time
from pathlib import Path
from typing import Any

import pytest
from fastmcp import Client

from steam_frame_mcp import inflight, settings, tools
from steam_frame_mcp.daemon_client import DaemonClient
from steam_frame_mcp.server import mcp
from tests.mock_daemon import MockDaemon


@pytest.fixture
def daemon(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    monkeypatch.setenv("STEAM_FRAME_MCP_CONFIG_DIR", str(tmp_path / "cfg"))
    monkeypatch.delenv("STEAM_FRAME_MCP_AUTO_BUBBLE", raising=False)
    sock = str(tmp_path / "inflight.sock")
    mock = MockDaemon(sock)
    mock.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        yield mock
    finally:
        tools.set_client(None)
        mock.stop()


def _call(name: str, args: dict[str, Any] | None = None) -> Any:
    async def run() -> Any:
        async with Client(mcp) as client:
            return await client.call_tool(name, args or {})

    return asyncio.run(run())


def _texts(mock: MockDaemon) -> list[str]:
    return [str(b["text"]) for b in mock.bubbles]


def test_inflight_bubble_fires_before_tool_execution(daemon: MockDaemon, monkeypatch) -> None:
    order: list[str] = []
    original_call = DaemonClient.call
    original_tool = tools.get_battery_status

    def spy_call(self, method, params=None, timeout_s=None):
        if method == "cursor_bubble":
            order.append(f"bubble:{(params or {}).get('text')}")
        return original_call(self, method, params, timeout_s)

    def spy_tool():
        order.append("tool")
        return original_tool()

    monkeypatch.setattr(DaemonClient, "call", spy_call)
    monkeypatch.setattr(tools, "get_battery_status", spy_tool)

    _call("get_battery_status")
    assert order == ["bubble:Checking battery\u2026", "tool"]
    assert "Checking battery\u2026" in _texts(daemon)
    assert daemon.cursor["visible"] is True


def test_inflight_bubble_respects_auto_bubble_off(daemon: MockDaemon) -> None:
    settings.set_capture_preferences(auto_bubble=False)
    _call("get_battery_status")
    assert daemon.bubbles == []

    settings.set_capture_preferences(auto_bubble=True)
    _call("get_battery_status")
    assert _texts(daemon) == ["Checking battery\u2026"]


def test_inflight_bubble_respects_env_off(daemon: MockDaemon, monkeypatch) -> None:
    monkeypatch.setenv("STEAM_FRAME_MCP_AUTO_BUBBLE", "0")
    _call("list_windows")
    assert daemon.bubbles == []


@pytest.mark.parametrize(
    "name,args",
    [
        ("cursor_bubble", {"text": "Explicit message"}),
        ("cursor_hide", {}),
        ("get_capture_preferences", {}),
        ("set_capture_preferences", {"toast": True}),
    ],
)
def test_inflight_bubble_skips_explicit_cursor_and_preference_tools(
    daemon: MockDaemon, name: str, args: dict[str, Any]
) -> None:
    _call(name, args)
    assert not any(text.endswith("\u2026") for text in _texts(daemon))
    if name == "cursor_bubble":
        assert _texts(daemon) == ["Explicit message"]


def test_inflight_bubble_skips_cursor_glide(daemon: MockDaemon) -> None:
    _call("cursor_glide", {"x": 0.0, "y": 1.4, "z": -1.0})
    assert not any(text.endswith("\u2026") for text in _texts(daemon))


def test_inflight_bubble_swallows_daemon_errors(daemon: MockDaemon, monkeypatch) -> None:
    def boom(*_args, **_kwargs):
        raise RuntimeError("daemon exploded")

    monkeypatch.setattr(DaemonClient, "call", boom)
    result = _call("get_battery_status")
    assert result.data["ok"] in (True, False)
    assert inflight.emit_inflight_bubble("get_battery_status", None) is False


def test_inflight_bubble_daemon_down_is_fast_and_harmless(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("STEAM_FRAME_MCP_CONFIG_DIR", str(tmp_path / "cfg"))
    tools.set_client(DaemonClient(socket_path=str(tmp_path / "missing.sock")))
    try:
        start = time.perf_counter()
        assert inflight.emit_inflight_bubble("get_spatial_state", None) is False
        assert (time.perf_counter() - start) < 0.05
        result = _call("get_battery_status")
        assert "ok" in result.data
    finally:
        tools.set_client(None)


def test_inflight_labels_are_concise_and_include_short_targets() -> None:
    label = inflight.inflight_label
    assert label("launch_floating_app", {"command": ["/usr/bin/firefox", "--new-window"]}) == (
        "Launching firefox\u2026"
    )
    assert label("launch_floating_app", {"command": "konsole"}) == "Launching konsole\u2026"
    assert label("get_spatial_state", None) == "Checking spatial state\u2026"
    assert label("capture_fov", {}) == "Capturing view\u2026"
    assert label("audio_output_volume", {"volume_percent": 30}) == "Adjusting audio\u2026"
    assert label("move_floating_window", {"overlay_key": "steam.app.123"}) == "Moving window\u2026"
    assert label("spawn_3d_model", {"source": "models/snowman.glb"}) == "Spawning snowman\u2026"
    assert label("brand_new_tool", {}) == "Brand new tool\u2026"


def test_direct_tool_calls_do_not_emit_inflight_bubble(daemon: MockDaemon) -> None:
    tools.get_battery_status()
    assert daemon.bubbles == []


def test_inflight_bubble_respects_explicit_empty_status(daemon: MockDaemon) -> None:
    _call("spawn_3d_model", {"source": "unit_sphere", "move_cursor": False, "status": ""})
    assert daemon.bubbles == []
