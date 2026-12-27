"""Shared pytest fixtures. Shutter audio is muted by default so on-device runs stay quiet."""

from __future__ import annotations

from collections.abc import Iterator
from typing import Any

import pytest

from steam_frame_mcp.freeze import reset_window_freezes


def pytest_configure(config: pytest.Config) -> None:
    config.addinivalue_line(
        "markers",
        "real_shutter_sound: opt out of the autouse shutter mute (tests play_shutter_sound itself)",
    )


@pytest.fixture(autouse=True)
def _reset_window_freezes() -> Iterator[None]:
    reset_window_freezes()
    yield
    reset_window_freezes()


@pytest.fixture(autouse=True)
def mute_shutter_sound(
    request: pytest.FixtureRequest, monkeypatch: pytest.MonkeyPatch
) -> Iterator[None]:
    """Mute camera1.wav during pytest. Mark a test with real_shutter_sound to opt out."""
    if request.node.get_closest_marker("real_shutter_sound"):
        yield
        return

    def _muted() -> dict[str, Any]:
        return {"played": False, "player": None, "path": None, "muted": True}

    monkeypatch.setattr("steam_frame_mcp.shutter.play_shutter_sound", _muted)
    monkeypatch.setattr("steam_frame_mcp.tools.play_shutter_sound", _muted)
    yield



@pytest.fixture(autouse=True)
def isolate_floating_placement(monkeypatch: pytest.MonkeyPatch) -> None:
    """Keep placement tests off live vrwebhelper CDP (8089), vrcmd, and the VR daemon.

    Defaults to "already floating in World"; tests covering auto-undock override these.
    """
    monkeypatch.setattr(
        "steam_frame_mcp.windows.inspect_floating_window",
        lambda key, port=None: {"ok": True, "dock_location": 4},
    )
    monkeypatch.setattr("steam_frame_mcp.windows._spatial_state", lambda: {})
