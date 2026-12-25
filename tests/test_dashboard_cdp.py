"""Unit tests for vrwebhelper CDP placement and docked-desktop restore."""

from __future__ import annotations

import json
import socket
import threading

import pytest

from steam_frame_mcp import dashboard_cdp as cdp
from steam_frame_mcp import tools, windows
from steam_frame_mcp.dashboard_cdp import (
    OP_PING,
    OP_PONG,
    OP_TEXT,
    CDPClient,
    get_systemui_ws_url,
    move_floating_window,
    resolve_vrwebhelper_port,
    switch_dashboard_overlay,
    ws_decode,
    ws_encode,
)
from steam_frame_mcp.windows import (
    MIN_DOCKED_HORIZONTAL_SHIFT_M,
    overlay_snapshot,
    relative_window_translation,
    snapshot_visible_gamescope_overlay,
)


def test_ws_frame_roundtrip_small() -> None:
    payload = b"hello"
    key = b"mask"
    frame = ws_encode(payload, opcode=OP_TEXT, mask_key=key)
    opcode, decoded, rest = ws_decode(frame)
    assert opcode == OP_TEXT
    assert decoded == payload
    assert rest == b""


def test_ws_frame_extended_126() -> None:
    payload = b"x" * 200
    frame = ws_encode(payload, mask_key=b"abcd")
    opcode, decoded, rest = ws_decode(frame)
    assert opcode == OP_TEXT
    assert decoded == payload
    assert rest == b""
    assert frame[1] & 0x7F == 126


def test_ws_frame_extended_127() -> None:
    payload = b"y" * 70000
    frame = ws_encode(payload, mask_key=b"efgh")
    opcode, decoded, rest = ws_decode(frame)
    assert opcode == OP_TEXT
    assert decoded == payload
    assert rest == b""
    assert frame[1] & 0x7F == 127


def test_ws_unmasked_server_frame() -> None:
    payload = b'{"id":1}'
    frame = ws_encode(payload, mask_key=b"")
    assert frame[1] & 0x80 == 0
    opcode, decoded, _rest = ws_decode(frame)
    assert opcode == OP_TEXT
    assert decoded == payload


def _nudge_call_sites(js: str) -> tuple[int, int, int]:
    just = js.find("SetJustFloatedFromDashboard(false)")
    switch = js.find("dashInst.switchToOverlayInternal")
    set_state = js.find("setState({ xfTransform")
    return just, switch, set_state


def test_nudge_race_ordering_in_move_js() -> None:
    js = cdp._MOVE_JS
    just, switch, set_state = _nudge_call_sites(js)
    assert 0 <= just < switch < set_state
    assert "xfTransform" in js
    assert "associatedSummonOverlayKeys" in js


class MockCdpServer:
    """Loopback HTTP /json/list + RFC 6455 CDP Runtime.evaluate server."""

    def __init__(self, send_ping: bool = False) -> None:
        self.evaluations: list[str] = []
        self.send_ping = send_ping
        self._stop = threading.Event()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", 0))
        self.port = int(self._sock.getsockname()[1])
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._sock.listen(8)
        self._sock.settimeout(0.2)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
        self._thread.join(timeout=2.0)

    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _addr = self._sock.accept()
            except TimeoutError:
                continue
            except OSError:
                break
            try:
                conn.settimeout(3.0)
                self._handle(conn)
            except OSError:
                pass
            finally:
                try:
                    conn.close()
                except OSError:
                    pass

    def _handle(self, conn: socket.socket) -> None:
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = conn.recv(4096)
            if not chunk:
                return
            data += chunk
        header, rest = data.split(b"\r\n\r\n", 1)
        request_line = header.split(b"\r\n", 1)[0].decode("ascii", "replace")
        headers: dict[str, str] = {}
        for line in header.decode("ascii", "replace").split("\r\n")[1:]:
            if ":" in line:
                key, value = line.split(":", 1)
                headers[key.strip().lower()] = value.strip()
        if request_line.startswith("GET /json"):
            body = json.dumps(
                [
                    {
                        "description": "",
                        "id": "page-1",
                        "title": "vrwebui_dashboard",
                        "type": "page",
                        "url": f"http://127.0.0.1:{self.port}/dashboard/systemui.html",
                        "webSocketDebuggerUrl": f"ws://127.0.0.1:{self.port}/devtools/page/1",
                    }
                ]
            ).encode("utf-8")
            conn.sendall(
                b"HTTP/1.1 200 OK\r\n"
                b"Content-Type: application/json\r\n"
                b"Connection: close\r\n"
                + f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
                + body
            )
            return
        if "upgrade" not in headers.get("connection", "").lower():
            conn.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
            return
        key = headers.get("sec-websocket-key", "")
        accept = cdp._ws_accept_key(key)
        conn.sendall(
            b"HTTP/1.1 101 Switching Protocols\r\n"
            b"Upgrade: websocket\r\n"
            b"Connection: Upgrade\r\n"
            + f"Sec-WebSocket-Accept: {accept}\r\n\r\n".encode("ascii")
        )
        buf = rest
        while True:
            while True:
                try:
                    opcode, payload, buf = ws_decode(buf)
                    break
                except ValueError:
                    chunk = conn.recv(4096)
                    if not chunk:
                        return
                    buf += chunk
            if opcode == OP_PONG:
                continue
            if opcode != OP_TEXT:
                continue
            message = json.loads(payload.decode("utf-8"))
            if message.get("method") != "Runtime.evaluate":
                continue
            expression = str((message.get("params") or {}).get("expression") or "")
            self.evaluations.append(expression)
            if self.send_ping:
                conn.sendall(ws_encode(b"probe", opcode=OP_PING, mask_key=b""))
            value = _fake_eval(expression)
            reply = {
                "id": message.get("id"),
                "result": {"result": {"type": "object", "value": value}},
            }
            conn.sendall(ws_encode(json.dumps(reply).encode("utf-8"), mask_key=b""))
            return


