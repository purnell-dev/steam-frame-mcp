"""MCP tool handlers. Kept as plain functions so unit tests can call them directly."""

from __future__ import annotations

import base64
import time
from collections.abc import Sequence
from pathlib import Path
from typing import Any

from steam_frame_mcp.capture import capture_screen as capture_screen_impl
from steam_frame_mcp.capture import capture_v4l2_png, default_fov_path, png_is_blank, read_png_rgba
from steam_frame_mcp.daemon_client import DaemonClient, DaemonError
from steam_frame_mcp.dashboard_cdp import move_floating_window as move_floating_window_cdp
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
from steam_frame_mcp.health import health_check as health_check_impl
from steam_frame_mcp.input_ei import input_action as input_action_impl
from steam_frame_mcp.model_convert import resolve_model_source
from steam_frame_mcp.parsers import parse_vrcmd_overlays
from steam_frame_mcp.runtime import run_cmd, vrcmd_path
from steam_frame_mcp.settings import resolve_capture_preferences
from steam_frame_mcp.settings import set_capture_preferences as store_prefs
from steam_frame_mcp.shutter import HAPTIC_DURATION_US, play_shutter_sound
from steam_frame_mcp.spatial import (
    CURSOR_STATUS,
    Chaperone,
    Panel,
    Vec3,
    cursor_first_sequence,
    matrix_from_pose,
    normalize_controllers,
    park_beside_panel,
)
from steam_frame_mcp.windows import close_window as close_window_impl
from steam_frame_mcp.windows import launch_floating_app as launch_floating_app_impl
from steam_frame_mcp.windows import list_windows as list_windows_impl
from steam_frame_mcp.windows import relative_window_translation, snapshot_visible_gamescope_overlay

_CLIENT: DaemonClient | None = None
_BUBBLE_KINDS = {"reply", "thought", "typing"}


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


def _avatar_glide(
    status: str,
    *,
    move_cursor: bool = True,
    point: Vec3 | None = None,
    overlay_key: str | None = None,
) -> dict[str, Any] | None:
    """Glide the OEM Grok cursor as the agent avatar. No-op when move_cursor is false."""
    if not move_cursor:
        return None
    params: dict[str, Any] = {"status": status, "duration_s": 0.4}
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


def get_spatial_state() -> dict[str, Any]:
    state = _daemon_call("get_spatial_state")
    windows = list_windows_impl()
    vrcmd = vrcmd_path()
    overlays_cli: list[dict[str, Any]] = []
    if vrcmd:
        proc = run_cmd([vrcmd, "--overlays"], timeout_s=8.0)
        overlays_cli = [
            {
                "key": item.key,
                "visible": item.visible,
                "width_px": item.width_px,
                "height_px": item.height_px,
                "flags": item.flags,
                "width_m": item.width_m,
            }
            for item in parse_vrcmd_overlays(proc.stdout)
        ]
    if "error" in state and not state.get("overlays"):
        state = {"ok": False, "error": state.get("error"), "overlays": []}
    state["controllers"] = normalize_controllers(state.get("controllers"))
    state["gamescope_windows"] = windows
    state["vrcmd_overlays"] = overlays_cli
    return state


def list_windows() -> dict[str, Any]:
    windows = list_windows_impl()
    return {"ok": True, "windows": windows, "count": len(windows)}


def launch_floating_app(
    command: Sequence[str] | str,
    timeout_s: float = 8.0,
    dock_location: str = "world",
    move_cursor: bool = True,
    position: str | None = None,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    gap_m: float = 0.20,
    relative_to: str | None = None,
    restore_previous_window: bool = True,
) -> dict[str, Any]:
    if isinstance(command, str):
        argv = command.split()
    else:
        argv = list(command)
    avatar = _avatar_glide(CURSOR_STATUS["launch"], move_cursor=move_cursor)
    spatial_state = None
    want_place = dock_location != "dashboard" and (
        restore_previous_window
        or position
        or relative_to
        or (x is not None and y is not None and z is not None)
    )
    if want_place:
        raw = _daemon_call("get_spatial_state")
        if isinstance(raw, dict) and "error" not in raw:
            spatial_state = raw
    result = launch_floating_app_impl(
        argv,
        timeout_s=timeout_s,
        dock_location=dock_location,
        position=position,
        x=x,
        y=y,
        z=z,
        gap_m=gap_m,
        relative_to=relative_to,
        restore_previous_window=restore_previous_window,
        spatial_state=spatial_state,
    )
    parked = None
    if move_cursor and result.overlay_key:
        parked = _avatar_glide(
            CURSOR_STATUS["launch"], move_cursor=True, overlay_key=result.overlay_key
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
        "move_cursor": move_cursor,
    }
    if result.previous_overlay_key:
        out["previous_overlay_key"] = result.previous_overlay_key
    if result.placement is not None:
        out["placement"] = result.placement
    if result.placement_warning:
        out["placement_warning"] = result.placement_warning
    if parked or avatar:
        out["cursor"] = parked or avatar
    return out


