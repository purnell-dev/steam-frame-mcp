"""Launch and close floating X11 apps on DISPLAY=:0 without poking Gamescope properties."""

from __future__ import annotations

import os
import signal
import subprocess
import time
from collections.abc import Sequence
from dataclasses import dataclass, field
from typing import Any

from steam_frame_mcp.daemon_client import DaemonClient, DaemonError
from steam_frame_mcp.dashboard_cdp import (
    debugger_unavailable_result,
    move_floating_window,
    vrwebhelper_available,
)
from steam_frame_mcp.parsers import (
    GamescopeWindow,
    OverlayInfo,
    is_gamescope_window_overlay,
    match_windows_to_overlays,
    parse_focusable_windows,
    parse_vrcmd_overlays,
)
from steam_frame_mcp.runtime import run_cmd, vrcmd_lib_env, vrcmd_path, which
from steam_frame_mcp.spatial import Vec3, hmd_axes, matrix_from_pose, quat_rotate
from steam_frame_mcp.x11util import send_wm_delete, xprop_root, xprop_window

# PIDs launched through this process, used by close_window.
TRACKED_PIDS: dict[int, dict[str, Any]] = {}

DOCK_WORLD = "world"
DOCK_LEFT = "lefthand"
DOCK_RIGHT = "righthand"
DOCK_DASHBOARD = "dashboard"
DOCK_LOCATIONS = (DOCK_WORLD, DOCK_LEFT, DOCK_RIGHT, DOCK_DASHBOARD)
RELATIVE_POSITIONS = ("right", "left", "above", "below")
DEFAULT_GAP_M = 0.20
# Docked dashboard desktops read smaller in OpenVR width_m than they look.
# Center-to-center horizontal shift is at least this (effective width + gap).
MIN_DOCKED_HORIZONTAL_SHIFT_M = 1.15
OVERLAY_ASPECT = 9.0 / 16.0
CDP_MOUNT_TIMEOUT_S = 2.0
CDP_MOUNT_POLL_S = 0.15


@dataclass
class LaunchResult:
    pid: int
    command: list[str]
    overlay_key: str | None = None
    window_id: int | None = None
    mapped: bool = False
    dock_location: str = DOCK_WORLD
    docked: bool = False
    notes: list[str] = field(default_factory=list)
    previous_overlay_key: str | None = None
    placement: dict[str, Any] | None = None
    placement_warning: str | None = None


def live_overlays() -> list[OverlayInfo]:
    overlays: list[OverlayInfo] = []
    vrcmd = vrcmd_path()
    if vrcmd:
        proc = run_cmd([vrcmd, "--overlays"], env=vrcmd_lib_env(), timeout_s=8.0)
        if proc.returncode == 0:
            overlays = parse_vrcmd_overlays(proc.stdout)
    names_missing = any(not item.name for item in overlays)
    if names_missing or not overlays:
        try:
            state = DaemonClient().call("get_spatial_state")
        except DaemonError:
            state = {}
        by_key = {item.key: item for item in overlays}
        for raw in state.get("overlays") or []:
            key = str(raw.get("key") or "")
            if not key:
                continue
            name = str(raw.get("name") or "")
            if key in by_key:
                if not by_key[key].name and name:
                    by_key[key].name = name
            else:
                overlays.append(OverlayInfo(key=key, name=name, visible=bool(raw.get("visible"))))
                by_key[key] = overlays[-1]
    return overlays


def _overlay_keys() -> list[str]:
    return [item.key for item in live_overlays()]


def list_windows() -> list[dict[str, Any]]:
    root = xprop_root(
        "GAMESCOPE_FOCUSABLE_WINDOWS",
        "GAMESCOPE_FOCUSED_WINDOW",
        "GAMESCOPE_MAIN_STEAMVR_OVERLAY",
    )
    windows = parse_focusable_windows(root.get("GAMESCOPE_FOCUSABLE_WINDOWS"))
    focused = root.get("GAMESCOPE_FOCUSED_WINDOW")
    metadata: dict[int, dict[str, Any]] = {}
    for window in windows:
        meta = xprop_window(window.window_id)
        metadata[window.window_id] = meta
        title = meta.get("_NET_WM_NAME") or meta.get("WM_NAME")
        if isinstance(title, str):
            window.title = title
        wm_class = meta.get("WM_CLASS")
        if isinstance(wm_class, str):
            window.wm_class = wm_class
        window_type = meta.get("_NET_WM_WINDOW_TYPE")
        if isinstance(window_type, str):
            window.window_type = window_type
        if window.pid is None and isinstance(meta.get("_NET_WM_PID"), int):
            window.pid = meta["_NET_WM_PID"]
    match_windows_to_overlays(windows, overlays=live_overlays())
    result: list[dict[str, Any]] = []
    for window in windows:
        meta = metadata.get(window.window_id) or {}
        result.append(
            {
                "window_id": window.window_id,
                "app_id": window.app_id,
                "pid": window.pid,
                "title": window.title,
                "wm_class": window.wm_class or meta.get("WM_CLASS"),
                "window_type": window.window_type or meta.get("_NET_WM_WINDOW_TYPE"),
                "overlay_key": window.overlay_key,
                "focused": focused == window.window_id,
            }
        )
    return result