def _payload_from_expression(expression: str) -> dict:
    close = expression.rfind(")")
    open_call = expression.rfind(")(", 0, close)
    if close < 0 or open_call < 0:
        return {}
    try:
        loaded = json.loads(expression[open_call + 2 : close])
    except json.JSONDecodeError:
        return {}
    return loaded if isinstance(loaded, dict) else {}


def _fake_eval(expression: str) -> dict:
    payload = _payload_from_expression(expression)
    translation = payload.get("translation") or {"x": 1.15, "y": 1.4, "z": -1.0}
    return {
        "ok": True,
        "old_xf": {
            "rotation": {"w": 1, "x": 0, "y": 0, "z": 0},
            "scale": {"x": 1, "y": 1, "z": 1},
            "translation": {"x": 0.0, "y": 1.4, "z": -1.0},
        },
        "new_xf": {
            "rotation": {"w": 1, "x": 0, "y": 0, "z": 0},
            "scale": {"x": 1, "y": 1, "z": 1},
            "translation": translation,
        },
        "restored_overlay_key": payload.get("restore_key"),
        "overlay_key": payload.get("overlay_key") or payload.get("target_key"),
    }


@pytest.fixture
def mock_cdp():
    server = MockCdpServer()
    server.start()
    try:
        yield server
    finally:
        server.stop()


def test_get_systemui_ws_url(mock_cdp: MockCdpServer) -> None:
    url = get_systemui_ws_url(port=mock_cdp.port)
    assert url == f"ws://127.0.0.1:{mock_cdp.port}/devtools/page/1"


def test_move_floating_window_roundtrip_and_nudge_order(mock_cdp: MockCdpServer) -> None:
    result = move_floating_window(
        "gamescope.gamescope-0.window.4242",
        translation={"x": 1.15, "y": 1.4, "z": -1.0},
        restore_overlay_key="gamescope.gamescope-0.window.2",
        port=mock_cdp.port,
    )
    assert result["ok"] is True
    assert result["old_xf"]["translation"]["y"] == 1.4
    assert result["new_xf"]["translation"]["x"] == 1.15
    assert result["restored_overlay_key"] == "gamescope.gamescope-0.window.2"
    assert mock_cdp.evaluations
    js = mock_cdp.evaluations[-1]
    just, switch, set_state = _nudge_call_sites(js)
    assert 0 <= just < switch < set_state
    assert "gamescope.gamescope-0.window.4242" in js
    assert "gamescope.gamescope-0.window.2" in js


def test_cdp_handles_ping_before_result() -> None:
    server = MockCdpServer(send_ping=True)
    server.start()
    try:
        with CDPClient(f"ws://127.0.0.1:{server.port}/devtools/page/1") as client:
            value = client.eval_js("1 + 1")
        assert isinstance(value, dict)
        assert value["ok"] is True
    finally:
        server.stop()


def test_switch_dashboard_overlay(mock_cdp: MockCdpServer) -> None:
    result = switch_dashboard_overlay("gamescope.gamescope-0.window.2", port=mock_cdp.port)
    assert result["ok"] is True
    assert mock_cdp.evaluations
    assert "switchToOverlayInternal" in mock_cdp.evaluations[-1]


