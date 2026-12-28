"""The MCP guidance tells the calling model to pick and set its own cursor pill name."""

from __future__ import annotations

import asyncio

from steam_frame_mcp import server


def _flat(text: str | None) -> str:
    return " ".join(str(text or "").split()).lower()


def test_instructions_require_agent_chosen_name() -> None:
    text = _flat(server.mcp.instructions)
    assert "cursor_set_label" in text
    assert "first spatial interaction" in text
    assert 'generic "mcp" placeholder' in text
    assert "never put status text in the name pill" in text
    assert "cursor_bubble" in text


def test_label_and_glide_docstrings_require_agent_chosen_name() -> None:
    listed = {t.name: t for t in asyncio.run(server.mcp.list_tools())}
    for name in ("cursor_set_label", "cursor_glide"):
        text = _flat(listed[name].description)
        assert '"mcp"' in text
        assert "status" in text
        assert "16 characters" in text
    assert "cursor_set_label" in _flat(listed["cursor_glide"].description)
    label_text = _flat(listed["cursor_set_label"].description)
    assert "first spatial interaction" in label_text
    assert "never put status text" in label_text