def parse_flatpak_apps(text: str) -> list[tuple[str, str]]:
    """Parse `flatpak list --app` into (application_id, name) pairs."""
    apps: list[tuple[str, str]] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.lower().startswith("name"):
            continue
        if "\t" in line:
            parts = [p.strip() for p in line.split("\t") if p.strip()]
        else:
            parts = line.split()
        if not parts:
            continue
        app_id = None
        name = ""
        for part in parts:
            if "." in part and not part.startswith("."):
                app_id = part
                break
        if app_id is None:
            continue
        for part in parts:
            if part != app_id and not part[0].isdigit() and part.lower() not in {
                "stable",
                "beta",
                "user",
                "system",
            }:
                name = part
                break
        apps.append((app_id, name))
    return apps


def resolve_flatpak_app_id(command_name: str, listing: str) -> str | None:
    """Match a short command (firefox) or app id to a Flatpak application id."""
    needle = command_name.strip()
    if not needle:
        return None
    lower = needle.lower()
    apps = parse_flatpak_apps(listing)
    for app_id, _name in apps:
        if app_id.lower() == lower:
            return app_id
    for app_id, name in apps:
        if name.lower() == lower:
            return app_id
        if app_id.rsplit(".", 1)[-1].lower() == lower:
            return app_id
    return None


def resolve_launch_command(command: Sequence[str], listing: str | None = None) -> list[str]:
    """Use PATH binaries as-is; otherwise map common names to `flatpak run <id>`."""
    argv = [str(part) for part in command]
    if not argv:
        raise ValueError("command is required")
    if argv[0] == "flatpak":
        return argv
    binary = argv[0]
    rest = argv[1:]
    if os.path.sep in binary or os.path.isabs(binary):
        return argv
    if which(binary):
        return argv
    text = listing
    if text is None:
        flatpak = which("flatpak")
        if not flatpak:
            return argv
        proc = run_cmd(
            [flatpak, "list", "--app", "--columns=application,name"],
            timeout_s=8.0,
        )
        if proc.returncode != 0:
            proc = run_cmd([flatpak, "list", "--app"], timeout_s=8.0)
        if proc.returncode != 0:
            return argv
        text = proc.stdout
    app_id = resolve_flatpak_app_id(binary, text)
    if not app_id:
        return argv
    return ["flatpak", "run", app_id, *rest]


def normalize_dock_location(location: str | None) -> str:
    value = (location or DOCK_WORLD).strip().lower()
    if value not in DOCK_LOCATIONS:
        raise ValueError(
            f"dock_location must be one of {', '.join(DOCK_LOCATIONS)}"
        )
    return value


def normalize_position(position: str | None) -> str | None:
    if position is None or str(position).strip() == "":
        return None
    value = str(position).strip().lower()
    if value not in RELATIVE_POSITIONS:
        raise ValueError(f"position must be one of {', '.join(RELATIVE_POSITIONS)}")
    return value


def _axis_length(matrix: list, col: int) -> float:
    dx = float(matrix[0][col])
    dy = float(matrix[1][col])
    dz = float(matrix[2][col])
    return (dx * dx + dy * dy + dz * dz) ** 0.5


