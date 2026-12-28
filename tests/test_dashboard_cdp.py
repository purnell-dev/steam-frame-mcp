"""Loopback CDP client, placement math, launch restore, and move_floating_window."""

from __future__ import annotations

import asyncio
import json
import socket
import threading
from typing import Any

import pytest

from steam_frame_mcp import dashboard_cdp as cdp
from steam_frame_mcp import tools, windows
from steam_frame_mcp.dashboard_cdp import (
    DEFAULT_PORT,
    MIN_DOCKED_HORIZONTAL_SHIFT_M,
    OP_PING,
    OP_PONG,
    OP_TEXT,
    PARENT_HEAD,
    decode_ws_frame,
    encode_ws_frame,
    move_js_nudge_order,
    parent_js_scale_guard,
    ws_accept_key,
)
from steam_frame_mcp.parsers import OverlayInfo
from steam_frame_mcp.server import mcp

DESKTOP_KEY = "gamescope.gamescope-0.window.2"
SPAWNED_KEY = "gamescope.gamescope-0.window.4242"

DOCKED_DESKTOP = {
    "key": DESKTOP_KEY,
    "visible": True,
    "width_m": 0.5,
    "transform_type": "DashboardTab",
    "flags": 0x8000,
    "pose": {
        "valid": True,
        "position": {"x": 0.0, "y": 1.4, "z": -1.2},
        "orientation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "matrix": [
            [1.0, 0.0, 0.0, 0.0],
            [0.0, 1.0, 0.0, 1.4],
            [0.0, 0.0, 1.0, -1.2],
        ],
    },
}


def _identity_pose(x: float, y: float, z: float, *, scale: float = 1.0) -> dict[str, Any]:
    return {
        "valid": True,
        "position": {"x": x, "y": y, "z": z},
        "orientation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "matrix": [
            [scale, 0.0, 0.0, x],
            [0.0, scale, 0.0, y],
            [0.0, 0.0, scale, z],
        ],
    }


