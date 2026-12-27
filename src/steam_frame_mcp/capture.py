"""Screen capture via gamescopectl, with xwd fallback and a tiny PNG writer."""

from __future__ import annotations

import asyncio
import base64
import ctypes
import ctypes.util
import math
import os
import signal
import struct
import time
import zlib
from pathlib import Path
from typing import Any

from steam_frame_mcp.runtime import run_cmd, which, xdg_runtime_dir


def _png_chunk(tag: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(tag + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)


class _PngImage(ctypes.Structure):
    """libpng simplified-API png_image (stable layout since libpng 1.6)."""

    _fields_ = [
        ("opaque", ctypes.c_void_p),
        ("version", ctypes.c_uint32),
        ("width", ctypes.c_uint32),
        ("height", ctypes.c_uint32),
        ("format", ctypes.c_uint32),
        ("flags", ctypes.c_uint32),
        ("colormap_entries", ctypes.c_uint32),
        ("warning_or_error", ctypes.c_uint32),
        ("message", ctypes.c_char * 64),
    ]


def _load_libpng() -> Any:
    try:
        lib = ctypes.CDLL(ctypes.util.find_library("png16") or "libpng16.so.16")
        lib.png_image_begin_read_from_memory.argtypes = [
            ctypes.POINTER(_PngImage),
            ctypes.c_char_p,
            ctypes.c_size_t,
        ]
        lib.png_image_begin_read_from_memory.restype = ctypes.c_int
        lib.png_image_finish_read.argtypes = [
            ctypes.POINTER(_PngImage),
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_int32,
            ctypes.c_void_p,
        ]
        lib.png_image_finish_read.restype = ctypes.c_int
        lib.png_image_free.argtypes = [ctypes.POINTER(_PngImage)]
        lib.png_image_free.restype = None
    except (OSError, AttributeError):
        return None
    return lib


_LIBPNG = _load_libpng()
_PNG_FORMAT_RGBA = 0x03


def _read_png_rgba_libpng(data: bytes) -> tuple[int, int, bytes] | None:
    """Decode via the system libpng (C speed). None means fall back to the Python decoder."""
    if _LIBPNG is None:
        return None
    image = _PngImage()
    image.version = 1
    if not _LIBPNG.png_image_begin_read_from_memory(ctypes.byref(image), data, len(data)):
        _LIBPNG.png_image_free(ctypes.byref(image))
        return None
    image.format = _PNG_FORMAT_RGBA
    buf = ctypes.create_string_buffer(image.width * image.height * 4)
    ok = _LIBPNG.png_image_finish_read(ctypes.byref(image), None, buf, 0, None)
    width, height = int(image.width), int(image.height)
    _LIBPNG.png_image_free(ctypes.byref(image))
    if not ok:
        return None
    return width, height, buf.raw


def _python_decoder_supports(data: bytes) -> bool:
    """True for the 8-bit non-interlaced gray/gray+alpha/RGB/RGBA PNGs read_png_rgba accepts."""
    if len(data) < 29 or data[:8] != b"\x89PNG\r\n\x1a\n" or data[12:16] != b"IHDR":
        return False
    bit_depth, color_type, interlace = data[24], data[25], data[28]
    return bit_depth == 8 and not interlace and color_type in (0, 2, 4, 6)


def read_png_rgba(path: Path) -> tuple[int, int, bytes]:
    """Decode an 8-bit non-interlaced RGB/RGBA/gray PNG into packed RGBA."""
    data = Path(path).read_bytes()
    if _python_decoder_supports(data):
        fast = _read_png_rgba_libpng(data)
        if fast is not None:
            return fast
    if len(data) < 24 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a png")
    pos = 8
    width = height = bit_depth = color_type = interlace = None
    idat = bytearray()
    while pos + 12 <= len(data):
        length = struct.unpack(">I", data[pos : pos + 4])[0]
        tag = data[pos + 4 : pos + 8]
        chunk = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if tag == b"IHDR":
            width, height, bit_depth, color_type, _comp, _filter, interlace = struct.unpack(
                ">IIBBBBB", chunk[:13]
            )
        elif tag == b"IDAT":
            idat.extend(chunk)
        elif tag == b"IEND":
            break
    if width is None or height is None or bit_depth != 8 or interlace:
        raise ValueError("unsupported png")
    if color_type not in (0, 2, 4, 6):
        raise ValueError("unsupported png color type")
    channels = {0: 1, 2: 3, 4: 2, 6: 4}[color_type]
    raw = zlib.decompress(bytes(idat))
    stride = width * channels
    expected = height * (stride + 1)
    if len(raw) < expected:
        raise ValueError("truncated png idat")

    def _paeth(a: int, b: int, c: int) -> int:
        p = a + b - c
        pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
        if pa <= pb and pa <= pc:
            return a
        if pb <= pc:
            return b
        return c

    rows: list[bytearray] = []
    offset = 0
    prev = bytearray(stride)
    for _ in range(height):
        ftype = raw[offset]
        filt = bytearray(raw[offset + 1 : offset + 1 + stride])
        offset += stride + 1
        recon = bytearray(stride)
        for i, val in enumerate(filt):
            a = recon[i - channels] if i >= channels else 0
            b = prev[i]
            c = prev[i - channels] if i >= channels else 0
            if ftype == 0:
                recon[i] = val
            elif ftype == 1:
                recon[i] = (val + a) & 255
            elif ftype == 2:
                recon[i] = (val + b) & 255
            elif ftype == 3:
                recon[i] = (val + ((a + b) // 2)) & 255
            elif ftype == 4:
                recon[i] = (val + _paeth(a, b, c)) & 255
            else:
                raise ValueError("unsupported png filter")
        rows.append(recon)
        prev = recon

    rgba = bytearray(width * height * 4)
    for y, row in enumerate(rows):
        for x in range(width):
            src = x * channels
            dst = (y * width + x) * 4
            if color_type == 6:
                rgba[dst : dst + 4] = row[src : src + 4]
            elif color_type == 2:
                rgba[dst : dst + 3] = row[src : src + 3]
                rgba[dst + 3] = 255
            elif color_type == 0:
                rgba[dst : dst + 3] = bytes((row[src], row[src], row[src]))
                rgba[dst + 3] = 255
            else:
                rgba[dst : dst + 3] = bytes((row[src], row[src], row[src]))
                rgba[dst + 3] = row[src + 1]
    return width, height, bytes(rgba)


def png_is_blank(path: Path, threshold: int = 10) -> bool:
    """True when the PNG is missing, tiny, or a single flat color (black/navy idle)."""
    try:
        width, height, rgba = read_png_rgba(path)
    except (OSError, ValueError, zlib.error):
        return True
    if width <= 0 or height <= 0:
        return True
    ranges = []
    for channel in range(3):
        values = set(rgba[channel::4])
        ranges.append(max(values) - min(values))
    return all(span <= threshold for span in ranges)


def downscale_rgba(rgba: bytes, width: int, height: int, max_width: int) -> tuple[int, int, bytes]:
    """Box-average downscale when wider than max_width. No-op if max_width <= 0 or already small."""
    if max_width <= 0 or width <= max_width or width <= 0 or height <= 0:
        return width, height, rgba
    new_w = max_width
    new_h = max(1, round(height * max_width / width))
    out = bytearray(new_w * new_h * 4)
    for y in range(new_h):
        y0 = y * height // new_h
        y1 = max(y0 + 1, (y + 1) * height // new_h)
        for x in range(new_w):
            x0 = x * width // new_w
            x1 = max(x0 + 1, (x + 1) * width // new_w)
            rs = gs = bs = ac = count = 0
            for yy in range(y0, y1):
                row = yy * width
                for xx in range(x0, x1):
                    i = (row + xx) * 4
                    rs += rgba[i]
                    gs += rgba[i + 1]
                    bs += rgba[i + 2]
                    ac += rgba[i + 3]
                    count += 1
            dst = (y * new_w + x) * 4
            out[dst] = rs // count
            out[dst + 1] = gs // count
            out[dst + 2] = bs // count
            out[dst + 3] = ac // count
    return new_w, new_h, bytes(out)


def write_png_rgba(path: Path, width: int, height: int, rgba: bytes) -> None:
    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)
        raw.extend(rgba[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n"
    png += _png_chunk(b"IHDR", ihdr)
    png += _png_chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += _png_chunk(b"IEND", b"")
    path.write_bytes(png)


def xwd_to_png(xwd_path: Path, png_path: Path) -> None:
    data = xwd_path.read_bytes()
    if len(data) < 100:
        raise ValueError("xwd too small")
    header_size = struct.unpack(">I", data[0:4])[0]
    width = struct.unpack(">I", data[16:20])[0]
    height = struct.unpack(">I", data[20:24])[0]
    bits_per_pixel = struct.unpack(">I", data[44:48])[0]
    bytes_per_line = struct.unpack(">I", data[48:52])[0]
    ncolors = struct.unpack(">I", data[76:80])[0]
    offset = header_size + ncolors * 12
    pixels = data[offset:]
    rgba = bytearray(width * height * 4)
    bpp = max(1, bits_per_pixel // 8)
    for y in range(height):
        row = pixels[y * bytes_per_line : (y + 1) * bytes_per_line]
        for x in range(width):
            src = x * bpp
            dst = (y * width + x) * 4
            if bpp >= 3:
                b, g, r = row[src], row[src + 1], row[src + 2]
                a = row[src + 3] if bpp >= 4 else 255
            else:
                v = row[src] if src < len(row) else 0
                r = g = b = v
                a = 255
            rgba[dst : dst + 4] = bytes((r, g, b, a))
    write_png_rgba(png_path, width, height, bytes(rgba))


def default_capture_path() -> Path:
    folder = xdg_runtime_dir() / "steam-frame-mcp"
    folder.mkdir(parents=True, exist_ok=True)
    return folder / "capture.png"


def wait_for_png(
    path: Path,
    timeout_s: float = 3.0,
    interval_s: float = 0.025,
) -> bool:
    """Poll until a PNG exists and has a stable non-empty size (gamescopectl writes async)."""
    deadline = time.time() + timeout_s
    last_size = -1
    while time.time() < deadline:
        try:
            size = path.stat().st_size if path.exists() else 0
        except OSError:
            size = 0
        if size > 0 and size == last_size:
            return True
        last_size = size
        time.sleep(interval_s)
    try:
        return path.exists() and path.stat().st_size > 0
    except OSError:
        return False


def capture_screen(
    path: str | None = None, include_base64: bool = False
) -> dict[str, object]:
    out = Path(path) if path else default_capture_path()
    out.parent.mkdir(parents=True, exist_ok=True)
    gamescope = which("gamescopectl")
    method = None
    notes: list[str] = []
    if gamescope:
        env = os.environ.copy()
        env.setdefault("WAYLAND_DISPLAY", "gamescope-0")
        proc = run_cmd([gamescope, "screenshot", str(out)], timeout_s=10.0, env=env)
        if proc.returncode == 0 and wait_for_png(out):
            method = "gamescopectl"
        else:
            notes.append(proc.stderr.strip() or "gamescopectl screenshot failed")
    if method is None:
        xwd = which("xwd")
        if not xwd:
            return {
                "ok": False,
                "path": str(out),
                "method": None,
                "notes": notes + ["neither gamescopectl nor xwd is available"],
            }
        xwd_path = out.with_suffix(".xwd")
        proc = run_cmd(
            [xwd, "-root", "-out", str(xwd_path)],
            timeout_s=10.0,
            env={"DISPLAY": ":0"},
        )
        if proc.returncode != 0 or not xwd_path.exists():
            return {
                "ok": False,
                "path": str(out),
                "method": None,
                "notes": notes + [proc.stderr.strip() or "xwd failed"],
            }
        xwd_to_png(xwd_path, out)
        method = "xwd"
    payload: dict[str, object] = {
        "ok": True,
        "path": str(out),
        "method": method,
        "notes": notes,
    }
    if include_base64 and out.exists():
        payload["image_base64"] = base64.b64encode(out.read_bytes()).decode("ascii")
        payload["mime_type"] = "image/png"
    return payload


DEFAULT_V4L2_DEVICE = "/dev/video99"
V4L2_WAKE_FRAMES = 12
CLIP_DURATION_MIN_S = 1.0
CLIP_DURATION_MAX_S = 30.0
CLIP_FPS_MIN = 5
CLIP_FPS_MAX = 60
CLIP_WIDTH_MIN = 320
CLIP_WIDTH_MAX = 1920
CLIP_TIMEOUT_PAD_S = 15.0
_RECORD_LOCK = asyncio.Lock()


def default_fov_path() -> Path:
    folder = xdg_runtime_dir() / "steam-frame-mcp"
    folder.mkdir(parents=True, exist_ok=True)
    return folder / "fov.png"


async def capture_v4l2_png(
    video_device: str = DEFAULT_V4L2_DEVICE,
    path: str | Path | None = None,
    frames: int = V4L2_WAKE_FRAMES,
    timeout_s: float = 10.0,
) -> dict[str, Any]:
    """Grab ~10-15 V4L2 frames so steamvr-v4l2cam wakes system.HeadsetView, keep the last."""
    out = Path(path) if path else default_fov_path()
    out.parent.mkdir(parents=True, exist_ok=True)
    ffmpeg = which("ffmpeg")
    if not ffmpeg:
        return {
            "ok": False,
            "path": str(out),
            "source": "v4l2",
            "method": "v4l2",
            "notes": ["ffmpeg is not available"],
        }
    nframes = max(1, int(frames))
    proc = await asyncio.create_subprocess_exec(
        ffmpeg,
        "-y",
        "-hide_banner",
        "-loglevel",
        "error",
        "-f",
        "v4l2",
        "-i",
        video_device,
        "-frames:v",
        str(nframes),
        "-update",
        "1",
        str(out),
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    notes: list[str] = []
    try:
        _stdout, stderr = await asyncio.wait_for(proc.communicate(), timeout=timeout_s)
    except TimeoutError:
        proc.kill()
        await proc.communicate()
        return {
            "ok": False,
            "path": str(out),
            "source": "v4l2",
            "method": "v4l2",
            "notes": ["ffmpeg v4l2 capture timed out"],
        }
    err_text = (stderr or b"").decode("utf-8", "replace").strip()
    if err_text:
        notes.append(err_text)
    if proc.returncode != 0 or not out.exists() or out.stat().st_size <= 0:
        notes.append("ffmpeg v4l2 capture failed")
        return {
            "ok": False,
            "path": str(out),
            "source": "v4l2",
            "method": "v4l2",
            "notes": notes,
        }
    if png_is_blank(out):
        notes.append("v4l2 frame is blank")
        return {
            "ok": False,
            "path": str(out),
            "source": "v4l2",
            "method": "v4l2",
            "notes": notes,
            "non_blank": False,
        }
    return {
        "ok": True,
        "path": str(out),
        "source": "v4l2",
        "method": "v4l2",
        "notes": notes,
        "non_blank": True,
    }


def default_clip_path() -> Path:
    folder = xdg_runtime_dir() / "steam-frame-mcp" / "clips"
    folder.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    return folder / f"clip-{stamp}.mp4"


def _clamp_float(value: float, lo: float, hi: float, default: float) -> float:
    try:
        number = float(value)
    except (TypeError, ValueError):
        return default
    if not math.isfinite(number):
        return default
    return min(hi, max(lo, number))


def _clamp_int(value: int, lo: int, hi: int, default: int) -> int:
    try:
        number = int(value)
    except (TypeError, ValueError):
        return default
    return min(hi, max(lo, number))


def _pulse_monitor_source() -> str | None:
    """Return a Pulse/PipeWire monitor source, or None if none can be found."""
    pactl = which("pactl")
    if not pactl:
        return "default"
    proc = run_cmd([pactl, "get-default-sink"], timeout_s=2.0)
    sink = (proc.stdout or "").strip()
    if proc.returncode == 0 and sink:
        return f"{sink}.monitor"
    return None


def _ffmpeg_clip_argv(
    ffmpeg: str,
    *,
    device: str,
    out: Path,
    duration_s: float,
    fps: int,
    max_width: int,
    audio_source: str | None,
) -> list[str]:
    argv = [
        ffmpeg,
        "-y",
        "-hide_banner",
        "-loglevel",
        "error",
        "-f",
        "v4l2",
        "-i",
        device,
    ]
    if audio_source:
        argv.extend(["-f", "pulse", "-i", audio_source])
    argv.extend(
        [
            "-t",
            f"{duration_s:g}",
            "-r",
            str(fps),
            "-vf",
            f"scale='min({max_width},iw)':-2",
            "-c:v",
            "libx264",
            "-preset",
            "ultrafast",
            "-crf",
            "23",
            "-pix_fmt",
            "yuv420p",
            "-movflags",
            "+faststart",
        ]
    )
    if audio_source:
        argv.extend(["-c:a", "aac", "-b:a", "128k"])
    argv.append(str(out))
    return argv


async def _stop_ffmpeg(proc: asyncio.subprocess.Process, sig: int, grace_s: float) -> bytes:
    if proc.returncode is not None:
        return b""
    try:
        proc.send_signal(sig)
    except ProcessLookupError:
        return b""
    try:
        _stdout, stderr = await asyncio.wait_for(proc.communicate(), timeout=grace_s)
        return stderr or b""
    except TimeoutError:
        return b""


def _clip_written(out: Path) -> bool:
    try:
        return out.exists() and out.stat().st_size > 0
    except OSError:
        return False


async def _run_ffmpeg(argv: list[str], timeout_s: float) -> tuple[int | None, str]:
    proc = await asyncio.create_subprocess_exec(
        *argv,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE,
    )
    stderr = b""
    try:
        _stdout, stderr = await asyncio.wait_for(proc.communicate(), timeout=timeout_s)
    except TimeoutError:
        stderr = await _stop_ffmpeg(proc, signal.SIGINT, 5.0)
        if proc.returncode is None:
            stderr = await _stop_ffmpeg(proc, signal.SIGTERM, 3.0) or stderr
        if proc.returncode is None:
            try:
                proc.kill()
            except ProcessLookupError:
                pass
            _stdout, killed_err = await proc.communicate()
            stderr = killed_err or stderr
    return proc.returncode, (stderr or b"").decode("utf-8", "replace").strip()


def _clip_error(
    error: str,
    *,
    path: str | None = None,
    device: str | None = None,
    notes: list[str] | None = None,
    busy: bool = False,
) -> dict[str, Any]:
    payload: dict[str, Any] = {"ok": False, "error": error}
    if path is not None:
        payload["path"] = path
    if device is not None:
        payload["device"] = device
    if notes:
        payload["notes"] = notes
    if busy:
        payload["busy"] = True
    return payload


async def _record_clip_unlocked(
    *,
    duration_s: float,
    fps: int,
    max_width: int,
    audio: bool,
    path: str | None,
    device: str,
) -> dict[str, Any]:
    t0 = time.monotonic()
    duration_s = _clamp_float(duration_s, CLIP_DURATION_MIN_S, CLIP_DURATION_MAX_S, 10.0)
    fps = _clamp_int(fps, CLIP_FPS_MIN, CLIP_FPS_MAX, 30)
    max_width = _clamp_int(max_width, CLIP_WIDTH_MIN, CLIP_WIDTH_MAX, 1280)
    device = device or DEFAULT_V4L2_DEVICE
    notes: list[str] = []

    ffmpeg = which("ffmpeg")
    if not ffmpeg:
        return _clip_error("ffmpeg is not available", device=device)
    if not Path(device).exists():
        return _clip_error(f"video device not found: {device}", device=device)

    if path:
        out = Path(path)
        try:
            out.parent.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            return _clip_error(
                f"cannot create clip directory: {exc}",
                path=str(out),
                device=device,
            )
    else:
        out = default_clip_path()

    audio_source: str | None = None
    audio_used = False
    if audio:
        audio_source = _pulse_monitor_source()
        if audio_source is None:
            notes.append("pulse audio source not found; recording video only")
        else:
            audio_used = True

    timeout_s = duration_s + CLIP_TIMEOUT_PAD_S
    argv = _ffmpeg_clip_argv(
        ffmpeg,
        device=device,
        out=out,
        duration_s=duration_s,
        fps=fps,
        max_width=max_width,
        audio_source=audio_source if audio_used else None,
    )
    _, stderr = await _run_ffmpeg(argv, timeout_s)
    if stderr:
        notes.append(stderr)

    if not _clip_written(out) and audio_used:
        notes.append("pulse audio capture failed; retrying video only")
        audio_used = False
        if out.exists():
            try:
                out.unlink()
            except OSError:
                pass
        argv = _ffmpeg_clip_argv(
            ffmpeg,
            device=device,
            out=out,
            duration_s=duration_s,
            fps=fps,
            max_width=max_width,
            audio_source=None,
        )
        _, stderr = await _run_ffmpeg(argv, timeout_s)
        if stderr:
            notes.append(stderr)

    elapsed_s = time.monotonic() - t0
    if not _clip_written(out):
        return _clip_error(
            "ffmpeg recording failed",
            path=str(out),
            device=device,
            notes=notes or ["ffmpeg produced no output"],
        )

    payload: dict[str, Any] = {
        "ok": True,
        "path": str(out),
        "size_bytes": out.stat().st_size,
        "duration_s": duration_s,
        "fps": fps,
        "max_width": max_width,
        "audio": audio_used,
        "device": device,
        "headset_view_shown": True,
        "elapsed_s": elapsed_s,
    }
    if notes:
        payload["notes"] = notes
    return payload


async def record_clip(
    duration_s: float = 10.0,
    fps: int = 30,
    max_width: int = 1280,
    audio: bool = False,
    path: str | None = None,
    device: str = DEFAULT_V4L2_DEVICE,
) -> dict[str, Any]:
    """Record an MP4 of the SteamVR headset mirror via on-headset ffmpeg/libx264.

    Opening ``/dev/video99`` makes SteamVR's ``system.HeadsetView`` overlay briefly
    visible for the duration of the recording; it auto-hides ~2s after ffmpeg
    closes the device.
    """
    if _RECORD_LOCK.locked():
        return _clip_error("recording already in progress", device=device, busy=True)
    async with _RECORD_LOCK:
        return await _record_clip_unlocked(
            duration_s=duration_s,
            fps=fps,
            max_width=max_width,
            audio=bool(audio),
            path=path,
            device=device,
        )