def move_floating_window(
    overlay_key: str,
    position: str | None = None,
    relative_to: str | None = None,
    gap_m: float = 0.20,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    dx: float | None = None,
    dy: float | None = None,
    dz: float | None = None,
    restore_overlay_key: str | None = None,
) -> dict[str, Any]:
    """Move an already-floating Gamescope window via dashboard CDP."""
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    translation = None
    delta = None
    rotation = None
    explicit = x is not None and y is not None and z is not None
    if explicit:
        translation = {"x": float(x), "y": float(y), "z": float(z)}
    elif position:
        state = _daemon_call("get_spatial_state")
        ref_state = state if isinstance(state, dict) and "error" not in state else None
        ref = snapshot_visible_gamescope_overlay(overlay_key=relative_to, state=ref_state)
        if ref is None:
            return {"ok": False, "error": "reference overlay not found"}
        try:
            translation = relative_window_translation(ref, position, gap_m)
        except ValueError as exc:
            return {"ok": False, "error": str(exc)}
        rotation = ref.get("orientation") if isinstance(ref.get("orientation"), dict) else None
    elif dx is not None or dy is not None or dz is not None:
        delta = {"x": float(dx or 0.0), "y": float(dy or 0.0), "z": float(dz or 0.0)}
    if translation is None and delta is None and not restore_overlay_key:
        return {
            "ok": False,
            "error": "provide position, x/y/z, dx/dy/dz, or restore_overlay_key",
        }
    return move_floating_window_cdp(
        overlay_key,
        translation=translation,
        delta=delta,
        rotation=rotation,
        restore_overlay_key=restore_overlay_key,
    )


def close_window(
    pid: int | None = None,
    window_id: int | None = None,
    move_cursor: bool = True,
) -> dict[str, Any]:
    overlay_key = _overlay_key_for_window(pid, window_id) if move_cursor else None
    avatar = None
    if pid is not None or window_id is not None:
        avatar = _avatar_glide(
            CURSOR_STATUS["close"], move_cursor=move_cursor, overlay_key=overlay_key
        )
    result = close_window_impl(pid=pid, window_id=window_id)
    result["move_cursor"] = move_cursor
    if avatar:
        result["cursor"] = avatar
    return result


def capture_screen(path: str | None = None, include_base64: bool = False) -> dict[str, Any]:
    return capture_screen_impl(path=path, include_base64=include_base64)


def _controller_connected(sample: dict[str, Any] | None) -> bool:
    if not isinstance(sample, dict):
        return False
    return bool(sample.get("connected") and sample.get("valid"))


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
    if v4l2.get("ok") and not png_is_blank(out):
        v4l2.setdefault("source", "v4l2")
        return v4l2
    if v4l2.get("ok") and png_is_blank(out):
        notes.append("v4l2 frame is blank")
    return None


def _fire_capture_cues(
    controller_role: str | None,
    shutter_sound: bool | None,
) -> dict[str, Any]:
    prefs = resolve_capture_preferences(shutter_sound=shutter_sound)
    cues: dict[str, Any] = {
        "shutter_sound": prefs.shutter_sound,
        "shutter_haptic": prefs.shutter_haptic,
        "shutter_played": False,
        "haptic_ok": False,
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
    measure_depth: bool | None = None,
) -> dict[str, Any]:
    """Capture mixed-reality FOV via IVRScreenshots, then visible HeadsetView, then V4L2."""
    t0 = time.monotonic()
    out = Path(path) if path else default_fov_path()
    out.parent.mkdir(parents=True, exist_ok=True)
    notes: list[str] = []
    state = _daemon_call("get_spatial_state")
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

    source = None
    captured: dict[str, Any] = {}
    order = (
        ("v4l2", "vr_screenshot", "headset_view")
        if prefer_v4l2
        else ("vr_screenshot", "headset_view", "v4l2")
    )
    for method in order:
        if method == "vr_screenshot":
            got = _try_vr_screenshot(out, notes, keep_stereo=want_depth)
        elif method == "headset_view":
            got = _try_headset_view(out, notes)
        else:
            got = await _try_v4l2(out, notes, video_device)
        if got:
            source = str(got.get("source") or method)
            captured = got
            break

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
        }
        return payload

    try:
        width, height, _rgba = read_png_rgba(out)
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
        }

    sample = _pick_controller(state, controller)
    pointed_overlay = None
    laser_2d = None
    origin_2d = None
    crop_uv = cropped_16_9_for_source(source)
    screenshot_fov = uses_screenshot_fov(source, projection if isinstance(projection, dict) else None)
    if sample:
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
        ann = annotate_fov_png(
            out,
            out,
            laser_2d,
            origin_2d=origin_2d,
            draw_ray=True,
            include_crop=include_crop,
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
        depth = measure_stereo_depth(stereo_path, pixel=depth_pixel, projection=proj)
        unlink_quiet(stereo_path)
    elif stereo_path:
        unlink_quiet(stereo_path)

    src_w, src_h = width, height
    if max_width and width > max_width:
        width, height = maybe_downscale_png(out, max_width)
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
    }
    payload.update(_fire_capture_cues(payload["controller"], shutter_sound))
    if crop_path:
        payload["crop_path"] = crop_path
    return _attach_image_fields(payload, out, include_base64)