class MockCDPServer:
    """Loopback HTTP /json/list + RFC 6455 CDP WebSocket."""

    def __init__(self) -> None:
        self.port = 0
        self.evaluated: list[str] = []
        self.payloads: list[dict[str, Any]] = []
        self.pongs: list[bytes] = []
        self.ping_before_result = False
        self.missing_until = 0
        self.large_result_bytes = 0
        self.dashboard_visible = False
        self.dashboard_visibility_state = 0
        self.dashboard_diminished = False
        self.dashboard_api_missing = False
        self.relatch_count = 0
        self.relatch_missing = False
        self.existing_parent = ""
        self.existing_xf: dict[str, Any] = {
            "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
            "scale": {"x": 1.0, "y": 1.0, "z": 1.0},
            "translation": {"x": 0.0, "y": 0.06, "z": -0.06},
        }
        self.xf_missing = False
        self.missing_curvature_frame = False
        self.curve_default = True
        self.curve_override: bool | None = None
        self.curvature_actions: list[str] = []
        self.missing_resize_frame = False
        self.resize_missing_until = 0
        self.window_base_height_m = 1.5
        self.window_height_m = 1.5
        self.window_aspect = 16.0 / 9.0
        self.dashboard_scale = 1.0
        self.resize_calls: list[dict[str, Any]] = []
        self._sock: socket.socket | None = None
        self._thread: threading.Thread | None = None
        self._stop = threading.Event()

    def start(self) -> int:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("127.0.0.1", 0))
        sock.listen(8)
        sock.settimeout(0.25)
        self._sock = sock
        self.port = sock.getsockname()[1]
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()
        return self.port

    def stop(self) -> None:
        self._stop.set()
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
        if self._thread is not None:
            self._thread.join(timeout=2.0)

    def _run(self) -> None:
        assert self._sock is not None
        while not self._stop.is_set():
            try:
                conn, _addr = self._sock.accept()
            except TimeoutError:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _handle(self, conn: socket.socket) -> None:
        conn.settimeout(4.0)
        try:
            buf = bytearray()
            while b"\r\n\r\n" not in buf:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                buf.extend(chunk)
            header, _rest = bytes(buf).split(b"\r\n\r\n", 1)
            request = header.decode("iso-8859-1").split("\r\n")
            first = request[0]
            headers = {}
            for line in request[1:]:
                if ":" in line:
                    name, value = line.split(":", 1)
                    headers[name.strip().lower()] = value.strip()
            if first.startswith("GET /json"):
                pages = self._json_pages()
                body = json.dumps(pages).encode("utf-8")
                conn.sendall(
                    b"HTTP/1.1 200 OK\r\n"
                    b"Content-Type: application/json\r\n"
                    + f"Content-Length: {len(body)}\r\n".encode("ascii")
                    + b"Connection: close\r\n\r\n"
                    + body
                )
                return
            if headers.get("upgrade", "").lower() != "websocket":
                conn.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
                return
            key = headers.get("sec-websocket-key", "")
            accept = ws_accept_key(key)
            conn.sendall(
                b"HTTP/1.1 101 Switching Protocols\r\n"
                b"Upgrade: websocket\r\n"
                b"Connection: Upgrade\r\n"
                + f"Sec-WebSocket-Accept: {accept}\r\n\r\n".encode("ascii")
            )
            self._ws_loop(conn)
        except OSError:
            return
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def _json_pages(self) -> list[dict[str, Any]]:
        return [
            {
                "url": "http://127.0.0.1/other.html",
                "webSocketDebuggerUrl": f"ws://127.0.0.1:{self.port}/devtools/page/other",
            },
            {
                "description": "",
                "title": "vrwebui_dashboard",
                "url": f"http://127.0.0.1:{self.port}/dashboard/systemui.html",
                "webSocketDebuggerUrl": f"ws://127.0.0.1:{self.port}/devtools/page/systemui",
            },
        ]

    def _ws_loop(self, conn: socket.socket) -> None:
        while not self._stop.is_set():
            opcode, payload = decode_ws_frame(conn)
            if opcode == OP_PONG:
                self.pongs.append(payload)
                continue
            if opcode == OP_PING:
                conn.sendall(encode_ws_frame(payload, OP_PONG, mask=False))
                continue
            if opcode != OP_TEXT:
                continue
            message = json.loads(payload.decode("utf-8"))
            if message.get("method") != "Runtime.evaluate":
                continue
            expression = str((message.get("params") or {}).get("expression") or "")
            self.evaluated.append(expression)
            value = self._eval(expression)
            if self.large_result_bytes:
                value = dict(value)
                value["pad"] = "x" * self.large_result_bytes
            reply = {
                "id": message.get("id"),
                "result": {"result": {"type": "object", "value": value}},
            }
            raw = json.dumps(reply).encode("utf-8")
            if self.ping_before_result:
                conn.sendall(encode_ws_frame(b"cdp-ping", OP_PING, mask=False))
            conn.sendall(encode_ws_frame(raw, OP_TEXT, mask=False))

    def _eval(self, expression: str) -> dict[str, Any]:
        payload: dict[str, Any] = {}
        last_paren = expression.rfind("(")
        if last_paren >= 0 and expression.endswith(")"):
            try:
                payload = json.loads(expression[last_paren + 1 : -1])
            except json.JSONDecodeError:
                payload = {}
        self.payloads.append(payload)
        dashboard_js = (
            "isFullyVisible" in expression
            or "showOrHideDashboardOrFrameInternal(request)" in expression
            or "ForceRelatchDashboard()" in expression
        )
        if dashboard_js:
            return self._eval_dashboard(expression, payload)
        if "ToggleCurvature" in expression:
            return self._eval_curvature(payload)
        if "mainPanelHeightOverride" in expression and "_sfBaseHeight" in expression:
            return self._eval_resize(payload)
        if "switchToOverlayInternal(p.overlayKey" in expression:
            return {"ok": True, "overlay_key": payload.get("overlayKey")}
        if "dock_location" in expression and "setState" not in expression:
            xf: dict[str, Any] = {}
            if not self.xf_missing:
                xf = {
                    "rotation": dict(
                        self.existing_xf.get("rotation")
                        or {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}
                    ),
                    "scale": dict(
                        self.existing_xf.get("scale") or {"x": 1.0, "y": 1.0, "z": 1.0}
                    ),
                    "translation": dict(
                        self.existing_xf.get("translation")
                        or {"x": 0.0, "y": 0.06, "z": -0.06}
                    ),
                }
            return {
                "ok": True,
                "xf": xf,
                "sParentDevice": self.existing_parent,
                "dock_location": 4,
            }
        if self.missing_until > 0:
            self.missing_until -= 1
            return {"ok": False, "error": "floating component not found"}
        if "setState" in expression and "sParentDevice" in expression:
            return self._eval_parent(payload)
        old_xf = {
            "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
            "scale": {"x": 1.0, "y": 1.0, "z": 1.0},
            "translation": {"x": 0.0, "y": 0.06, "z": -0.06},
        }
        translation = dict(old_xf["translation"])
        if payload.get("delta"):
            delta = payload["delta"]
            translation["x"] += float(delta.get("x") or 0.0)
            translation["y"] += float(delta.get("y") or 0.0)
            translation["z"] += float(delta.get("z") or 0.0)
        if payload.get("translation"):
            translation = {
                "x": float(payload["translation"]["x"]),
                "y": float(payload["translation"]["y"]),
                "z": float(payload["translation"]["z"]),
            }
        new_xf = {
            "rotation": payload.get("rotation") or old_xf["rotation"],
            "scale": old_xf["scale"],
            "translation": translation,
        }
        return {
            "ok": True,
            "old_xf": old_xf,
            "new_xf": new_xf,
            "restored_overlay_key": payload.get("refKey"),
        }

    def _eval_parent(self, payload: dict[str, Any]) -> dict[str, Any]:
        old_xf: dict[str, Any] = {}
        if not self.xf_missing:
            old_xf = {
                "rotation": dict(
                    self.existing_xf.get("rotation") or {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}
                ),
                "translation": dict(
                    self.existing_xf.get("translation") or {"x": 0.0, "y": 0.06, "z": -0.06}
                ),
            }
            if self.existing_xf.get("scale"):
                old_xf["scale"] = dict(self.existing_xf["scale"])
        old_trans = old_xf.get("translation") if isinstance(old_xf.get("translation"), dict) else {}
        translation = {
            "x": float(old_trans.get("x", 0.0)),
            "y": float(old_trans.get("y", 0.0)),
            "z": float(old_trans.get("z", 0.0)),
        }
        if payload.get("delta"):
            delta = payload["delta"]
            translation["x"] += float(delta.get("x") or 0.0)
            translation["y"] += float(delta.get("y") or 0.0)
            translation["z"] += float(delta.get("z") or 0.0)
        if payload.get("translation"):
            translation = {
                "x": float(payload["translation"]["x"]),
                "y": float(payload["translation"]["y"]),
                "z": float(payload["translation"]["z"]),
            }
        scale = payload.get("scale") or old_xf.get("scale") or {"x": 1.0, "y": 1.0, "z": 1.0}
        rotation = payload.get("rotation") or old_xf.get("rotation") or {
            "w": 1.0,
            "x": 0.0,
            "y": 0.0,
            "z": 0.0,
        }
        new_xf = {"rotation": rotation, "scale": scale, "translation": translation}
        parent = payload.get("parentDevice")
        if parent is None:
            parent = ""
        old_parent = self.existing_parent
        self.existing_parent = parent
        self.existing_xf = new_xf
        self.xf_missing = False
        return {
            "ok": True,
            "sParentDevice": parent,
            "old_parent": old_parent,
            "old_xf": old_xf,
            "xfTransform": new_xf,
            "new_xf": new_xf,
        }

    def _should_curve(self) -> bool:
        if self.curve_override is not None:
            return bool(self.curve_override)
        return bool(self.curve_default)

    def _eval_resize(self, payload: dict[str, Any]) -> dict[str, Any]:
        if self.missing_resize_frame:
            return {"ok": False, "error": "window frame not found"}
        if self.resize_missing_until > 0:
            self.resize_missing_until -= 1
            return {"ok": False, "error": "window frame not found"}
        base_h = float(self.window_base_height_m)
        before_h = float(self.window_height_m)
        before_scale = before_h / base_h
        if payload.get("reset"):
            target_h = base_h
        elif payload.get("widthM") is not None:
            target_h = float(payload["widthM"]) / (self.window_aspect * self.dashboard_scale)
            target_h = max(base_h * 0.15, min(base_h * 3.0, target_h))
        else:
            target_h = base_h * float(payload.get("scale") or 1.0)
        self.window_height_m = target_h
        self.resize_calls.append(dict(payload))
        return {
            "ok": True,
            "overlay_key": payload.get("targetKey"),
            "frame_id": 9001,
            "base_height_m": base_h,
            "before_height_m": before_h,
            "after_height_m": target_h,
            "before_scale": before_scale,
            "scale": target_h / base_h,
            "reset": bool(payload.get("reset")),
        }

    def _eval_curvature(self, payload: dict[str, Any]) -> dict[str, Any]:
        if self.missing_curvature_frame:
            return {"ok": False, "error": "curvature frame not found"}
        before = self._should_curve()
        reset = bool(payload.get("reset"))
        curved = payload.get("curved")
        if reset:
            self.curvature_actions.append("ClearCurveOverride")
            self.curve_override = None
        elif curved is None:
            self.curvature_actions.append("ToggleCurvature")
            self.curve_override = not before
        elif before != bool(curved):
            self.curvature_actions.append("ToggleCurvature")
            self.curve_override = not before
        after = self._should_curve()
        return {
            "ok": True,
            "overlay_key": payload.get("targetKey"),
            "before": before,
            "after": after,
            "curved": after,
            "toggled": before != after,
        }

    def _eval_dashboard(self, expression: str, payload: dict[str, Any]) -> dict[str, Any]:
        invoking = "showOrHideDashboardOrFrameInternal(request)" in expression
        relatching = "ForceRelatchDashboard()" in expression
        if self.dashboard_api_missing:
            if invoking:
                return {
                    "ok": False,
                    "error": "window.Dashboard.showOrHideDashboardOrFrameInternal is unavailable",
                }
            if relatching:
                return {"ok": False, "error": "DashboardStore.ForceRelatchDashboard is unavailable"}
            return {
                "ok": True,
                "visible": None,
                "visibility_state": None,
                "diminished": None,
                "has_store": False,
                "has_dashboard": False,
            }
        if invoking:
            action = payload.get("dashboard_visibility_action")
            if action == 2:
                self.dashboard_visible = True
                self.dashboard_visibility_state = 2
            elif action == 3:
                self.dashboard_visible = False
                self.dashboard_visibility_state = 0
            elif action == 4:
                self.dashboard_visible = not self.dashboard_visible
                self.dashboard_visibility_state = 2 if self.dashboard_visible else 0
            return {"ok": True, "requested": dict(payload)}
        if relatching:
            if self.relatch_missing:
                return {"ok": False, "error": "DashboardStore.ForceRelatchDashboard is unavailable"}
            self.relatch_count += 1
            return {"ok": True}
        return {
            "ok": True,
            "visible": self.dashboard_visible,
            "visibility_state": self.dashboard_visibility_state,
            "diminished": self.dashboard_diminished,
            "has_store": True,
            "has_dashboard": True,
        }


