"""MCP tool handlers. Kept as plain functions so unit tests can call them directly."""

from __future__ import annotations

import asyncio
import base64
import functools
import shutil
import time
from collections.abc import Sequence
from pathlib import Path
from typing import Any, Literal

from steam_frame_mcp.arcturus import toggle_arcturus_vision as toggle_arcturus_vision_impl
from steam_frame_mcp.audio import control_volume as control_audio_volume
from steam_frame_mcp.battery import get_battery_status as get_battery_status_impl
from steam_frame_mcp.capture import capture_screen as capture_screen_impl
from steam_frame_mcp.capture import (
    capture_v4l2_png,
    default_fov_path,
    png_is_blank,
    read_png_rgba,
)
from steam_frame_mcp.capture import record_clip as record_clip_impl
from steam_frame_mcp.daemon_client import DaemonClient, DaemonError
from steam_frame_mcp.dashboard_cdp import (
    DEFAULT_GAP_M,
    PLACEMENT_RETRY_S,
    inspect_floating_window,
    normalize_window_scale,
    place_floated_window,
    resolve_placement_pose,
    switch_dashboard_overlay,
    verify_live_placement,
)
from steam_frame_mcp.dashboard_cdp import control_dashboard as control_dashboard_cdp
from steam_frame_mcp.dashboard_cdp import resize_floating_window as resize_floating_window_cdp
from steam_frame_mcp.dashboard_cdp import toggle_window_curvature as toggle_window_curvature_cdp
from steam_frame_mcp.depth import measure_stereo_depth, unlink_quiet
from steam_frame_mcp.fov import (
    add_vec,
    annotate_fov_png,
    cropped_16_9_for_source,
    maybe_downscale_png,
    project_world_point_to_fov,
    scale_laser_2d,
    uses_screenshot_fov,
)
from steam_frame_mcp.freeze import (
    KIND_ALL,
    KIND_CALLOUT,
    KIND_MODEL,
    KIND_SNAPSHOT,
    KIND_WINDOW,
    frozen_windows,
    ident_text,
    is_all_target,
    is_window_frozen,
    mark_window_frozen,
    normalize_kind,
)
from steam_frame_mcp.health import health_check as health_check_impl
from steam_frame_mcp.input_ei import input_action as input_action_impl
from steam_frame_mcp.kde_monitors import kde_monitors as kde_monitors_impl
from steam_frame_mcp.model_convert import resolve_model_source
from steam_frame_mcp.parsers import OverlayInfo
from steam_frame_mcp.power import performance_mode as performance_mode_impl
from steam_frame_mcp.settings import (
    resolve_auto_bubble,
    resolve_auto_cursor,
    resolve_capture_preferences,
    stored_capture_preferences,
)
from steam_frame_mcp.settings import set_capture_preferences as store_prefs
from steam_frame_mcp.shutter import HAPTIC_DURATION_US, play_shutter_sound
from steam_frame_mcp.snapshots import (
    MAX_SNAPSHOTS,
    build_frozen_snapshot,
    coerce_uv_points,
    extract_hmd_pose,
    get_store,
    new_snapshot_id,
)
from steam_frame_mcp.snapshots import project_points as project_snapshot_points_impl
from steam_frame_mcp.snapshots import project_region as project_snapshot_region_impl
from steam_frame_mcp.spatial import (
    CURSOR_STATUS,
    WORLD_POSE_PARENT_CLEARED_ONLY,
    WORLD_POSE_UNCHANGED,
    Chaperone,
    Panel,
    Vec3,
    cursor_first_sequence,
    matrix_from_pose,
    normalize_controllers,
    park_beside_panel,
    world_xf_for_freeze,
)
from steam_frame_mcp.window_follow import (
    FOLLOW_HMD,
    FOLLOW_WORLD,
    apply_window_follow,
    normalize_follow,
    resolve_head_offset,
)
from steam_frame_mcp.windows import (
    DOCK_DASHBOARD,
    _spatial_state,
    daemon_overlays,
    ensure_world_floating,
    live_overlays,
    normalize_dock_location,
)
from steam_frame_mcp.windows import close_window as close_window_impl
from steam_frame_mcp.windows import dock_overlay as dock_overlay_impl
from steam_frame_mcp.windows import launch_floating_app as launch_floating_app_impl
from steam_frame_mcp.windows import list_windows as list_windows_impl

_CLIENT: DaemonClient | None = None
_BUBBLE_KINDS = {"reply", "thought", "typing"}
_AUTO_CURSOR_THOUGHT_TTL_S = 3.0


def get_client() -> DaemonClient:
    global _CLIENT
    if _CLIENT is None:
        _CLIENT = DaemonClient()
    return _CLIENT


def set_client(client: DaemonClient | None) -> None:
    global _CLIENT
    _CLIENT = client


def _daemon_call(
    method: str,
    params: dict[str, Any] | None = None,
    timeout_s: float | None = None,
) -> dict[str, Any]:
    try:
        result = get_client().call(method, params, timeout_s=timeout_s)
        return result if isinstance(result, dict) else {"result": result}
    except DaemonError as exc:
        return {"ok": False, "error": str(exc)}


def _is_cursor_overlay(key: str) -> bool:
    return key == "steam.frame.mcp.cursor" or ".cursor." in key or key.endswith(".cursor")


def _is_helper_overlay(key: str) -> bool:
    return (
        _is_cursor_overlay(key)
        or key == "steam.frame.mcp.scenegraph"
        or key == "steam.frame.mcp.cursor_bubbles"
        or key == "steam.frame.mcp.toast"
    )


def _spatial_from_state(
    state: dict[str, Any],
) -> tuple[Vec3, list[Panel], Chaperone, list | None]:
    hmd = state.get("hmd") or {}
    pos = hmd.get("position") or {}
    hmd_position = Vec3(float(pos.get("x", 0)), float(pos.get("y", 1.6)), float(pos.get("z", 0)))
    hmd_matrix = matrix_from_pose(hmd)
    panels: list[Panel] = []
    seen: set[str] = set()
    for overlay in state.get("overlays") or []:
        if not overlay.get("visible", True):
            continue
        key = str(overlay.get("key", ""))
        if _is_helper_overlay(key):
            continue
        pose = (overlay.get("pose") or {}).get("position") or {}
        default_width = 0.45 if "callout" in key else 0.28 if "object" in key else 1.0
        panels.append(
            Panel(
                key=key,
                position=Vec3(
                    float(pose.get("x", 0)),
                    float(pose.get("y", 0)),
                    float(pose.get("z", 0)),
                ),
                width_m=float(overlay.get("width_m") or default_width),
            )
        )
        seen.add(key)
    for drawing in state.get("drawings") or []:
        drawing_id = str(drawing.get("id") or "")
        key = str(drawing.get("overlay_key") or (f"steam.frame.mcp.{drawing_id}" if drawing_id else ""))
        if not key or key in seen or _is_helper_overlay(key):
            continue
        pose = drawing.get("position") or {}
        kind = str(drawing.get("kind") or "callout")
        default_width = 0.45 if kind == "callout" else 0.28
        panels.append(
            Panel(
                key=key,
                position=Vec3(
                    float(pose.get("x", 0)),
                    float(pose.get("y", 0)),
                    float(pose.get("z", 0)),
                ),
                width_m=float(drawing.get("width_m") or default_width),
            )
        )
        seen.add(key)
    for model in state.get("models") or []:
        model_id = str(model.get("id") or "")
        key = f"steam.frame.mcp.model.{model_id}" if model_id else ""
        if not key or key in seen:
            continue
        scale = model.get("scale")
        if isinstance(scale, (list, tuple)) and scale:
            width = max(float(v) for v in scale)
        else:
            width = float(scale or 0.2)
        panels.append(
            Panel(
                key=key,
                position=Vec3(
                    float(model.get("x", 0)),
                    float(model.get("y", 0)),
                    float(model.get("z", 0)),
                ),
                width_m=width,
            )
        )
        seen.add(key)
    chap = state.get("chaperone") or {}
    chaperone = Chaperone(
        min_x=float(chap.get("min_x", -1)),
        max_x=float(chap.get("max_x", 1)),
        min_z=float(chap.get("min_z", -1)),
        max_z=float(chap.get("max_z", 1)),
        floor_y=float(chap.get("floor_y", 0)),
        play_width=float(chap.get("play_width", 2)),
        play_depth=float(chap.get("play_depth", 2)),
        valid=bool(chap.get("valid", True)),
    )
    return hmd_position, panels, chaperone, hmd_matrix


def _overlay_pose(state: dict[str, Any], overlay_key: str | None) -> tuple[Vec3, float] | None:
    if not overlay_key:
        return None
    for overlay in state.get("overlays") or []:
        if str(overlay.get("key") or "") != overlay_key:
            continue
        pose = (overlay.get("pose") or {}).get("position") or {}
        return (
            Vec3(float(pose.get("x", 0)), float(pose.get("y", 1.4)), float(pose.get("z", -1))),
            float(overlay.get("width_m") or 1.0),
        )
    return None


def _listed_windows() -> list[dict[str, Any]]:
    try:
        return list_windows_impl()
    except OSError:
        return []


def _overlay_key_for_window(pid: int | None, window_id: int | None) -> str | None:
    for window in _listed_windows():
        if window_id is not None and window.get("window_id") == window_id:
            key = window.get("overlay_key")
            return str(key) if key else None
        if pid is not None and window.get("pid") == pid:
            key = window.get("overlay_key")
            return str(key) if key else None
    return None


def _focused_overlay_key() -> str | None:
    for window in _listed_windows():
        if window.get("focused") and window.get("overlay_key"):
            return str(window["overlay_key"])
    return None


def _vec3_from_mapping(data: Any) -> Vec3 | None:
    if not isinstance(data, dict):
        return None
    try:
        return Vec3(float(data["x"]), float(data["y"]), float(data["z"]))
    except (KeyError, TypeError, ValueError):
        return None


def _spawn_status(source: str) -> str:
    name = Path(str(source or "")).name or str(source or "model")
    stem = Path(name).stem if "." in name else name
    label = stem or "model"
    return f"Spawning {label}"


def _resolve_status_text(status: str | None, default: str) -> str | None:
    """Explicit non-empty status wins; empty string suppresses; else auto_bubble default."""
    if status is not None:
        text = str(status).strip()
        return text or None
    if resolve_auto_bubble():
        return default
    return None


def _emit_status_bubble(status: str | None, default: str) -> tuple[str | None, dict[str, Any] | None]:
    """Best-effort thought bubble. Never raises into the primary tool action."""
    text = _resolve_status_text(status, default)
    if not text:
        return None, None
    try:
        shown = cursor_bubble(text, kind="thought", ttl_s=_AUTO_CURSOR_THOUGHT_TTL_S)
    except Exception:
        return text, None
    if shown.get("ok"):
        return text, shown
    return text, None


