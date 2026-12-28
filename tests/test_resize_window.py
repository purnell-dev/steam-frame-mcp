"""Focused tests for native SteamVR floating-window resizing."""

from __future__ import annotations

import asyncio
import json
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest

from steam_frame_mcp import dashboard_cdp as cdp
from steam_frame_mcp import inflight, tools, windows
from steam_frame_mcp.daemon_client import DaemonClient
from steam_frame_mcp.parsers import OverlayInfo
from steam_frame_mcp.server import mcp
from tests.mock_daemon import MockDaemon
from tests.test_dashboard_cdp import DOCKED_DESKTOP, SPAWNED_KEY, MockCDPServer


def _windows() -> list[dict[str, Any]]:
    return [{"window_id": 4242, "overlay_key": SPAWNED_KEY, "title": "YouTube"}]


@pytest.fixture
def mock_cdp():
    server = MockCDPServer()
    server.start()
    try:
        yield server
    finally:
        server.stop()


def test_resize_floating_window_tool_is_registered() -> None:
    listed = asyncio.run(mcp.list_tools())
    by_name = {tool.name: tool for tool in listed}
    assert "resize_floating_window" in by_name

    def _props(name: str) -> dict[str, Any]:
        tool = by_name[name]
        schema = getattr(tool, "inputSchema", None) or getattr(tool, "parameters", None) or {}
        if hasattr(schema, "model_dump"):
            schema = schema.model_dump()
        return schema.get("properties") or {} if isinstance(schema, dict) else {}

    resize_props = _props("resize_floating_window")
    for field in ("overlay_key", "window_id", "scale", "width_m", "reset", "move_cursor", "status"):
        assert field in resize_props
    assert "scale" in _props("move_floating_window")
    assert "scale" in _props("launch_floating_app")


def test_resize_js_guards() -> None:
    expression = cdp._build_resize_expression(SPAWNED_KEY, scale=0.45)
    guards = cdp.resize_js_guards(expression)
    assert guards["memoized_props"] > 0
    assert guards["state_node_props"] > 0
    # Live MobX frames expose mainPanelHeightOverride as a non-configurable own getter.
    assert guards["define_property"] == -1
    assert guards["delete_override"] == -1
    assert "Object.defineProperty" not in expression
    assert guards["forced_height"] > 0
    assert guards["default_component_props"] > 0
    assert guards["props_rerender"] > 0
    assert "componentProps.size.forcedUniformDashboardHeight" not in expression
    assert guards["associated_keys"] > 0
    assert guards["overlay_key_fallback"] > 0
    assert guards["xf_transform_gate"] == -1
    assert "'xfTransform' in sn.state" not in expression
    payload = {"targetKey": SPAWNED_KEY, "scale": 0.45, "widthM": None, "reset": False}
    assert json.dumps(payload, separators=(",", ":")) in expression


def test_scale_and_width_validation() -> None:
    assert cdp.normalize_window_scale(None) is None
    assert cdp.normalize_window_scale(0.15) == pytest.approx(0.15)
    assert cdp.normalize_window_scale(3.0) == pytest.approx(3.0)
    for bad in (0.0, -0.5, 0.14, 3.01, float("nan"), float("inf")):
        with pytest.raises(ValueError, match="scale must be between"):
            cdp.normalize_window_scale(bad)

    assert cdp.normalize_window_width_m(None) is None
    assert cdp.normalize_window_width_m(0.25) == pytest.approx(0.25)
    assert cdp.normalize_window_width_m(6.0) == pytest.approx(6.0)
    for bad in (0.0, -1.0, 0.24, 6.01, float("nan"), float("inf")):
        with pytest.raises(ValueError, match="width_m must be between"):
            cdp.normalize_window_width_m(bad)