@pytest.fixture
def mock_cdp():
    server = MockCDPServer()
    server.start()
    try:
        yield server
    finally:
        server.stop()


def test_ws_frame_lengths_and_client_masking() -> None:
    for size in (10, 200, 70000):
        payload = bytes((i % 251) for i in range(size))
        left, right = socket.socketpair()
        try:
            left.sendall(encode_ws_frame(payload, OP_TEXT, mask=True))
            opcode, got = decode_ws_frame(right)
            assert opcode == OP_TEXT
            assert got == payload
            encoded = encode_ws_frame(payload, OP_TEXT, mask=True)
            assert encoded[1] & 0x80  # client mask bit
            if size < 126:
                assert (encoded[1] & 0x7F) == size
            elif size < 65536:
                assert (encoded[1] & 0x7F) == 126
            else:
                assert (encoded[1] & 0x7F) == 127
        finally:
            left.close()
            right.close()


def test_ws_accept_key_rfc6455_example() -> None:
    # RFC 6455 section 1.3 / 4.2.2 example key.
    assert ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="


def test_port_from_env_then_vrsettings(tmp_path, monkeypatch) -> None:
    monkeypatch.delenv(cdp.ENV_PORT, raising=False)
    monkeypatch.setenv("XDG_CONFIG_HOME", str(tmp_path))
    settings = tmp_path / "openvr" / "config" / "steamvr.vrsettings"
    settings.parent.mkdir(parents=True)
    settings.write_text(json.dumps({"VRWebHelper": {"DebuggerPort": 18089}}), encoding="utf-8")
    assert cdp.resolve_vrwebhelper_port() == 18089
    monkeypatch.setenv(cdp.ENV_PORT, "19089")
    assert cdp.resolve_vrwebhelper_port() == 19089
    assert cdp.resolve_vrwebhelper_port(8089) == 8089
    monkeypatch.delenv(cdp.ENV_PORT, raising=False)
    monkeypatch.delenv("XDG_CONFIG_HOME", raising=False)
    monkeypatch.setattr(cdp, "_debugger_port_from_vrsettings", lambda path=None: None)
    assert cdp.resolve_vrwebhelper_port() == DEFAULT_PORT