def test_port_closed_returns_hint() -> None:
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("127.0.0.1", 0))
    closed_port = int(probe.getsockname()[1])
    probe.close()
    result = move_floating_window(
        "gamescope.gamescope-0.window.1",
        translation={"x": 0.0, "y": 1.4, "z": -1.0},
        port=closed_port,
    )
    assert result["ok"] is False
    assert "hint" in result
    assert str(closed_port) in result["hint"]
    assert "DebuggerEnabled" in result["hint"]


def test_port_from_env(monkeypatch, mock_cdp: MockCdpServer) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    assert resolve_vrwebhelper_port() == mock_cdp.port
    result = move_floating_window(
        "gamescope.gamescope-0.window.9",
        delta={"x": 0.1, "y": 0.0, "z": 0.0},
    )
    assert result["ok"] is True


def test_port_from_steamvr_settings(monkeypatch, tmp_path, mock_cdp: MockCdpServer) -> None:
    monkeypatch.delenv("STEAM_FRAME_VRWEBHELPER_PORT", raising=False)
    settings = tmp_path / "steamvr.vrsettings"
    settings.write_text(
        json.dumps({"VRWebHelper": {"DebuggerEnabled": True, "DebuggerPort": mock_cdp.port}}),
        encoding="utf-8",
    )
    monkeypatch.setenv("STEAM_FRAME_STEAMVR_SETTINGS", str(settings))
    assert resolve_vrwebhelper_port() == mock_cdp.port


def _identity_ref(key: str = "gamescope.gamescope-0.window.2", **overrides) -> dict:
    ref = {
        "key": key,
        "width_m": 0.5,
        "effective_width_m": 0.5,
        "transform_type": "DashboardTab",
        "in_dashboard": True,
        "position": {"x": 0.0, "y": 1.4, "z": -1.2},
        "orientation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "right": {"x": 1.0, "y": 0.0, "z": 0.0},
        "up": {"x": 0.0, "y": 1.0, "z": 0.0},
        "scale": 1.0,
    }
    ref.update(overrides)
    return ref


def test_relative_shift_docked_desktop_min_horizontal() -> None:
    trans = relative_window_translation(_identity_ref(), "right", gap_m=0.20)
    assert trans["x"] == pytest.approx(MIN_DOCKED_HORIZONTAL_SHIFT_M)
    assert trans["y"] == pytest.approx(1.4)
    assert trans["z"] == pytest.approx(-1.2)
    left = relative_window_translation(_identity_ref(), "left", gap_m=0.20)
    assert left["x"] == pytest.approx(-MIN_DOCKED_HORIZONTAL_SHIFT_M)


def test_relative_shift_floating_uses_width_plus_gap() -> None:
    ref = _identity_ref(transform_type="Absolute", in_dashboard=False, effective_width_m=0.5)
    trans = relative_window_translation(ref, "right", gap_m=0.20)
    assert trans["x"] == pytest.approx(0.70)
    flagged = _identity_ref(transform_type="Absolute", in_dashboard=True, effective_width_m=0.5)
    assert relative_window_translation(flagged, "right", gap_m=0.20)["x"] == pytest.approx(0.70)


def test_relative_shift_above_uses_aspect() -> None:
    trans = relative_window_translation(_identity_ref(transform_type="Absolute", in_dashboard=False), "above", gap_m=0.20)
    expected = 0.5 * (9.0 / 16.0) + 0.20
    assert trans["y"] == pytest.approx(1.4 + expected)
    assert trans["x"] == pytest.approx(0.0)


def test_overlay_snapshot_uses_matrix_scale_and_axes() -> None:
    overlay = {
        "key": "gamescope.gamescope-0.window.2",
        "visible": True,
        "width_m": 1.0,
        "transform_type": "DashboardTab",
        "pose": {
            "valid": True,
            "position": {"x": 0.2, "y": 1.5, "z": -1.1},
            "orientation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
            "matrix": [
                [2.0, 0.0, 0.0, 0.2],
                [0.0, 2.0, 0.0, 1.5],
                [0.0, 0.0, 2.0, -1.1],
            ],
        },
    }
    snap = overlay_snapshot(overlay)
    assert snap["effective_width_m"] == pytest.approx(2.0)
    assert snap["right"]["x"] == pytest.approx(1.0)
    assert snap["up"]["y"] == pytest.approx(1.0)
    assert snap["in_dashboard"] is True