def test_cdp_resize_scale_width_and_reset(mock_cdp) -> None:
    scaled = cdp.resize_floating_window(SPAWNED_KEY, scale=0.4, port=mock_cdp.port)
    assert scaled["ok"] is True
    assert scaled["overlay_key"] == SPAWNED_KEY
    assert scaled["scale"] == pytest.approx(0.4)
    assert scaled["after_height_m"] == pytest.approx(0.6)
    assert scaled["before_scale"] == pytest.approx(1.0)

    by_width = cdp.resize_floating_window(SPAWNED_KEY, width_m=1.0, port=mock_cdp.port)
    assert by_width["ok"] is True
    assert by_width["after_height_m"] == pytest.approx(1.0 / (16.0 / 9.0))
    assert by_width["scale"] == pytest.approx((1.0 / (16.0 / 9.0)) / 1.5)

    reset = cdp.resize_floating_window(SPAWNED_KEY, reset=True, port=mock_cdp.port)
    assert reset["ok"] is True
    assert reset["reset"] is True
    assert reset["scale"] == pytest.approx(1.0)
    assert reset["after_height_m"] == pytest.approx(1.5)


def test_cdp_resize_validation_errors(mock_cdp) -> None:
    assert cdp.resize_floating_window("", scale=0.5, port=mock_cdp.port)["ok"] is False
    both = cdp.resize_floating_window(SPAWNED_KEY, scale=0.5, width_m=1.0, port=mock_cdp.port)
    assert both["ok"] is False
    assert "not both" in both["error"]
    neither = cdp.resize_floating_window(SPAWNED_KEY, port=mock_cdp.port)
    assert neither["ok"] is False
    assert "required" in neither["error"]
    out_of_range = cdp.resize_floating_window(SPAWNED_KEY, scale=0.05, port=mock_cdp.port)
    assert out_of_range["ok"] is False
    assert "between" in out_of_range["error"]


def test_cdp_resize_retry_waits_for_frame(mock_cdp) -> None:
    mock_cdp.resize_missing_until = 2
    res = cdp.resize_window_with_retry(
        SPAWNED_KEY, scale=0.5, port=mock_cdp.port, retry_s=1.0, poll_s=0.01
    )
    assert res["ok"] is True
    assert res["scale"] == pytest.approx(0.5)


def test_tools_resize_by_overlay_key_and_window_id(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    monkeypatch.setattr(tools, "list_windows_impl", _windows)
    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)

    by_key = tools.resize_floating_window(
        overlay_key=SPAWNED_KEY, scale=0.35, move_cursor=False, status=""
    )
    assert by_key["ok"] is True
    assert by_key["overlay_key"] == SPAWNED_KEY
    assert by_key["window_id"] == 4242
    assert by_key["scale"] == pytest.approx(0.35)
    assert by_key["move_cursor"] is False

    by_wid = tools.resize_floating_window(
        window_id=4242, width_m=0.8, move_cursor=False, status=""
    )
    assert by_wid["ok"] is True
    assert by_wid["overlay_key"] == SPAWNED_KEY
    assert by_wid["window_id"] == 4242


def test_tools_resize_errors_and_frozen(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    monkeypatch.setattr(tools, "list_windows_impl", lambda: [])

    missing_id = tools.resize_floating_window(scale=0.5, move_cursor=False, status="")
    assert missing_id["ok"] is False
    assert "required" in missing_id["error"]

    not_found = tools.resize_floating_window(window_id=999, scale=0.5, move_cursor=False, status="")
    assert not_found["ok"] is False
    assert "not found" in not_found["error"]

    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: True)
    frozen = tools.resize_floating_window(
        overlay_key=SPAWNED_KEY, scale=0.5, move_cursor=False, status=""
    )
    assert frozen["ok"] is False
    assert frozen["frozen"] is True

    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)
    mock_cdp.missing_resize_frame = True
    no_frame = tools.resize_floating_window(
        overlay_key=SPAWNED_KEY, scale=0.5, move_cursor=False, status=""
    )
    assert no_frame["ok"] is False
    assert "window frame not found" in no_frame["error"]


