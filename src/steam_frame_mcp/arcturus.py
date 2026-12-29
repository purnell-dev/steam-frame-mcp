"""Toggle Arcturus Vision between color passthrough and night vision (B&W).

Arcturus Vision's "Camera Switch" background app (``arcturus-camera-switch.service``)
owns the session-bus name ``com.arcturusvision.CameraPreview`` and exports the GTK
action ``set-color-passthrough`` (boolean parameter) on ``org.gtk.Actions``. That is
the same action its own UI toggle drives.

The action is not stateful, so the live mode is read from the camera lock Camera
Switch uses to take the cameras: in night vision it holds an exclusive ``flock`` on
``/tmp/passthrough_camera.lock`` (visible in ``/proc/locks``); in color passthrough
it holds none. Verified on the Frame by switching both ways.
"""

from __future__ import annotations

import os
import subprocess
import time
from pathlib import Path
from typing import Any

BUS_NAME = "com.arcturusvision.CameraPreview"
OBJECT_PATH = "/com/arcturusvision/CameraPreview"
ACTION = "set-color-passthrough"
CAMERA_LOCK = Path("/tmp/passthrough_camera.lock")
PROC_LOCKS = Path("/proc/locks")
SETTLE_TIMEOUT_S = 5.0
SETTLE_POLL_S = 0.1


def _session_env() -> dict[str, str]:
    runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    env = dict(os.environ)
    env["XDG_RUNTIME_DIR"] = runtime
    env.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path={runtime}/bus")
    return env


def _busctl(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["busctl", "--user", *args],
        capture_output=True,
        text=True,
        timeout=10,
        env=_session_env(),
        check=False,
    )


def night_vision_active(lock_path: Path = CAMERA_LOCK, locks_path: Path = PROC_LOCKS) -> bool:
    """True when Camera Switch holds its exclusive lock (night vision / B&W)."""
    try:
        st = lock_path.stat()
        locks = locks_path.read_text()
    except OSError:
        return False
    key = f"{os.major(st.st_dev):02x}:{os.minor(st.st_dev):02x}:{st.st_ino}"
    for line in locks.splitlines():
        fields = line.split()
        # e.g. "34: FLOCK  ADVISORY  WRITE 2832 00:3a:71 0 EOF"
        if len(fields) >= 6 and fields[1] == "FLOCK" and fields[3] == "WRITE" and fields[5] == key:
            return True
    return False


def _service_available() -> bool:
    proc = _busctl(
        "call",
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "NameHasOwner",
        "s",
        BUS_NAME,
    )
    return proc.returncode == 0 and proc.stdout.strip() == "b true"


def _set_color_passthrough(color: bool) -> str | None:
    proc = _busctl(
        "call",
        BUS_NAME,
        OBJECT_PATH,
        "org.gtk.Actions",
        "Activate",
        "sava{sv}",
        ACTION,
        "1",
        "b",
        "true" if color else "false",
        "0",
    )
    if proc.returncode != 0:
        return (proc.stderr or proc.stdout).strip() or "D-Bus call failed"
    return None


def _state(enabled: bool) -> dict[str, Any]:
    return {
        "ok": True,
        "enabled": enabled,
        "mode": "night_vision" if enabled else "passthrough",
    }


def toggle_arcturus_vision(enabled: bool | None = None) -> dict[str, Any]:
    """Switch Arcturus Vision night vision on/off, or toggle when ``enabled`` is None."""
    if not _service_available():
        return {
            "ok": False,
            "error": "Arcturus Vision Camera Switch is not running "
            "(arcturus-camera-switch.service)",
        }
    current = night_vision_active()
    target = (not current) if enabled is None else bool(enabled)
    if target == current:
        return _state(current)
    error = _set_color_passthrough(not target)
    if error:
        return {"ok": False, "error": error, "enabled": night_vision_active()}
    deadline = time.monotonic() + SETTLE_TIMEOUT_S
    while night_vision_active() != target and time.monotonic() < deadline:
        time.sleep(SETTLE_POLL_S)
    observed = night_vision_active()
    result = _state(observed)
    if observed != target:
        result["ok"] = False
        result["error"] = "Camera Switch did not change mode (cameras busy or unavailable)"
    return result
