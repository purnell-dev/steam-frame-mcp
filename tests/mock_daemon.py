"""Minimal JSON-RPC mock of frame-vr-daemon for Python integration tests."""

from __future__ import annotations

import json
import os
import socket
import threading
from pathlib import Path
from typing import Any


def _mock_surfaces_near(a: dict, b: dict, margin: float = 0.15, height_tol: float = 0.10) -> bool:
    """Axis-aligned approximation of the daemon's yaw-aware footprint proximity check."""
    if abs(float(a["y"]) - float(b["y"])) > height_tol:
        return False
    gap_x = abs(float(a["x"]) - float(b["x"])) - (float(a["width_m"]) + float(b["width_m"])) / 2.0
    gap_z = abs(float(a["z"]) - float(b["z"])) - (float(a["depth_m"]) + float(b["depth_m"])) / 2.0
    return max(gap_x, 0.0) ** 2 + max(gap_z, 0.0) ** 2 <= margin * margin + 1e-9


class MockDaemon:
    def __init__(self, socket_path: str) -> None:
        self.socket_path = socket_path
        self._stop = threading.Event()
        self._ready = threading.Event()
        self._thread: threading.Thread | None = None
        self.cursor = {
            "x": 0.0,
            "y": 1.4,
            "z": -1.0,
            "visible": False,
            "alpha": 0.0,
            "status": "",
            "bubble_count": 0,
            "dragging": False,
            "dragged_by": None,
            "gliding": False,
        }
        self.bubbles: list[dict[str, Any]] = []
        self._bubble_n = 0
        self.drawings: dict[str, dict[str, Any]] = {}
        self.models: dict[str, dict[str, Any]] = {}
        self.glides: list[dict[str, Any]] = []
        self.headset_view_visible = True
        self.headset_view_blank = False
        self.vr_screenshot_ok = True
        self.vr_screenshot_blank = False
        self.vr_screenshot_size = (960, 1080)
        self.captures: list[dict[str, Any]] = []
        self.vr_captures: list[dict[str, Any]] = []
        self.surfaces: dict[str, dict[str, Any]] = {}
        self.outline_surface_id = ""
        self.haptics: list[dict[str, Any]] = []
        self.toasts: list[dict[str, Any]] = []
        self.toast_ok = True
        self.impulses: list[dict[str, Any]] = []
        self.hmd: dict[str, Any] = {
            "valid": True,
            "position": {"x": 0.0, "y": 1.6, "z": 0.0},
            "orientation": {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0},
            "matrix": [
                [1.0, 0.0, 0.0, 0.0],
                [0.0, 1.0, 0.0, 1.6],
                [0.0, 0.0, 1.0, 0.0],
            ],
            "projection": {
                "left_eye": {
                    "left": -1.670,
                    "right": 1.206,
                    "top": -1.722,
                    "bottom": 1.175,
                    "eye_to_head_x": -0.03478,
                },
                "right_eye": {
                    "left": -1.206,
                    "right": 1.670,
                    "top": -1.722,
                    "bottom": 1.175,
                    "eye_to_head_x": 0.03478,
                },
                "screenshot_fov_h_deg": 85.0,
                "screenshot_fov_v_deg": 85.0,
            },
        }
        self.dashboard_visible = False
        self.left_controller: dict[str, Any] = {
            "role": "left",
            "connected": True,
            "valid": True,
            "tracking_result": 200,
            "tracking_result_name": "Running_OK",
            "origin": {"x": -0.1, "y": 1.4, "z": -0.2},
            "direction": {"x": 0.0, "y": 0.0, "z": -1.0},
            "tip_calibrated": False,
            "pose": {
                "valid": True,
                "position": {"x": -0.1, "y": 1.4, "z": -0.2},
            },
            "buttons": {
                "trigger": True,
                "grip": False,
                "grip_touched": False,
                "menu": False,
                "trigger_value": 1.0,
                "grip_value": 0.0,
            },
            "hit": {
                "overlay_key": "valve.steam.gamepadui.main",
                "name": "valve.steam.gamepadui.main",
                "point": {"x": -0.1, "y": 1.4, "z": -1.2},
                "normal": {"x": 0.0, "y": 0.0, "z": 1.0},
                "distance_m": 1.0,
                "uv": {"u": 0.428571, "v": 0.5},
            },
            "aim_point": {"x": -0.1, "y": 1.4, "z": -1.2},
        }
        self.right_controller: dict[str, Any] = {
            "role": "right",
            "connected": True,
            "valid": True,
            "tracking_result": 200,
            "tracking_result_name": "Running_OK",
            "origin": {"x": 0.3, "y": 1.5, "z": -0.2},
            "direction": {"x": 1.0, "y": 0.0, "z": 0.0},
            "tip_calibrated": False,
            "pose": {
                "valid": True,
                "position": {"x": 0.3, "y": 1.5, "z": -0.2},
            },
            "buttons": {
                "trigger": False,
                "grip": False,
                "grip_touched": False,
                "menu": False,
                "trigger_value": 0.0,
                "grip_value": 0.0,
            },
            "hit": None,
            "aim_point": {"x": 1.3, "y": 1.5, "z": -0.2},
        }

    @staticmethod
    def _pattern_rgba(width: int, height: int, blank: bool) -> bytes:
        if blank:
            return bytes([8, 16, 48, 255] * (width * height))
        pixels = bytearray(width * height * 4)
        for y in range(height):
            row = y * width * 4
            g = y * 255 // max(1, height - 1)
            for x in range(width):
                i = row + x * 4
                pixels[i] = x * 255 // max(1, width - 1)
                pixels[i + 1] = g
                pixels[i + 2] = 96
                pixels[i + 3] = 255
        return bytes(pixels)

    @staticmethod
    def _bubble_ttl(kind: str) -> float:
        return {"thought": 5.0, "typing": 15.0, "reply": 12.0}.get(kind, 12.0)

    def _push_bubble(
        self, text: str, kind: str, ttl_s: float | None = None
    ) -> dict[str, Any]:
        if kind in ("reply", "thought"):
            self.bubbles = [item for item in self.bubbles if item.get("kind") != "typing"]
        self._bubble_n += 1
        item = {
            "id": f"bubble-{self._bubble_n}",
            "text": "• • •" if kind == "typing" else text,
            "kind": kind,
            "ttl_s": float(ttl_s) if ttl_s is not None else self._bubble_ttl(kind),
        }
        self.bubbles.append(item)
        if len(self.bubbles) > 3:
            self.bubbles = self.bubbles[-3:]
        self.cursor["bubble_count"] = len(self.bubbles)
        self._reveal_cursor_for_bubble()
        return item

    def _reveal_cursor_for_bubble(self) -> None:
        # A bubble is never shown without the 3D cursor beside it.
        self.cursor["visible"] = True
        self.cursor["alpha"] = 1.0

    def _bubbles_payload(self, ok: bool = True, error: str | None = None) -> dict[str, Any]:
        cursor_up = bool(self.cursor.get("visible")) and float(self.cursor.get("alpha") or 0.0) > 0.01
        payload: dict[str, Any] = {
            "ok": ok,
            "active_count": len(self.bubbles),
            "count": len(self.bubbles),
            "visible": bool(self.bubbles) and cursor_up,
            "alpha": 1.0 if self.bubbles else 0.0,
            "bubbles": list(self.bubbles),
        }
        if error:
            payload["error"] = error
        return payload

    def start(self) -> None:
        Path(self.socket_path).unlink(missing_ok=True)
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()
        if not self._ready.wait(1.0):
            raise RuntimeError("mock daemon failed to bind")

    def stop(self) -> None:
        self._stop.set()
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
                sock.settimeout(0.2)
                sock.connect(self.socket_path)
        except OSError:
            pass
        if self._thread:
            self._thread.join(timeout=1.0)
        Path(self.socket_path).unlink(missing_ok=True)

    def _serve(self) -> None:
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(self.socket_path)
        os.chmod(self.socket_path, 0o600)
        server.listen(8)
        server.settimeout(0.1)
        self._ready.set()
        while not self._stop.is_set():
            try:
                client, _ = server.accept()
            except TimeoutError:
                continue
            except OSError:
                break
            with client:
                data = b""
                while b"\n" not in data:
                    chunk = client.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                if not data:
                    continue
                line = data.decode("utf-8").splitlines()[0]
                response = self._dispatch(json.loads(line))
                client.sendall((json.dumps(response) + "\n").encode("utf-8"))
        server.close()

    def _dispatch(self, request: dict[str, Any]) -> dict[str, Any]:
        method = request.get("method")
        params = request.get("params") or {}
        req_id = request.get("id")
        if method == "ping":
            result: Any = {"ok": True, "backend": "mock", "ready": True}
        elif method == "get_spatial_state":
            result = {
                "backend": "mock",
                "dashboard_visible": bool(self.dashboard_visible),
                "hmd": self.hmd,
                "controllers": {
                    "left": dict(self.left_controller),
                    "right": dict(self.right_controller),
                },
                "chaperone": {
                    "valid": True,
                    "min_x": -1.0,
                    "max_x": 1.0,
                    "min_z": -1.0,
                    "max_z": 1.0,
                    "play_width": 2.0,
                    "play_depth": 2.0,
                    "floor_y": 0.0,
                    "file_fallback": False,
                },
                "overlays": [
                    {
                        "key": "valve.steam.gamepadui.main",
                        "visible": True,
                        "width_m": 1.4,
                        "transform_type": "DashboardTab",
                        "pose_source": "GetTransformForOverlayCoordinates",
                        "pose": {
                            "valid": True,
                            "position": {"x": 0.0, "y": 1.4, "z": -1.2},
                        },
                    }
                ],
                "cursor": dict(self.cursor),
                "cursor_bubbles": self._bubbles_payload(),
                "drawings": list(self.drawings.values()),
                "models": list(self.models.values()),
                "surfaces": list(self.surfaces.values()),
            }
        elif method == "cursor_glide":
            status = str(params.get("status") or params.get("label") or "")
            self.glides.append(dict(params))
            self.cursor.update(
                {
                    "x": float(params.get("x", 0.0)),
                    "y": float(params.get("y", 1.4)),
                    "z": float(params.get("z", -1.0)),
                    "visible": True,
                    "alpha": 1.0,
                    "status": status,
                }
            )
            label = getattr(self, "cursor_label", "MCP")
            thought = str(params.get("thought") or "")
            if thought:
                ttl = params.get("thought_ttl_s")
                self._push_bubble(thought, "thought", float(ttl) if ttl is not None else None)
            result = {
                "ok": True,
                "to": dict(self.cursor),
                "staged": params.get("auto_stage", False),
                "status": status,
                "label": label,
                "alpha": 1.0,
                "active_count": len(self.bubbles),
                "bubbles": list(self.bubbles),
            }
        elif method == "cursor_set_label":
            self.cursor_label = str(params.get("label") or "").strip() or "MCP"
            result = {"ok": True, "cursor_label": self.cursor_label, "label": self.cursor_label}
        elif method == "cursor_hide":
            self.cursor["visible"] = False
            self.cursor["alpha"] = 0.0
            self.cursor["dragging"] = False
            self.cursor["dragged_by"] = None
            self.cursor["gliding"] = False
            self.bubbles.clear()
            self.cursor["bubble_count"] = 0
            result = {"ok": True, "visible": False, "active_count": 0}
        elif method == "cursor_bubble":
            if params.get("clear"):
                self.bubbles.clear()
                self.cursor["bubble_count"] = 0
                result = self._bubbles_payload()
            else:
                kind = str(params.get("kind") or "reply").strip().lower()
                if kind not in ("reply", "thought", "typing"):
                    result = self._bubbles_payload(ok=False, error="invalid kind")
                else:
                    text = str(params.get("text") or "")
                    if kind != "typing" and not text.strip():
                        result = self._bubbles_payload(ok=False, error="text is required")
                    else:
                        ttl = params.get("ttl_s")
                        if ttl is not None and float(ttl) <= 0:
                            result = self._bubbles_payload(ok=False, error="ttl_s must be positive")
                        else:
                            self._push_bubble(
                                text, kind, float(ttl) if ttl is not None else None
                            )
                            result = self._bubbles_payload()
        elif method == "draw_callout":
            drawing_id = params.get("id") or f"callout-{len(self.drawings) + 1}"
            pos = {
                "x": float(params.get("x", self.cursor["x"])),
                "y": float(params.get("y", self.cursor["y"])),
                "z": float(params.get("z", self.cursor["z"])),
            }
            if params.get("cursor_first", True):
                self.cursor.update({**pos, "visible": True})
            body = str(params.get("body") or "")
            line_count = body.count("\n") + (1 if body else 0)
            max_scroll = max(0, (line_count - 16) * 36)
            offset = int(params.get("scroll_offset") or 0)
            offset = max(0, min(offset, max_scroll))
            self.drawings[drawing_id] = {
                "id": drawing_id,
                "kind": "callout",
                "overlay_key": f"steam.frame.mcp.{drawing_id}",
                "position": pos,
                "scroll_offset": offset,
                "max_scroll": max_scroll,
                "overflowing": max_scroll > 0,
                "frozen": False,
            }
            result = {
                "ok": True,
                "id": drawing_id,
                "position": pos,
                "cursor": dict(self.cursor),
                "cursor_first": params.get("cursor_first", True),
                "scroll_offset": offset,
                "max_scroll": max_scroll,
                "overflowing": max_scroll > 0,
                "frozen": False,
            }
        elif method == "scroll_callout":
            drawing_id = str(params.get("id") or params.get("drawing_id") or "")
            drawing = self.drawings.get(drawing_id) if drawing_id else None
            if not drawing or drawing.get("kind") != "callout":
                result = {"ok": False, "error": "callout not found", "id": drawing_id}
            else:
                max_scroll = int(drawing.get("max_scroll") or 0)
                if "scroll_offset" in params and params["scroll_offset"] is not None:
                    offset = int(params["scroll_offset"])
                else:
                    offset = int(drawing.get("scroll_offset") or 0) + int(params.get("delta") or 0)
                offset = max(0, min(offset, max_scroll))
                drawing["scroll_offset"] = offset
                result = {
                    "ok": True,
                    "id": drawing_id,
                    "scroll_offset": offset,
                    "max_scroll": max_scroll,
                    "overflowing": bool(drawing.get("overflowing")),
                }
        elif method == "draw_3d_object":
            drawing_id = params.get("id") or f"object-{len(self.drawings) + 1}"
            pos = {
                "x": float(params.get("x", 0.2)),
                "y": float(params.get("y", 1.3)),
                "z": float(params.get("z", -0.8)),
            }
            if params.get("cursor_first", True):
                self.cursor.update({**pos, "visible": True})
            kind = params.get("kind", "cube")
            self.drawings[drawing_id] = {
                "id": drawing_id,
                "kind": kind,
                "overlay_key": f"steam.frame.mcp.{drawing_id}",
                "position": pos,
                "frozen": False,
            }
            result = {
                "ok": True,
                "id": drawing_id,
                "kind": kind,
                "position": pos,
                "frozen": False,
            }
        elif method == "spawn_3d_model":
            model_id = str(params.get("id") or f"model-{len(self.models) + 1}")
            scale = params.get("scale", 0.2)
            if isinstance(scale, (int, float)):
                scale_v = [float(scale), float(scale), float(scale)]
            else:
                scale_v = [float(v) for v in scale]
            source = str(params.get("source", "unit_cube"))
            half_extents = [abs(scale_v[0]) * 0.5, abs(scale_v[1]) * 0.5, abs(scale_v[2]) * 0.5]
            bottom_offset_y = half_extents[1]
            if source.lower().endswith(".obj") and Path(source).is_file():
                xs: list[float] = []
                ys: list[float] = []
                zs: list[float] = []
                for line in Path(source).read_text(encoding="utf-8", errors="ignore").splitlines():
                    stripped = line.lstrip()
                    if stripped.startswith(("v ", "v\t")):
                        parts = stripped.split()
                        if len(parts) >= 4:
                            try:
                                xs.append(float(parts[1]))
                                ys.append(float(parts[2]))
                                zs.append(float(parts[3]))
                            except ValueError:
                                pass
                if xs:
                    half_extents = [
                        (max(xs) - min(xs)) * 0.5 * abs(scale_v[0]),
                        (max(ys) - min(ys)) * 0.5 * abs(scale_v[1]),
                        (max(zs) - min(zs)) * 0.5 * abs(scale_v[2]),
                    ]
                    bottom_offset_y = -min(ys) * scale_v[1] if scale_v[1] >= 0 else max(ys) * abs(scale_v[1])

            resolved_surface_id: str | None = None
            surface_error: str | None = None
            x_val = float(params.get("x", 0.0))
            y_val = float(params.get("y", 1.4))
            z_val = float(params.get("z", -1.0))
            req_surface_id = params.get("surface_id")
            if req_surface_id:
                req_sid = str(req_surface_id)
                target_surface: dict[str, Any] | None = None
                if req_sid == "nearest":
                    if not self.surfaces:
                        surface_error = "no surfaces available"
                    else:
                        ref_x = float(params["x"]) if "x" in params else 0.0
                        ref_y = 1.6
                        ref_z = float(params["z"]) if "z" in params else 0.0
                        has_xz = "x" in params or "z" in params
                        def _dist2(s: dict[str, Any]) -> float:
                            dx = float(s["x"]) - ref_x
                            dz = float(s["z"]) - ref_z
                            dy = 0.0 if has_xz else float(s["y"]) - ref_y
                            return dx * dx + dy * dy + dz * dz
                        target_surface = min(self.surfaces.values(), key=_dist2)
                else:
                    target_surface = self.surfaces.get(req_sid)
                    if target_surface is None:
                        surface_error = f"unknown surface_id: {req_sid}"
                if target_surface is not None:
                    resolved_surface_id = str(target_surface["id"])
                    if "x" not in params:
                        x_val = float(target_surface["x"])
                    if "z" not in params:
                        z_val = float(target_surface["z"])
                    if "y" not in params:
                        y_val = float(target_surface["y"]) + bottom_offset_y

            if surface_error is not None:
                result = {"ok": False, "error": surface_error}
            else:
                rotation = params.get("rotation") or [1.0, 0.0, 0.0, 0.0]
                anchor = str(params.get("anchor") or "world").strip().lower() or "world"
                if anchor == "head":
                    anchor = "hmd"
                allowed = {"world", "hmd", "hmd_lazy", "left_controller", "right_controller"}
                if anchor not in allowed:
                    result = {
                        "ok": False,
                        "error": "anchor must be one of world, hmd, hmd_lazy, left_controller, right_controller",
                    }
                elif params.get("physics") and anchor not in {"", "world"}:
                    result = {
                        "ok": False,
                        "error": "physics is only supported for world-anchored models",
                    }
                else:
                    model = {
                        "id": model_id,
                        "source": source,
                        "anchor": anchor,
                        "x": x_val,
                        "y": y_val,
                        "z": z_val,
                        "scale": scale_v,
                        "rotation": list(rotation),
                        "solid": bool(params.get("solid", False)),
                        "opacity": float(params.get("opacity", 1.0)),
                        "wireframe": bool(params.get("wireframe", False)),
                        "half_extents": half_extents,
                        "bottom_offset_y": bottom_offset_y,
                    }
                    if params.get("color"):
                        model["color"] = params["color"]
                    model["physics"] = bool(params.get("physics", False))
                    model["frozen"] = False
                    model["grabbed_by"] = None
                    if model["physics"]:
                        model["mass"] = float(params.get("mass", 1.0))
                        model["restitution"] = float(params.get("restitution", 0.45))
                        model["friction"] = float(params.get("friction", 0.6))
                        vel = params.get("velocity") or [0.0, 0.0, 0.0]
                        model["velocity"] = [float(v) for v in vel]
                        model["sleeping"] = False
                    self.models[model_id] = model
                    result = {"ok": True, "id": model_id, "model": model, "published": True}
                    if resolved_surface_id is not None:
                        result["surface_id"] = resolved_surface_id
        elif method == "update_3d_model":
            model_id = str(params.get("id") or "")
            if not model_id:
                result = {"ok": False, "error": "id is required"}
            else:
                model = self.models.get(model_id)
                if not model:
                    result = {"ok": False, "error": "unknown model id"}
                elif model.get("frozen") and any(
                    k in params
                    for k in ("x", "y", "z", "rotation", "anchor", "scale", "velocity", "physics")
                ):
                    result = {
                        "ok": False,
                        "error": "model is frozen",
                        "id": model_id,
                        "frozen": True,
                    }
                else:
                    for key in (
                        "x",
                        "y",
                        "z",
                        "source",
                        "solid",
                        "opacity",
                        "wireframe",
                        "color",
                        "anchor",
                    ):
                        if key in params:
                            model[key] = params[key]
                    if "scale" in params:
                        scale = params["scale"]
                        model["scale"] = (
                            [float(scale)] * 3
                            if isinstance(scale, (int, float))
                            else [float(v) for v in scale]
                        )
                    if "rotation" in params:
                        model["rotation"] = list(params["rotation"])
                    if "euler_deg" in params:
                        model["euler_deg"] = list(params["euler_deg"])
                    if "physics" in params:
                        model["physics"] = bool(params["physics"])
                    for key in ("mass", "restitution", "friction"):
                        if key in params:
                            model[key] = float(params[key])
                    if "velocity" in params:
                        model["velocity"] = [float(v) for v in params["velocity"]]
                    result = {"ok": True, "id": model_id, "model": model, "published": True}
        elif method == "remove_3d_model":
            model_id = str(params.get("id") or "")
            existed = model_id in self.models
            self.models.pop(model_id, None)
            result = {"ok": existed, "id": model_id, "removed": existed}
        elif method == "clear_3d_models":
            self.models.clear()
            result = {"ok": True, "cleared": True}
        elif method == "capture_headset_view":
            from steam_frame_mcp.capture import write_png_rgba

            output = str(params.get("output_path") or params.get("path") or "/tmp/headset_view.png")
            self.captures.append(dict(params))
            width, height = 160, 90
            Path(output).parent.mkdir(parents=True, exist_ok=True)
            write_png_rgba(
                Path(output),
                width,
                height,
                self._pattern_rgba(width, height, self.headset_view_blank),
            )
            result = {
                "ok": True,
                "visible": self.headset_view_visible,
                "non_blank": not self.headset_view_blank,
                "width": width,
                "height": height,
                "latency_ms": 4.0,
                "path": output,
            }
        elif method == "capture_vr_screenshot":
            from steam_frame_mcp.capture import write_png_rgba

            output = str(params.get("output_path") or params.get("path") or "/tmp/vr_screenshot.png")
            self.vr_captures.append(dict(params))
            if not self.vr_screenshot_ok:
                result = {
                    "ok": False,
                    "path": output,
                    "width": 0,
                    "height": 0,
                    "latency_ms": 1.0,
                    "source": "vr_screenshot",
                    "error": "vr_screenshot failed",
                }
            else:
                width, height = self.vr_screenshot_size
                Path(output).parent.mkdir(parents=True, exist_ok=True)
                write_png_rgba(
                    Path(output),
                    width,
                    height,
                    self._pattern_rgba(width, height, self.vr_screenshot_blank),
                )
                result = {
                    "ok": True,
                    "path": output,
                    "width": width,
                    "height": height,
                    "latency_ms": 12.0,
                    "source": "vr_screenshot",
                }
                if params.get("keep_stereo"):
                    stereo = Path(output).with_name(Path(output).stem + "_stereo.png")
                    sw, sh = width * 2, height
                    shift = 16
                    left = self._pattern_rgba(width, height, self.vr_screenshot_blank)
                    pixels = bytearray(sw * sh * 4)
                    row_l = width * 4
                    row_s = sw * 4
                    for y in range(sh):
                        src = y * row_l
                        dst = y * row_s
                        pixels[dst : dst + row_l] = left[src : src + row_l]
                        src_shift = src + shift * 4
                        n = (width - shift) * 4
                        pixels[dst + row_l : dst + row_l + n] = left[src_shift : src_shift + n]
                        edge = left[src + row_l - 4 : src + row_l]
                        for x in range(width - shift, width):
                            off = dst + row_l + x * 4
                            pixels[off : off + 4] = edge
                    write_png_rgba(stereo, sw, sh, bytes(pixels))
                    result["stereo_path"] = str(stereo)
        elif method == "trigger_haptic":
            pulse = {
                "hand": params.get("hand", "auto"),
                "duration_us": int(params.get("duration_us", 2500)),
            }
            self.haptics.append(pulse)
            result = {
                "ok": True,
                "fired": True,
                "hand": pulse["hand"],
                "duration_us": pulse["duration_us"],
                "mock": True,
            }
        elif method == "show_toast":
            text = str(params.get("text") or "")
            overlay_key = str(params.get("overlay_key") or "steam.frame.mcp.scenegraph")
            notification_id = len(self.toasts) + 1
            shown = {
                "text": text,
                "overlay_key": overlay_key,
                "notification_id": notification_id,
            }
            self.toasts.append(shown)
            if not self.toast_ok:
                result = {
                    "ok": False,
                    "notification_id": 0,
                    "error": "notifications interface unavailable",
                }
            elif not text:
                result = {"ok": False, "notification_id": 0, "error": "text is required"}
            else:
                result = {
                    "ok": True,
                    "notification_id": notification_id,
                    "error": "",
                }
        elif method == "mark_surface":
            surface_id = str(params.get("id") or f"surface-{len(self.surfaces) + 1}")
            surface = {
                "id": surface_id,
                "name": params.get("name", "table"),
                "x": float(params.get("x", 0.5)),
                "y": float(params.get("y", 0.765)),
                "z": float(params.get("z", -0.6)),
                "width_m": float(params.get("width_m", 0.8)),
                "depth_m": float(params.get("depth_m", 0.5)),
                "yaw_rad": float(params.get("yaw_rad", 0.0)),
                "source": "manual",
            }
            # Newest wins: replace surfaces whose footprint is within 0.15 m at a similar height.
            replaced = [
                sid for sid, other in self.surfaces.items() if _mock_surfaces_near(surface, other)
            ]
            for sid in replaced:
                self.surfaces.pop(sid, None)
            self.surfaces[surface_id] = surface
            if bool(params.get("show_outline", True)) and not getattr(self, "surfaces_hidden", False):
                self.outline_surface_id = surface_id
                self.outline_fade_after_s = 3.0
            elif self.outline_surface_id in replaced:
                self.outline_surface_id = ""
            result = {
                "ok": True,
                "id": surface_id,
                "surface": surface,
                "hand": params.get("hand", "auto"),
                "replaced_ids": replaced,
                "outline_visible": self.outline_surface_id == surface_id,
            }
        elif method == "remove_surface":
            surface_id = str(params.get("surface_id") or params.get("id") or "")
            existed = surface_id in self.surfaces
            self.surfaces.pop(surface_id, None)
            if self.outline_surface_id == surface_id:
                self.outline_surface_id = ""
            result = {"ok": existed, "id": surface_id, "removed": existed}
        elif method == "set_resting_surface":
            enabled = params.get("enabled")
            if not isinstance(enabled, bool):
                result = {
                    "ok": False,
                    "error": "enabled (bool) is required",
                    "resting_surface": getattr(self, "resting_surface", False),
                }
            else:
                self.resting_surface = enabled
                result = {"ok": True, "resting_surface": enabled}
        elif method == "list_surfaces":
            hidden = getattr(self, "surfaces_hidden", False)
            result = {
                "ok": True,
                "surfaces": list(self.surfaces.values()),
                "outline_visible": bool(self.outline_surface_id) and not hidden,
                "outline_surface_id": "" if hidden else self.outline_surface_id,
                "outline_fade_after_s": (
                    float(getattr(self, "outline_fade_after_s", 0.0))
                    if (self.outline_surface_id and not hidden)
                    else 0.0
                ),
                "surfaces_hidden": hidden,
                "resting_surface": getattr(self, "resting_surface", False),
            }
        elif method == "show_surface_outline":
            surface_id = str(params.get("surface_id") or params.get("id") or "")
            hidden = getattr(self, "surfaces_hidden", False)
            fade_after_s = float(params.get("fade_after_s") or 30.0)
            if not surface_id and self.surfaces:
                surface_id = list(self.surfaces)[-1]
            if surface_id not in self.surfaces:
                result = {
                    "ok": False,
                    "id": surface_id,
                    "error": "unknown surface id",
                    "surfaces_hidden": hidden,
                }
            else:
                if bool(params.get("visible", True)):
                    if not hidden:
                        self.outline_surface_id = surface_id
                        self.outline_fade_after_s = fade_after_s
                elif self.outline_surface_id == surface_id:
                    self.outline_surface_id = ""
                result = {
                    "ok": True,
                    "id": surface_id,
                    "outline_visible": (self.outline_surface_id == surface_id) and not hidden,
                    "outline_surface_id": "" if hidden else self.outline_surface_id,
                    "fade_after_s": fade_after_s,
                    "surfaces_hidden": hidden,
                }
        elif method == "set_surface_color":
            surface_id = str(params.get("surface_id") or params.get("id") or "")
            if not surface_id and self.surfaces:
                surface_id = list(self.surfaces)[-1]
            if surface_id not in self.surfaces:
                result = {"ok": False, "id": surface_id, "error": "unknown surface id"}
            else:
                surface = self.surfaces[surface_id]
                color = params.get("color")
                if color is None or color == "":
                    surface["color"] = None
                elif isinstance(color, str):
                    raw = color[1:] if color.startswith("#") else color
                    if len(raw) not in (3, 6) or any(c not in "0123456789abcdefABCDEF" for c in raw):
                        result = {"ok": False, "id": surface_id, "error": "invalid hex color"}
                        return result
                    if len(raw) == 3:
                        raw = "".join(c * 2 for c in raw)
                    surface["color"] = "#" + raw.lower()
                if params.get("opacity") is not None:
                    surface["color_opacity"] = max(0.05, min(1.0, float(params["opacity"])))
                else:
                    surface.setdefault("color_opacity", 0.28)
                hidden = getattr(self, "surfaces_hidden", False)
                result = {
                    "ok": True,
                    "id": surface_id,
                    "color": surface.get("color"),
                    "color_opacity": surface["color_opacity"],
                    "rendered": (not hidden) and bool(surface.get("color")),
                    "surfaces_hidden": hidden,
                    "surface": surface,
                }
        elif method == "toggle_surfaces_hidden":
            if "hidden" in params and params["hidden"] is not None:
                self.surfaces_hidden = bool(params["hidden"])
            else:
                self.surfaces_hidden = not getattr(self, "surfaces_hidden", False)
            if self.surfaces_hidden:
                self.outline_surface_id = ""
            result = {"ok": True, "surfaces_hidden": self.surfaces_hidden}
        elif method == "apply_impulse":
            object_id = str(params.get("object_id") or params.get("id") or "")
            self.impulses.append(dict(params))
            model = self.models.get(object_id)
            if not model:
                result = {"ok": False, "error": "unknown model id"}
            elif model.get("frozen"):
                result = {"ok": False, "error": "model is frozen", "id": object_id, "frozen": True}
            else:
                model["physics"] = True
                model["sleeping"] = False
                impulse = params.get("impulse") or [0.0, 0.0, 0.0]
                mass = float(model.get("mass") or 1.0)
                vel = model.get("velocity") or [0.0, 0.0, 0.0]
                model["velocity"] = [
                    float(vel[0]) + float(impulse[0]) / mass,
                    float(vel[1]) + float(impulse[1]) / mass,
                    float(vel[2]) + float(impulse[2]) / mass,
                ]
                result = {
                    "ok": True,
                    "id": object_id,
                    "velocity": model["velocity"],
                    "sleeping": False,
                }
        elif method == "set_object_physics":
            object_id = str(params.get("object_id") or params.get("id") or "")
            model = self.models.get(object_id)
            if not model:
                result = {"ok": False, "error": "unknown model id"}
            elif model.get("frozen"):
                result = {"ok": False, "error": "model is frozen", "id": object_id, "frozen": True}
            else:
                model["physics"] = bool(params.get("physics", True))
                for key in ("mass", "restitution", "friction"):
                    if key in params:
                        model[key] = float(params[key])
                if params.get("velocity") is not None:
                    model["velocity"] = [float(v) for v in params["velocity"]]
                    model["sleeping"] = False
                result = {"ok": True, "id": object_id, "model": model}
        elif method in {"set_frozen", "freeze", "unfreeze"}:
            ident = str(params.get("id") or params.get("target") or "")
            kind = str(params.get("kind") or "").strip().lower()
            frozen = bool(params["frozen"]) if "frozen" in params else method != "unfreeze"
            all_targets = ident in {"", "all", "*"} or kind == "all"

            def _freeze_model(model: dict[str, Any]) -> dict[str, Any]:
                if frozen:
                    model["frozen"] = True
                    model["velocity"] = [0.0, 0.0, 0.0]
                    model["sleeping"] = True
                    model["grabbed_by"] = None
                    if str(model.get("anchor") or "world") not in {"", "world"}:
                        model["anchor"] = "world"
                else:
                    model["frozen"] = False
                return {
                    "kind": "model",
                    "id": model["id"],
                    "frozen": bool(model["frozen"]),
                }

            def _freeze_drawing(drawing: dict[str, Any]) -> dict[str, Any]:
                drawing["frozen"] = frozen
                kind_out = "callout" if drawing.get("kind") == "callout" else drawing.get("kind")
                return {
                    "kind": kind_out,
                    "id": drawing["id"],
                    "overlay_key": drawing.get("overlay_key"),
                    "frozen": frozen,
                    "drawing": drawing,
                }

            if all_targets:
                items: list[dict[str, Any]] = []
                want_model = kind in {"", "all", "model", "models"}
                want_drawing = kind in {
                    "",
                    "all",
                    "callout",
                    "callouts",
                    "drawing",
                    "drawings",
                    "object",
                    "objects",
                }
                if want_model:
                    for model in self.models.values():
                        items.append(_freeze_model(model))
                if want_drawing:
                    for drawing in self.drawings.values():
                        items.append(_freeze_drawing(drawing))
                result = {"ok": True, "frozen": frozen, "count": len(items), "items": items}
            else:
                matched: dict[str, Any] | None = None
                want_model = kind in {"", "model", "models"}
                want_drawing = kind in {
                    "",
                    "callout",
                    "callouts",
                    "drawing",
                    "drawings",
                    "object",
                    "objects",
                    "marker",
                    "markers",
                }
                if want_model and ident in self.models:
                    model = self.models[ident]
                    item = _freeze_model(model)
                    result = {
                        "ok": True,
                        "kind": "model",
                        "id": ident,
                        "frozen": frozen,
                        "model": model,
                        "items": [item],
                    }
                    matched = result
                elif want_drawing:
                    drawing = self.drawings.get(ident)
                    if drawing is None:
                        for item_d in self.drawings.values():
                            if item_d.get("overlay_key") == ident:
                                drawing = item_d
                                break
                    if drawing is not None:
                        item = _freeze_drawing(drawing)
                        result = {
                            "ok": True,
                            "kind": item["kind"],
                            "id": drawing["id"],
                            "overlay_key": drawing.get("overlay_key"),
                            "frozen": frozen,
                            "drawing": drawing,
                            "items": [item],
                        }
                        matched = result
                if matched is None:
                    result = {"ok": False, "error": "unknown id", "id": ident}
        elif method == "list_frozen":
            models = [m for m in self.models.values() if m.get("frozen")]
            drawings = [d for d in self.drawings.values() if d.get("frozen")]
            items = []
            for model in models:
                items.append({"kind": "model", "id": model["id"], "frozen": True})
            for drawing in drawings:
                items.append(
                    {
                        "kind": "callout" if drawing.get("kind") == "callout" else drawing.get("kind"),
                        "id": drawing["id"],
                        "overlay_key": drawing.get("overlay_key"),
                        "frozen": True,
                    }
                )
            result = {
                "ok": True,
                "models": models,
                "drawings": drawings,
                "items": items,
                "count": len(items),
            }
        elif method == "clear_drawings":
            drawing_id = params.get("id")
            include_models = params.get("include_models", True)
            if drawing_id:
                self.drawings.pop(drawing_id, None)
                cleared = [drawing_id]
                models_cleared: list[str] = []
            else:
                cleared = list(self.drawings)
                self.drawings.clear()
                models_cleared = list(self.models) if include_models else []
                if include_models:
                    self.models.clear()
            result = {
                "ok": True,
                "cleared": cleared,
                "cleared_models": models_cleared,
                "include_models": include_models,
            }
        else:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32601, "message": f"unknown method {method}"},
            }
        return {"jsonrpc": "2.0", "id": req_id, "result": result}