def test_snapshot_prefers_visible_docked_gamescope() -> None:
    state = {
        "overlays": [
            {"key": "valve.steam.gamepadui.main", "visible": True, "width_m": 1.4},
            {
                "key": "gamescope.gamescope-0.window.7",
                "visible": True,
                "width_m": 0.8,
                "transform_type": "Absolute",
                "pose": {"position": {"x": 1.0, "y": 1.4, "z": -1.0}},
            },
            {
                "key": "gamescope.gamescope-0.window.2",
                "visible": True,
                "width_m": 0.5,
                "transform_type": "DashboardTab",
                "pose": {"position": {"x": 0.0, "y": 1.4, "z": -1.2}},
            },
        ]
    }
    snap = snapshot_visible_gamescope_overlay(state=state)
    assert snap is not None
    assert snap["key"] == "gamescope.gamescope-0.window.2"


def _launch_harness(monkeypatch, listed, keys, snapshot, placer=None):
    docked: list[tuple[str, str]] = []
    moves: list[dict] = []

    class FakeProc:
        pid = 5555

    def on_popen(*_args, **_kwargs):
        listed.append(
            {
                "window_id": 4242,
                "pid": 5555,
                "overlay_key": "gamescope.gamescope-0.window.4242",
            }
        )
        keys.append("gamescope.gamescope-0.window.4242")
        return FakeProc()

    def fake_dock(key, location="world"):
        docked.append((key, location))
        return {"ok": True, "docked": True, "dock_location": location}

    def default_placer(overlay_key, **kwargs):
        moves.append({"overlay_key": overlay_key, **kwargs})
        return {
            "ok": True,
            "old_xf": {"translation": {"x": 0.0, "y": 1.4, "z": -1.2}},
            "new_xf": {"translation": kwargs.get("translation")},
            "restored_overlay_key": kwargs.get("restore_overlay_key"),
        }

    monkeypatch.setattr(windows, "list_windows", lambda: list(listed))
    monkeypatch.setattr(windows, "_overlay_keys", lambda: list(keys))
    monkeypatch.setattr(windows.subprocess, "Popen", on_popen)
    monkeypatch.setattr(windows, "dock_overlay", fake_dock)
    monkeypatch.setattr(windows, "resolve_launch_command", lambda command, listing=None: list(command))
    monkeypatch.setattr(windows, "snapshot_visible_gamescope_overlay", snapshot)
    monkeypatch.setattr(windows, "apply_floating_placement", placer or default_placer)
    return docked, moves


def test_launch_relative_right_and_restore(monkeypatch) -> None:
    desktop = "gamescope.gamescope-0.window.2"
    listed = [{"window_id": 2, "pid": 1, "overlay_key": desktop}]
    keys = [desktop]
    ref = _identity_ref(desktop)

    def snapshot(overlay_key=None, state=None):
        if overlay_key and overlay_key != desktop:
            return None
        return dict(ref)

    _docked, moves = _launch_harness(monkeypatch, listed, keys, snapshot)
    result = windows.launch_floating_app(
        ["konsole"], timeout_s=1.0, poll_interval_s=0.01, position="right", gap_m=0.20
    )
    assert result.overlay_key == "gamescope.gamescope-0.window.4242"
    assert result.docked is True
    assert result.previous_overlay_key == desktop
    assert len(moves) == 1
    assert moves[0]["restore_overlay_key"] == desktop
    assert moves[0]["translation"]["x"] == pytest.approx(MIN_DOCKED_HORIZONTAL_SHIFT_M)
    assert moves[0]["rotation"]["w"] == 1.0


def test_launch_explicit_xyz(monkeypatch) -> None:
    desktop = "gamescope.gamescope-0.window.2"
    listed = [{"window_id": 2, "pid": 1, "overlay_key": desktop}]
    keys = [desktop]

    def snapshot(overlay_key=None, state=None):
        return _identity_ref(desktop)

    _docked, moves = _launch_harness(monkeypatch, listed, keys, snapshot)
    result = windows.launch_floating_app(
        ["konsole"],
        timeout_s=1.0,
        poll_interval_s=0.01,
        position="right",
        x=0.4,
        y=1.5,
        z=-0.9,
    )
    assert result.overlay_key == "gamescope.gamescope-0.window.4242"
    assert moves[0]["translation"] == {"x": 0.4, "y": 1.5, "z": -0.9}


