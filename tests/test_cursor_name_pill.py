"""Cursor name pill: agent-chosen name only, default MCP, status goes to bubbles."""

from __future__ import annotations

import asyncio
from pathlib import Path

from steam_frame_mcp import server, tools
from steam_frame_mcp.daemon_client import DaemonClient
from tests.mock_daemon import MockDaemon


def test_cursor_set_label_roundtrip(tmp_path: Path) -> None:
    sock = str(tmp_path / "label.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        assert tools.cursor_glide(x=0.1, y=1.3, z=-0.9, status="drawing")["label"] == "MCP"
        res = tools.cursor_set_label("Nova")
        assert res["ok"] is True
        assert res["cursor_label"] == "Nova"
        glide = tools.cursor_glide(x=0.1, y=1.3, z=-0.9, status="placing lamp")
        assert glide["label"] == "Nova"
        assert glide["status"] == "placing lamp"
        assert tools.cursor_set_label("")["cursor_label"] == "MCP"
    finally:
        tools.set_client(None)
        daemon.stop()


def test_cursor_set_label_registered() -> None:
    names = {t.name for t in asyncio.run(server.mcp.list_tools())}
    assert "cursor_set_label" in names