def test_relative_shift_uses_docked_minimum_clearance() -> None:
    right = cdp.compute_relative_translation(DOCKED_DESKTOP, "right", gap_m=0.20)
    left = cdp.compute_relative_translation(DOCKED_DESKTOP, "left", gap_m=0.20)
    above = cdp.compute_relative_translation(DOCKED_DESKTOP, "above", gap_m=0.20)
    below = cdp.compute_relative_translation(DOCKED_DESKTOP, "below", gap_m=0.20)
    assert right["x"] == pytest.approx(MIN_DOCKED_HORIZONTAL_SHIFT_M)
    assert left["x"] == pytest.approx(-MIN_DOCKED_HORIZONTAL_SHIFT_M)
    assert right["y"] == pytest.approx(1.4)
    assert right["z"] == pytest.approx(-1.2)
    assert above["y"] > 1.4
    assert below["y"] < 1.4
    assert above["x"] == pytest.approx(0.0)


def test_relative_shift_absolute_overlay_uses_width_plus_gap() -> None:
    overlay = {
        "key": SPAWNED_KEY,
        "width_m": 0.5,
        "transform_type": "Absolute",
        "pose": _identity_pose(0.0, 1.4, -1.0),
    }
    right = cdp.compute_relative_translation(overlay, "right", gap_m=0.20)
    assert right["x"] == pytest.approx(0.70)


def test_relative_shift_applies_pose_matrix_scale() -> None:
    overlay = {
        "key": DESKTOP_KEY,
        "width_m": 0.5,
        "transform_type": "DashboardTab",
        "pose": _identity_pose(0.0, 1.4, -1.2, scale=3.0),
    }
    # effective width 1.5 + gap 0.2 = 1.7, above the 1.15 docked floor
    right = cdp.compute_relative_translation(overlay, "right", gap_m=0.20)
    assert right["x"] == pytest.approx(1.7)


def test_pick_visible_prefers_focused_docked_gamescope() -> None:
    state = {
        "overlays": [
            {
                "key": "valve.steam.gamepadui.main",
                "visible": True,
                "width_m": 1.4,
                "transform_type": "DashboardTab",
            },
            DOCKED_DESKTOP,
            {
                "key": SPAWNED_KEY,
                "visible": True,
                "width_m": 1.0,
                "transform_type": "Absolute",
                "pose": _identity_pose(1.0, 1.4, -1.0),
            },
        ]
    }
    windows = [
        {"window_id": 2, "overlay_key": DESKTOP_KEY, "focused": True},
        {"window_id": 4242, "overlay_key": SPAWNED_KEY, "focused": False},
    ]
    picked = cdp.pick_visible_gamescope_overlay(state, windows)
    assert picked is not None
    assert picked["key"] == DESKTOP_KEY


def test_nudge_race_order_in_move_js_template() -> None:
    expression = cdp._build_move_expression(
        SPAWNED_KEY,
        translation={"x": 1.15, "y": 1.4, "z": -1.2},
        restore_overlay_key=DESKTOP_KEY,
    )
    order = move_js_nudge_order(expression)
    assert order["set_just_floated"] > 0
    assert order["switch_overlay"] > 0
    assert order["set_state"] > 0
    assert order["set_just_floated"] < order["set_state"]
    assert order["switch_overlay"] < order["set_state"]
    assert "m_NudgeReactionHandle" not in expression


