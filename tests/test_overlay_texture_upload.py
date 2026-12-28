"""Guard the OpenVR overlay texture path against the SetOverlayRaw shm leak.

Steam Frame's vrclient leaks one shared-memory block per SetOverlayRaw call and
refuses new blocks after 200, returning VROverlayError_RequestFailed. That left
the Grok cursor and its bubbles permanently invisible. Overlay textures must go
through SetOverlayFromFile with a fresh, monotonically increasing PNG path per
upload instead. Two alternating paths were not enough: SteamVR caches file
textures by path, so a 3rd+ upload could show a stale texture.
"""

from pathlib import Path

BACKEND = Path(__file__).resolve().parents[1] / "daemon" / "src" / "sf_vr_openvr.cpp"


def _texture_upload_body() -> str:
    src = BACKEND.read_text(encoding="utf-8")
    start = src.index("bool set_overlay_texture(")
    end = src.index("bool set_overlay_transform(", start)
    return src[start:end]


def test_overlay_textures_do_not_use_set_overlay_raw() -> None:
    body = _texture_upload_body()
    assert "SetOverlayRaw(" not in body
    assert "SetOverlayFromFile(" in body


def test_overlay_texture_files_use_unique_paths() -> None:
    body = _texture_upload_body()
    assert "texture_flip_" not in body
    assert "flip ^= 1u" not in body
    assert "files.next_seq()" in body
    assert "files.commit(path)" in body
    assert "write_png_rgba(" in body
    helper = (BACKEND.parents[1] / "src" / "sf_overlay_tex.cpp").read_text(encoding="utf-8")
    assert "std::to_string(seq)" in helper
