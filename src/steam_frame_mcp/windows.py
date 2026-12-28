"""Launch and close floating X11 apps on DISPLAY=:0 without poking Gamescope properties."""

from __future__ import annotations

import os
import signal
import subprocess
import time
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

from steam_frame_mcp.daemon_client import DaemonClient, DaemonError
from steam_frame_mcp.dashboard_cdp import (
    DEFAULT_GAP_M,
    inspect_floating_window,
    normalize_position,
    normalize_window_scale,
    overlay_rotation,
    pick_visible_gamescope_overlay,
    place_floated_window,
    resize_window_with_retry,
    resolve_placement_pose,
    switch_dashboard_overlay,
    verify_live_placement,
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
from steam_frame_mcp.x11util import send_wm_delete, xprop_root, xprop_window

# PIDs launched through this process, used by close_window.
TRACKED_PIDS: dict[int, dict[str, Any]] = {}

DOCK_WORLD = "world"
DOCK_LEFT = "lefthand"
DOCK_RIGHT = "righthand"
DOCK_DASHBOARD = "dashboard"
DOCK_LOCATIONS = (DOCK_WORLD, DOCK_LEFT, DOCK_RIGHT, DOCK_DASHBOARD)
# systemui docking.location enum for a window floating in World.
WORLD_DOCK_ENUM = 4
FLOAT_WAIT_S = 2.0
FLOAT_POLL_S = 0.04

DOCK_ALIASES = {
    "undock": DOCK_WORLD,
    "float": DOCK_WORLD,
    "world": DOCK_WORLD,
    "lefthand": DOCK_LEFT,
    "left_hand": DOCK_LEFT,
    "left": DOCK_LEFT,
    "righthand": DOCK_RIGHT,
    "right_hand": DOCK_RIGHT,
    "right": DOCK_RIGHT,
    "dock": DOCK_DASHBOARD,
    "dashboard": DOCK_DASHBOARD,
}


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
    resize: dict[str, Any] | None = None
    resize_warning: str | None = None


def _vrcmd_overlays() -> list[OverlayInfo]:
    """Fresh overlay listing from `vrcmd --overlays` (includes overlay names)."""
    vrcmd = vrcmd_path()
    if not vrcmd:
        return []
    proc = run_cmd([vrcmd, "--overlays"], env=vrcmd_lib_env(), timeout_s=8.0)
    if proc.returncode != 0:
        return []
    return parse_vrcmd_overlays(proc.stdout)


def daemon_overlays(state: Mapping[str, Any] | None) -> list[OverlayInfo] | None:
    """Overlay list from a daemon get_spatial_state result, or None if absent."""
    if not isinstance(state, Mapping) or not isinstance(state.get("overlays"), list):
        return None
    overlays: list[OverlayInfo] = []
    for raw in state["overlays"]:
        if not isinstance(raw, Mapping):
            continue
        key = str(raw.get("key") or "")
        if not key:
            continue
        flags = raw.get("flags")
        width_m = raw.get("width_m")
        overlays.append(
            OverlayInfo(
                key=key,
                name=str(raw.get("name") or ""),
                visible=bool(raw.get("visible")),
                flags=flags if isinstance(flags, int) else 0,
                width_m=float(width_m) if isinstance(width_m, (int, float)) else None,
            )
        )
    return overlays


def live_overlays(
    prefer_daemon: bool = True,
    state: Mapping[str, Any] | None = None,
) -> list[OverlayInfo]:
    """Live overlays, preferring frame-vr-daemon (~1 ms) over spawning vrcmd (~35 ms).

    The daemon refreshes its external overlay-key list from `vrcmd --overlays` at
    most every 10 s, so a brand-new overlay can be missing there briefly. Callers
    that wait for a newly created overlay (launch_floating_app) pass
    prefer_daemon=False. ``state`` reuses an already-fetched daemon state.
    """
    if prefer_daemon:
        overlays = daemon_overlays(state if state is not None else _spatial_state())
        if overlays:
            return overlays
    overlays = _vrcmd_overlays()
    names_missing = any(not item.name for item in overlays)
    if names_missing or not overlays:
        by_key = {item.key: item for item in overlays}
        for item in daemon_overlays(_spatial_state()) or []:
            if item.key in by_key:
                if not by_key[item.key].name and item.name:
                    by_key[item.key].name = item.name
            else:
                overlays.append(item)
                by_key[item.key] = item
    return overlays


def list_windows(
    overlays: list[OverlayInfo] | None = None,
    *,
    prefer_daemon: bool = True,
) -> list[dict[str, Any]]:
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
    if overlays is None:
        overlays = live_overlays(prefer_daemon=prefer_daemon)
    match_windows_to_overlays(windows, overlays=overlays)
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
    value = DOCK_ALIASES.get(value, value)
    if value not in DOCK_LOCATIONS:
        raise ValueError(
            f"dock_location must be one of {', '.join(DOCK_LOCATIONS)}"
        )
    return value


def dock_overlay(
    overlay_key: str,
    location: str = DOCK_WORLD,
    *,
    allow_dashboard: bool = False,
) -> dict[str, Any]:
    """Float or re-dock a Gamescope overlay via vrcmd --dock-overlay.

    Dashboard is a no-op by default so launch_floating_app can leave a newly
    spawned window on the dashboard tab. Pass allow_dashboard=True to invoke
    ``vrcmd --dock-overlay dashboard <overlay_key>`` (re-dock an existing window).
    """
    loc = normalize_dock_location(location)
    if loc == DOCK_DASHBOARD and not allow_dashboard:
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
    return {"ok": True, "docked": loc != DOCK_DASHBOARD, "dock_location": loc}


def is_world_floating(inspected: Mapping[str, Any] | None) -> bool:
    """True when systemui reports the floating component docked in World (4).

    OpenVR keeps reporting transform_type "DashboardTab" for World-floated
    Gamescope overlays, so only systemui's dock_location is reliable here.
    """
    if not inspected or not inspected.get("ok"):
        return False
    try:
        return int(inspected.get("dock_location")) == WORLD_DOCK_ENUM
    except (TypeError, ValueError):
        return False


def ensure_world_floating(
    overlay_key: str,
    *,
    port: int | None = None,
    wait_s: float = FLOAT_WAIT_S,
    poll_s: float = FLOAT_POLL_S,
    dock: bool = True,
) -> dict[str, Any]:
    """Undock a dashboard-docked Gamescope window to World and wait for it to float.

    Returns {ok, already_floating, undocked}; ok is False when the window could
    not be floated (or CDP is unavailable, in which case ``hint`` is set).
    Pass dock=False when the caller already issued the World undock; the window
    is then only polled until it floats.
    """
    inspected = inspect_floating_window(overlay_key, port=port)
    if is_world_floating(inspected):
        return {"ok": True, "already_floating": True, "undocked": False}
    if inspected.get("hint"):
        return {
            "ok": False,
            "already_floating": False,
            "undocked": False,
            "error": inspected.get("error"),
            "hint": inspected["hint"],
        }
    docked = dock_overlay(overlay_key, DOCK_WORLD) if dock else {"ok": True}
    if not docked.get("ok"):
        return {
            "ok": False,
            "already_floating": False,
            "undocked": False,
            "error": str(docked.get("error") or "vrcmd --dock-overlay world failed"),
        }
    deadline = time.monotonic() + max(0.0, wait_s)
    while True:
        inspected = inspect_floating_window(overlay_key, port=port)
        if is_world_floating(inspected):
            return {"ok": True, "already_floating": False, "undocked": True}
        if inspected.get("hint") or time.monotonic() >= deadline:
            out: dict[str, Any] = {
                "ok": False,
                "already_floating": False,
                "undocked": True,
                "error": str(inspected.get("error") or "floating component not found"),
            }
            if inspected.get("hint"):
                out["hint"] = inspected["hint"]
            return out
        time.sleep(poll_s)


def _new_window_overlay_keys(current_keys: Sequence[str], before_keys: set[str]) -> list[str]:
    return [
        key
        for key in current_keys
        if is_gamescope_window_overlay(key) and key not in before_keys
    ]


def _snapshot_window_overlay_keys(
    windows: Sequence[dict[str, Any]],
    overlays: Sequence[OverlayInfo],
) -> set[str]:
    keys = {item.key for item in overlays}
    for item in windows:
        key = item.get("overlay_key")
        if isinstance(key, str) and is_gamescope_window_overlay(key):
            keys.add(key)
    return keys


def _spatial_state() -> dict[str, Any]:
    try:
        state = DaemonClient().call("get_spatial_state")
    except DaemonError:
        return {}
    return state if isinstance(state, dict) else {}


def launch_floating_app(
    command: Sequence[str],
    timeout_s: float = 8.0,
    poll_interval_s: float = 0.05,
    dock_location: str = DOCK_WORLD,
    position: str | None = None,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    gap_m: float = DEFAULT_GAP_M,
    relative_to: str | None = None,
    restore_previous_window: bool = True,
    scale: float | None = None,
) -> LaunchResult:
    if not command:
        raise ValueError("command is required")
    loc = normalize_dock_location(dock_location)
    pos = normalize_position(position)
    norm_scale = normalize_window_scale(scale)
    argv = resolve_launch_command(command)
    env = os.environ.copy()
    env["DISPLAY"] = ":0"
    # Do not set or rewrite GAMESCOPE_* / STEAM_GAME properties.
    # One fresh vrcmd listing serves both the window match and the key snapshot.
    before_overlays = live_overlays(prefer_daemon=False)
    before_windows = list_windows(before_overlays)
    before_ids = {item["window_id"] for item in before_windows}
    before_keys = _snapshot_window_overlay_keys(before_windows, before_overlays)
    before_state = _spatial_state()
    reference = pick_visible_gamescope_overlay(
        before_state, before_windows, relative_to=relative_to
    )
    proc = subprocess.Popen(  # noqa: S603
        argv,
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    TRACKED_PIDS[proc.pid] = {"command": argv, "window_id": None}
    previous_key = None
    if isinstance(reference, dict) and reference.get("key"):
        previous_key = str(reference["key"])
    result = LaunchResult(
        pid=proc.pid,
        command=argv,
        dock_location=loc,
        previous_overlay_key=previous_key,
    )
    if argv != list(command):
        result.notes.append("resolved via flatpak")
    deadline = time.monotonic() + timeout_s
    while True:
        # Fresh vrcmd listing once per pass: the daemon key cache can lag new overlays.
        overlays = live_overlays(prefer_daemon=False)
        windows = list_windows(overlays)
        overlay_keys = [item.key for item in overlays]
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
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            result.notes.append("window not detected before timeout")
            return result
        time.sleep(min(poll_interval_s, remaining))

    if result.overlay_key and loc != DOCK_DASHBOARD:
        dock = dock_overlay(result.overlay_key, loc)
        result.docked = bool(dock.get("docked"))
        if not dock.get("ok"):
            result.notes.append(str(dock.get("error") or "dock overlay failed"))
        elif loc == DOCK_WORLD:
            _apply_world_placement(
                result,
                reference=reference,
                position=pos,
                x=x,
                y=y,
                z=z,
                gap_m=gap_m,
                relative_to=relative_to,
                restore_previous_window=restore_previous_window,
                state=before_state,
                windows=before_windows,
            )
    elif loc == DOCK_DASHBOARD:
        result.notes.append("left in dashboard")
    if norm_scale is not None and result.overlay_key:
        resized = resize_window_with_retry(result.overlay_key, scale=norm_scale)
        result.resize = resized
        if not resized.get("ok"):
            warning = str(resized.get("hint") or resized.get("error") or "window resize failed")
            result.resize_warning = warning
            result.notes.append(warning)
    return result


def _apply_world_placement(
    result: LaunchResult,
    *,
    reference: dict[str, Any] | None,
    position: str | None,
    x: float | None,
    y: float | None,
    z: float | None,
    gap_m: float,
    relative_to: str | None,
    restore_previous_window: bool,
    state: dict[str, Any],
    windows: Sequence[dict[str, Any]],
) -> None:
    overlay_key = result.overlay_key
    if not overlay_key:
        return
    restore_key = None
    if restore_previous_window:
        restore_key = result.previous_overlay_key
        if restore_key == overlay_key:
            restore_key = None
    live_state = _spatial_state()
    if live_state.get("overlays"):
        state = live_state
    try:
        pose = resolve_placement_pose(
            state=state,
            position=position,
            relative_to=relative_to,
            gap_m=gap_m,
            x=x,
            y=y,
            z=z,
            windows=windows,
            default_ref=reference,
            target_overlay_key=overlay_key,
        )
    except ValueError as exc:
        result.placement_warning = str(exc)
        result.notes.append(str(exc))
        return
    translation = pose.get("translation")
    rotation = pose.get("rotation")
    if rotation is None and reference is not None:
        rotation = overlay_rotation(reference)
    # launch_floating_app already undocked this overlay to World.
    floated = ensure_world_floating(overlay_key, dock=not result.docked)
    if not floated.get("ok") and not floated.get("hint"):
        warning = str(floated.get("error") or "could not float window to world")
        result.placement_warning = warning
        result.notes.append(warning)
        if restore_key:
            switch_dashboard_overlay(restore_key)
        return
    placed = place_floated_window(
        overlay_key,
        translation=translation,
        rotation=rotation,
        restore_overlay_key=restore_key,
    )
    if floated.get("undocked"):
        placed["auto_undocked"] = True
    result.placement = placed
    if placed.get("ok"):
        placed.update(
            verify_live_placement(
                _spatial_state(), overlay_key, pose.get("relative_to") or restore_key
            )
        )
        restored = placed.get("restored_overlay_key")
        if restored:
            result.notes.append(f"restored dashboard overlay {restored}")
        return
    if restore_key:
        switched = switch_dashboard_overlay(restore_key)
        if switched.get("ok"):
            placed["restored_overlay_key"] = restore_key
            result.notes.append(f"restored dashboard overlay {restore_key}")
    warning = str(placed.get("hint") or placed.get("error") or "cdp placement unavailable")
    result.placement_warning = warning
    result.notes.append(warning)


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
