"""Persistent capture preferences under the steam-frame-mcp config dir."""

from __future__ import annotations

import json
import os
from dataclasses import dataclass
from pathlib import Path
from typing import Any


def config_dir() -> Path:
    env = os.environ.get("STEAM_FRAME_MCP_CONFIG_DIR")
    if env:
        return Path(env)
    xdg = os.environ.get("XDG_CONFIG_HOME")
    if xdg:
        return Path(xdg) / "steam-frame-mcp"
    return Path.home() / ".config" / "steam-frame-mcp"


def settings_path() -> Path:
    return config_dir() / "settings.json"


def _parse_bool(value: Any, default: bool = True) -> bool:
    if value is None:
        return default
    if isinstance(value, bool):
        return value
    if isinstance(value, (int, float)):
        return bool(value)
    text = str(value).strip().lower()
    if text in {"1", "true", "yes", "on"}:
        return True
    if text in {"0", "false", "no", "off"}:
        return False
    return default


@dataclass
class CapturePreferences:
    shutter_sound: bool = True
    shutter_haptic: bool = True
    toast: bool = True
    auto_cursor: bool = True
    auto_bubble: bool = True


def load_settings() -> dict[str, Any]:
    path = settings_path()
    if not path.is_file():
        return {}
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return {}
    return data if isinstance(data, dict) else {}


def save_settings(data: dict[str, Any]) -> Path:
    path = settings_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)
    return path


def set_capture_preferences(
    shutter_sound: bool | None = None,
    shutter_haptic: bool | None = None,
    toast: bool | None = None,
    auto_cursor: bool | None = None,
    auto_bubble: bool | None = None,
) -> CapturePreferences:
    data = load_settings()
    if shutter_sound is not None:
        data["shutter_sound"] = bool(shutter_sound)
    if shutter_haptic is not None:
        data["shutter_haptic"] = bool(shutter_haptic)
    if auto_cursor is not None:
        data["auto_cursor"] = bool(auto_cursor)
    if auto_bubble is not None:
        data["auto_bubble"] = bool(auto_bubble)
    save_settings(data)
    return stored_capture_preferences()


def stored_capture_preferences() -> CapturePreferences:
    data = load_settings()
    return CapturePreferences(
        shutter_sound=_parse_bool(data.get("shutter_sound"), True),
        shutter_haptic=_parse_bool(data.get("shutter_haptic"), True),
        toast=True,  # Ignore legacy persisted values; capture toasts default on.
        auto_cursor=_parse_bool(data.get("auto_cursor"), True),
        auto_bubble=_parse_bool(data.get("auto_bubble"), True),
    )


def resolve_capture_preferences(
    shutter_sound: bool | None = None,
    toast: bool | None = None,
) -> CapturePreferences:
    """Per-call arg > STEAM_FRAME_MCP_* env > settings.json > default true.

    Toasts ignore env and settings: they are on unless this call sets toast=False.
    """
    stored = stored_capture_preferences()
    env_sound = os.environ.get("STEAM_FRAME_MCP_SHUTTER_SOUND")
    sound = stored.shutter_sound
    if env_sound is not None and env_sound != "":
        sound = _parse_bool(env_sound, sound)
    if shutter_sound is not None:
        sound = bool(shutter_sound)
    toast_pref = True if toast is None else bool(toast)
    return CapturePreferences(
        shutter_sound=sound,
        shutter_haptic=stored.shutter_haptic,
        toast=toast_pref,
        auto_cursor=resolve_auto_cursor(),
        auto_bubble=resolve_auto_bubble(),
    )


def resolve_auto_cursor(move_cursor: bool | None = None) -> bool:
    """Per-call move_cursor > STEAM_FRAME_MCP_AUTO_CURSOR env > settings.json > default true."""
    stored = stored_capture_preferences()
    enabled = stored.auto_cursor
    env = os.environ.get("STEAM_FRAME_MCP_AUTO_CURSOR")
    if env is not None and env != "":
        enabled = _parse_bool(env, enabled)
    if move_cursor is not None:
        enabled = bool(move_cursor)
    return enabled


def resolve_auto_bubble() -> bool:
    """STEAM_FRAME_MCP_AUTO_BUBBLE env > settings.json > default true."""
    stored = stored_capture_preferences()
    enabled = stored.auto_bubble
    env = os.environ.get("STEAM_FRAME_MCP_AUTO_BUBBLE")
    if env is not None and env != "":
        enabled = _parse_bool(env, enabled)
    return enabled