def _attach_status(
    result: dict[str, Any],
    text: str | None,
    bubble: dict[str, Any] | None,
) -> dict[str, Any]:
    if text:
        result["status"] = text
    if bubble:
        result["bubbles"] = bubble.get("bubbles")
        result["active_count"] = bubble.get("active_count")
    return result


_STILL_DOCKED_HINT = (
    "window is still docked; float it first with dock_window(..., location=\"world\")"
)


def _hint_if_still_docked(result: dict[str, Any]) -> dict[str, Any]:
    """Keep 'floating component not found' and hint that the window can be floated."""
    blobs = (
        str(result.get("error") or ""),
        str(result.get("hint") or ""),
        str(result.get("detach_warning") or ""),
    )
    if any("floating component not found" in blob.lower() for blob in blobs):
        result.setdefault("hint", _STILL_DOCKED_HINT)
    return result


def _avatar_glide(
    status: str,
    *,
    move_cursor: bool | None = None,
    point: Vec3 | None = None,
    overlay_key: str | None = None,
    thought: str | None = None,
) -> dict[str, Any] | None:
    """Glide the agent cursor avatar. Honors auto_cursor preference.

    Thought bubbles are opt-in here; spatial tools piggyback status via cursor_bubble.
    """
    if not resolve_auto_cursor(move_cursor):
        return None
    params: dict[str, Any] = {"status": status, "duration_s": 0.4}
    if thought:
        params["thought"] = thought
        params["thought_ttl_s"] = _AUTO_CURSOR_THOUGHT_TTL_S
    state = _daemon_call("get_spatial_state")
    if "error" not in state:
        hmd, panels, chaperone, hmd_matrix = _spatial_from_state(state)
        parked: Vec3 | None = point
        overlay = _overlay_pose(state, overlay_key)
        if overlay is not None:
            parked = park_beside_panel(overlay[0], overlay[1], hmd, hmd_matrix)
        if parked is None:
            parked = cursor_first_sequence(None, hmd, panels, chaperone, hmd_matrix).point
        params.update(parked.as_dict())
    result = _daemon_call("cursor_glide", params)
    result.setdefault("status", status)
    result.setdefault("move_cursor", True)
    return result


def health_check() -> dict[str, Any]:
    return health_check_impl(get_client())


def get_battery_status() -> dict[str, Any]:
    """Read headset and peripheral battery status from Linux sysfs. Read-only."""
    return get_battery_status_impl()


def toggle_arcturus_vision(enabled: bool | None = None) -> dict[str, Any]:
    """Turn Arcturus Vision night vision on/off (None toggles). Off is color passthrough."""
    return toggle_arcturus_vision_impl(enabled)


def performance_mode(mode: str | None = None, status: str | None = None) -> dict[str, Any]:
    """Get or set Steam Frame Playtime / Performance via Steam CEF, with steamosctl fallback.

    Omit mode for a read-only get. Reads skip auto-bubble unless status is passed.
    Mutations piggyback a thought bubble ("Setting performance mode" by default).
    """
    mutating = mode is not None
    if mutating or status is not None:
        status_text, bubble = _emit_status_bubble(status, "Setting performance mode")
    else:
        status_text, bubble = None, None
    result = performance_mode_impl(mode)
    if mutating or status is not None:
        return _attach_status(result, status_text, bubble)
    return result


def _overlay_rows(overlays: Sequence[OverlayInfo], *, pixel_size: bool) -> list[dict[str, Any]]:
    return [
        {
            "key": item.key,
            "visible": item.visible,
            "width_px": item.width_px if pixel_size else None,
            "height_px": item.height_px if pixel_size else None,
            "flags": item.flags,
            "width_m": item.width_m,
        }
        for item in overlays
    ]


def get_spatial_state() -> dict[str, Any]:
    state = _daemon_call("get_spatial_state")
    # Reuse the daemon's overlay list (one daemon call, no vrcmd spawn). The daemon
    # does not report pixel sizes, so width_px/height_px are None on that path.
    daemon_list = daemon_overlays(state)
    if daemon_list:
        windows = list_windows_impl(daemon_list)
        overlays_cli = _overlay_rows(daemon_list, pixel_size=False)
    else:
        fresh = live_overlays(prefer_daemon=False)
        windows = list_windows_impl(fresh)
        overlays_cli = _overlay_rows(fresh, pixel_size=True)
    if "error" in state and not state.get("overlays"):
        state = {"ok": False, "error": state.get("error"), "overlays": []}
    state["controllers"] = normalize_controllers(state.get("controllers"))
    for window in windows:
        window["frozen"] = is_window_frozen(window.get("overlay_key"), window.get("window_id"))
    for overlay in state.get("overlays") or []:
        if isinstance(overlay, dict):
            overlay["frozen"] = is_window_frozen(overlay.get("key"))
    state["gamescope_windows"] = windows
    state["vrcmd_overlays"] = overlays_cli
    return state


def list_windows() -> dict[str, Any]:
    windows = list_windows_impl()
    for window in windows:
        window["frozen"] = is_window_frozen(window.get("overlay_key"), window.get("window_id"))
    return {"ok": True, "windows": windows, "count": len(windows)}