def overlay_snapshot(overlay: dict[str, Any]) -> dict[str, Any]:
    """Standing-space pose, local right/up, and effective width for one overlay."""
    pose = overlay.get("pose") if isinstance(overlay.get("pose"), dict) else {}
    matrix = matrix_from_pose(pose)
    scale_x = 1.0
    if matrix:
        right, up, _fwd = hmd_axes(matrix)
        scale_x = _axis_length(matrix, 0) or 1.0
        rlen = right.length()
        ulen = up.length()
        if rlen > 1e-6:
            right = right.scale(1.0 / rlen)
        if ulen > 1e-6:
            up = up.scale(1.0 / ulen)
    else:
        ori = pose.get("orientation") if isinstance(pose.get("orientation"), dict) else None
        right = quat_rotate(ori, Vec3(1.0, 0.0, 0.0))
        up = quat_rotate(ori, Vec3(0.0, 1.0, 0.0))
    width_m = float(overlay.get("width_m") or 1.0)
    effective = width_m * scale_x if scale_x > 1e-4 else width_m
    ttype = str(overlay.get("transform_type") or "")
    flags = overlay.get("flags")
    in_dashboard = ttype == "DashboardTab" or (isinstance(flags, int) and bool(flags & 0x8000))
    pos = pose.get("position") if isinstance(pose.get("position"), dict) else {}
    ori = pose.get("orientation") if isinstance(pose.get("orientation"), dict) else {
        "w": 1.0,
        "x": 0.0,
        "y": 0.0,
        "z": 0.0,
    }
    return {
        "key": str(overlay.get("key") or ""),
        "width_m": width_m,
        "effective_width_m": effective,
        "transform_type": ttype,
        "in_dashboard": bool(in_dashboard),
        "position": {
            "x": float(pos.get("x", 0.0)),
            "y": float(pos.get("y", 0.0)),
            "z": float(pos.get("z", 0.0)),
        },
        "orientation": {
            "w": float(ori.get("w", 1.0)),
            "x": float(ori.get("x", 0.0)),
            "y": float(ori.get("y", 0.0)),
            "z": float(ori.get("z", 0.0)),
        },
        "right": right.as_dict(),
        "up": up.as_dict(),
        "scale": scale_x,
    }


def snapshot_visible_gamescope_overlay(
    overlay_key: str | None = None,
    state: dict[str, Any] | None = None,
) -> dict[str, Any] | None:
    """Visible Gamescope window overlay from spatial state (prefers a docked desktop)."""
    if state is None:
        try:
            state = DaemonClient().call("get_spatial_state")
        except DaemonError:
            return None
        if not isinstance(state, dict):
            return None
    overlays = [item for item in (state.get("overlays") or []) if isinstance(item, dict)]
    gamescope = [
        item
        for item in overlays
        if is_gamescope_window_overlay(str(item.get("key") or ""))
    ]
    if overlay_key:
        for item in gamescope:
            if item.get("key") == overlay_key:
                return overlay_snapshot(item)
        return None
    visible = [item for item in gamescope if item.get("visible")]
    docked = [
        item for item in visible if str(item.get("transform_type") or "") == "DashboardTab"
    ]
    chosen = docked or visible or gamescope
    if not chosen:
        return None
    return overlay_snapshot(chosen[0])


def relative_window_translation(
    snapshot: dict[str, Any],
    position: str,
    gap_m: float = DEFAULT_GAP_M,
) -> dict[str, float]:
    """Non-overlapping standing-space translation along the reference local right/up axes."""
    pos = normalize_position(position)
    if pos is None:
        raise ValueError("position is required")
    origin = snapshot.get("position") or {}
    right = snapshot.get("right") or {"x": 1.0, "y": 0.0, "z": 0.0}
    up = snapshot.get("up") or {"x": 0.0, "y": 1.0, "z": 0.0}
    width = float(snapshot.get("effective_width_m") or snapshot.get("width_m") or 1.0)
    ttype = str(snapshot.get("transform_type") or "")
    if pos in {"right", "left"}:
        shift = width + float(gap_m)
        if ttype == "DashboardTab":
            shift = max(shift, MIN_DOCKED_HORIZONTAL_SHIFT_M)
        axis = right
        sign = 1.0 if pos == "right" else -1.0
    else:
        shift = width * OVERLAY_ASPECT + float(gap_m)
        axis = up
        sign = 1.0 if pos == "above" else -1.0
    return {
        "x": float(origin.get("x", 0.0)) + sign * float(axis.get("x", 0.0)) * shift,
        "y": float(origin.get("y", 0.0)) + sign * float(axis.get("y", 0.0)) * shift,
        "z": float(origin.get("z", 0.0)) + sign * float(axis.get("z", 0.0)) * shift,
    }


def apply_floating_placement(
    overlay_key: str,
    *,
    translation: dict[str, float] | None = None,
    rotation: dict[str, float] | None = None,
    restore_overlay_key: str | None = None,
    timeout_s: float = CDP_MOUNT_TIMEOUT_S,
    poll_s: float = CDP_MOUNT_POLL_S,
    port: int | None = None,
) -> dict[str, Any]:
    """Wait for the React floating component to mount, then CDP-move and optionally restore."""
    if translation is None and restore_overlay_key is None:
        return {"ok": True, "skipped": True}
    if not vrwebhelper_available(port):
        return debugger_unavailable_result(port)
    deadline = time.time() + timeout_s
    last: dict[str, Any] = {"ok": False, "error": "floating component not mounted"}
    while True:
        last = move_floating_window(
            overlay_key,
            translation=translation,
            rotation=rotation,
            restore_overlay_key=restore_overlay_key,
            port=port,
        )
        if last.get("ok"):
            return last
        if time.time() >= deadline:
            return last
        time.sleep(poll_s)


