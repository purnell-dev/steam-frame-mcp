"""Immediate in-flight 3D cursor bubble at the MCP tool-call boundary."""

from __future__ import annotations

import os
import shlex
from pathlib import Path
from typing import Any

from fastmcp.server.middleware import CallNext, Middleware, MiddlewareContext
from fastmcp.tools.base import ToolResult
from mcp import types as mt

from steam_frame_mcp.settings import resolve_auto_bubble
from steam_frame_mcp.tools import get_client

INFLIGHT_TTL_S = 6.0
INFLIGHT_TIMEOUT_S = 0.25
_MAX_TARGET_CHARS = 24

# Explicit cursor, bubble, and preference tools own the bubble themselves.
SKIP_TOOLS = frozenset(
    {
        "cursor_bubble",
        "cursor_glide",
        "cursor_hide",
        "set_capture_preferences",
        "get_capture_preferences",
    }
)

_LABELS: dict[str, str] = {
    "health_check": "Checking health",
    "get_battery_status": "Checking battery",
    "get_spatial_state": "Checking spatial state",
    "list_windows": "Listing windows",
    "launch_floating_app": "Launching app",
    "move_floating_window": "Moving window",
    "resize_floating_window": "Resizing window",
    "dock_window": "Docking window",
    "toggle_curvature": "Adjusting curvature",
    "control_dashboard": "Controlling dashboard",
    "freeze": "Freezing",
    "unfreeze": "Unfreezing",
    "list_frozen": "Listing frozen items",
    "close_window": "Closing window",
    "audio_output_volume": "Adjusting audio",
    "mic_input_volume": "Adjusting microphone",
    "capture_screen": "Capturing screen",
    "capture_fov": "Capturing view",
    "record_clip": "Recording clip",
    "capture_spatial_snapshot": "Capturing snapshot",
    "list_spatial_snapshots": "Listing snapshots",
    "delete_spatial_snapshot": "Deleting snapshot",
    "project_snapshot_points": "Projecting points",
    "project_snapshot_region": "Projecting region",
    "input_action": "Sending input",
    "draw_callout": "Drawing callout",
    "scroll_callout": "Scrolling callout",
    "draw_3d_object": "Drawing object",
    "spawn_3d_model": "Spawning model",
    "update_3d_model": "Updating model",
    "remove_3d_model": "Removing model",
    "show_toast": "Showing toast",
    "trigger_haptic": "Triggering haptic",
    "apply_impulse": "Applying impulse",
    "set_object_physics": "Setting physics",
    "mark_surface": "Marking surface",
    "show_surface_outline": "Updating surface outline",
    "set_surface_color": "Updating surface color",
    "toggle_surfaces_hidden": "Toggling surfaces visibility",
    "remove_surface": "Removing surface",
    "list_surfaces": "Listing surfaces",
    "clear_drawings": "Clearing drawings",
}


def _short(value: Any) -> str | None:
    if value is None:
        return None
    text = str(value).strip()
    if not text or len(text) > _MAX_TARGET_CHARS:
        return None
    return text


def _command_name(command: Any) -> str | None:
    try:
        if isinstance(command, str):
            parts = shlex.split(command)
        elif isinstance(command, (list, tuple)):
            parts = [str(p) for p in command]
        else:
            return None
    except ValueError:
        return None
    for part in parts:
        if "=" in part and not part.startswith(("/", ".")):
            continue  # leading VAR=value env assignments
        name = Path(part).name
        if name in {"env", "flatpak", "run"}:
            continue
        return _short(name)
    return None


def _with_target(verb: str, target: str | None) -> str:
    return f"{verb} {target}" if target else verb


def inflight_label(name: str, arguments: dict[str, Any] | None) -> str:
    """Crisp human-readable in-flight label for a tool call."""
    args = arguments or {}
    label: str | None = None
    if name == "launch_floating_app":
        label = _with_target("Launching", _command_name(args.get("command")))
        if label == "Launching":
            label = "Launching app"
    elif name == "toggle_arcturus_vision":
        label = "Switching Arcturus Vision"
    elif name == "performance_mode":
        label = (
            "Setting performance mode"
            if args.get("mode") is not None
            else "Checking performance mode"
        )
    elif name in {"audio_output_volume", "mic_input_volume"}:
        mutating = any(args.get(k) is not None for k in ("volume_percent", "delta_percent", "mute"))
        noun = "audio" if name == "audio_output_volume" else "microphone"
        label = f"Adjusting {noun}" if mutating else f"Checking {noun}"
    elif name == "kde_monitors":
        action = str(args.get("action") or "status").lower()
        label = "Checking monitors" if action == "status" else "Configuring monitors"
    elif name == "dock_window":
        location = str(args.get("location") or "world").lower()
        label = "Floating window" if location in {"world", "undock", "float"} else "Docking window"
    elif name == "spawn_3d_model":
        source = args.get("source") or args.get("model") or args.get("path")
        target = _short(Path(str(source)).stem) if source else None
        label = _with_target("Spawning", target) if target else "Spawning model"
    elif name in {"move_floating_window", "resize_floating_window", "close_window", "freeze", "unfreeze", "toggle_curvature"}:
        base = _LABELS[name]
        target = _short(args.get("overlay_key") or args.get("target"))
        if target and ("." in target or "/" in target):
            target = None  # raw overlay keys are not human-readable
        label = _with_target(base, target)
    if label is None:
        label = _LABELS.get(name) or (name.replace("_", " ").strip().capitalize() or "Working")
    return f"{label}\u2026"


def emit_inflight_bubble(name: str, arguments: dict[str, Any] | None) -> bool:
    """Best-effort single daemon call. Never raises; never blocks a tool call."""
    try:
        if not name or name in SKIP_TOOLS or not resolve_auto_bubble():
            return False
        if arguments and arguments.get("status") == "":
            return False  # caller explicitly suppressed status bubbles
        client = get_client()
        if not os.path.exists(client.socket_path):
            return False
        client.call(
            "cursor_bubble",
            {"text": inflight_label(name, arguments), "kind": "thought", "ttl_s": INFLIGHT_TTL_S},
            timeout_s=INFLIGHT_TIMEOUT_S,
        )
        return True
    except Exception:
        return False


class InflightBubbleMiddleware(Middleware):
    """Show an in-flight cursor bubble the moment a tool call arrives, before it runs."""

    async def on_call_tool(
        self,
        context: MiddlewareContext[mt.CallToolRequestParams],
        call_next: CallNext[mt.CallToolRequestParams, ToolResult],
    ) -> ToolResult:
        try:
            emit_inflight_bubble(context.message.name, context.message.arguments)
        except Exception:
            pass
        return await call_next(context)
