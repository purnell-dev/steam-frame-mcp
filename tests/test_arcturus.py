from __future__ import annotations

import os
from pathlib import Path

import pytest

from steam_frame_mcp import arcturus, tools


def _locks_for(lock: Path, kind: str) -> str:
    st = lock.stat()
    key = f"{os.major(st.st_dev):02x}:{os.minor(st.st_dev):02x}:{st.st_ino}"
    return (
        "1: FLOCK  ADVISORY  READ 2904 08:08:2851615 0 EOF\n"
        f"34: FLOCK  ADVISORY  {kind} 2832 {key} 0 EOF\n"
    )


def test_night_vision_detected_from_exclusive_lock(tmp_path: Path) -> None:
    lock = tmp_path / "passthrough_camera.lock"
    lock.touch()
    locks = tmp_path / "locks"
    locks.write_text(_locks_for(lock, "WRITE"))
    assert arcturus.night_vision_active(lock, locks) is True
    locks.write_text(_locks_for(lock, "READ"))
    assert arcturus.night_vision_active(lock, locks) is False
    locks.write_text("")
    assert arcturus.night_vision_active(lock, locks) is False
    assert arcturus.night_vision_active(tmp_path / "missing", locks) is False


class FakeSwitch:
    def __init__(self, night: bool = False, settles: bool = True) -> None:
        self.night = night
        self.settles = settles
        self.calls: list[bool] = []

    def set_color(self, color: bool) -> str | None:
        self.calls.append(color)
        if self.settles:
            self.night = not color
        return None


@pytest.fixture
def fake(monkeypatch: pytest.MonkeyPatch) -> FakeSwitch:
    switch = FakeSwitch()
    monkeypatch.setattr(arcturus, "_service_available", lambda: True)
    monkeypatch.setattr(arcturus, "night_vision_active", lambda: switch.night)
    monkeypatch.setattr(arcturus, "_set_color_passthrough", switch.set_color)
    monkeypatch.setattr(arcturus, "SETTLE_TIMEOUT_S", 0.2)
    return switch


def test_enable_night_vision(fake: FakeSwitch) -> None:
    result = tools.toggle_arcturus_vision(enabled=True)
    assert result == {"ok": True, "enabled": True, "mode": "night_vision"}
    assert fake.calls == [False]


def test_disable_returns_to_passthrough(fake: FakeSwitch) -> None:
    fake.night = True
    result = tools.toggle_arcturus_vision(enabled=False)
    assert result == {"ok": True, "enabled": False, "mode": "passthrough"}
    assert fake.calls == [True]


def test_none_toggles(fake: FakeSwitch) -> None:
    assert tools.toggle_arcturus_vision()["enabled"] is True
    assert tools.toggle_arcturus_vision()["enabled"] is False
    assert fake.calls == [False, True]


def test_already_in_state_does_not_switch(fake: FakeSwitch) -> None:
    result = tools.toggle_arcturus_vision(enabled=False)
    assert result["enabled"] is False
    assert fake.calls == []


def test_reports_when_mode_does_not_change(fake: FakeSwitch) -> None:
    fake.settles = False
    result = tools.toggle_arcturus_vision(enabled=True)
    assert result["ok"] is False
    assert result["enabled"] is False


def test_reports_when_camera_switch_missing(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(arcturus, "_service_available", lambda: False)
    result = tools.toggle_arcturus_vision()
    assert result["ok"] is False
    assert "not running" in result["error"]