def launch_floating_app(
    command: Sequence[str] | str,
    timeout_s: float = 8.0,
    dock_location: str = "world",
    move_cursor: bool | None = None,
    position: str | None = None,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    gap_m: float = DEFAULT_GAP_M,
    relative_to: str | None = None,
    restore_previous_window: bool = True,
    follow: str = "world",
    offset_x: float | None = None,
    offset_y: float | None = None,
    offset_z: float | None = None,
    scale: float | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    if isinstance(command, str):
        argv = command.split()
    else:
        argv = list(command)
    try:
        follow_mode = normalize_follow(follow)
        norm_scale = normalize_window_scale(scale)
    except ValueError as exc:
        return {"ok": False, "error": str(exc)}
    following = follow_mode != FOLLOW_WORLD
    launch_x, launch_y, launch_z = x, y, z
    launch_position = position
    if following:
        # Float to world first, then native-parent to /user/head in one CDP call.
        dock_location = "world"
        launch_x = launch_y = launch_z = None
        launch_position = None
    use_cursor = resolve_auto_cursor(move_cursor)
    status_text, bubble = _emit_status_bubble(status, "Launching window")
    avatar = _avatar_glide(status_text or "Launching window", move_cursor=use_cursor)
    result = launch_floating_app_impl(
        argv,
        timeout_s=timeout_s,
        dock_location=dock_location,
        position=launch_position,
        x=launch_x,
        y=launch_y,
        z=launch_z,
        gap_m=gap_m,
        relative_to=relative_to,
        restore_previous_window=restore_previous_window,
        scale=norm_scale,
    )
    parked = None
    if use_cursor and result.overlay_key:
        parked = _avatar_glide(
            "Launching window", move_cursor=True, overlay_key=result.overlay_key
        )
    out: dict[str, Any] = {
        "ok": True,
        "pid": result.pid,
        "command": result.command,
        "overlay_key": result.overlay_key,
        "window_id": result.window_id,
        "mapped": result.mapped,
        "dock_location": result.dock_location,
        "docked": result.docked,
        "notes": result.notes,
        "move_cursor": use_cursor,
        "previous_overlay_key": result.previous_overlay_key,
        "restore_previous_window": bool(restore_previous_window and dock_location == "world"),
    }
    if result.placement is not None:
        out["placement"] = result.placement
    if result.placement_warning:
        out["placement_warning"] = result.placement_warning
    if result.resize is not None:
        out["resize"] = result.resize
        if result.resize.get("ok") and "scale" in result.resize:
            out["scale"] = result.resize["scale"]
    if result.resize_warning:
        out["resize_warning"] = result.resize_warning
    out["follow"] = follow_mode
    if following and result.overlay_key:
        offset = resolve_head_offset(
            offset_x=offset_x, offset_y=offset_y, offset_z=offset_z, x=x, y=y, z=z
        )
        attached = apply_window_follow(
            result.overlay_key, follow_mode, offset=offset, retry_s=PLACEMENT_RETRY_S
        )
        out["follow"] = attached.get("follow", follow_mode)
        out["follow_offset"] = offset.as_dict()
        out["sParentDevice"] = attached.get("sParentDevice")
        xf = attached.get("xfTransform") or attached.get("new_xf")
        if xf is not None:
            out["xfTransform"] = xf
        if not attached.get("ok"):
            warning = str(attached.get("hint") or attached.get("error") or "hmd parent attach failed")
            out["follow_warning"] = warning
    if parked or avatar:
        out["cursor"] = parked or avatar
    return _attach_status(out, status_text, bubble)


def move_floating_window(
    overlay_key: str,
    position: str | None = None,
    relative_to: str | None = None,
    gap_m: float = DEFAULT_GAP_M,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    dx: float | None = None,
    dy: float | None = None,
    dz: float | None = None,
    restore_overlay_key: str | None = None,
    follow: str | None = None,
    offset_x: float | None = None,
    offset_y: float | None = None,
    offset_z: float | None = None,
    scale: float | None = None,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Move (and optionally resize) an already-floating Gamescope window via vrwebhelper CDP."""
    status_text, bubble = _emit_status_bubble(status, "Moving window")
    if not overlay_key:
        return _attach_status({"ok": False, "error": "overlay_key is required"}, status_text, bubble)
    try:
        norm_scale = normalize_window_scale(scale)
    except ValueError as exc:
        return _attach_status({"ok": False, "error": str(exc)}, status_text, bubble)
    if is_window_frozen(overlay_key):
        return _attach_status(
            {
                "ok": False,
                "error": "window is frozen",
                "overlay_key": overlay_key,
                "frozen": True,
            },
            status_text,
            bubble,
        )
    floated = ensure_world_floating(overlay_key)
    if not floated.get("ok") and not floated.get("hint"):
        failed: dict[str, Any] = {
            "ok": False,
            "overlay_key": overlay_key,
            "error": str(floated.get("error") or "floating component not found"),
        }
        return _attach_status(_hint_if_still_docked(failed), status_text, bubble)
    follow_mode = None
    if follow is not None:
        try:
            follow_mode = normalize_follow(follow)
        except ValueError as exc:
            return _attach_status({"ok": False, "error": str(exc)}, status_text, bubble)
        if follow_mode == FOLLOW_HMD:
            offset = resolve_head_offset(
                offset_x=offset_x, offset_y=offset_y, offset_z=offset_z, x=x, y=y, z=z
            )
            attached = apply_window_follow(overlay_key, follow_mode, offset=offset)
            if norm_scale is not None and attached.get("ok"):
                resized = resize_floating_window_cdp(overlay_key, scale=norm_scale)
                attached["resize"] = resized
                if resized.get("ok") and "scale" in resized:
                    attached["scale"] = resized["scale"]
                elif not resized.get("ok"):
                    attached["resize_warning"] = str(
                        resized.get("hint") or resized.get("error") or "window resize failed"
                    )
            use_cursor = resolve_auto_cursor(move_cursor)
            attached["move_cursor"] = use_cursor
            if use_cursor:
                avatar = _avatar_glide(
                    status_text or "Moving window", move_cursor=True, overlay_key=overlay_key
                )
                if avatar:
                    attached["cursor"] = avatar
            return _attach_status(_hint_if_still_docked(attached), status_text, bubble)
    has_placement = bool(
        position
        or (x is not None and y is not None and z is not None)
        or dx is not None
        or dy is not None
        or dz is not None
    )
    pose: dict[str, Any] = {}
    state: dict[str, Any] = {}
    if follow_mode == FOLLOW_WORLD and not has_placement:
        moved = apply_window_follow(overlay_key, FOLLOW_WORLD)
    elif norm_scale is not None and not has_placement and follow_mode is None:
        moved = resize_floating_window_cdp(overlay_key, scale=norm_scale)
    else:
        state = _daemon_call("get_spatial_state")
        if "error" in state and not state.get("overlays"):
            state = {"overlays": []}
        try:
            pose = resolve_placement_pose(
                state=state,
                position=position,
                relative_to=relative_to,
                gap_m=gap_m,
                x=x,
                y=y,
                z=z,
                dx=dx,
                dy=dy,
                dz=dz,
                windows=_listed_windows(),
                target_overlay_key=overlay_key,
            )
        except ValueError as exc:
            return _attach_status({"ok": False, "error": str(exc)}, status_text, bubble)
        if follow_mode == FOLLOW_WORLD:
            moved = apply_window_follow(
                overlay_key,
                FOLLOW_WORLD,
                translation=pose.get("translation"),
                delta=pose.get("delta"),
                rotation=pose.get("rotation"),
            )
        else:
            if restore_overlay_key is None and floated.get("undocked"):
                # Undocking hid the dashboard tab; bring the reference desktop back.
                restore_overlay_key = pose.get("relative_to")
                if restore_overlay_key == overlay_key:
                    restore_overlay_key = None
            moved = place_floated_window(
                overlay_key,
                translation=pose.get("translation"),
                delta=pose.get("delta"),
                rotation=pose.get("rotation"),
                restore_overlay_key=restore_overlay_key,
            )
    moved["overlay_key"] = overlay_key
    if floated.get("undocked"):
        moved["auto_undocked"] = True
        if restore_overlay_key and not moved.get("ok"):
            if switch_dashboard_overlay(restore_overlay_key).get("ok"):
                moved["restored_overlay_key"] = restore_overlay_key
    if norm_scale is not None and moved.get("ok") and "scale" not in moved:
        resized = resize_floating_window_cdp(overlay_key, scale=norm_scale)
        moved["resize"] = resized
        if resized.get("ok") and "scale" in resized:
            moved["scale"] = resized["scale"]
        elif not resized.get("ok"):
            moved["resize_warning"] = str(
                resized.get("hint") or resized.get("error") or "window resize failed"
            )
    if moved.get("ok"):
        state = _spatial_state()
        reference_key = pose.get("relative_to") or relative_to or restore_overlay_key
        moved.update(verify_live_placement(state, overlay_key, reference_key))
    if pose.get("position"):
        moved["position"] = pose["position"]
    if pose.get("relative_to"):
        moved["relative_to"] = pose["relative_to"]
    if follow_mode is not None:
        moved["follow"] = follow_mode
    use_cursor = resolve_auto_cursor(move_cursor)
    moved["move_cursor"] = use_cursor
    if use_cursor:
        trans = None
        new_xf = moved.get("new_xf") if isinstance(moved.get("new_xf"), dict) else {}
        trans = _vec3_from_mapping(new_xf.get("translation") if isinstance(new_xf, dict) else None)
        if trans is None:
            trans = _vec3_from_mapping(pose.get("translation"))
        avatar = _avatar_glide(
            status_text or "Moving window", move_cursor=True, point=trans, overlay_key=overlay_key
        )
        if avatar:
            moved["cursor"] = avatar
    return _attach_status(_hint_if_still_docked(moved), status_text, bubble)


def resize_floating_window(
    overlay_key: str | None = None,
    window_id: int | None = None,
    scale: float | None = None,
    width_m: float | None = None,
    reset: bool = False,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Resize a Gamescope window via SteamVR's native frame.size.mainPanelHeightOverride.

    Pass scale (0.15..3.0, relative to vanilla default 1.0 = ~1.5 m tall / ~2.67 m wide
    at 16:9), width_m (target world width in meters, 0.25..6.0), or reset=True to
    restore vanilla size. Resolve by overlay_key or window_id.
    """
    default_status = "Resetting window size" if reset else "Resizing window"
    status_text, bubble = _emit_status_bubble(status, default_status)

    key = ident_text(overlay_key) or None
    match = None
    if key:
        match = _window_match(key)
    elif window_id is not None:
        match = _window_match(str(window_id))
    else:
        return _attach_status(
            {"ok": False, "error": "overlay_key or window_id is required"},
            status_text,
            bubble,
        )

    resolved_key = str((match or {}).get("overlay_key") or key or "")
    resolved_wid = (match or {}).get("window_id")
    if not isinstance(resolved_wid, int):
        resolved_wid = window_id if isinstance(window_id, int) else None
    if not resolved_key:
        missing: dict[str, Any] = {"ok": False, "error": "window not found"}
        if resolved_wid is not None:
            missing["window_id"] = resolved_wid
        return _attach_status(missing, status_text, bubble)

    if is_window_frozen(resolved_key, resolved_wid):
        return _attach_status(
            {
                "ok": False,
                "error": "window is frozen",
                "overlay_key": resolved_key,
                "frozen": True,
            },
            status_text,
            bubble,
        )

    resized = resize_floating_window_cdp(
        resolved_key, scale=scale, width_m=width_m, reset=reset
    )
    resized.setdefault("overlay_key", resolved_key)
    if resolved_wid is not None:
        resized.setdefault("window_id", resolved_wid)
    use_cursor = resolve_auto_cursor(move_cursor)
    resized["move_cursor"] = use_cursor
    if use_cursor and resized.get("ok"):
        avatar = _avatar_glide(
            status_text or default_status, move_cursor=True, overlay_key=resolved_key
        )
        if avatar:
            resized["cursor"] = avatar
    return _attach_status(resized, status_text, bubble)


def dock_window(
    overlay_key: str | None = None,
    window_id: int | None = None,
    location: str = "world",
    status: str | None = None,
) -> dict[str, Any]:
    """Dock or undock an already-open Gamescope window via vrcmd --dock-overlay."""
    try:
        loc = normalize_dock_location(location)
    except ValueError as exc:
        return {"ok": False, "error": str(exc)}
    default_status = "Docking window" if loc == DOCK_DASHBOARD else "Floating window"
    status_text, bubble = _emit_status_bubble(status, default_status)

    key = ident_text(overlay_key) or None
    match = None
    if key:
        match = _window_match(key)
    elif window_id is not None:
        match = _window_match(str(window_id))
    else:
        return _attach_status(
            {"ok": False, "error": "overlay_key or window_id is required"},
            status_text,
            bubble,
        )

    resolved_key = str((match or {}).get("overlay_key") or key or "")
    resolved_wid = (match or {}).get("window_id")
    if not isinstance(resolved_wid, int):
        resolved_wid = window_id if isinstance(window_id, int) else None
    if not resolved_key:
        missing: dict[str, Any] = {"ok": False, "error": "window not found"}
        if resolved_wid is not None:
            missing["window_id"] = resolved_wid
        return _attach_status(missing, status_text, bubble)

    docked = dock_overlay_impl(resolved_key, loc, allow_dashboard=True)
    out: dict[str, Any] = {
        "ok": bool(docked.get("ok")),
        "overlay_key": resolved_key,
        "window_id": resolved_wid,
        "dock_location": loc,
        "docked": bool(docked.get("docked")),
    }
    if docked.get("error"):
        out["error"] = docked["error"]
    if is_window_frozen(resolved_key, resolved_wid):
        out["frozen"] = True
        if loc == DOCK_DASHBOARD:
            out["notes"] = [
                "window freeze flag left in place; unfreeze before moving after re-float"
            ]
    return _attach_status(out, status_text, bubble)


def toggle_curvature(
    overlay_key: str | None = None,
    window_id: int | None = None,
    curved: bool | None = None,
    reset: bool = False,
    status: str | None = None,
) -> dict[str, Any]:
    """Toggle or set SteamVR window curvature via the native three-dot-menu action."""
    default_status = "Toggling curvature" if curved is None and not reset else "Setting curvature"
    status_text, bubble = _emit_status_bubble(status, default_status)

    key = ident_text(overlay_key) or None
    match = None
    if key:
        match = _window_match(key)
    elif window_id is not None:
        match = _window_match(str(window_id))
    else:
        return _attach_status(
            {"ok": False, "error": "overlay_key or window_id is required"},
            status_text,
            bubble,
        )

    resolved_key = str((match or {}).get("overlay_key") or key or "")
    resolved_wid = (match or {}).get("window_id")
    if not isinstance(resolved_wid, int):
        resolved_wid = window_id if isinstance(window_id, int) else None
    if not resolved_key:
        missing: dict[str, Any] = {"ok": False, "error": "window not found"}
        if resolved_wid is not None:
            missing["window_id"] = resolved_wid
        return _attach_status(missing, status_text, bubble)

    toggled = toggle_window_curvature_cdp(resolved_key, curved=curved, reset=reset)
    toggled.setdefault("overlay_key", resolved_key)
    if resolved_wid is not None:
        toggled.setdefault("window_id", resolved_wid)
    return _attach_status(toggled, status_text, bubble)


def control_dashboard(action: str = "open", recenter: bool = True) -> dict[str, Any]:
    """Open, close, toggle, recenter, or read the SteamVR dashboard dock."""
    return control_dashboard_cdp(action, recenter=recenter)


def close_window(
    pid: int | None = None,
    window_id: int | None = None,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    overlay_key = _overlay_key_for_window(pid, window_id)
    use_cursor = resolve_auto_cursor(move_cursor)
    status_text, bubble = _emit_status_bubble(status, "Closing window")
    avatar = None
    if pid is not None or window_id is not None:
        avatar = _avatar_glide(
            status_text or "Closing window", move_cursor=use_cursor, overlay_key=overlay_key
        )
    result = close_window_impl(pid=pid, window_id=window_id)
    result["move_cursor"] = use_cursor
    if avatar:
        result["cursor"] = avatar
    return _attach_status(result, status_text, bubble)


def _audio_status_result(
    result: dict[str, Any],
    status: str | None,
    default: str,
    *,
    mutating: bool,
) -> dict[str, Any]:
    """Auto-bubble on mutations; read-only queries bubble only when status is passed."""
    if mutating or status is not None:
        status_text, bubble = _emit_status_bubble(status, default)
        return _attach_status(result, status_text, bubble)
    return result


def audio_output_volume(
    volume_percent: int | None = None,
    delta_percent: int | None = None,
    mute: bool | Literal["toggle"] | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Read or set the default speaker sink via wpctl @DEFAULT_AUDIO_SINK@."""
    mutating = volume_percent is not None or delta_percent is not None or mute is not None
    result = control_audio_volume(
        "output",
        volume_percent=volume_percent,
        delta_percent=delta_percent,
        mute=mute,
    )
    return _audio_status_result(result, status, "Setting volume", mutating=mutating)


def mic_input_volume(
    volume_percent: int | None = None,
    delta_percent: int | None = None,
    mute: bool | Literal["toggle"] | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Read or set the default microphone source via wpctl @DEFAULT_AUDIO_SOURCE@.

    When that source is a PipeWire ALSA loopback, volume/mute are applied to both
    the loopback wrapper and the physical ALSA capture node (`node.driver-id`).
    """
    mutating = volume_percent is not None or delta_percent is not None or mute is not None
    result = control_audio_volume(
        "mic",
        volume_percent=volume_percent,
        delta_percent=delta_percent,
        mute=mute,
    )
    return _audio_status_result(result, status, "Setting mic volume", mutating=mutating)


def capture_screen(
    path: str | None = None, include_base64: bool = False, toast: bool | None = True
) -> dict[str, Any]:
    """Capture the Gamescope screen with gamescopectl screenshot, falling back to xwd.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    payload: dict[str, Any] = capture_screen_impl(path=path, include_base64=include_base64)
    if payload.get("ok"):
        payload.update(_fire_capture_toast(toast, "Screenshot captured"))
    return payload


def _controller_connected(sample: dict[str, Any] | None) -> bool:
    if not isinstance(sample, dict):
        return False
    return bool(sample.get("connected") and sample.get("valid"))


def _controller_pose_valid(sample: dict[str, Any] | None) -> bool:
    if not isinstance(sample, dict):
        return False
    pose = sample.get("pose") if isinstance(sample.get("pose"), dict) else None
    pose_valid = True
    if isinstance(pose, dict) and "valid" in pose:
        pose_valid = bool(pose.get("valid"))
    top_valid = bool(sample.get("valid", pose_valid))
    return top_valid and pose_valid


def _pick_controller(state: dict[str, Any], controller: str) -> dict[str, Any] | None:
    hands = state.get("controllers") or {}
    role = str(controller or "auto").lower()
    if role == "none":
        return None
    if role in ("left", "right"):
        sample = hands.get(role)
        return sample if isinstance(sample, dict) else None
    right = hands.get("right") if isinstance(hands.get("right"), dict) else None
    left = hands.get("left") if isinstance(hands.get("left"), dict) else None
    if _controller_connected(right):
        return right
    if _controller_connected(left):
        return left
    return right or left


def _laser_target(
    sample: dict[str, Any], default_ray_distance_m: float
) -> tuple[dict[str, float] | None, dict[str, Any] | None, dict[str, float] | None]:
    origin = sample.get("origin") if isinstance(sample.get("origin"), dict) else None
    direction = sample.get("direction") if isinstance(sample.get("direction"), dict) else None
    hit = sample.get("hit") if isinstance(sample.get("hit"), dict) else None
    if hit and isinstance(hit.get("point"), dict):
        pointed = {
            "overlay_key": hit.get("overlay_key"),
            "name": hit.get("name"),
            "uv": hit.get("uv"),
            "distance_m": hit.get("distance_m"),
            "point": hit.get("point"),
        }
        return hit["point"], pointed, origin
    if origin and direction:
        return add_vec(origin, direction, default_ray_distance_m), None, origin
    return None, None, origin


def _attach_image_fields(payload: dict[str, Any], path: Path, include_base64: bool) -> dict[str, Any]:
    if include_base64 and path.exists():
        payload["image_base64"] = base64.b64encode(path.read_bytes()).decode("ascii")
        payload["mime_type"] = "image/png"
    return payload


def _try_vr_screenshot(
    out: Path, notes: list[str], keep_stereo: bool = False
) -> dict[str, Any] | None:
    captured = _daemon_call(
        "capture_vr_screenshot",
        {"output_path": str(out), "keep_stereo": bool(keep_stereo)},
        timeout_s=8.0,
    )
    if captured.get("ok") and out.exists() and not png_is_blank(out):
        captured.setdefault("source", "vr_screenshot")
        return captured
    why: list[str] = []
    if captured.get("error"):
        why.append(str(captured["error"]))
    if captured.get("ok") and png_is_blank(out):
        why.append("vr_screenshot blank")
    if not captured.get("ok") and not captured.get("error"):
        why.append("capture_vr_screenshot failed")
    notes.extend(why)
    return None


def _try_headset_view(out: Path, notes: list[str]) -> dict[str, Any] | None:
    captured = _daemon_call(
        "capture_headset_view",
        {"output_path": str(out)},
        timeout_s=12.0,
    )
    if captured.get("ok") and captured.get("visible") and captured.get("non_blank"):
        captured.setdefault("source", "headset_view")
        return captured
    why: list[str] = []
    if captured.get("error"):
        why.append(str(captured["error"]))
    if captured.get("ok") and not captured.get("visible"):
        why.append("system.HeadsetView hidden")
    if captured.get("ok") and not captured.get("non_blank"):
        why.append("system.HeadsetView blank")
    if not captured.get("ok") and not captured.get("error"):
        why.append("capture_headset_view failed")
    notes.extend(why)
    return None


async def _try_v4l2(out: Path, notes: list[str], video_device: str) -> dict[str, Any] | None:
    v4l2 = await capture_v4l2_png(video_device=video_device, path=out)
    notes.extend(list(v4l2.get("notes") or []))
    blank = await asyncio.to_thread(png_is_blank, out) if v4l2.get("ok") else False
    if v4l2.get("ok") and not blank:
        v4l2.setdefault("source", "v4l2")
        return v4l2
    if v4l2.get("ok") and blank:
        notes.append("v4l2 frame is blank")
    return None


async def _capture_mr_source(
    out: Path,
    notes: list[str],
    *,
    prefer_v4l2: bool,
    video_device: str,
    keep_stereo: bool,
) -> tuple[str | None, dict[str, Any]]:
    order = (
        ("v4l2", "vr_screenshot", "headset_view")
        if prefer_v4l2
        else ("vr_screenshot", "headset_view", "v4l2")
    )
    for method in order:
        if method == "vr_screenshot":
            got = await asyncio.to_thread(
                _try_vr_screenshot, out, notes, keep_stereo=keep_stereo
            )
        elif method == "headset_view":
            got = await asyncio.to_thread(_try_headset_view, out, notes)
        else:
            got = await _try_v4l2(out, notes, video_device)
        if got:
            return str(got.get("source") or method), got
    return None, {}


def _fire_capture_toast(toast: bool | None, text: str) -> dict[str, Any]:
    enabled = resolve_capture_preferences(toast=toast).toast
    ok = False
    if enabled:
        try:
            shown = _daemon_call("show_toast", {"text": text})
            ok = bool(shown.get("ok"))
        except Exception:
            ok = False
    return {"toast": enabled, "toast_ok": ok}


def _fire_capture_cues(
    controller_role: str | None,
    shutter_sound: bool | None,
    toast: bool | None = True,
    toast_text: str = "Screenshot captured",
) -> dict[str, Any]:
    prefs = resolve_capture_preferences(shutter_sound=shutter_sound, toast=toast)
    cues: dict[str, Any] = {
        "shutter_sound": prefs.shutter_sound,
        "shutter_haptic": prefs.shutter_haptic,
        "toast": prefs.toast,
        "shutter_played": False,
        "haptic_ok": False,
        "toast_ok": False,
    }
    if prefs.shutter_sound:
        played = play_shutter_sound()
        cues["shutter_played"] = bool(played.get("played"))
        if played.get("player"):
            cues["shutter_player"] = played["player"]
    if prefs.shutter_haptic:
        hand = controller_role or "auto"
        haptic = _daemon_call(
            "trigger_haptic",
            {"hand": hand, "duration_us": HAPTIC_DURATION_US},
        )
        cues["haptic_ok"] = bool(haptic.get("ok") and haptic.get("fired", True))
        cues["haptic"] = haptic
    if prefs.toast:
        cues.update(_fire_capture_toast(True, toast_text))
    return cues


async def capture_fov(
    controller: str = "auto",
    annotate_laser: bool = True,
    include_crop: bool = False,
    default_ray_distance_m: float = 1.2,
    prefer_v4l2: bool = False,
    video_device: str = "/dev/video99",
    max_width: int = 1280,
    path: str | None = None,
    include_base64: bool = False,
    shutter_sound: bool | None = None,
    toast: bool | None = True,
    measure_depth: bool | None = None,
) -> dict[str, Any]:
    """Capture mixed-reality FOV via IVRScreenshots, then visible HeadsetView, then V4L2.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    t0 = time.monotonic()
    out = Path(path) if path else default_fov_path()
    out.parent.mkdir(parents=True, exist_ok=True)
    notes: list[str] = []
    state = await asyncio.to_thread(_daemon_call, "get_spatial_state")
    if state.get("error"):
        notes.append(str(state.get("error")))
    hmd = state.get("hmd") if isinstance(state.get("hmd"), dict) else {}
    projection = hmd.get("projection") if isinstance(hmd, dict) else None
    hmd_matrix = None
    if isinstance(hmd, dict) and isinstance(hmd.get("matrix"), list):
        hmd_matrix = hmd.get("matrix")
    hmd_position = (hmd.get("position") if isinstance(hmd, dict) else None) or {
        "x": 0.0,
        "y": 1.6,
        "z": 0.0,
    }

    want_depth = bool(annotate_laser) if measure_depth is None else bool(measure_depth)

    source, captured = await _capture_mr_source(
        out, notes, prefer_v4l2=prefer_v4l2, video_device=video_device, keep_stereo=want_depth
    )

    if source is None:
        payload: dict[str, Any] = {
            "ok": False,
            "path": str(out),
            "source": None,
            "method": None,
            "notes": notes + ["no live mixed-reality frame"],
            "width": 0,
            "height": 0,
            "latency_ms": (time.monotonic() - t0) * 1000.0,
            "pointed_overlay": None,
            "laser_2d": None,
            "hmd_position": hmd_position,
            "depth": None,
            "shutter_sound": False,
            "shutter_haptic": False,
            "toast": False,
            "toast_ok": False,
        }
        return payload

    try:
        width, height, _rgba = await asyncio.to_thread(read_png_rgba, out)
    except (OSError, ValueError) as exc:
        return {
            "ok": False,
            "path": str(out),
            "source": source,
            "method": source,
            "notes": notes + [str(exc)],
            "width": 0,
            "height": 0,
            "latency_ms": (time.monotonic() - t0) * 1000.0,
            "pointed_overlay": None,
            "laser_2d": None,
            "hmd_position": hmd_position,
            "depth": None,
            "shutter_sound": False,
            "shutter_haptic": False,
            "toast": False,
            "toast_ok": False,
        }

    sample = _pick_controller(state, controller)
    pointed_overlay = None
    laser_2d = None
    origin_2d = None
    controller_pose_valid = _controller_pose_valid(sample) if sample else None
    if sample and controller_pose_valid is False:
        notes.append("controller pose invalid")
    crop_uv = cropped_16_9_for_source(source)
    screenshot_fov = uses_screenshot_fov(source, projection if isinstance(projection, dict) else None)
    if sample and controller_pose_valid:
        target, pointed_overlay, origin = _laser_target(sample, default_ray_distance_m)
        if target:
            laser_2d = project_world_point_to_fov(
                target,
                hmd_matrix,
                projection,
                width,
                height,
                eye="left",
                cropped_16_9=crop_uv,
                use_screenshot_fov=screenshot_fov,
            )
        if origin:
            origin_2d = project_world_point_to_fov(
                origin,
                hmd_matrix,
                projection,
                width,
                height,
                eye="left",
                cropped_16_9=crop_uv,
                use_screenshot_fov=screenshot_fov,
            )

    crop_path = None
    if annotate_laser and laser_2d:
        ann = await asyncio.to_thread(
            functools.partial(
                annotate_fov_png,
                out,
                out,
                laser_2d,
                origin_2d=origin_2d,
                draw_ray=True,
                include_crop=include_crop,
            )
        )
        crop_path = ann.get("crop_path")

    depth = None
    stereo_path = captured.get("stereo_path") if want_depth else None
    if want_depth and stereo_path:
        if laser_2d and laser_2d.get("on_screen"):
            depth_pixel = (float(laser_2d.get("x", 0.0)), float(laser_2d.get("y", 0.0)))
        else:
            depth_pixel = ((width - 1) / 2.0, (height - 1) / 2.0)
        proj = projection if isinstance(projection, dict) else None
        depth = await asyncio.to_thread(
            measure_stereo_depth, stereo_path, pixel=depth_pixel, projection=proj
        )
        unlink_quiet(stereo_path)
    elif stereo_path:
        unlink_quiet(stereo_path)

    src_w, src_h = width, height
    if max_width and width > max_width:
        width, height = await asyncio.to_thread(maybe_downscale_png, out, max_width)
        laser_2d = scale_laser_2d(laser_2d, src_w, src_h, width, height)

    latency_ms = captured.get("latency_ms")
    if not isinstance(latency_ms, (int, float)):
        latency_ms = (time.monotonic() - t0) * 1000.0

    payload = {
        "ok": True,
        "path": str(out),
        "source": source,
        "method": source,
        "notes": notes,
        "width": width,
        "height": height,
        "latency_ms": float(latency_ms),
        "pointed_overlay": pointed_overlay,
        "laser_2d": laser_2d,
        "hmd_position": hmd_position,
        "depth": depth,
        "visible": bool(captured.get("visible", source != "headset_view")),
        "non_blank": True,
        "controller": None if not sample else sample.get("role"),
        "controller_pose_valid": controller_pose_valid,
    }
    payload.update(
        _fire_capture_cues(
            payload["controller"],
            shutter_sound,
            toast=toast,
            toast_text="Screenshot captured",
        )
    )
    if crop_path:
        payload["crop_path"] = crop_path
    return _attach_image_fields(payload, out, include_base64)


async def record_clip(
    duration_s: float = 10.0,
    fps: int = 30,
    max_width: int = 1280,
    audio: bool = False,
    path: str | None = None,
    device: str = "/dev/video99",
    toast: bool | None = True,
) -> dict[str, Any]:
    """Record an MP4 clip of the SteamVR headset mirror via ffmpeg/libx264.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    avatar = _avatar_glide(CURSOR_STATUS["record"])
    result = await record_clip_impl(
        duration_s=duration_s,
        fps=fps,
        max_width=max_width,
        audio=audio,
        path=path,
        device=device,
    )
    if result.get("ok"):
        result.update(await asyncio.to_thread(_fire_capture_toast, toast, "Video clip recorded"))
    if avatar:
        result["cursor"] = avatar
    return result


async def capture_spatial_snapshot(
    include_base64: bool = True,
    prefer_v4l2: bool = False,
    video_device: str = "/dev/video99",
    shutter_sound: bool | None = None,
    toast: bool | None = True,
    move_cursor: bool | None = None,
) -> dict[str, Any]:
    """Freeze a mixed-reality still plus shutter-time HMD pose for later 2D→3D projection.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    t0 = time.monotonic()
    store = get_store()
    if store.count() >= MAX_SNAPSHOTS:
        return {
            "ok": False,
            "error": f"snapshot limit ({MAX_SNAPSHOTS}); delete one with delete_spatial_snapshot",
        }
    sid = new_snapshot_id()
    folder = store.root / sid
    folder.mkdir(parents=True, exist_ok=True)
    preview = folder / "preview.png"
    notes: list[str] = []

    state_before = _daemon_call("get_spatial_state")
    if state_before.get("error"):
        notes.append(str(state_before.get("error")))
    pose_before = extract_hmd_pose(state_before)

    source, captured = await _capture_mr_source(
        preview,
        notes,
        prefer_v4l2=prefer_v4l2,
        video_device=video_device,
        keep_stereo=True,
    )

    state_after = _daemon_call("get_spatial_state")
    pose_after = extract_hmd_pose(state_after)

    if source is None:
        shutil.rmtree(folder, ignore_errors=True)
        return {
            "ok": False,
            "error": "no live mixed-reality frame",
            "notes": notes + ["no live mixed-reality frame"],
            "latency_ms": (time.monotonic() - t0) * 1000.0,
        }

    try:
        width, height, _rgba = await asyncio.to_thread(read_png_rgba, preview)
    except (OSError, ValueError) as exc:
        shutil.rmtree(folder, ignore_errors=True)
        return {
            "ok": False,
            "error": str(exc),
            "notes": notes + [str(exc)],
            "latency_ms": (time.monotonic() - t0) * 1000.0,
        }

    stereo_path: Path | None = None
    stereo_dest = folder / "stereo.png"
    stereo_src = captured.get("stereo_path")
    if stereo_src:
        src_path = Path(str(stereo_src))
        if src_path.is_file():
            if src_path.resolve() != stereo_dest.resolve():
                stereo_dest.write_bytes(src_path.read_bytes())
                unlink_quiet(src_path)
            stereo_path = stereo_dest
    sidecar = preview.with_name(preview.stem + "_stereo.png")
    if stereo_path is None and sidecar.is_file():
        sidecar.replace(stereo_dest)
        stereo_path = stereo_dest

    latency_ms = captured.get("latency_ms")
    if not isinstance(latency_ms, (int, float)):
        latency_ms = (time.monotonic() - t0) * 1000.0

    snap = await asyncio.to_thread(
        functools.partial(
            build_frozen_snapshot,
        snapshot_id=sid,
        source=source,
        preview_path=preview,
        stereo_path=stereo_path,
        width=width,
        height=height,
        pose_before=pose_before,
        pose_after=pose_after,
        notes=notes,
        latency_ms=float(latency_ms),
        cache_depth_grid=True,
        )
    )
    store.put(snap)
    payload = snap.public_dict()
    payload["ok"] = True
    if snap.motion.get("warning"):
        payload["motion_warning"] = snap.motion["warning"]
        notes.append(str(snap.motion["warning"]))
        payload["notes"] = notes
    toast_text = "Spatial snapshot captured"
    if snap.snapshot_id:
        toast_text = f"{toast_text}\n{snap.snapshot_id}"
    payload.update(
        _fire_capture_cues(None, shutter_sound, toast=toast, toast_text=toast_text)
    )
    use_cursor = resolve_auto_cursor(move_cursor)
    payload["move_cursor"] = use_cursor
    if use_cursor:
        avatar = _avatar_glide("Capturing snapshot", move_cursor=True)
        if avatar:
            payload["cursor"] = avatar
    return _attach_image_fields(payload, preview, include_base64)


def list_spatial_snapshots() -> dict[str, Any]:
    snaps = get_store().list()
    return {
        "ok": True,
        "count": len(snaps),
        "snapshots": [item.public_dict() for item in snaps],
        "persistent": True,
    }


def delete_spatial_snapshot(snapshot_id: str) -> dict[str, Any]:
    """Remove one frozen snapshot, or pass snapshot_id='all' to clear the store."""
    store = get_store()
    sid = str(snapshot_id or "").strip()
    if not sid:
        return {"ok": False, "error": "snapshot_id is required"}
    if sid.lower() in {"all", "*", "clear"}:
        removed = store.delete_all()
        return {"ok": True, "removed": removed, "count": len(removed)}
    existed = store.delete(sid)
    if not existed:
        return {"ok": False, "error": f"unknown snapshot_id {sid}", "snapshot_id": sid}
    return {"ok": True, "snapshot_id": sid, "removed": True}


def project_snapshot_points(
    snapshot_id: str,
    points: list[list[float]] | list[float] | None = None,
    u: float | None = None,
    v: float | None = None,
    normalized: bool | None = None,
    fallback_distance_m: float | None = None,
) -> dict[str, Any]:
    """Project frozen snapshot pixel(s) into Standing world (x, y, z). Independent of live HMD pose."""
    snap = get_store().get(str(snapshot_id))
    if snap is None:
        return {"ok": False, "error": f"unknown snapshot_id {snapshot_id}"}
    uv = coerce_uv_points(points, u, v)
    if not uv:
        return {"ok": False, "error": "pass u,v or points=[[u,v], ...]"}
    projected = project_snapshot_points_impl(
        snap, uv, normalized=normalized, fallback_distance_m=fallback_distance_m
    )
    return {
        "ok": True,
        "snapshot_id": snap.snapshot_id,
        "points": projected,
        "hmd_position": snap.hmd_pose.get("position"),
        "frozen": True,
        "persistent": True,
    }


def project_snapshot_region(
    snapshot_id: str,
    box: list[float] | None = None,
    polygon: list[list[float]] | None = None,
    normalized: bool | None = None,
    fallback_distance_m: float | None = None,
    sample_count: int = 64,
    ransac_threshold_m: float = 0.03,
) -> dict[str, Any]:
    """Fit a world-space plane to a 2D box or polygon on a frozen snapshot."""
    snap = get_store().get(str(snapshot_id))
    if snap is None:
        return {"ok": False, "error": f"unknown snapshot_id {snapshot_id}"}
    result = project_snapshot_region_impl(
        snap,
        box=box,
        polygon=polygon,
        normalized=normalized,
        fallback_distance_m=fallback_distance_m,
        sample_count=sample_count,
        ransac_threshold_m=ransac_threshold_m,
    )
    result["snapshot_id"] = snap.snapshot_id
    result["frozen"] = True
    result["persistent"] = True
    return result


def set_capture_preferences(
    shutter_sound: bool | None = None,
    shutter_haptic: bool | None = None,
    toast: bool | None = None,
    auto_cursor: bool | None = None,
    auto_bubble: bool | None = None,
) -> dict[str, Any]:
    store_prefs(
        shutter_sound=shutter_sound,
        shutter_haptic=shutter_haptic,
        toast=toast,
        auto_cursor=auto_cursor,
        auto_bubble=auto_bubble,
    )
    return get_capture_preferences()


def get_capture_preferences() -> dict[str, Any]:
    prefs = stored_capture_preferences()
    return {
        "ok": True,
        "shutter_sound": prefs.shutter_sound,
        "shutter_haptic": prefs.shutter_haptic,
        "toast": prefs.toast,
        "auto_cursor": prefs.auto_cursor,
        "auto_bubble": prefs.auto_bubble,
    }


def mark_surface(
    name: str,
    hand: str = "auto",
    width_m: float = 0.8,
    depth_m: float = 0.5,
    y_offset_m: float = 0.035,
    show_outline: bool = True,
) -> dict[str, Any]:
    return _daemon_call(
        "mark_surface",
        {
            "name": name,
            "hand": hand,
            "width_m": width_m,
            "depth_m": depth_m,
            "y_offset_m": y_offset_m,
            "show_outline": show_outline,
        },
    )


def show_surface_outline(
    surface_id: str = "",
    visible: bool = True,
    persist: bool = False,
    fade_after_s: float | None = None,
) -> dict[str, Any]:
    params: dict[str, Any] = {
        "surface_id": surface_id,
        "visible": visible,
        "persist": persist,
    }
    if fade_after_s is not None:
        params["fade_after_s"] = fade_after_s
    return _daemon_call("show_surface_outline", params)


def set_surface_color(
    surface_id: str,
    color: str | None = None,
    opacity: float | None = None,
) -> dict[str, Any]:
    params: dict[str, Any] = {"surface_id": surface_id, "color": color}
    if opacity is not None:
        params["opacity"] = opacity
    return _daemon_call("set_surface_color", params)


def toggle_surfaces_hidden(hidden: bool | None = None) -> dict[str, Any]:
    params: dict[str, Any] = {}
    if hidden is not None:
        params["hidden"] = hidden
    return _daemon_call("toggle_surfaces_hidden", params)


def set_resting_surface(enabled: bool) -> dict[str, Any]:
    return _daemon_call("set_resting_surface", {"enabled": bool(enabled)})


def remove_surface(surface_id: str) -> dict[str, Any]:
    return _daemon_call("remove_surface", {"surface_id": surface_id})


def list_surfaces() -> dict[str, Any]:
    result = _daemon_call("list_surfaces")
    if "surfaces" not in result:
        result.setdefault("surfaces", [])
    result.setdefault("ok", "error" not in result)
    return result


def apply_impulse(object_id: str, impulse: list[float]) -> dict[str, Any]:
    return _daemon_call("apply_impulse", {"object_id": object_id, "impulse": list(impulse)})


def set_object_physics(
    object_id: str,
    physics: bool = True,
    mass: float | None = None,
    restitution: float | None = None,
    friction: float | None = None,
    velocity: list[float] | None = None,
) -> dict[str, Any]:
    params: dict[str, Any] = {"object_id": object_id, "physics": physics}
    if mass is not None:
        params["mass"] = mass
    if restitution is not None:
        params["restitution"] = restitution
    if friction is not None:
        params["friction"] = friction
    if velocity is not None:
        params["velocity"] = list(velocity)
    return _daemon_call("set_object_physics", params)


def input_action(
    action: str,
    dx: float = 0.0,
    dy: float = 0.0,
    x: float = 0.0,
    y: float = 0.0,
    button: int = 1,
    scroll_x: int = 0,
    scroll_y: int = 0,
    key: str | None = None,
    text: str | None = None,
    dry_run: bool = False,
    move_cursor: bool | None = None,
) -> dict[str, Any]:
    avatar = None
    use_cursor = resolve_auto_cursor(move_cursor)
    if not dry_run:
        overlay_key = _focused_overlay_key() if use_cursor else None
        avatar = _avatar_glide(
            CURSOR_STATUS.get(action, "clicking"),
            move_cursor=use_cursor,
            overlay_key=overlay_key,
        )
    result = input_action_impl(
        action=action,
        dx=dx,
        dy=dy,
        x=x,
        y=y,
        button=button,
        scroll_x=scroll_x,
        scroll_y=scroll_y,
        key=key,
        text=text,
        dry_run=dry_run,
    )
    result["move_cursor"] = bool(use_cursor and not dry_run)
    if avatar:
        result["cursor"] = avatar
    return result


def cursor_glide(
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    duration_s: float = 0.45,
    auto_stage: bool = False,
    status: str | None = None,
    idle_timeout_s: float | None = None,
    thought: str | None = None,
    thought_ttl_s: float | None = None,
) -> dict[str, Any]:
    params: dict[str, Any] = {"duration_s": duration_s}
    if status:
        params["status"] = status
    if idle_timeout_s is not None:
        params["idle_timeout_s"] = idle_timeout_s
    if thought:
        params["thought"] = thought
    if thought_ttl_s is not None:
        params["thought_ttl_s"] = float(thought_ttl_s)
    explicit = x is not None and y is not None and z is not None
    if explicit and not auto_stage:
        params.update({"x": x, "y": y, "z": z})
    else:
        params["auto_stage"] = True
        state = _daemon_call("get_spatial_state")
        if "error" not in state:
            hmd, panels, chaperone, hmd_matrix = _spatial_from_state(state)
            staged = cursor_first_sequence(None, hmd, panels, chaperone, hmd_matrix)
            params.update(staged.point.as_dict())
            params["auto_stage"] = False
    result = _daemon_call("cursor_glide", params)
    result.setdefault("cursor_first", True)
    return result


def cursor_hide() -> dict[str, Any]:
    return _daemon_call("cursor_hide")


def cursor_set_label(label: str = "") -> dict[str, Any]:
    """Set the agent name shown in the pill beneath the 3D cursor (name only, no status).

    Agents should pick their own short name (1-2 words, about 16 characters max) and set it
    before or on their first spatial interaction rather than leaving the default "MCP".
    """
    return _daemon_call("cursor_set_label", {"label": str(label or "")})


def cursor_bubble(
    text: str = "",
    kind: str = "reply",
    ttl_s: float | None = None,
    clear: bool = False,
) -> dict[str, Any]:
    if clear:
        return _daemon_call("cursor_bubble", {"clear": True})
    kind_n = str(kind or "reply").strip().lower()
    if kind_n not in _BUBBLE_KINDS:
        return {"ok": False, "error": "invalid kind", "active_count": 0, "bubbles": []}
    if kind_n != "typing" and not str(text or "").strip():
        return {"ok": False, "error": "text is required", "active_count": 0, "bubbles": []}
    if ttl_s is not None and float(ttl_s) <= 0:
        return {"ok": False, "error": "ttl_s must be positive", "active_count": 0, "bubbles": []}
    params: dict[str, Any] = {"text": str(text or ""), "kind": kind_n}
    if ttl_s is not None:
        params["ttl_s"] = float(ttl_s)
    return _daemon_call("cursor_bubble", params)


def draw_callout(
    title: str,
    body: str = "",
    badge: str = "",
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    cursor_first: bool = True,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    use_cursor = bool(cursor_first and resolve_auto_cursor(move_cursor))
    default = f"Drawing {title}".strip() if title else "Drawing"
    status_text, bubble = _emit_status_bubble(status, default)
    params: dict[str, Any] = {
        "title": title,
        "body": body,
        "badge": badge,
        "cursor_first": use_cursor,
        "move_cursor": use_cursor,
        "status": (status_text or default) if use_cursor else "",
    }
    if x is not None and y is not None and z is not None:
        params.update({"x": x, "y": y, "z": z})
    else:
        state = _daemon_call("get_spatial_state")
        if "error" not in state:
            hmd, panels, chaperone, hmd_matrix = _spatial_from_state(state)
            staged = cursor_first_sequence(None, hmd, panels, chaperone, hmd_matrix)
            params.update(staged.point.as_dict())
            params["staged"] = True
    result = _daemon_call("draw_callout", params)
    result.setdefault("sequence", ["cursor_glide", "spawn"] if use_cursor else ["spawn"])
    result["move_cursor"] = use_cursor
    return _attach_status(result, status_text, bubble)


def scroll_callout(
    drawing_id: str,
    scroll_offset: int | None = None,
    delta: int | None = None,
) -> dict[str, Any]:
    params: dict[str, Any] = {"id": str(drawing_id)}
    if scroll_offset is not None:
        params["scroll_offset"] = int(scroll_offset)
    elif delta is not None:
        params["delta"] = int(delta)
    return _daemon_call("scroll_callout", params)


def draw_3d_object(
    kind: str = "cube",
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    width_m: float = 0.28,
    cursor_first: bool = True,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    use_cursor = bool(cursor_first and resolve_auto_cursor(move_cursor))
    default = f"Drawing {kind}".strip() if kind else "Drawing"
    status_text, bubble = _emit_status_bubble(status, default)
    params: dict[str, Any] = {
        "kind": kind,
        "width_m": width_m,
        "cursor_first": use_cursor,
        "move_cursor": use_cursor,
        "status": (status_text or default) if use_cursor else "",
    }
    if x is not None and y is not None and z is not None:
        params.update({"x": x, "y": y, "z": z})
    else:
        state = _daemon_call("get_spatial_state")
        if "error" not in state:
            hmd, panels, chaperone, hmd_matrix = _spatial_from_state(state)
            staged = cursor_first_sequence(None, hmd, panels, chaperone, hmd_matrix)
            params.update(staged.point.as_dict())
    result = _daemon_call("draw_3d_object", params)
    result.setdefault("sequence", ["cursor_glide", "spawn"] if use_cursor else ["spawn"])
    result["move_cursor"] = use_cursor
    return _attach_status(result, status_text, bubble)


def spawn_3d_model(
    source: str,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    scale: float | list[float] = 0.2,
    rotation: list[float] | None = None,
    euler_deg: list[float] | None = None,
    color: str | None = None,
    solid: bool = False,
    opacity: float = 1.0,
    wireframe: bool = False,
    model_id: str | None = None,
    auto_stage: bool = True,
    move_cursor: bool | None = None,
    physics: bool = False,
    mass: float = 1.0,
    restitution: float = 0.45,
    friction: float = 0.6,
    velocity: list[float] | None = None,
    surface_id: str | None = None,
    anchor: str = "world",
    status: str | None = None,
) -> dict[str, Any]:
    resolved = resolve_model_source(source)
    if not resolved.get("ok"):
        status_text, bubble = _emit_status_bubble(status, "Spawning model")
        return _attach_status(
            {"ok": False, "error": resolved.get("error", "invalid source"), "source": source},
            status_text,
            bubble,
        )

    params: dict[str, Any] = {
        "source": resolved["source"],
        "scale": scale,
        "solid": solid,
        "opacity": opacity,
        "wireframe": wireframe,
        "physics": physics,
        "mass": mass,
        "restitution": restitution,
        "friction": friction,
        "anchor": anchor or "world",
    }
    if velocity is not None:
        params["velocity"] = list(velocity)
    if model_id:
        params["id"] = model_id
    if color:
        params["color"] = color
    if rotation is not None:
        params["rotation"] = list(rotation)
    if euler_deg is not None:
        params["euler_deg"] = list(euler_deg)

    staged = False
    anchored = (anchor or "world").strip().lower() not in {"", "world"}
    if surface_id:
        params["surface_id"] = surface_id
        if x is not None:
            params["x"] = x
        if y is not None:
            params["y"] = y
        if z is not None:
            params["z"] = z
    else:
        explicit = x is not None and y is not None and z is not None
        if explicit:
            params.update({"x": x, "y": y, "z": z})
        elif anchored:
            # Device-space HUD offset is applied by the daemon when omitted.
            pass
        elif auto_stage:
            state = _daemon_call("get_spatial_state")
            if "error" not in state:
                hmd, panels, chaperone, hmd_matrix = _spatial_from_state(state)
                staged_pt = cursor_first_sequence(None, hmd, panels, chaperone, hmd_matrix)
                params.update(staged_pt.point.as_dict())
                staged = True
            else:
                params.update({"x": 0.0, "y": 1.4, "z": -1.0})
        else:
            params.update({"x": 0.0, "y": 1.4, "z": -1.0})

    avatar = None
    use_cursor = resolve_auto_cursor(move_cursor)
    label = _spawn_status(str(resolved.get("source") or source))
    status_text, bubble = _emit_status_bubble(status, label)
    has_all_coords = "x" in params and "y" in params and "z" in params
    if use_cursor and has_all_coords:
        point = Vec3(float(params["x"]), float(params["y"]), float(params["z"]))
        avatar = _avatar_glide(status_text or label, move_cursor=True, point=point)

    result = _daemon_call("spawn_3d_model", params)
    if use_cursor and not has_all_coords and result.get("ok") and isinstance(result.get("model"), dict):
        m = result["model"]
        if all(k in m for k in ("x", "y", "z")):
            point = Vec3(float(m["x"]), float(m["y"]), float(m["z"]))
            avatar = _avatar_glide(status_text or label, move_cursor=True, point=point)
    result.setdefault("sequence", ["cursor_glide", "spawn"] if use_cursor else ["spawn"])
    result["move_cursor"] = use_cursor
    result["converted"] = bool(resolved.get("converted"))
    result["source"] = resolved["source"]
    result["staged"] = staged
    if avatar:
        result["cursor"] = avatar
    return _attach_status(result, status_text, bubble)


def update_3d_model(
    model_id: str,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    scale: float | list[float] | None = None,
    rotation: list[float] | None = None,
    euler_deg: list[float] | None = None,
    color: str | None = None,
    solid: bool | None = None,
    opacity: float | None = None,
    wireframe: bool | None = None,
    source: str | None = None,
    physics: bool | None = None,
    mass: float | None = None,
    restitution: float | None = None,
    friction: float | None = None,
    velocity: list[float] | None = None,
    anchor: str | None = None,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    params: dict[str, Any] = {"id": model_id}
    if x is not None:
        params["x"] = x
    if y is not None:
        params["y"] = y
    if z is not None:
        params["z"] = z
    if scale is not None:
        params["scale"] = scale
    if rotation is not None:
        params["rotation"] = list(rotation)
    if euler_deg is not None:
        params["euler_deg"] = list(euler_deg)
    if color is not None:
        params["color"] = color
    if solid is not None:
        params["solid"] = solid
    if opacity is not None:
        params["opacity"] = opacity
    if wireframe is not None:
        params["wireframe"] = wireframe
    if source is not None:
        params["source"] = source
    if physics is not None:
        params["physics"] = physics
    if mass is not None:
        params["mass"] = mass
    if restitution is not None:
        params["restitution"] = restitution
    if friction is not None:
        params["friction"] = friction
    if velocity is not None:
        params["velocity"] = list(velocity)
    if anchor is not None:
        params["anchor"] = anchor

    status_text, bubble = _emit_status_bubble(status, "Updating model")
    use_cursor = resolve_auto_cursor(move_cursor)
    point = None
    if x is not None and y is not None and z is not None:
        point = Vec3(float(x), float(y), float(z))
    avatar = _avatar_glide(status_text or "Updating model", move_cursor=use_cursor, point=point)
    result = _daemon_call("update_3d_model", params)
    result["move_cursor"] = use_cursor
    if avatar:
        result["cursor"] = avatar
    return _attach_status(result, status_text, bubble)


def show_toast(text: str, overlay_key: str | None = None) -> dict[str, Any]:
    params: dict[str, Any] = {"text": text}
    if overlay_key:
        params["overlay_key"] = overlay_key
    return _daemon_call("show_toast", params)


def trigger_haptic(hand: str = "auto", duration_us: int = HAPTIC_DURATION_US) -> dict[str, Any]:
    return _daemon_call(
        "trigger_haptic",
        {"hand": hand, "duration_us": int(duration_us)},
    )


def remove_3d_model(
    model_id: str, move_cursor: bool | None = None, status: str | None = None
) -> dict[str, Any]:
    use_cursor = resolve_auto_cursor(move_cursor)
    status_text, bubble = _emit_status_bubble(status, "Removing model")
    avatar = _avatar_glide(status_text or "Removing model", move_cursor=use_cursor)
    result = _daemon_call("remove_3d_model", {"id": model_id})
    result["move_cursor"] = use_cursor
    if avatar:
        result["cursor"] = avatar
    return _attach_status(result, status_text, bubble)


def clear_drawings(
    drawing_id: str | None = None,
    move_cursor: bool | None = None,
    include_models: bool = True,
    status: str | None = None,
) -> dict[str, Any]:
    overlay_key = f"steam.frame.mcp.{drawing_id}" if drawing_id else None
    use_cursor = resolve_auto_cursor(move_cursor)
    status_text, bubble = _emit_status_bubble(status, "Clearing")
    avatar = _avatar_glide(
        status_text or "Clearing", move_cursor=use_cursor, overlay_key=overlay_key
    )
    params: dict[str, Any] = {"include_models": bool(include_models and not drawing_id)}
    if drawing_id:
        params["id"] = drawing_id
    result = _daemon_call("clear_drawings", params)
    result["move_cursor"] = use_cursor
    result["include_models"] = params["include_models"]
    if avatar:
        result["cursor"] = avatar
    return _attach_status(result, status_text, bubble)


def _window_match(ident: str) -> dict[str, Any] | None:
    if not ident:
        return None
    windows = _listed_windows()
    for window in windows:
        key = str(window.get("overlay_key") or "")
        if key and key == ident:
            return window
    try:
        wid = int(ident)
    except ValueError:
        wid = None
    if wid is not None:
        for window in windows:
            if window.get("window_id") == wid:
                return window
    for record in frozen_windows().values():
        if record.get("overlay_key") == ident:
            return {
                "overlay_key": ident,
                "window_id": record.get("window_id"),
            }
        if wid is not None and record.get("window_id") == wid:
            return {
                "overlay_key": record.get("overlay_key"),
                "window_id": wid,
            }
    return None


def _copy_freeze_diagnostics(result: dict[str, Any], extra: dict[str, Any]) -> dict[str, Any]:
    for key in (
        "previous_parent_device",
        "world_pose_snapshotted",
        "world_pose_source",
        "world_position",
        "xfTransform",
        "detach_ok",
        "sParentDevice",
    ):
        if key in extra:
            result[key] = extra[key]
    if extra.get("detach_warning"):
        result["detach_warning"] = extra["detach_warning"]
        result["ok"] = True
    return result


def _freeze_window(overlay_key: str, window_id: int | None, frozen: bool) -> dict[str, Any]:
    extra: dict[str, Any] = {}
    if frozen:
        extra.update(_snapshot_and_clear_window_parent(overlay_key))
    result = mark_window_frozen(
        overlay_key, window_id=window_id, frozen=frozen, extra=extra or None
    )
    if frozen:
        _copy_freeze_diagnostics(result, extra)
        if "sParentDevice" not in result:
            result["sParentDevice"] = extra.get("sParentDevice", "")
    else:
        result["sParentDevice"] = result.get("sParentDevice", "")
    return _hint_if_still_docked(result)


def _snapshot_and_clear_window_parent(overlay_key: str) -> dict[str, Any]:
    """Clear sParentDevice after writing a standing-space snapshot of the live pose.

    When the window is already in world space (``sParentDevice == ""``), the
    current ``xfTransform`` is left untouched. When it is parented to a tracked
    device, ``T_world = T_parent * T_local`` is written so the window stays
    where it is floating in the room.
    """
    extra: dict[str, Any] = {
        "sParentDevice": "",
        "previous_parent_device": "",
        "world_pose_snapshotted": False,
        "world_pose_source": WORLD_POSE_PARENT_CLEARED_ONLY,
    }
    inspected = inspect_floating_window(overlay_key)
    if not inspected.get("ok"):
        detached = apply_window_follow(overlay_key, FOLLOW_WORLD)
        extra["sParentDevice"] = detached.get("sParentDevice", "")
        extra["detach_ok"] = bool(detached.get("ok"))
        xf = detached.get("xfTransform") or detached.get("new_xf")
        if isinstance(xf, dict):
            extra["xfTransform"] = xf
            trans = xf.get("translation")
            if isinstance(trans, dict):
                extra["world_position"] = trans
        if not detached.get("ok"):
            extra["detach_warning"] = str(
                detached.get("hint") or detached.get("error") or "sParentDevice clear failed"
            )
        return extra

    parent = str(inspected.get("sParentDevice") or "")
    local_xf = inspected.get("xf") if isinstance(inspected.get("xf"), dict) else None
    if local_xf is None and isinstance(inspected.get("xfTransform"), dict):
        local_xf = inspected.get("xfTransform")
    extra["previous_parent_device"] = parent
    extra["sParentDevice"] = ""

    if not parent.strip():
        extra["detach_ok"] = True
        extra["world_pose_snapshotted"] = False
        extra["world_pose_source"] = WORLD_POSE_UNCHANGED
        if isinstance(local_xf, dict):
            extra["xfTransform"] = local_xf
            trans = local_xf.get("translation")
            if isinstance(trans, dict):
                extra["world_position"] = trans
        return extra

    state = _daemon_call("get_spatial_state")
    if "error" in state and not state.get("overlays") and not state.get("hmd"):
        state = {}
    plan = world_xf_for_freeze(
        parent_device=parent,
        local_xf=local_xf,
        spatial_state=state,
        overlay_key=overlay_key,
    )
    extra["previous_parent_device"] = plan.get("previous_parent_device", parent)
    extra["world_pose_source"] = plan.get("world_pose_source", WORLD_POSE_PARENT_CLEARED_ONLY)
    extra["world_pose_snapshotted"] = bool(plan.get("world_pose_snapshotted"))
    if plan.get("world_position") is not None:
        extra["world_position"] = plan["world_position"]
    if plan.get("xfTransform") is not None:
        extra["xfTransform"] = plan["xfTransform"]

    write_kwargs: dict[str, Any] = {}
    world_xf = plan.get("xfTransform") if plan.get("world_pose_snapshotted") else None
    if isinstance(world_xf, dict):
        write_kwargs["translation"] = world_xf.get("translation")
        write_kwargs["rotation"] = world_xf.get("rotation")
        write_kwargs["scale"] = world_xf.get("scale")
    detached = apply_window_follow(overlay_key, FOLLOW_WORLD, **write_kwargs)
    extra["sParentDevice"] = detached.get("sParentDevice", "")
    extra["detach_ok"] = bool(detached.get("ok"))
    written = detached.get("xfTransform") or detached.get("new_xf")
    if isinstance(written, dict):
        extra["xfTransform"] = written
        trans = written.get("translation")
        if isinstance(trans, dict):
            extra["world_position"] = trans
    if plan.get("warning"):
        extra["detach_warning"] = str(plan["warning"])
    if not detached.get("ok"):
        extra["detach_warning"] = str(
            detached.get("hint") or detached.get("error") or extra.get("detach_warning")
            or "sParentDevice clear failed"
        )
    return extra


def _freeze_snapshot(snapshot_id: str, frozen: bool) -> dict[str, Any]:
    store = get_store()
    snap = store.get(snapshot_id)
    if snap is None:
        return {"ok": False, "error": f"unknown snapshot_id {snapshot_id}", "kind": KIND_SNAPSHOT}
    snap.frozen = bool(frozen)
    store.put(snap)
    payload = snap.public_dict()
    payload["ok"] = True
    payload["kind"] = KIND_SNAPSHOT
    payload["id"] = snap.snapshot_id
    payload["frozen"] = bool(snap.frozen)
    payload["persistent"] = True
    return payload


def _freeze_daemon(ident: str, kind: str | None, frozen: bool) -> dict[str, Any]:
    params: dict[str, Any] = {"id": ident, "frozen": frozen}
    if kind:
        params["kind"] = kind
    return _daemon_call("set_frozen", params)


def _collect_items(payload: dict[str, Any]) -> list[dict[str, Any]]:
    items = payload.get("items")
    if isinstance(items, list):
        return [item for item in items if isinstance(item, dict)]
    if payload.get("ok") and payload.get("id"):
        return [
            {
                "kind": payload.get("kind"),
                "id": payload.get("id"),
                "frozen": payload.get("frozen"),
                "overlay_key": payload.get("overlay_key"),
            }
        ]
    return []


def _set_frozen(
    frozen: bool,
    *,
    id: str | None = None,
    kind: str | None = None,
    target: str | None = None,
    overlay_key: str | None = None,
    window_id: int | None = None,
) -> dict[str, Any]:
    try:
        kind_n = normalize_kind(kind)
    except ValueError as exc:
        return {"ok": False, "error": str(exc), "frozen": frozen}

    ident = ident_text(id if id is not None else target)
    key = ident_text(overlay_key)
    if window_id is not None and kind_n is None:
        kind_n = KIND_WINDOW
    if key and kind_n is None:
        kind_n = KIND_WINDOW
    if not key and window_id is None and (
        is_all_target(ident, kind_n) or (kind_n is not None and not ident)
    ):
        return _set_frozen_all(frozen, kind_n)

    if kind_n == KIND_WINDOW or key or window_id is not None:
        match = None
        if key:
            match = _window_match(key) or {"overlay_key": key, "window_id": window_id}
        elif window_id is not None:
            match = _window_match(str(window_id)) or {"overlay_key": "", "window_id": window_id}
        elif ident:
            match = _window_match(ident)
        overlay = str((match or {}).get("overlay_key") or key or ident)
        if not overlay:
            return {"ok": False, "error": "overlay_key is required", "kind": KIND_WINDOW}
        wid = (match or {}).get("window_id")
        if wid is None:
            wid = window_id
        return _freeze_window(overlay, wid if isinstance(wid, int) else None, frozen)

    if kind_n == KIND_SNAPSHOT:
        if not ident:
            return {"ok": False, "error": "id is required", "kind": KIND_SNAPSHOT}
        return _freeze_snapshot(ident, frozen)

    if kind_n in {KIND_MODEL, KIND_CALLOUT}:
        if not ident:
            return {"ok": False, "error": "id is required", "kind": kind_n}
        result = _freeze_daemon(ident, kind_n, frozen)
        if result.get("ok"):
            result.setdefault("frozen", frozen)
            result.setdefault("kind", kind_n)
            result.setdefault("id", ident)
        return result

    # Auto-detect: window, then daemon model/callout, then snapshot.
    if ident:
        match = _window_match(ident)
        if match and match.get("overlay_key"):
            wid = match.get("window_id")
            return _freeze_window(
                str(match["overlay_key"]),
                wid if isinstance(wid, int) else None,
                frozen,
            )
        daemon = _freeze_daemon(ident, None, frozen)
        if daemon.get("ok"):
            daemon.setdefault("frozen", frozen)
            daemon.setdefault("id", ident)
            return daemon
        snap = get_store().get(ident)
        if snap is not None:
            return _freeze_snapshot(ident, frozen)
        error = str(daemon.get("error") or "unknown id")
        return {"ok": False, "error": error, "id": ident}

    return {"ok": False, "error": "id, overlay_key, or kind=all is required", "frozen": frozen}


def _set_frozen_all(frozen: bool, kind: str | None) -> dict[str, Any]:
    items: list[dict[str, Any]] = []
    warnings: list[str] = []
    want_window = kind in {None, KIND_ALL, KIND_WINDOW}
    want_daemon = kind in {None, KIND_ALL, KIND_MODEL, KIND_CALLOUT}
    want_snapshot = kind in {None, KIND_ALL, KIND_SNAPSHOT}

    if want_window:
        seen: set[str] = set()
        for window in _listed_windows():
            key = str(window.get("overlay_key") or "")
            if not key or key in seen:
                continue
            seen.add(key)
            result = _freeze_window(key, window.get("window_id"), frozen)
            items.append(result)
            if result.get("detach_warning"):
                warnings.append(str(result["detach_warning"]))
        if not frozen:
            for key in list(frozen_windows()):
                if key in seen:
                    continue
                items.append(_freeze_window(key, None, False))

    if want_daemon:
        daemon_kind = None if kind in {None, KIND_ALL} else kind
        params: dict[str, Any] = {"id": "all", "frozen": frozen}
        if daemon_kind:
            params["kind"] = daemon_kind
        daemon = _daemon_call("set_frozen", params)
        if daemon.get("ok"):
            items.extend(_collect_items(daemon))
        elif daemon.get("error"):
            warnings.append(str(daemon["error"]))

    if want_snapshot:
        for snap in get_store().list():
            items.append(_freeze_snapshot(snap.snapshot_id, frozen))

    return {
        "ok": True,
        "frozen": frozen,
        "count": len(items),
        "items": items,
        "warnings": warnings,
    }


def freeze(
    id: str | None = None,
    kind: str | None = None,
    target: str | None = None,
    overlay_key: str | None = None,
    window_id: int | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Lock a window, 3D model, callout/marker, or snapshot at its current world pose."""
    status_text, bubble = _emit_status_bubble(status, "Freezing item")
    result = _set_frozen(
        True,
        id=id,
        kind=kind,
        target=target,
        overlay_key=overlay_key,
        window_id=window_id,
    )
    return _attach_status(_hint_if_still_docked(result), status_text, bubble)


def unfreeze(
    id: str | None = None,
    kind: str | None = None,
    target: str | None = None,
    overlay_key: str | None = None,
    window_id: int | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Clear the frozen lock so the target can move, follow, or simulate again."""
    status_text, bubble = _emit_status_bubble(status, "Unfreezing item")
    result = _set_frozen(
        False,
        id=id,
        kind=kind,
        target=target,
        overlay_key=overlay_key,
        window_id=window_id,
    )
    return _attach_status(result, status_text, bubble)


def list_frozen() -> dict[str, Any]:
    """List windows, models, callouts, and snapshots currently marked frozen."""
    windows: list[dict[str, Any]] = []
    for overlay_key, record in frozen_windows().items():
        item = {
            "kind": KIND_WINDOW,
            "id": overlay_key,
            "overlay_key": overlay_key,
            "window_id": record.get("window_id"),
            "frozen": True,
        }
        windows.append(item)
    for window in _listed_windows():
        key = str(window.get("overlay_key") or "")
        if key and is_window_frozen(key, window.get("window_id")):
            if not any(item.get("overlay_key") == key for item in windows):
                windows.append(
                    {
                        "kind": KIND_WINDOW,
                        "id": key,
                        "overlay_key": key,
                        "window_id": window.get("window_id"),
                        "frozen": True,
                    }
                )

    daemon = _daemon_call("list_frozen")
    models = list(daemon.get("models") or []) if daemon.get("ok") else []
    drawings = list(daemon.get("drawings") or []) if daemon.get("ok") else []
    if not daemon.get("ok"):
        state = _daemon_call("get_spatial_state")
        models = [m for m in (state.get("models") or []) if isinstance(m, dict) and m.get("frozen")]
        drawings = [
            d for d in (state.get("drawings") or []) if isinstance(d, dict) and d.get("frozen")
        ]

    snapshots: list[dict[str, Any]] = []
    for snap in get_store().list():
        if not snap.frozen:
            continue
        payload = snap.public_dict()
        payload["id"] = snap.snapshot_id
        payload["kind"] = KIND_SNAPSHOT
        snapshots.append(payload)
    items: list[dict[str, Any]] = []
    items.extend(windows)
    for model in models:
        items.append(
            {
                "kind": KIND_MODEL,
                "id": model.get("id"),
                "frozen": True,
                "x": model.get("x"),
                "y": model.get("y"),
                "z": model.get("z"),
            }
        )
    for drawing in drawings:
        items.append(
            {
                "kind": KIND_CALLOUT if drawing.get("kind") == "callout" else drawing.get("kind"),
                "id": drawing.get("id"),
                "overlay_key": drawing.get("overlay_key"),
                "frozen": True,
                "position": drawing.get("position"),
            }
        )
    for snap in snapshots:
        items.append(
            {
                "kind": KIND_SNAPSHOT,
                "id": snap.get("snapshot_id"),
                "snapshot_id": snap.get("snapshot_id"),
                "frozen": True,
                "persistent": True,
            }
        )
    return {
        "ok": True,
        "windows": windows,
        "models": models,
        "callouts": drawings,
        "snapshots": snapshots,
        "items": items,
        "count": len(items),
    }


def kde_monitors(
    action: str = "status",
    count: int | None = None,
    output: str | int | None = None,
    side: str | None = None,
    auto_configure: bool = False,
) -> dict[str, Any]:
    """Native multi-monitor KDE Desktop Mode control (see kde_monitors module)."""
    return kde_monitors_impl(
        action=action, count=count, output=output, side=side, auto_configure=auto_configure
    )