def test_tools_move_floating_window_with_scale(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)
    monkeypatch.setattr(tools, "_listed_windows", _windows)
    monkeypatch.setattr(tools, "ensure_world_floating", lambda _k: {"ok": True, "undocked": False})
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: {"overlays": [DOCKED_DESKTOP]})
    monkeypatch.setattr(tools, "_spatial_state", lambda: {"overlays": [DOCKED_DESKTOP]})

    # Move + scale together
    moved = tools.move_floating_window(
        SPAWNED_KEY, x=-0.4, y=1.3, z=-1.1, scale=0.45, move_cursor=False, status=""
    )
    assert moved["ok"] is True
    assert moved["scale"] == pytest.approx(0.45)
    assert moved["resize"]["ok"] is True

    # Scale-only via move_floating_window
    scaled_only = tools.move_floating_window(
        SPAWNED_KEY, scale=0.35, move_cursor=False, status=""
    )
    assert scaled_only["ok"] is True
    assert scaled_only["scale"] == pytest.approx(0.35)

    # Invalid scale fails fast
    bad = tools.move_floating_window(
        SPAWNED_KEY, x=0.0, y=1.2, z=-1.0, scale=9.0, move_cursor=False, status=""
    )
    assert bad["ok"] is False
    assert "scale must be between" in bad["error"]


def test_tools_launch_floating_app_with_scale(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))

    # Invalid scale rejected before launching anything
    bad = tools.launch_floating_app(["xterm"], scale=0.05, move_cursor=False, status="")
    assert bad["ok"] is False
    assert "scale must be between" in bad["error"]

    class _FakeProc:
        pid = 55555

    calls = {"list": 0}

    def _fake_overlays(prefer_daemon: bool = False):
        calls["list"] += 1
        if calls["list"] == 1:
            return []
        return [OverlayInfo(key=SPAWNED_KEY, name="xterm", visible=True, width_m=2.67)]

    def _fake_list_windows(overlays=None):
        if not overlays:
            return []
        return [{"window_id": 4242, "overlay_key": SPAWNED_KEY, "pid": 55555, "title": "xterm"}]

    monkeypatch.setattr(windows, "live_overlays", _fake_overlays)
    monkeypatch.setattr(windows, "list_windows", _fake_list_windows)
    monkeypatch.setattr(windows, "_spatial_state", lambda: {"overlays": []})
    monkeypatch.setattr(windows, "resolve_launch_command", lambda cmd: list(cmd))
    monkeypatch.setattr(windows.subprocess, "Popen", lambda *a, **kw: _FakeProc())
    monkeypatch.setattr(windows, "dock_overlay", lambda key, loc: {"ok": True, "docked": True})
    monkeypatch.setattr(windows, "ensure_world_floating", lambda key, dock=False: {"ok": True})
    monkeypatch.setattr(
        windows,
        "place_floated_window",
        lambda key, **kw: {"ok": True, "new_xf": {"translation": {"x": 0.0, "y": 1.2, "z": -1.2}}},
    )

    launched = tools.launch_floating_app(
        ["xterm"], x=0.0, y=1.2, z=-1.2, scale=0.4, move_cursor=False, status=""
    )
    assert launched["ok"] is True
    assert launched["overlay_key"] == SPAWNED_KEY
    assert launched["scale"] == pytest.approx(0.4)
    assert launched["resize"]["ok"] is True


def test_resize_inflight_and_cursor_bubble(tmp_path: Path, monkeypatch, mock_cdp) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    monkeypatch.setattr(tools, "list_windows_impl", _windows)
    monkeypatch.setattr(tools, "is_window_frozen", lambda *_a, **_k: False)
    assert inflight.inflight_label("resize_floating_window", {"overlay_key": SPAWNED_KEY}) == "Resizing window…"

    sock = str(tmp_path / "resize.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        res = tools.resize_floating_window(
            overlay_key=SPAWNED_KEY, scale=0.5, move_cursor=True
        )
        assert res["ok"] is True
        assert res["status"] == "Resizing window"
        assert res["move_cursor"] is True
    finally:
        tools.set_client(None)
        daemon.stop()