def test_parent_js_always_includes_scale_and_clears_stuck_drag() -> None:
    expression = cdp._build_parent_expression(
        SPAWNED_KEY,
        PARENT_HEAD,
        translation={"x": 0.0, "y": -0.15, "z": -1.2},
        rotation={"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
    )
    guard = parent_js_scale_guard(expression)
    assert guard["scale_in_xf"] > 0
    assert guard["set_being_dragged"] > 0
    assert guard["set_just_floated"] > 0
    assert guard["set_state"] > 0
    assert guard["set_being_dragged"] < guard["set_state"]
    assert '"parentDevice":"/user/head"' in expression
    payload = {
        "targetKey": SPAWNED_KEY,
        "parentDevice": PARENT_HEAD,
        "translation": {"x": 0.0, "y": -0.15, "z": -1.2},
        "delta": None,
        "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "scale": None,
    }
    assert json.dumps(payload, separators=(",", ":")) in expression


def test_set_floating_parent_hmd_one_call(mock_cdp) -> None:
    attached = cdp.set_floating_parent(
        SPAWNED_KEY,
        PARENT_HEAD,
        translation={"x": 0.0, "y": -0.15, "z": -1.2},
        rotation={"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        port=mock_cdp.port,
    )
    assert attached["ok"] is True
    assert attached["sParentDevice"] == PARENT_HEAD
    xf = attached["xfTransform"]
    assert xf["translation"] == {"x": 0.0, "y": -0.15, "z": -1.2}
    assert xf["rotation"] == {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}
    assert xf["scale"] == {"x": 1.0, "y": 1.0, "z": 1.0}
    parent_evals = [e for e in mock_cdp.evaluated if "sParentDevice" in e and "setState" in e]
    assert len(parent_evals) == 1
    assert mock_cdp.payloads[-1]["parentDevice"] == PARENT_HEAD


def test_set_floating_parent_preserves_and_defaults_scale(mock_cdp) -> None:
    mock_cdp.existing_xf["scale"] = {"x": 1.5, "y": 1.5, "z": 1.5}
    preserved = cdp.set_floating_parent(
        SPAWNED_KEY,
        PARENT_HEAD,
        translation={"x": 0.0, "y": -0.15, "z": -1.2},
        port=mock_cdp.port,
    )
    assert preserved["xfTransform"]["scale"] == {"x": 1.5, "y": 1.5, "z": 1.5}

    mock_cdp.existing_xf = {
        "rotation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
        "translation": {"x": 0.1, "y": 1.0, "z": -0.8},
    }
    defaulted = cdp.set_floating_parent(SPAWNED_KEY, "", port=mock_cdp.port)
    assert defaulted["ok"] is True
    assert defaulted["sParentDevice"] == ""
    assert defaulted["xfTransform"]["scale"] == {"x": 1.0, "y": 1.0, "z": 1.0}
    assert defaulted["xfTransform"]["translation"]["z"] == pytest.approx(-0.8)


def test_get_systemui_ws_url_and_move(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    ws = cdp.get_systemui_ws_url()
    assert ws is not None
    assert "systemui" in ws
    moved = cdp.move_floating_window(
        SPAWNED_KEY,
        translation={"x": 1.15, "y": 1.4, "z": -1.2},
        restore_overlay_key=DESKTOP_KEY,
        port=mock_cdp.port,
    )
    assert moved["ok"] is True
    assert moved["old_xf"]["translation"]["y"] == pytest.approx(0.06)
    assert moved["new_xf"]["translation"]["x"] == pytest.approx(1.15)
    assert moved["restored_overlay_key"] == DESKTOP_KEY
    assert mock_cdp.evaluated
    order = move_js_nudge_order(mock_cdp.evaluated[-1])
    assert order["set_just_floated"] < order["set_state"]
    assert order["switch_overlay"] < order["set_state"]
    payload = mock_cdp.payloads[-1]
    assert payload["targetKey"] == SPAWNED_KEY
    assert payload["refKey"] == DESKTOP_KEY


def test_persistent_cdp_reuses_websocket(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    session = cdp.PersistentCDPSession(port=mock_cdp.port)
    try:
        first = session.move_floating_window(
            SPAWNED_KEY, translation={"x": 0.1, "y": 1.4, "z": -1.2}
        )
        second = session.inspect_floating_window(SPAWNED_KEY)
        third = session.move_floating_window(
            SPAWNED_KEY, translation={"x": 0.2, "y": 1.4, "z": -1.1}
        )
    finally:
        session.close()
    assert first["ok"] is True
    assert second["ok"] is True
    assert "xf" in second
    assert third["ok"] is True
    assert session.connects == 1
    assert len(mock_cdp.evaluated) == 3


def test_cdp_ping_pong_before_eval_result(mock_cdp) -> None:
    mock_cdp.ping_before_result = True
    moved = cdp.move_floating_window(
        SPAWNED_KEY,
        translation={"x": 0.2, "y": 1.3, "z": -0.8},
        port=mock_cdp.port,
    )
    assert moved["ok"] is True
    assert moved["new_xf"]["translation"]["z"] == pytest.approx(-0.8)


def test_cdp_large_server_frame(mock_cdp) -> None:
    mock_cdp.large_result_bytes = 70000
    moved = cdp.move_floating_window(
        SPAWNED_KEY,
        delta={"x": 0.1, "y": 0.0, "z": 0.0},
        port=mock_cdp.port,
    )
    assert moved["ok"] is True
    assert moved["new_xf"]["translation"]["x"] == pytest.approx(0.1)
    assert len(moved.get("pad") or "") == 70000


def test_switch_dashboard_overlay(mock_cdp) -> None:
    result = cdp.switch_dashboard_overlay(DESKTOP_KEY, port=mock_cdp.port)
    assert result["ok"] is True
    assert result["overlay_key"] == DESKTOP_KEY


def test_place_floated_window_retries_until_component_mounts(mock_cdp) -> None:
    mock_cdp.missing_until = 2
    placed = cdp.place_floated_window(
        SPAWNED_KEY,
        translation={"x": 1.0, "y": 1.4, "z": -1.0},
        restore_overlay_key=DESKTOP_KEY,
        port=mock_cdp.port,
        retry_s=2.0,
        poll_s=0.01,
    )
    assert placed["ok"] is True
    assert len(mock_cdp.evaluated) >= 3


def test_closed_port_returns_hint_without_raising() -> None:
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("127.0.0.1", 0))
    closed = probe.getsockname()[1]
    probe.close()
    result = cdp.move_floating_window(SPAWNED_KEY, translation={"x": 0, "y": 1, "z": -1}, port=closed)
    assert result["ok"] is False
    assert "hint" in result
    assert "DebuggerEnabled" in result["hint"]
    assert str(closed) in result["hint"]


def _stub_launch(monkeypatch, listed, keys) -> list[tuple[str, str]]:
    docked: list[tuple[str, str]] = []

    class FakeProc:
        pid = 5555

    def fake_popen(*_args, **_kwargs):
        listed.append({"window_id": 4242, "pid": 5555, "overlay_key": SPAWNED_KEY, "focused": False})
        keys.append(SPAWNED_KEY)
        return FakeProc()

    monkeypatch.setattr(windows, "list_windows", lambda *_a, **_k: list(listed))
    monkeypatch.setattr(windows, "live_overlays", lambda *_a, **_k: [OverlayInfo(key=key) for key in keys])
    monkeypatch.setattr(windows.subprocess, "Popen", fake_popen)
    monkeypatch.setattr(
        windows,
        "dock_overlay",
        lambda key, location="world": docked.append((key, location))
        or {"ok": True, "docked": True, "dock_location": location},
    )
    monkeypatch.setattr(windows, "resolve_launch_command", lambda command, listing=None: list(command))
    monkeypatch.setattr(
        windows,
        "_spatial_state",
        lambda: {"overlays": [dict(DOCKED_DESKTOP)]},
    )
    return docked


def test_launch_relative_right_and_restore(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    listed = [{"window_id": 2, "pid": 1, "overlay_key": DESKTOP_KEY, "focused": True}]
    keys = [DESKTOP_KEY]
    docked = _stub_launch(monkeypatch, listed, keys)
    result = windows.launch_floating_app(
        ["konsole"],
        timeout_s=1.0,
        poll_interval_s=0.01,
        position="right",
        gap_m=0.20,
        restore_previous_window=True,
    )
    assert result.overlay_key == SPAWNED_KEY
    assert result.docked is True
    assert result.previous_overlay_key == DESKTOP_KEY
    assert result.placement_warning is None
    assert result.placement is not None
    assert result.placement["ok"] is True
    assert docked == [(SPAWNED_KEY, "world")]
    xf = result.placement["new_xf"]["translation"]
    assert xf["x"] == pytest.approx(MIN_DOCKED_HORIZONTAL_SHIFT_M)
    assert result.placement["restored_overlay_key"] == DESKTOP_KEY
    payload = mock_cdp.payloads[-1]
    assert payload["refKey"] == DESKTOP_KEY
    assert payload["translation"]["x"] == pytest.approx(MIN_DOCKED_HORIZONTAL_SHIFT_M)


def test_launch_explicit_xyz_overrides_position(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    listed = [{"window_id": 2, "pid": 1, "overlay_key": DESKTOP_KEY, "focused": True}]
    keys = [DESKTOP_KEY]
    _stub_launch(monkeypatch, listed, keys)
    result = windows.launch_floating_app(
        ["konsole"],
        timeout_s=1.0,
        poll_interval_s=0.01,
        position="right",
        x=0.4,
        y=1.1,
        z=-0.9,
    )
    assert result.placement is not None
    trans = result.placement["new_xf"]["translation"]
    assert trans == {"x": 0.4, "y": 1.1, "z": -0.9}


def test_launch_without_cdp_still_succeeds(monkeypatch) -> None:
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("127.0.0.1", 0))
    closed = probe.getsockname()[1]
    probe.close()
    monkeypatch.setenv(cdp.ENV_PORT, str(closed))
    listed = [{"window_id": 2, "pid": 1, "overlay_key": DESKTOP_KEY, "focused": True}]
    keys = [DESKTOP_KEY]
    _stub_launch(monkeypatch, listed, keys)
    result = windows.launch_floating_app(
        ["konsole"], timeout_s=1.0, poll_interval_s=0.01, position="right"
    )
    assert result.docked is True
    assert result.overlay_key == SPAWNED_KEY
    assert result.placement_warning
    assert "DebuggerEnabled" in result.placement_warning


def test_launch_skips_restore_when_disabled(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    listed = [{"window_id": 2, "pid": 1, "overlay_key": DESKTOP_KEY, "focused": True}]
    keys = [DESKTOP_KEY]
    _stub_launch(monkeypatch, listed, keys)
    result = windows.launch_floating_app(
        ["konsole"],
        timeout_s=1.0,
        poll_interval_s=0.01,
        position="left",
        restore_previous_window=False,
    )
    assert result.previous_overlay_key == DESKTOP_KEY
    assert mock_cdp.payloads[-1]["refKey"] is None
    assert result.placement is not None
    assert result.placement["new_xf"]["translation"]["x"] == pytest.approx(
        -MIN_DOCKED_HORIZONTAL_SHIFT_M
    )


def test_tools_move_floating_window_relative(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    monkeypatch.setattr(
        tools,
        "_daemon_call",
        lambda method, params=None, timeout_s=None: {"overlays": [dict(DOCKED_DESKTOP)]},
    )
    monkeypatch.setattr(
        tools,
        "_listed_windows",
        lambda: [{"window_id": 2, "overlay_key": DESKTOP_KEY, "focused": True}],
    )
    moved = tools.move_floating_window(
        SPAWNED_KEY,
        position="right",
        relative_to=DESKTOP_KEY,
        restore_overlay_key=DESKTOP_KEY,
    )
    assert moved["ok"] is True
    assert moved["overlay_key"] == SPAWNED_KEY
    assert moved["position"] == "right"
    assert moved["new_xf"]["translation"]["x"] == pytest.approx(MIN_DOCKED_HORIZONTAL_SHIFT_M)
    assert moved["old_xf"]["translation"]["z"] == pytest.approx(-0.06)


def test_tools_move_floating_window_delta_and_xyz(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    monkeypatch.setattr(tools, "_daemon_call", lambda *a, **k: {"overlays": []})
    monkeypatch.setattr(tools, "_listed_windows", lambda: [])
    delta = tools.move_floating_window(SPAWNED_KEY, dx=0.25, dy=0.0, dz=-0.1)
    assert delta["ok"] is True
    assert delta["new_xf"]["translation"]["x"] == pytest.approx(0.25)
    assert delta["new_xf"]["translation"]["z"] == pytest.approx(-0.16)
    xyz = tools.move_floating_window(SPAWNED_KEY, x=0.3, y=1.2, z=-0.7, position="right")
    assert xyz["new_xf"]["translation"] == {"x": 0.3, "y": 1.2, "z": -0.7}


def test_move_floating_window_tool_is_registered() -> None:
    listed = asyncio.run(mcp.list_tools())
    names = {tool.name for tool in listed}
    assert "move_floating_window" in names
    assert "launch_floating_app" in names


def test_tools_launch_hmd_follow_docks_world(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    listed = [{"window_id": 2, "pid": 1, "overlay_key": DESKTOP_KEY, "focused": True}]
    keys = [DESKTOP_KEY]
    docked = _stub_launch(monkeypatch, listed, keys)
    monkeypatch.setattr(tools, "_avatar_glide", lambda *a, **k: None)
    out = tools.launch_floating_app(
        ["konsole"],
        timeout_s=1.0,
        follow="hmd",
        move_cursor=False,
        offset_x=0.0,
        offset_y=-0.15,
        offset_z=-1.2,
    )
    assert out["ok"] is True
    assert out["follow"] == "hmd"
    assert out["follow_offset"]["z"] == pytest.approx(-1.2)
    assert out["sParentDevice"] == PARENT_HEAD
    xf = out["xfTransform"]
    assert xf["translation"] == {"x": 0.0, "y": -0.15, "z": -1.2}
    assert xf["rotation"] == {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}
    assert xf["scale"] == {"x": 1.0, "y": 1.0, "z": 1.0}
    assert docked == [(SPAWNED_KEY, "world")]
    parent_payloads = [p for p in mock_cdp.payloads if p.get("parentDevice") == PARENT_HEAD]
    assert parent_payloads
    assert parent_payloads[-1]["translation"]["z"] == pytest.approx(-1.2)


def test_tools_launch_forwards_placement(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    listed = [{"window_id": 2, "pid": 1, "overlay_key": DESKTOP_KEY, "focused": True}]
    keys = [DESKTOP_KEY]
    _stub_launch(monkeypatch, listed, keys)
    monkeypatch.setattr(tools, "_avatar_glide", lambda *a, **k: None)
    out = tools.launch_floating_app(
        ["konsole"],
        timeout_s=1.0,
        position="above",
        move_cursor=False,
    )
    assert out["ok"] is True
    assert out["previous_overlay_key"] == DESKTOP_KEY
    assert out["placement"]["ok"] is True
    assert "placement_warning" not in out
    assert out["placement"]["new_xf"]["translation"]["y"] > 1.4


def _dashboard_requests(server: MockCDPServer) -> list[dict[str, Any]]:
    return [p for p in server.payloads if "dashboard_visibility_action" in p]


def test_get_dashboard_visibility(mock_cdp) -> None:
    mock_cdp.dashboard_visible = True
    mock_cdp.dashboard_visibility_state = 2
    mock_cdp.dashboard_diminished = False
    result = cdp.get_dashboard_visibility(port=mock_cdp.port)
    assert result["ok"] is True
    assert result["visible"] is True
    assert result["visibility_state"] == 2
    assert result["diminished"] is False
    assert result["has_store"] is True
    assert result["has_dashboard"] is True
    expr = mock_cdp.evaluated[-1]
    assert "isFullyVisible" in expr
    assert "showOrHideDashboardOrFrameInternal(request)" not in expr


def test_show_or_hide_dashboard_payload_shape(mock_cdp) -> None:
    shown = cdp.show_or_hide_dashboard(
        cdp.DASHBOARD_VISIBILITY_SHOW,
        relatch_condition=cdp.DASHBOARD_RELATCH_ALWAYS,
        port=mock_cdp.port,
    )
    assert shown["ok"] is True
    requested = shown["requested"]
    assert requested["dashboard_visibility_action"] == 2
    assert requested["reason"] == "steam-frame-mcp"
    assert requested["relatch_dashboard"] == {"condition": 1, "deadzone": 8}
    payload = _dashboard_requests(mock_cdp)[-1]
    assert payload == requested
    assert "showOrHideDashboardOrFrameInternal" in mock_cdp.evaluated[-1]

    hidden = cdp.show_or_hide_dashboard(cdp.DASHBOARD_VISIBILITY_HIDE, port=mock_cdp.port)
    assert hidden["ok"] is True
    assert hidden["requested"]["dashboard_visibility_action"] == 3
    assert "relatch_dashboard" not in hidden["requested"]

    toggled = cdp.show_or_hide_dashboard(cdp.DASHBOARD_VISIBILITY_TOGGLE, port=mock_cdp.port)
    assert toggled["requested"]["dashboard_visibility_action"] == 4


def test_force_relatch_dashboard(mock_cdp) -> None:
    result = cdp.force_relatch_dashboard(port=mock_cdp.port)
    assert result["ok"] is True
    assert mock_cdp.relatch_count == 1
    assert "ForceRelatchDashboard" in mock_cdp.evaluated[-1]


def test_control_dashboard_status_and_open_relatch(mock_cdp) -> None:
    status = cdp.control_dashboard("status", port=mock_cdp.port)
    assert status["ok"] is True
    assert status["action"] == "status"
    assert status["visible_before"] is False
    assert status["visible_after"] is False
    assert status["visibility_state"] == 0
    assert status["diminished"] is False
    assert _dashboard_requests(mock_cdp) == []

    opened = cdp.control_dashboard("open", port=mock_cdp.port)
    assert opened["ok"] is True
    assert opened["action"] == "open"
    assert opened["visible_before"] is False
    assert opened["visible_after"] is True
    assert opened["relatch"] is True
    assert opened["requested"]["dashboard_visibility_action"] == 2
    assert opened["requested"]["relatch_dashboard"]["condition"] == 1
    assert opened["requested"]["reason"] == "steam-frame-mcp"


def test_control_dashboard_open_without_force_relatch(mock_cdp) -> None:
    opened = cdp.control_dashboard("open", recenter=False, port=mock_cdp.port)
    assert opened["ok"] is True
    assert opened["relatch"] is False
    assert opened["requested"]["relatch_dashboard"]["condition"] == 0
    assert opened["requested"]["relatch_dashboard"]["deadzone"] == 8
    assert opened["visible_after"] is True


def test_control_dashboard_close_toggle_recenter(mock_cdp) -> None:
    closed = cdp.control_dashboard("close", port=mock_cdp.port)
    assert closed["ok"] is True
    assert closed["action"] == "close"
    assert closed["visible_after"] is False
    assert closed["requested"]["dashboard_visibility_action"] == 3

    toggled = cdp.control_dashboard("toggle", port=mock_cdp.port)
    assert toggled["ok"] is True
    assert toggled["visible_before"] is False
    assert toggled["visible_after"] is True
    assert toggled["requested"]["dashboard_visibility_action"] == 4
    assert "relatch_dashboard" not in toggled["requested"]

    toggled_off = cdp.control_dashboard("toggle", port=mock_cdp.port)
    assert toggled_off["visible_before"] is True
    assert toggled_off["visible_after"] is False

    mock_cdp.dashboard_visible = True
    mock_cdp.dashboard_visibility_state = 2
    recentered = cdp.control_dashboard("recenter", port=mock_cdp.port)
    assert recentered["ok"] is True
    assert recentered["visible_before"] is True
    assert recentered["visible_after"] is True
    assert recentered["force_relatch"] is True
    assert recentered["relatch"] is True
    assert mock_cdp.relatch_count == 1
    assert any("ForceRelatchDashboard" in expr for expr in mock_cdp.evaluated)
    assert _dashboard_requests(mock_cdp)[-1]["dashboard_visibility_action"] == 4


def test_control_dashboard_recenter_opens_when_hidden(mock_cdp) -> None:
    mock_cdp.dashboard_visible = False
    recentered = cdp.control_dashboard("recenter", port=mock_cdp.port)
    assert recentered["ok"] is True
    assert recentered["visible_before"] is False
    assert recentered["visible_after"] is True
    assert recentered.get("force_relatch") is None
    assert recentered["requested"]["dashboard_visibility_action"] == 2
    assert recentered["requested"]["relatch_dashboard"]["condition"] == 1
    assert mock_cdp.relatch_count == 0


def test_control_dashboard_recenter_falls_back_when_relatch_missing(mock_cdp) -> None:
    mock_cdp.dashboard_visible = True
    mock_cdp.relatch_missing = True
    recentered = cdp.control_dashboard("recenter", port=mock_cdp.port)
    assert recentered["ok"] is True
    assert recentered["visible_after"] is True
    assert recentered.get("force_relatch") is None
    assert recentered["requested"]["dashboard_visibility_action"] == 2
    assert recentered["requested"]["relatch_dashboard"]["condition"] == 1
    assert any("ForceRelatchDashboard failed" in n or "unavailable" in n for n in recentered["notes"])


def test_control_dashboard_invalid_action() -> None:
    result = cdp.control_dashboard("nudge")
    assert result["ok"] is False
    assert result["action"] == "nudge"
    assert "open" in result["error"]
    assert result["visible_before"] is None


def test_control_dashboard_missing_api(mock_cdp) -> None:
    mock_cdp.dashboard_api_missing = True
    status = cdp.control_dashboard("status", port=mock_cdp.port)
    assert status["ok"] is True
    assert status["visible_before"] is None
    assert any("unavailable" in n for n in status["notes"])

    opened = cdp.control_dashboard("open", port=mock_cdp.port)
    assert opened["ok"] is False
    assert "showOrHideDashboardOrFrameInternal" in opened["error"]
    assert opened["visible_after"] is None


def test_control_dashboard_closed_port_returns_hint() -> None:
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("127.0.0.1", 0))
    closed = probe.getsockname()[1]
    probe.close()
    result = cdp.control_dashboard("open", port=closed)
    assert result["ok"] is False
    assert result["action"] == "open"
    assert "hint" in result
    assert "DebuggerEnabled" in result["hint"]
    assert str(closed) in result["hint"]


def test_tools_control_dashboard_open_and_status(mock_cdp, monkeypatch) -> None:
    monkeypatch.setenv(cdp.ENV_PORT, str(mock_cdp.port))
    status = tools.control_dashboard("status")
    assert status["ok"] is True
    assert status["visible_after"] is False
    opened = tools.control_dashboard("open")
    assert opened["ok"] is True
    assert opened["visible_after"] is True
    assert opened["requested"]["relatch_dashboard"]["condition"] == 1
    again = tools.control_dashboard("open")
    assert again["visible_before"] is True
    assert again["visible_after"] is True


def test_control_dashboard_tool_is_registered() -> None:
    listed = asyncio.run(mcp.list_tools())
    names = {tool.name for tool in listed}
    assert "control_dashboard" in names
    tool = next(item for item in listed if item.name == "control_dashboard")
    schema = getattr(tool, "inputSchema", None) or getattr(tool, "parameters", None) or {}
    if hasattr(schema, "model_dump"):
        schema = schema.model_dump()
    elif not isinstance(schema, dict):
        schema = {}
    props = schema.get("properties") or {}
    assert "action" in props
    assert "recenter" in props
