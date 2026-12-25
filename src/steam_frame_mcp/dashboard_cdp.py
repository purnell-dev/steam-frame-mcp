"""Loopback Chrome DevTools client for SteamVR vrwebhelper dashboard placement.

Talks to 127.0.0.1 only. The RFC 6455 WebSocket client is stdlib-only
(socket, urllib.request, hashlib, base64, struct).
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import socket
import struct
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any
from urllib.parse import urlparse

DEFAULT_PORT = 8089
ENV_PORT = "STEAM_FRAME_VRWEBHELPER_PORT"
ENV_SETTINGS = "STEAM_FRAME_STEAMVR_SETTINGS"
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
LOOPBACK_HOSTS = {"127.0.0.1", "localhost"}

OP_TEXT = 0x1
OP_BINARY = 0x2
OP_CLOSE = 0x8
OP_PING = 0x9
OP_PONG = 0xA

# Hardware-verified: SetJustFloatedFromDashboard + switchToOverlayInternal MUST
# run before setState({ xfTransform }). Otherwise MobX m_NudgeReactionHandle
# overwrites the pose with SteamVR's (0, +0.06, -0.06) float nudge.
_MOVE_JS = r"""
function(p) {
  const targetKey = p.target_key;
  const restoreKey = p.restore_key || null;
  const root = document.getElementById("root");
  if (!root) return {ok: false, error: "no root"};
  let fiber = null;
  for (const k of Object.keys(root)) {
    if (k.startsWith("__reactContainer$") || k.startsWith("__reactFiber$")) {
      fiber = root[k];
      break;
    }
  }
  if (!fiber) return {ok: false, error: "no fiber"};
  let targetComp = null;
  let dashInst = null;
  const seen = new Set();
  function walk(n) {
    if (!n || seen.has(n)) return;
    seen.add(n);
    const sn = n.stateNode;
    if (sn && typeof sn === "object") {
      if (!targetComp && sn.state && ("xfTransform" in sn.state) && sn.props && sn.props.frame &&
          (sn.props.frame.associatedSummonOverlayKeys || []).includes(targetKey)) {
        targetComp = sn;
      }
      if (!dashInst && typeof sn.switchToOverlayInternal === "function") {
        dashInst = sn;
      }
    }
    walk(n.child);
    walk(n.sibling);
    walk(n.current);
    if (sn && sn.current) walk(sn.current);
  }
  walk(fiber);
  if (!targetComp) return {ok: false, error: "floating component not mounted"};
  const oldXf = (targetComp.state && targetComp.state.xfTransform) || {};
  const oldT = oldXf.translation || {x: 0, y: 0, z: 0};
  let translation = p.translation || null;
  if (!translation && p.delta) {
    translation = {
      x: oldT.x + p.delta.x,
      y: oldT.y + p.delta.y,
      z: oldT.z + p.delta.z
    };
  }
  const shouldSet = !!(p.translation || p.delta || p.rotation);
  const newXf = {
    rotation: p.rotation || oldXf.rotation || {w: 1, x: 0, y: 0, z: 0},
    scale: oldXf.scale || {x: 1, y: 1, z: 1},
    translation: translation || oldT
  };
  function plainXf(xf) {
    if (!xf) return null;
    const r = xf.rotation || {};
    const s = xf.scale || {};
    const t = xf.translation || {};
    return {
      rotation: {w: r.w, x: r.x, y: r.y, z: r.z},
      scale: {x: s.x, y: s.y, z: s.z},
      translation: {x: t.x, y: t.y, z: t.z}
    };
  }
  const docking = targetComp.props && targetComp.props.frame && targetComp.props.frame.docking;
  if (docking && typeof docking.SetJustFloatedFromDashboard === "function") {
    docking.SetJustFloatedFromDashboard(false);
  }
  if (restoreKey && dashInst) {
    dashInst.switchToOverlayInternal(restoreKey, false);
  }
  if (shouldSet) {
    targetComp.setState({ xfTransform: newXf });
  }
  return {
    ok: true,
    old_xf: plainXf(oldXf),
    new_xf: shouldSet ? plainXf(newXf) : plainXf(oldXf),
    restored_overlay_key: restoreKey
  };
}
"""

_SWITCH_JS = r"""
function(p) {
  const overlayKey = p.overlay_key;
  const root = document.getElementById("root");
  if (!root) return {ok: false, error: "no root"};
  let fiber = null;
  for (const k of Object.keys(root)) {
    if (k.startsWith("__reactContainer$") || k.startsWith("__reactFiber$")) {
      fiber = root[k];
      break;
    }
  }
  if (!fiber) return {ok: false, error: "no fiber"};
  let dashInst = null;
  const seen = new Set();
  function walk(n) {
    if (!n || seen.has(n)) return;
    seen.add(n);
    const sn = n.stateNode;
    if (sn && typeof sn === "object" && typeof sn.switchToOverlayInternal === "function") {
      dashInst = sn;
      return;
    }
    walk(n.child);
    walk(n.sibling);
    walk(n.current);
    if (sn && sn.current) walk(sn.current);
  }
  walk(fiber);
  if (!dashInst) return {ok: false, error: "dashboard instance not found"};
  dashInst.switchToOverlayInternal(overlayKey, false);
  return {ok: true, overlay_key: overlayKey};
}
"""


def steamvr_settings_path() -> Path:
    env = os.environ.get(ENV_SETTINGS)
    if env:
        return Path(env)
    return Path.home() / ".config" / "openvr" / "config" / "steamvr.vrsettings"


def _port_from_settings() -> int | None:
    path = steamvr_settings_path()
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError, UnicodeError):
        return None
    if not isinstance(data, dict):
        return None
    helper = data.get("VRWebHelper")
    if not isinstance(helper, dict):
        return None
    port = helper.get("DebuggerPort")
    try:
        value = int(port)
    except (TypeError, ValueError):
        return None
    if 1 <= value <= 65535:
        return value
    return None


def resolve_vrwebhelper_port(port: int | None = None) -> int:
    if port is not None:
        return int(port)
    env = os.environ.get(ENV_PORT)
    if env:
        try:
            value = int(env)
            if 1 <= value <= 65535:
                return value
        except ValueError:
            pass
    from_settings = _port_from_settings()
    if from_settings is not None:
        return from_settings
    return DEFAULT_PORT


def debugger_hint(port: int | None = None) -> str:
    p = resolve_vrwebhelper_port(port)
    return (
        f"vrwebhelper debugger is not listening on 127.0.0.1:{p}. "
        "Enable VRWebHelper.DebuggerEnabled in steamvr.vrsettings."
    )


def debugger_unavailable_result(
    port: int | None = None, error: str | None = None
) -> dict[str, Any]:
    p = resolve_vrwebhelper_port(port)
    return {
        "ok": False,
        "error": error or "vrwebhelper debugger unavailable",
        "hint": debugger_hint(p),
    }


def vrwebhelper_available(port: int | None = None, timeout_s: float = 0.25) -> bool:
    p = resolve_vrwebhelper_port(port)
    try:
        with socket.create_connection(("127.0.0.1", p), timeout=timeout_s):
            return True
    except OSError:
        return False


def ws_encode(payload: bytes, opcode: int = OP_TEXT, mask_key: bytes | None = None) -> bytes:
    """RFC 6455 frame. Clients must mask; pass mask_key=b'' for an unmasked server frame."""
    if mask_key is None:
        mask_key = os.urandom(4)
    masked = bool(mask_key)
    n = len(payload)
    header = bytearray()
    header.append(0x80 | (opcode & 0x0F))
    if n < 126:
        header.append((0x80 if masked else 0) | n)
    elif n < 65536:
        header.append((0x80 if masked else 0) | 126)
        header.extend(struct.pack("!H", n))
    else:
        header.append((0x80 if masked else 0) | 127)
        header.extend(struct.pack("!Q", n))
    if masked:
        if len(mask_key) != 4:
            raise ValueError("mask key must be 4 bytes")
        header.extend(mask_key)
        body = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    else:
        body = payload
    return bytes(header) + body


def ws_decode(data: bytes) -> tuple[int, bytes, bytes]:
    """Decode one RFC 6455 frame. Returns (opcode, payload, remainder)."""
    if len(data) < 2:
        raise ValueError("truncated websocket frame")
    opcode = data[0] & 0x0F
    masked = bool(data[1] & 0x80)
    n = data[1] & 0x7F
    offset = 2
    if n == 126:
        if len(data) < offset + 2:
            raise ValueError("truncated websocket frame")
        n = struct.unpack("!H", data[offset : offset + 2])[0]
        offset += 2
    elif n == 127:
        if len(data) < offset + 8:
            raise ValueError("truncated websocket frame")
        n = struct.unpack("!Q", data[offset : offset + 8])[0]
        offset += 8
    mask_key = b""
    if masked:
        if len(data) < offset + 4:
            raise ValueError("truncated websocket frame")
        mask_key = data[offset : offset + 4]
        offset += 4
    end = offset + n
    if len(data) < end:
        raise ValueError("truncated websocket frame")
    payload = data[offset:end]
    if masked:
        payload = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    return opcode, payload, data[end:]


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise OSError("websocket closed")
        buf.extend(chunk)
    return bytes(buf)


def ws_recv_frame(sock: socket.socket) -> tuple[int, bytes]:
    hdr = _recv_exact(sock, 2)
    opcode = hdr[0] & 0x0F
    masked = bool(hdr[1] & 0x80)
    n = hdr[1] & 0x7F
    if n == 126:
        n = struct.unpack("!H", _recv_exact(sock, 2))[0]
    elif n == 127:
        n = struct.unpack("!Q", _recv_exact(sock, 8))[0]
    mask_key = _recv_exact(sock, 4) if masked else b""
    payload = _recv_exact(sock, n)
    if masked:
        payload = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    return opcode, payload


def _ws_accept_key(key: str) -> str:
    digest = hashlib.sha1((key + WS_GUID).encode("ascii")).digest()
    return base64.b64encode(digest).decode("ascii")


def _loopback_ws_target(ws_url: str) -> tuple[str, int, str]:
    parsed = urlparse(ws_url)
    if parsed.scheme not in {"ws", "http"}:
        raise ValueError("unsupported websocket url")
    host = parsed.hostname or ""
    if host not in LOOPBACK_HOSTS:
        raise ValueError("vrwebhelper websocket is not loopback")
    port = int(parsed.port or DEFAULT_PORT)
    path = parsed.path or "/"
    if parsed.query:
        path = f"{path}?{parsed.query}"
    return "127.0.0.1", port, path


def get_systemui_ws_url(port: int | None = None, timeout_s: float = 1.0) -> str | None:
    """Return webSocketDebuggerUrl for the systemui.html (vrwebui_dashboard) page."""
    p = resolve_vrwebhelper_port(port)
    last_error: Exception | None = None
    for path in ("/json/list", "/json"):
        url = f"http://127.0.0.1:{p}{path}"
        try:
            req = urllib.request.Request(url, method="GET")
            with urllib.request.urlopen(req, timeout=timeout_s) as resp:
                raw = resp.read().decode("utf-8")
            pages = json.loads(raw)
        except (OSError, urllib.error.URLError, json.JSONDecodeError, UnicodeError) as exc:
            last_error = exc
            continue
        if not isinstance(pages, list):
            continue
        for page in pages:
            if not isinstance(page, dict):
                continue
            page_url = str(page.get("url") or "")
            title = str(page.get("title") or "")
            if "systemui.html" in page_url or "vrwebui_dashboard" in page_url or "vrwebui_dashboard" in title:
                ws = page.get("webSocketDebuggerUrl")
                if isinstance(ws, str) and ws:
                    return ws
        last_error = ValueError("systemui.html page not listed")
    if last_error:
        raise last_error
    return None


def _js_call(fn_src: str, payload: dict[str, Any]) -> str:
    return f"({fn_src})({json.dumps(payload)})"


class CDPClient:
    """Minimal CDP Runtime.evaluate client over a masked RFC 6455 socket."""

    def __init__(self, ws_url: str, timeout_s: float = 5.0) -> None:
        self.ws_url = ws_url
        self.timeout_s = timeout_s
        self._sock: socket.socket | None = None
        self._next_id = 1
        self._connect()

    def _connect(self) -> None:
        host, port, path = _loopback_ws_target(self.ws_url)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            f"Origin: http://{host}:{port}\r\n"
            "\r\n"
        )
        sock = socket.create_connection((host, port), timeout=self.timeout_s)
        try:
            sock.settimeout(self.timeout_s)
            sock.sendall(req.encode("ascii"))
            buf = bytearray()
            while b"\r\n\r\n" not in buf:
                chunk = sock.recv(4096)
                if not chunk:
                    raise OSError("websocket handshake closed")
                buf.extend(chunk)
                if len(buf) > 65536:
                    raise OSError("websocket handshake too large")
            header, _rest = bytes(buf).split(b"\r\n\r\n", 1)
            status = header.split(b"\r\n", 1)[0].decode("ascii", "replace")
            if "101" not in status:
                raise OSError(f"websocket handshake failed: {status}")
            accept = ""
            for line in header.decode("ascii", "replace").split("\r\n")[1:]:
                if line.lower().startswith("sec-websocket-accept:"):
                    accept = line.split(":", 1)[1].strip()
                    break
            if accept != _ws_accept_key(key):
                raise OSError("websocket accept mismatch")
        except Exception:
            sock.close()
            raise
        self._sock = sock

    def _send(self, payload: bytes, opcode: int = OP_TEXT) -> None:
        if self._sock is None:
            raise OSError("cdp socket closed")
        self._sock.sendall(ws_encode(payload, opcode=opcode))

    def eval_js(self, expression: str, timeout_s: float | None = None) -> Any:
        if self._sock is None:
            raise OSError("cdp socket closed")
        req_id = self._next_id
        self._next_id += 1
        message = {
            "id": req_id,
            "method": "Runtime.evaluate",
            "params": {
                "expression": expression,
                "returnByValue": True,
                "awaitPromise": False,
            },
        }
        self._send(json.dumps(message).encode("utf-8"))
        deadline = time.time() + (self.timeout_s if timeout_s is None else timeout_s)
        while True:
            remaining = deadline - time.time()
            if remaining <= 0:
                raise TimeoutError("cdp evaluate timed out")
            self._sock.settimeout(remaining)
            opcode, payload = ws_recv_frame(self._sock)
            if opcode == OP_PING:
                self._send(payload, opcode=OP_PONG)
                continue
            if opcode == OP_PONG:
                continue
            if opcode == OP_CLOSE:
                raise OSError("cdp websocket closed")
            if opcode not in (OP_TEXT, OP_BINARY):
                continue
            data = json.loads(payload.decode("utf-8"))
            if data.get("id") != req_id:
                continue
            if "error" in data:
                err = data["error"]
                raise OSError(str(err.get("message", err) if isinstance(err, dict) else err))
            result = data.get("result") or {}
            if result.get("exceptionDetails"):
                details = result["exceptionDetails"]
                if isinstance(details, dict):
                    exc = details.get("exception") if isinstance(details.get("exception"), dict) else {}
                    text = details.get("text") or exc.get("description") or "js exception"
                else:
                    text = "js exception"
                return {"ok": False, "error": str(text)}
            inner = result.get("result") or {}
            return inner.get("value")

    def close(self) -> None:
        sock = self._sock
        self._sock = None
        if sock is None:
            return
        try:
            sock.sendall(ws_encode(b"", opcode=OP_CLOSE))
        except OSError:
            pass
        try:
            sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        sock.close()

    def __enter__(self) -> CDPClient:
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()


def _eval_on_systemui(expression: str, port: int | None = None) -> dict[str, Any]:
    p = resolve_vrwebhelper_port(port)
    if not vrwebhelper_available(p):
        return debugger_unavailable_result(p)
    try:
        ws = get_systemui_ws_url(port=p)
    except (OSError, ValueError, urllib.error.URLError) as exc:
        return debugger_unavailable_result(p, str(exc))
    if not ws:
        return debugger_unavailable_result(p, "systemui.html page not found")
    try:
        with CDPClient(ws) as client:
            value = client.eval_js(expression)
    except (OSError, TimeoutError, ValueError) as exc:
        return debugger_unavailable_result(p, str(exc))
    if isinstance(value, dict):
        return value
    return {"ok": False, "error": "unexpected cdp result"}


def move_floating_window(
    overlay_key: str,
    *,
    translation: dict[str, float] | None = None,
    delta: dict[str, float] | None = None,
    rotation: dict[str, float] | None = None,
    restore_overlay_key: str | None = None,
    port: int | None = None,
) -> dict[str, Any]:
    """Set a floating Gamescope window xfTransform via dashboard CDP.

    Ordering is fixed in the evaluated JS: clear the just-floated flag and
    restore a docked reference overlay before setState, so MobX cannot race
    the new pose with SteamVR's float nudge.
    """
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    payload: dict[str, Any] = {"target_key": overlay_key}
    if translation is not None:
        payload["translation"] = {
            "x": float(translation["x"]),
            "y": float(translation["y"]),
            "z": float(translation["z"]),
        }
    if delta is not None:
        payload["delta"] = {
            "x": float(delta.get("x", 0.0)),
            "y": float(delta.get("y", 0.0)),
            "z": float(delta.get("z", 0.0)),
        }
    if rotation is not None:
        payload["rotation"] = {
            "w": float(rotation.get("w", 1.0)),
            "x": float(rotation.get("x", 0.0)),
            "y": float(rotation.get("y", 0.0)),
            "z": float(rotation.get("z", 0.0)),
        }
    if restore_overlay_key:
        payload["restore_key"] = restore_overlay_key
    return _eval_on_systemui(_js_call(_MOVE_JS, payload), port=port)


def switch_dashboard_overlay(overlay_key: str, *, port: int | None = None) -> dict[str, Any]:
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    return _eval_on_systemui(_js_call(_SWITCH_JS, {"overlay_key": overlay_key}), port=port)
