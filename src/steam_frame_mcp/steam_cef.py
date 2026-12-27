"""Steam CEF DevTools (loopback :8080) for Quick Access Playtime / Performance.

Stock Steam Frame launches with `-cef-enable-debugging`, so
`http://127.0.0.1:8080/json` already exposes a SharedJSContext target. Setting
client field 22010 via `SteamClient.Settings.SetSetting` is the OEM path that
flips hardware clocks, Gamescope timing, Wi-Fi PM, config.vdf, OpenVR, and the
Quick Access applet together.
"""

from __future__ import annotations

import json
import os
import socket
from typing import Any

from steam_frame_mcp.dashboard_cdp import (
    LOOPBACK,
    CDPClient,
    _is_unavailable_error,
    fetch_devtools_targets,
)
from steam_frame_mcp.settings_proto import (
    encode_profile_setting_b64,
    extract_profile_from_settings,
)

DEFAULT_PORT = 8080
ENV_PORT = "STEAM_FRAME_CEF_PORT"
JSON_PATHS = ("/json", "/json/list")
LIST_TIMEOUT_S = 0.6
EVAL_TIMEOUT_S = 2.0
READ_TIMEOUT_MS = 1500

_SET_JS = """(function(p) {
  if (typeof SteamClient === 'undefined' || !SteamClient.Settings ||
      typeof SteamClient.Settings.SetSetting !== 'function') {
    return {ok: false, error: 'SteamClient.Settings.SetSetting unavailable'};
  }
  SteamClient.Settings.SetSetting(p.payload);
  return {ok: true};
})"""

_GET_JS = """(function(p) {
  if (typeof SteamClient === 'undefined' || !SteamClient.Settings) {
    return Promise.resolve({ok: false, error: 'SteamClient.Settings unavailable'});
  }
  if (typeof SteamClient.Settings.RegisterForSettingsArrayChanges !== 'function') {
    return Promise.resolve({ok: false, error: 'RegisterForSettingsArrayChanges unavailable'});
  }
  var waitMs = p.timeout_ms || 1500;
  return new Promise(function(resolve) {
    var settled = false;
    var unreg = null;
    var timer = setTimeout(function() {
      finish({ok: false, error: 'settings callback timed out'});
    }, waitMs);
    function finish(result) {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      try {
        if (typeof unreg === 'function') unreg();
        else if (unreg != null && typeof SteamClient.Settings.UnregisterForSettingsArrayChanges === 'function') {
          SteamClient.Settings.UnregisterForSettingsArrayChanges(unreg);
        }
      } catch (e) {}
      resolve(result);
    }
    try {
      // Called on SteamClient.Settings: a detached copy throws 'Unknown method'.
      unreg = SteamClient.Settings.RegisterForSettingsArrayChanges(function(arr) {
        // CDP returnByValue serializes an ArrayBuffer as {}; hand back base64.
        var b64 = function(v) {
          var bytes = v instanceof ArrayBuffer ? new Uint8Array(v)
            : (ArrayBuffer.isView(v) ? new Uint8Array(v.buffer, v.byteOffset, v.byteLength) : null);
          if (!bytes) return Array.isArray(v) ? v.map(b64) : v;
          var bin = '';
          for (var i = 0; i < bytes.length; i++) bin += String.fromCharCode(bytes[i]);
          return btoa(bin);
        };
        arr = b64(arr);
        finish({ok: true, settings: arr});
      });
    } catch (e) {
      finish({ok: false, error: String((e && e.message) || e)});
    }
  });
})"""


def resolve_steam_cef_port(port: int | None = None) -> int:
    """Explicit port > STEAM_FRAME_CEF_PORT > 8080."""
    if port is not None:
        return int(port)
    env = os.environ.get(ENV_PORT)
    if env is not None and str(env).strip() != "":
        try:
            return int(env)
        except ValueError:
            pass
    return DEFAULT_PORT


def port_open(port: int, timeout_s: float = 0.25) -> bool:
    try:
        with socket.create_connection((LOOPBACK, int(port)), timeout=timeout_s):
            return True
    except OSError:
        return False


def get_shared_js_context_ws_url(port: int | None = None, timeout_s: float = LIST_TIMEOUT_S) -> str | None:
    """Return the SharedJSContext websocket URL, or None if CEF is unreachable."""
    resolved = resolve_steam_cef_port(port)
    if not port_open(resolved):
        return None
    pages = fetch_devtools_targets(resolved, timeout_s=timeout_s, paths=JSON_PATHS)
    for page in pages:
        if not isinstance(page, dict):
            continue
        blob = str(page.get("title") or "") + " " + str(page.get("url") or "")
        if "SharedJSContext" not in blob:
            continue
        ws = page.get("webSocketDebuggerUrl")
        if ws:
            return str(ws)
    return None


def is_reachable(port: int | None = None) -> bool:
    return get_shared_js_context_ws_url(port=port) is not None


def _eval(
    expression: str,
    *,
    port: int | None = None,
    timeout_s: float = EVAL_TIMEOUT_S,
    await_promise: bool = False,
) -> dict[str, Any]:
    resolved = resolve_steam_cef_port(port)
    try:
        ws_url = get_shared_js_context_ws_url(port=resolved, timeout_s=min(LIST_TIMEOUT_S, timeout_s))
    except Exception as exc:
        if _is_unavailable_error(exc):
            return {"ok": False, "error": str(exc) or "steam CEF unreachable"}
        raise
    if not ws_url:
        return {"ok": False, "error": "steam CEF SharedJSContext unreachable"}
    try:
        with CDPClient(ws_url, timeout_s=timeout_s) as client:
            value = client.eval_js(expression, timeout_s=timeout_s, await_promise=await_promise)
    except Exception as exc:
        if _is_unavailable_error(exc):
            return {"ok": False, "error": str(exc) or "steam CEF unreachable"}
        return {"ok": False, "error": str(exc)}
    if isinstance(value, dict):
        value.setdefault("ok", "error" not in value)
        return value
    return {"ok": False, "error": "unexpected cdp result", "result": value}


def set_performance_profile(profile: str, *, port: int | None = None) -> dict[str, Any]:
    """Write field 22010 through SteamClient.Settings.SetSetting."""
    payload = encode_profile_setting_b64(profile)
    expression = _SET_JS + "(" + json.dumps({"payload": payload}, separators=(",", ":")) + ")"
    result = _eval(expression, port=port, await_promise=False)
    if result.get("ok"):
        result["payload"] = payload
        result["profile"] = profile
    return result


def get_performance_profile(*, port: int | None = None) -> dict[str, Any]:
    """One-shot RegisterForSettingsArrayChanges and decode field 22010."""
    expression = (
        _GET_JS + "(" + json.dumps({"timeout_ms": READ_TIMEOUT_MS}, separators=(",", ":")) + ")"
    )
    result = _eval(expression, port=port, timeout_s=EVAL_TIMEOUT_S, await_promise=True)
    if not result.get("ok"):
        return result
    name = extract_profile_from_settings(result.get("settings", result))
    if not name:
        return {
            "ok": False,
            "error": "field 22010 missing from Steam settings",
            "settings": result.get("settings"),
        }
    return {"ok": True, "profile": name, "settings": result.get("settings")}