_MOBX_FRAME_HARNESS = r"""
const fs = require('fs');
const exprs = JSON.parse(fs.readFileSync(process.argv[2], 'utf8'));
const KEY = exprs.scale.match(/"targetKey":"([^"]+)"/)[1];
function makeFrame(reactProps) {
  let props = reactProps;
  const frame = {frameID: 7, associatedSummonOverlayKeys: [KEY], docking: {visualDockLocation: 1}};
  Object.defineProperty(frame, 'props', {configurable: false, enumerable: true,
    get() { return props; }, set(v) { props = v; }});
  const size = {frame: frame, defaultComponentProps: {allowResizing: 2}};
  Object.defineProperty(size, 'componentProps', {configurable: false, get() {
    const cp = (frame.props && frame.props.componentProps) || {};
    return Object.assign({}, size.defaultComponentProps, cp.size || {});
  }});
  // Mirrors SteamVR: non-configurable MobX computed own descriptor.
  Object.defineProperty(size, 'mainPanelHeightOverride', {configurable: false, enumerable: true, get() {
    if (frame.docking.visualDockLocation === 2) return 2;
    const f = size.componentProps.forcedUniformDashboardHeight;
    return f != null ? f : undefined;
  }});
  frame.size = size;
  return frame;
}
const reactProps = {title: 'w', componentProps: {tab: {}, closing: {}}};
const frame = makeFrame(reactProps);
const fiber = {memoizedProps: {frame: frame}, child: null, sibling: null};
global.document = {getElementById: () => ({'__reactFiber$x': fiber})};
const read = () => (frame.size.mainPanelHeightOverride === undefined ? null : frame.size.mainPanelHeightOverride);
// React's useLayoutEffect reassigns frame.props from its own (size-less) props on every render.
const rerender = () => { frame.props = reactProps; };
const out = {};
function attempt(name, expr) {
  try { out[name] = eval(expr); } catch (e) { out[name] = {ok: false, thrown: String(e)}; }
  out[name + '_read'] = read();
}
attempt('scale', exprs.scale);
rerender();
out.scale_after_rerender = read();
attempt('width', exprs.width);
rerender();
out.width_after_rerender = read();
attempt('reset', exprs.reset);
out.reset_default = frame.size.defaultComponentProps.forcedUniformDashboardHeight === undefined;
attempt('again', exprs.scale);
attempt('scale_one', exprs.scale_one);
out.scale_one_default = frame.size.defaultComponentProps.forcedUniformDashboardHeight === undefined;
process.stdout.write(JSON.stringify(out));
"""


def test_resize_js_runs_on_non_configurable_mobx_getter(tmp_path: Path) -> None:
    node = shutil.which("node")
    if node is None:
        pytest.skip("node is not installed")
    key = SPAWNED_KEY
    exprs = {
        "scale": cdp._build_resize_expression(key, scale=0.5),
        "width": cdp._build_resize_expression(key, width_m=1.0),
        "reset": cdp._build_resize_expression(key, reset=True),
        "scale_one": cdp._build_resize_expression(key, scale=1.0),
    }
    for expression in exprs.values():
        assert "Object.defineProperty" not in expression
        assert "forcedUniformDashboardHeight" in expression
    expr_path = tmp_path / "exprs.json"
    expr_path.write_text(json.dumps(exprs))
    harness = tmp_path / "harness.js"
    harness.write_text(_MOBX_FRAME_HARNESS)
    proc = subprocess.run(
        [node, str(harness), str(expr_path)],
        capture_output=True,
        text=True,
        check=True,
        timeout=30,
    )
    out = json.loads(proc.stdout)
    assert out["scale"]["ok"] is True, out["scale"]
    assert out["scale"]["new_height_m"] == pytest.approx(0.75)
    assert out["scale_read"] == pytest.approx(0.75)
    assert out["scale_after_rerender"] == pytest.approx(0.75)
    assert out["width"]["ok"] is True, out["width"]
    assert out["width"]["new_height_m"] == pytest.approx(1.0 / (16.0 / 9.0))
    assert out["width_after_rerender"] == pytest.approx(1.0 / (16.0 / 9.0))
    assert out["reset"]["ok"] is True, out["reset"]
    assert out["reset"]["scale"] == pytest.approx(1.0)
    assert out["reset_read"] is None
    assert out["reset_default"] is True
    assert out["again"]["ok"] is True
    assert out["scale_one"]["ok"] is True, out["scale_one"]
    assert out["scale_one_read"] is None
    assert out["scale_one_default"] is True