def dock_overlay(overlay_key: str, location: str = DOCK_WORLD) -> dict[str, Any]:
    """Float a Gamescope overlay out of the dashboard tab bar via vrcmd --dock-overlay."""
    loc = normalize_dock_location(location)
    if loc == DOCK_DASHBOARD:
        return {"ok": True, "docked": False, "dock_location": loc, "skipped": True}
    if not is_gamescope_window_overlay(overlay_key):
        return {
            "ok": False,
            "docked": False,
            "dock_location": loc,
            "error": "overlay key is not a gamescope window overlay",
        }
    vrcmd = vrcmd_path()
    if not vrcmd:
        return {"ok": False, "docked": False, "dock_location": loc, "error": "vrcmd not found"}
    proc = run_cmd(
        [vrcmd, "--dock-overlay", loc, overlay_key],
        env=vrcmd_lib_env(),
        timeout_s=8.0,
    )
    if proc.returncode != 0:
        return {
            "ok": False,
            "docked": False,
            "dock_location": loc,
            "error": (proc.stderr or proc.stdout).strip() or "vrcmd --dock-overlay failed",
        }
    return {"ok": True, "docked": True, "dock_location": loc}


def _new_window_overlay_keys(current_keys: Sequence[str], before_keys: set[str]) -> list[str]:
    return [
        key
        for key in current_keys
        if is_gamescope_window_overlay(key) and key not in before_keys
    ]


def _snapshot_window_overlay_keys(windows: Sequence[dict[str, Any]]) -> set[str]:
    keys = set(_overlay_keys())
    for item in windows:
        key = item.get("overlay_key")
        if isinstance(key, str) and is_gamescope_window_overlay(key):
            keys.add(key)
    return keys