def test_launch_cdp_unavailable_warns_and_still_docks(monkeypatch) -> None:
    desktop = "gamescope.gamescope-0.window.2"
    listed = [{"window_id": 2, "pid": 1, "overlay_key": desktop}]
    keys = [desktop]

    def snapshot(overlay_key=None, state=None):
        return _identity_ref(desktop)

    def placer(overlay_key, **kwargs):
        return cdp.debugger_unavailable_result(8089)

    _docked, _moves = _launch_harness(monkeypatch, listed, keys, snapshot, placer=placer)
    result = windows.launch_floating_app(
        ["konsole"], timeout_s=1.0, poll_interval_s=0.01, restore_previous_window=True
    )
    assert result.docked is True
    assert result.overlay_key == "gamescope.gamescope-0.window.4242"
    assert result.placement_warning
    assert "DebuggerEnabled" in result.placement_warning


def test_tools_move_floating_window_explicit(monkeypatch, mock_cdp: MockCdpServer) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    result = tools.move_floating_window(
        "gamescope.gamescope-0.window.4242",
        x=0.3,
        y=1.4,
        z=-1.1,
        restore_overlay_key="gamescope.gamescope-0.window.2",
    )
    assert result["ok"] is True
    assert result["old_xf"]
    assert result["new_xf"]


def test_tools_move_floating_window_relative(monkeypatch, mock_cdp: MockCdpServer) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    ref = _identity_ref()
    monkeypatch.setattr(tools, "snapshot_visible_gamescope_overlay", lambda **_k: ref)
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: {"overlays": []})
    result = tools.move_floating_window(
        "gamescope.gamescope-0.window.4242",
        position="right",
        gap_m=0.20,
    )
    assert result["ok"] is True
    js = mock_cdp.evaluations[-1]
    assert "1.15" in js or '"x": 1.15' in js.replace("1.150", "1.15")


def test_tools_move_floating_window_delta(monkeypatch, mock_cdp: MockCdpServer) -> None:
    monkeypatch.setenv("STEAM_FRAME_VRWEBHELPER_PORT", str(mock_cdp.port))
    result = tools.move_floating_window(
        "gamescope.gamescope-0.window.4242",
        dx=0.25,
        dy=0.0,
        dz=-0.1,
    )
    assert result["ok"] is True
    assert '"delta"' in mock_cdp.evaluations[-1] or "delta" in mock_cdp.evaluations[-1]


def test_tools_move_floating_window_requires_target() -> None:
    result = tools.move_floating_window("")
    assert result["ok"] is False
    missing = tools.move_floating_window("gamescope.gamescope-0.window.1")
    assert missing["ok"] is False
    assert "provide" in missing["error"]


def test_apply_floating_placement_retries_until_mounted(monkeypatch) -> None:
    calls: list[int] = []

    def fake_move(*_args, **_kwargs):
        calls.append(1)
        if len(calls) < 3:
            return {"ok": False, "error": "floating component not mounted"}
        return {"ok": True, "old_xf": {}, "new_xf": {}}

    monkeypatch.setattr(windows, "vrwebhelper_available", lambda port=None: True)
    monkeypatch.setattr(windows, "move_floating_window", fake_move)
    monkeypatch.setattr(windows.time, "sleep", lambda *_a, **_k: None)
    result = windows.apply_floating_placement(
        "gamescope.gamescope-0.window.4242",
        translation={"x": 0.4, "y": 1.4, "z": -1.0},
        timeout_s=2.0,
        poll_s=0.01,
    )
    assert result["ok"] is True
    assert len(calls) == 3


def test_tools_launch_passes_placement_fields(monkeypatch) -> None:
    result = windows.LaunchResult(
        pid=7,
        command=["konsole"],
        overlay_key="gamescope.gamescope-0.window.4242",
        window_id=4242,
        mapped=True,
        docked=True,
        previous_overlay_key="gamescope.gamescope-0.window.2",
        placement={"ok": False, "error": "unavailable"},
        placement_warning="vrwebhelper debugger is not listening on 127.0.0.1:8089. Enable VRWebHelper.DebuggerEnabled in steamvr.vrsettings.",
    )
    monkeypatch.setattr(tools, "launch_floating_app_impl", lambda *_a, **_k: result)
    monkeypatch.setattr(tools, "_avatar_glide", lambda *_a, **_k: None)
    monkeypatch.setattr(tools, "_daemon_call", lambda *_a, **_k: {"overlays": []})
    out = tools.launch_floating_app(["konsole"], move_cursor=False)
    assert out["ok"] is True
    assert out["previous_overlay_key"] == "gamescope.gamescope-0.window.2"
    assert "placement_warning" in out
    assert out["placement"]["ok"] is False