def set_capture_preferences(
    shutter_sound: bool | None = None,
    shutter_haptic: bool | None = None,
) -> dict[str, Any]:
    prefs = store_prefs(shutter_sound=shutter_sound, shutter_haptic=shutter_haptic)
    return {
        "ok": True,
        "shutter_sound": prefs.shutter_sound,
        "shutter_haptic": prefs.shutter_haptic,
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


def show_surface_outline(surface_id: str = "", visible: bool = True) -> dict[str, Any]:
    return _daemon_call(
        "show_surface_outline", {"surface_id": surface_id, "visible": visible}
    )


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
    move_cursor: bool = True,
) -> dict[str, Any]:
    avatar = None
    if not dry_run:
        overlay_key = _focused_overlay_key() if move_cursor else None
        avatar = _avatar_glide(
            CURSOR_STATUS.get(action, "clicking"),
            move_cursor=move_cursor,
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
    result["move_cursor"] = bool(move_cursor and not dry_run)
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
    move_cursor: bool = True,
) -> dict[str, Any]:
    use_cursor = bool(cursor_first and move_cursor)
    params: dict[str, Any] = {
        "title": title,
        "body": body,
        "badge": badge,
        "cursor_first": use_cursor,
        "move_cursor": use_cursor,
        "status": CURSOR_STATUS["draw"] if use_cursor else "",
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
    return result


def draw_3d_object(
    kind: str = "cube",
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    width_m: float = 0.28,
    cursor_first: bool = True,
    move_cursor: bool = True,
) -> dict[str, Any]:
    use_cursor = bool(cursor_first and move_cursor)
    params: dict[str, Any] = {
        "kind": kind,
        "width_m": width_m,
        "cursor_first": use_cursor,
        "move_cursor": use_cursor,
        "status": CURSOR_STATUS["draw"] if use_cursor else "",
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
    return result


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
    move_cursor: bool = True,
    physics: bool = False,
    mass: float = 1.0,
    restitution: float = 0.45,
    friction: float = 0.6,
    velocity: list[float] | None = None,
    surface_id: str | None = None,
) -> dict[str, Any]:
    resolved = resolve_model_source(source)
    if not resolved.get("ok"):
        return {"ok": False, "error": resolved.get("error", "invalid source"), "source": source}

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
    has_all_coords = "x" in params and "y" in params and "z" in params
    if move_cursor and has_all_coords:
        point = Vec3(float(params["x"]), float(params["y"]), float(params["z"]))
        avatar = _avatar_glide(CURSOR_STATUS["spawn"], move_cursor=True, point=point)

    result = _daemon_call("spawn_3d_model", params)
    if move_cursor and not has_all_coords and result.get("ok") and isinstance(result.get("model"), dict):
        m = result["model"]
        if all(k in m for k in ("x", "y", "z")):
            point = Vec3(float(m["x"]), float(m["y"]), float(m["z"]))
            avatar = _avatar_glide(CURSOR_STATUS["spawn"], move_cursor=True, point=point)
    result.setdefault("sequence", ["cursor_glide", "spawn"] if move_cursor else ["spawn"])
    result["move_cursor"] = move_cursor
    result["converted"] = bool(resolved.get("converted"))
    result["source"] = resolved["source"]
    result["staged"] = staged
    if avatar:
        result["cursor"] = avatar
    return result


def remove_3d_model(model_id: str, move_cursor: bool = True) -> dict[str, Any]:
    avatar = _avatar_glide(CURSOR_STATUS["clear"], move_cursor=move_cursor)
    result = _daemon_call("remove_3d_model", {"id": model_id})
    result["move_cursor"] = move_cursor
    if avatar:
        result["cursor"] = avatar
    return result


def clear_drawings(
    drawing_id: str | None = None,
    move_cursor: bool = True,
    include_models: bool = True,
) -> dict[str, Any]:
    overlay_key = f"steam.frame.mcp.{drawing_id}" if drawing_id else None
    avatar = _avatar_glide(CURSOR_STATUS["clear"], move_cursor=move_cursor, overlay_key=overlay_key)
    params: dict[str, Any] = {"include_models": bool(include_models and not drawing_id)}
    if drawing_id:
        params["id"] = drawing_id
    result = _daemon_call("clear_drawings", params)
    result["move_cursor"] = move_cursor
    result["include_models"] = params["include_models"]
    if avatar:
        result["cursor"] = avatar
    return result