def launch_floating_app(
    command: Sequence[str],
    timeout_s: float = 8.0,
    poll_interval_s: float = 0.25,
    dock_location: str = DOCK_WORLD,
    position: str | None = None,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    gap_m: float = DEFAULT_GAP_M,
    relative_to: str | None = None,
    restore_previous_window: bool = True,
    spatial_state: dict[str, Any] | None = None,
) -> LaunchResult:
    if not command:
        raise ValueError("command is required")
    loc = normalize_dock_location(dock_location)
    rel = normalize_position(position)
    explicit_xyz = x is not None and y is not None and z is not None
    argv = resolve_launch_command(command)
    env = os.environ.copy()
    env["DISPLAY"] = ":0"
    # Do not set or rewrite GAMESCOPE_* / STEAM_GAME properties.
    docked_ref = None
    place_ref = None
    if loc == DOCK_WORLD and (restore_previous_window or rel or explicit_xyz or relative_to):
        docked_ref = snapshot_visible_gamescope_overlay(state=spatial_state)
        place_ref = (
            snapshot_visible_gamescope_overlay(overlay_key=relative_to, state=spatial_state)
            if relative_to
            else docked_ref
        )
    before_windows = list_windows()
    before_ids = {item["window_id"] for item in before_windows}
    before_keys = _snapshot_window_overlay_keys(before_windows)
    proc = subprocess.Popen(  # noqa: S603
        argv,
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    TRACKED_PIDS[proc.pid] = {"command": argv, "window_id": None}
    result = LaunchResult(pid=proc.pid, command=argv, dock_location=loc)
    if docked_ref and docked_ref.get("key"):
        result.previous_overlay_key = str(docked_ref["key"])
    if argv != list(command):
        result.notes.append("resolved via flatpak")
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        time.sleep(poll_interval_s)
        overlay_keys = list(_overlay_keys())
        windows = list_windows()
        for window in windows:
            key = window.get("overlay_key")
            if isinstance(key, str):
                overlay_keys.append(key)
        new_keys = _new_window_overlay_keys(overlay_keys, before_keys)
        matched: dict[str, Any] | None = None
        mapped_window: dict[str, Any] | None = None
        for window in windows:
            overlay_key = window.get("overlay_key")
            pid_match = window.get("pid") == proc.pid
            new_window = window.get("window_id") not in before_ids
            new_overlay = (
                isinstance(overlay_key, str)
                and is_gamescope_window_overlay(overlay_key)
                and overlay_key in new_keys
            )
            if pid_match or new_window:
                mapped_window = window
            if pid_match and new_overlay:
                matched = window
                break
            if matched is None and new_window and new_overlay:
                matched = window
        if matched is not None:
            result.window_id = int(matched["window_id"])
            result.overlay_key = matched.get("overlay_key")
            result.mapped = True
            TRACKED_PIDS[proc.pid]["window_id"] = result.window_id
            break
        if new_keys:
            key = max(new_keys, key=lambda item: int(item.rsplit(".", 1)[-1]))
            result.overlay_key = key
            result.mapped = True
            if mapped_window is not None:
                result.window_id = int(mapped_window["window_id"])
                TRACKED_PIDS[proc.pid]["window_id"] = result.window_id
            else:
                for window in windows:
                    if window.get("overlay_key") == key:
                        result.window_id = int(window["window_id"])
                        TRACKED_PIDS[proc.pid]["window_id"] = result.window_id
                        break
            break
    else:
        result.notes.append("window not detected before timeout")
        return result

    if result.overlay_key and loc != DOCK_DASHBOARD:
        dock = dock_overlay(result.overlay_key, loc)
        result.docked = bool(dock.get("docked"))
        if not dock.get("ok"):
            result.notes.append(str(dock.get("error") or "dock overlay failed"))
        elif loc == DOCK_WORLD:
            _place_launched_window(
                result,
                place_ref=place_ref,
                relative_position=rel,
                explicit_xyz=explicit_xyz,
                x=x,
                y=y,
                z=z,
                gap_m=gap_m,
                restore_previous_window=restore_previous_window,
            )
    elif loc == DOCK_DASHBOARD:
        result.notes.append("left in dashboard")
    return result


def _place_launched_window(
    result: LaunchResult,
    *,
    place_ref: dict[str, Any] | None,
    relative_position: str | None,
    explicit_xyz: bool,
    x: float | None,
    y: float | None,
    z: float | None,
    gap_m: float,
    restore_previous_window: bool,
) -> None:
    overlay_key = result.overlay_key
    if not overlay_key:
        return
    translation: dict[str, float] | None = None
    rotation: dict[str, float] | None = None
    if explicit_xyz:
        translation = {"x": float(x or 0.0), "y": float(y or 0.0), "z": float(z or 0.0)}
        if place_ref and isinstance(place_ref.get("orientation"), dict):
            rotation = place_ref["orientation"]
    elif relative_position:
        if place_ref is None:
            result.placement_warning = "no reference overlay for relative placement"
        else:
            translation = relative_window_translation(place_ref, relative_position, gap_m)
            if isinstance(place_ref.get("orientation"), dict):
                rotation = place_ref["orientation"]
    restore_key = None
    if (
        restore_previous_window
        and result.previous_overlay_key
        and result.previous_overlay_key != overlay_key
    ):
        restore_key = result.previous_overlay_key
    if translation is None and restore_key is None:
        return
    placed = apply_floating_placement(
        overlay_key,
        translation=translation,
        rotation=rotation,
        restore_overlay_key=restore_key,
    )
    result.placement = placed
    if not placed.get("ok"):
        result.placement_warning = str(placed.get("hint") or placed.get("error") or "placement failed")


def close_window(
    pid: int | None = None,
    window_id: int | None = None,
) -> dict[str, Any]:
    notes: list[str] = []
    if window_id is None and pid is not None:
        tracked = TRACKED_PIDS.get(pid) or {}
        window_id = tracked.get("window_id")
        if window_id is None:
            for window in list_windows():
                if window.get("pid") == pid:
                    window_id = int(window["window_id"])
                    break
    closed_via = None
    if window_id is not None:
        try:
            if send_wm_delete(int(window_id)):
                closed_via = "WM_DELETE_WINDOW"
            else:
                notes.append("WM_DELETE_WINDOW unavailable")
        except Exception:
            notes.append("WM_DELETE_WINDOW unavailable")
    if pid is not None:
        try:
            os.kill(pid, signal.SIGTERM)
            closed_via = closed_via or "SIGTERM"
        except ProcessLookupError:
            notes.append("pid already exited")
        except PermissionError:
            notes.append("SIGTERM not permitted")
        TRACKED_PIDS.pop(pid, None)
    if closed_via is None:
        return {"ok": False, "notes": notes or ["no pid or window_id provided"]}
    return {
        "ok": True,
        "pid": pid,
        "window_id": window_id,
        "closed_via": closed_via,
        "notes": notes,
    }


def gamescope_windows_snapshot() -> list[GamescopeWindow]:
    root = xprop_root("GAMESCOPE_FOCUSABLE_WINDOWS")
    return parse_focusable_windows(root.get("GAMESCOPE_FOCUSABLE_WINDOWS"))
