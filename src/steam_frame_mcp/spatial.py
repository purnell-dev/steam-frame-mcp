"""Cursor-first spatial staging: HMD-relative placement with panel avoidance."""

from __future__ import annotations

from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from math import sqrt
from typing import Any

# Consecutive auto-staged drawings sit this far apart, even beside a large dashboard.
NEIGHBOR_SPACING_M = 0.45
# Cap spherical keep-out so a ~2.67 m dashboard does not push the next drawing ~1 m away.
MAX_KEEPOUT_RADIUS_M = 0.40
# Matches daemon/include/sf_spatial.hpp cursor laser-grab constants.
CURSOR_OVERLAY_WIDTH_M = 0.16
CURSOR_GRAB_PAD_M = 0.08
RAY_DRAG_STICK_DEADZONE = 0.20
RAY_DRAG_STICK_SPEED_MPS = 1.5
RAY_DRAG_MIN_DISTANCE_M = 0.05
RAY_DRAG_MAX_DISTANCE_M = 8.0


@dataclass(frozen=True)
class Vec3:
    x: float
    y: float
    z: float

    def __add__(self, other: Vec3) -> Vec3:
        return Vec3(self.x + other.x, self.y + other.y, self.z + other.z)

    def __sub__(self, other: Vec3) -> Vec3:
        return Vec3(self.x - other.x, self.y - other.y, self.z - other.z)

    def scale(self, s: float) -> Vec3:
        return Vec3(self.x * s, self.y * s, self.z * s)

    def length(self) -> float:
        return sqrt(self.x * self.x + self.y * self.y + self.z * self.z)

    def as_dict(self) -> dict[str, float]:
        return {"x": self.x, "y": self.y, "z": self.z}


@dataclass(frozen=True)
class Panel:
    key: str
    position: Vec3
    width_m: float = 1.0


@dataclass(frozen=True)
class Chaperone:
    min_x: float = -1.0
    max_x: float = 1.0
    min_z: float = -1.0
    max_z: float = 1.0
    floor_y: float = 0.0
    play_width: float = 2.0
    play_depth: float = 2.0
    valid: bool = True


@dataclass
class StagingResult:
    point: Vec3
    avoided_panels: bool
    clamped: bool
    reason: str
    sequence: list[str] = field(default_factory=list)


def _clamp(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else hi if v > hi else v


def _normalize(v: Vec3) -> Vec3:
    n = v.length()
    if n < 1e-8:
        return Vec3(0.0, 0.0, -1.0)
    return v.scale(1.0 / n)


def cursor_overlay_hit_radius(width_m: float = CURSOR_OVERLAY_WIDTH_M) -> float:
    """World-space sphere radius around the agent cursor orb, including grab pad."""
    return max(width_m * 0.5 + CURSOR_GRAB_PAD_M, 0.04)


def apply_ray_drag_stick(distance_m: float, stick_y: float, dt: float) -> float:
    """Push a laser-grabbed pose farther (+) or closer (-) along the ray."""
    if dt <= 0.0 or abs(stick_y) <= RAY_DRAG_STICK_DEADZONE:
        return distance_m
    span = 1.0 - RAY_DRAG_STICK_DEADZONE
    mag = (abs(stick_y) - RAY_DRAG_STICK_DEADZONE) / span if span > 1e-4 else 0.0
    sign = 1.0 if stick_y > 0.0 else -1.0
    return _clamp(
        distance_m + sign * mag * RAY_DRAG_STICK_SPEED_MPS * dt,
        RAY_DRAG_MIN_DISTANCE_M,
        RAY_DRAG_MAX_DISTANCE_M,
    )


def ray_hits_sphere(
    origin: Vec3, direction: Vec3, center: Vec3, radius: float
) -> float | None:
    """Return hit distance along the ray, or None."""
    direction_n = _normalize(direction)
    oc = origin - center
    a = (
        direction_n.x * direction_n.x
        + direction_n.y * direction_n.y
        + direction_n.z * direction_n.z
    )
    if a < 1e-12:
        return None
    b = 2.0 * (oc.x * direction_n.x + oc.y * direction_n.y + oc.z * direction_n.z)
    c = oc.x * oc.x + oc.y * oc.y + oc.z * oc.z - radius * radius
    disc = b * b - 4.0 * a * c
    if disc < 0.0:
        return None
    sqrt_d = sqrt(disc)
    t = (-b - sqrt_d) / (2.0 * a)
    if t < 0.0:
        t = (-b + sqrt_d) / (2.0 * a)
    if t < 0.0:
        return None
    return t


def ray_hits_cursor_overlay(
    origin: Vec3,
    direction: Vec3,
    cursor_pos: Vec3,
    width_m: float = CURSOR_OVERLAY_WIDTH_M,
) -> float | None:
    """Hit distance along the laser, or None if the padded cursor orb is missed."""
    return ray_hits_sphere(origin, direction, cursor_pos, cursor_overlay_hit_radius(width_m))


def quat_rotate(
    orientation: dict[str, float] | Sequence[float] | None, vector: Vec3
) -> Vec3:
    """Rotate a vector by an OpenVR quaternion {w,x,y,z} or [w,x,y,z]."""
    if not orientation:
        return vector
    if isinstance(orientation, dict):
        qw = float(orientation.get("w", 1.0))
        qx = float(orientation.get("x", 0.0))
        qy = float(orientation.get("y", 0.0))
        qz = float(orientation.get("z", 0.0))
    else:
        qw, qx, qy, qz = (float(orientation[0]), float(orientation[1]), float(orientation[2]), float(orientation[3]))
    # q * v * q^-1
    tx = 2.0 * (qy * vector.z - qz * vector.y)
    ty = 2.0 * (qz * vector.x - qx * vector.z)
    tz = 2.0 * (qx * vector.y - qy * vector.x)
    return Vec3(
        vector.x + qw * tx + (qy * tz - qz * ty),
        vector.y + qw * ty + (qz * tx - qx * tz),
        vector.z + qw * tz + (qx * ty - qy * tx),
    )


IDENTITY_ROTATION = {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}
IDENTITY_SCALE = {"x": 1.0, "y": 1.0, "z": 1.0}
IDENTITY_TRANSLATION = {"x": 0.0, "y": 0.0, "z": 0.0}

# SteamVR dashboard sParentDevice paths (OpenVR input paths).
PARENT_DEVICE_HEAD = "/user/head"
PARENT_DEVICE_LEFT_HAND = "/user/hand/left"
PARENT_DEVICE_RIGHT_HAND = "/user/hand/right"

# freeze() world-pose snapshot sources.
WORLD_POSE_PARENT_TIMES_LOCAL = "parent_times_local"
WORLD_POSE_OVERLAY_UNSCALED = "overlay_unscaled"
WORLD_POSE_UNCHANGED = "unchanged"
WORLD_POSE_PARENT_CLEARED_ONLY = "parent_cleared_only"


def matrix_from_pose(pose: dict | None) -> list[list[float]] | None:
    if not pose:
        return None
    matrix = pose.get("matrix")
    copied = as_mat34(matrix)
    if copied is not None:
        return copied
    orientation = pose.get("orientation")
    if not orientation:
        return None
    right = quat_rotate(orientation, Vec3(1.0, 0.0, 0.0))
    up = quat_rotate(orientation, Vec3(0.0, 1.0, 0.0))
    back = quat_rotate(orientation, Vec3(0.0, 0.0, 1.0))
    pos = pose.get("position") or {}
    return [
        [right.x, up.x, back.x, float(pos.get("x", 0.0))],
        [right.y, up.y, back.y, float(pos.get("y", 0.0))],
        [right.z, up.z, back.z, float(pos.get("z", 0.0))],
    ]


def as_mat34(matrix: Any) -> list[list[float]] | None:
    """Copy an OpenVR 3x4 (or 4x4) row-major matrix. Translation is column 3.

    Dashboard CDP xfTransform is TransformTRS, not a matrix. frame-vr-daemon
    serializes HmdMatrix34_t as three rows of four floats: ``m[r][3]`` is Tx/Ty/Tz.
    A 4x4 is accepted by ignoring the fourth row (expected ``[0, 0, 0, 1]``).
    """
    if not isinstance(matrix, Sequence) or len(matrix) < 3:
        return None
    rows: list[list[float]] = []
    for r in range(3):
        row = matrix[r]
        if not isinstance(row, Sequence) or len(row) < 4:
            return None
        try:
            rows.append([float(row[0]), float(row[1]), float(row[2]), float(row[3])])
        except (TypeError, ValueError):
            return None
    return rows


def identity_mat34(position: Mapping[str, Any] | Vec3 | None = None) -> list[list[float]]:
    if isinstance(position, Vec3):
        x, y, z = position.x, position.y, position.z
    elif isinstance(position, Mapping):
        x = float(position.get("x", 0.0))
        y = float(position.get("y", 0.0))
        z = float(position.get("z", 0.0))
    else:
        x = y = z = 0.0
    return [
        [1.0, 0.0, 0.0, x],
        [0.0, 1.0, 0.0, y],
        [0.0, 0.0, 1.0, z],
    ]


def mat34_mul(a: Sequence[Sequence[float]], b: Sequence[Sequence[float]]) -> list[list[float]]:
    """Rigid 3x4 composition matching OpenVR / SteamVR MultiplyTransforms.

    ``C = A * B`` applies local ``B`` then parent ``A`` (column vectors).
    Translation lives in column 3: ``C[r][3] = A[r]·B[:,3] + A[r][3]``.
    """
    c = [[0.0, 0.0, 0.0, 0.0] for _ in range(3)]
    for r in range(3):
        for col in range(3):
            c[r][col] = a[r][0] * b[0][col] + a[r][1] * b[1][col] + a[r][2] * b[2][col]
        c[r][3] = a[r][0] * b[0][3] + a[r][1] * b[1][3] + a[r][2] * b[2][3] + a[r][3]
    return c


def mat34_translation(matrix: Sequence[Sequence[float]]) -> dict[str, float]:
    return {"x": float(matrix[0][3]), "y": float(matrix[1][3]), "z": float(matrix[2][3])}


def mat34_axis_length(matrix: Sequence[Sequence[float]], column: int = 0) -> float:
    try:
        rx = float(matrix[0][column])
        ry = float(matrix[1][column])
        rz = float(matrix[2][column])
    except (TypeError, ValueError, IndexError):
        return 1.0
    length = sqrt(rx * rx + ry * ry + rz * rz)
    return length if length > 1e-4 else 1.0


def unscale_mat34(matrix: Sequence[Sequence[float]]) -> tuple[list[list[float]], float]:
    """Orthonormalize the 3x3 of a possibly scaled OpenVR 3x4.

    ``GetTransformForOverlayCoordinates`` (UV 0.5, 0.5) returns the overlay-center
    pose in standing space, but the X-axis length is often the overlay width in
    meters. Dashboard ``xfTransform.scale`` is a separate TRS field and must not
    include that width. Translation (column 3) is already the center and is kept.
    """
    out = [list(row) for row in as_mat34(matrix) or identity_mat34()]
    axis_scale = mat34_axis_length(out, 0)
    for col in range(3):
        length = mat34_axis_length(out, col)
        if length <= 1e-4:
            continue
        inv = 1.0 / length
        out[0][col] *= inv
        out[1][col] *= inv
        out[2][col] *= inv
    return out, axis_scale


def quat_mul(a: Mapping[str, Any], b: Mapping[str, Any]) -> dict[str, float]:
    aw, ax, ay, az = (
        float(a.get("w", 1.0)),
        float(a.get("x", 0.0)),
        float(a.get("y", 0.0)),
        float(a.get("z", 0.0)),
    )
    bw, bx, by, bz = (
        float(b.get("w", 1.0)),
        float(b.get("x", 0.0)),
        float(b.get("y", 0.0)),
        float(b.get("z", 0.0)),
    )
    return {
        "w": aw * bw - ax * bx - ay * by - az * bz,
        "x": aw * bx + ax * bw + ay * bz - az * by,
        "y": aw * by - ax * bz + ay * bw + az * bx,
        "z": aw * bz + ax * by - ay * bx + az * bw,
    }


def quat_normalize(q: Mapping[str, Any]) -> dict[str, float]:
    w, x, y, z = (
        float(q.get("w", 1.0)),
        float(q.get("x", 0.0)),
        float(q.get("y", 0.0)),
        float(q.get("z", 0.0)),
    )
    n = sqrt(w * w + x * x + y * y + z * z)
    if n < 1e-8:
        return dict(IDENTITY_ROTATION)
    inv = 1.0 / n
    return {"w": w * inv, "x": x * inv, "y": y * inv, "z": z * inv}


def mat34_to_quat(matrix: Sequence[Sequence[float]]) -> dict[str, float]:
    """Quaternion from an OpenVR 3x4 (same convention as ``mat_to_quat``).

    OpenVR bakes the overlay scale into the 3x3 rotation columns, so each column
    is normalized first; otherwise the quaternion's component ratio is skewed.
    """
    matrix, _axis_scale = unscale_mat34(matrix)
    m00, m01, m02 = float(matrix[0][0]), float(matrix[0][1]), float(matrix[0][2])
    m10, m11, m12 = float(matrix[1][0]), float(matrix[1][1]), float(matrix[1][2])
    m20, m21, m22 = float(matrix[2][0]), float(matrix[2][1]), float(matrix[2][2])
    tr = m00 + m11 + m22
    if tr > 0.0:
        s = sqrt(tr + 1.0) * 2.0
        return {"w": 0.25 * s, "x": (m21 - m12) / s, "y": (m02 - m20) / s, "z": (m10 - m01) / s}
    if m00 > m11 and m00 > m22:
        s = sqrt(1.0 + m00 - m11 - m22) * 2.0
        return {"w": (m21 - m12) / s, "x": 0.25 * s, "y": (m01 + m10) / s, "z": (m02 + m20) / s}
    if m11 > m22:
        s = sqrt(1.0 + m11 - m00 - m22) * 2.0
        return {"w": (m02 - m20) / s, "x": (m01 + m10) / s, "y": 0.25 * s, "z": (m12 + m21) / s}
    s = sqrt(1.0 + m22 - m00 - m11) * 2.0
    return {"w": (m10 - m01) / s, "x": (m02 + m20) / s, "y": (m12 + m21) / s, "z": 0.25 * s}


def xf_vec3(value: Mapping[str, Any] | Sequence[Any] | None, *, default: float = 0.0) -> dict[str, float]:
    if isinstance(value, Mapping):
        return {
            "x": float(value.get("x", default)),
            "y": float(value.get("y", default)),
            "z": float(value.get("z", default)),
        }
    if isinstance(value, Sequence) and not isinstance(value, (str, bytes)) and len(value) >= 3:
        return {"x": float(value[0]), "y": float(value[1]), "z": float(value[2])}
    return {"x": default, "y": default, "z": default}


def xf_quat(value: Mapping[str, Any] | Sequence[Any] | None) -> dict[str, float]:
    if isinstance(value, Mapping):
        return quat_normalize(
            {
                "w": float(value.get("w", 1.0)),
                "x": float(value.get("x", 0.0)),
                "y": float(value.get("y", 0.0)),
                "z": float(value.get("z", 0.0)),
            }
        )
    if isinstance(value, Sequence) and not isinstance(value, (str, bytes)) and len(value) >= 4:
        return quat_normalize(
            {"w": float(value[0]), "x": float(value[1]), "y": float(value[2]), "z": float(value[3])}
        )
    return dict(IDENTITY_ROTATION)


def xf_scale(value: Mapping[str, Any] | Sequence[Any] | None) -> dict[str, float]:
    return xf_vec3(value, default=1.0)


def xf_to_mat34(xf: Mapping[str, Any] | None) -> list[list[float]]:
    """Dashboard TransformTRS -> OpenVR 3x4. Scale is applied to the 3x3 columns."""
    xf = xf if isinstance(xf, Mapping) else {}
    rot = xf_quat(xf.get("rotation"))
    trans = xf_vec3(xf.get("translation"))
    scale = xf_scale(xf.get("scale"))
    right = quat_rotate(rot, Vec3(1.0, 0.0, 0.0)).scale(scale["x"])
    up = quat_rotate(rot, Vec3(0.0, 1.0, 0.0)).scale(scale["y"])
    back = quat_rotate(rot, Vec3(0.0, 0.0, 1.0)).scale(scale["z"])
    return [
        [right.x, up.x, back.x, trans["x"]],
        [right.y, up.y, back.y, trans["y"]],
        [right.z, up.z, back.z, trans["z"]],
    ]


def mat34_to_xf(
    matrix: Sequence[Sequence[float]],
    scale: Mapping[str, Any] | Sequence[Any] | None = None,
) -> dict[str, dict[str, float]]:
    """Standing-space TransformTRS. Rotation is taken from the unscaled 3x3."""
    unscaled, _axis = unscale_mat34(matrix)
    return {
        "translation": mat34_translation(unscaled),
        "rotation": quat_normalize(mat34_to_quat(unscaled)),
        "scale": xf_scale(scale),
    }


def tracked_pose_mat34(pose: Mapping[str, Any] | None) -> list[list[float]] | None:
    """World 3x4 of an HMD or controller sample. None when the pose is missing/invalid."""
    if not isinstance(pose, Mapping):
        return None
    if pose.get("valid") is False:
        return None
    matrix = matrix_from_pose(dict(pose))
    if matrix is not None:
        return matrix
    pos = pose.get("position") if isinstance(pose.get("position"), Mapping) else None
    if pos is None:
        return None
    return identity_mat34(pos)


def parent_device_pose_mat34(
    state: Mapping[str, Any] | None, parent_device: str | None
) -> list[list[float]] | None:
    """Live standing-space pose of ``sParentDevice`` from ``get_spatial_state``."""
    path = str(parent_device or "").strip()
    if not path or not isinstance(state, Mapping):
        return None
    lowered = path.lower()
    if lowered.startswith("/user/head") or lowered in {"head", "hmd", "/user/head"}:
        hmd = state.get("hmd")
        return tracked_pose_mat34(hmd if isinstance(hmd, Mapping) else None)
    controllers = state.get("controllers") if isinstance(state.get("controllers"), Mapping) else {}
    role = None
    if "/user/hand/left" in lowered or lowered.endswith("/left") or lowered == "left":
        role = "left"
    elif "/user/hand/right" in lowered or lowered.endswith("/right") or lowered == "right":
        role = "right"
    if role is None:
        return None
    hand = controllers.get(role) if isinstance(controllers, Mapping) else None
    if not isinstance(hand, Mapping):
        return None
    if hand.get("connected") is False or hand.get("valid") is False:
        return None
    pose = hand.get("pose") if isinstance(hand.get("pose"), Mapping) else hand
    return tracked_pose_mat34(pose if isinstance(pose, Mapping) else None)


def overlay_world_xf(
    overlay: Mapping[str, Any] | None,
    scale: Mapping[str, Any] | Sequence[Any] | None = None,
) -> dict[str, dict[str, float]] | None:
    """Unscaled standing-space xfTransform from a daemon overlay sample.

    Overlay poses come from ``GetTransformForOverlayCoordinates``; the 3x3 is
    unscaled so overlay width is not written into dashboard ``xfTransform.scale``.
    """
    if not isinstance(overlay, Mapping):
        return None
    pose = overlay.get("pose") if isinstance(overlay.get("pose"), Mapping) else None
    if pose is not None and pose.get("valid") is False:
        return None
    matrix = tracked_pose_mat34(pose) if pose is not None else None
    if matrix is None:
        return None
    return mat34_to_xf(matrix, scale)


def compose_world_xf(
    parent_mat: Sequence[Sequence[float]],
    local_xf: Mapping[str, Any] | None,
) -> dict[str, dict[str, float]]:
    """``T_world = T_parent * T_local`` in dashboard TransformTRS form.

    ``T_parent`` is an OpenVR 3x4 (HMD/controller). ``T_local`` is dashboard
    ``xfTransform`` in parent space. The local dashboard scale is preserved on
    the result rather than baking overlay-width axis scale into ``scale``.
    """
    local = local_xf if isinstance(local_xf, Mapping) else {}
    world_mat = mat34_mul(parent_mat, xf_to_mat34(local))
    return mat34_to_xf(world_mat, xf_scale(local.get("scale")))


def xf_has_pose(xf: Mapping[str, Any] | None) -> bool:
    if not isinstance(xf, Mapping):
        return False
    return "translation" in xf or "rotation" in xf


def find_overlay_in_state(
    state: Mapping[str, Any] | None, overlay_key: str | None
) -> dict[str, Any] | None:
    if not overlay_key or not isinstance(state, Mapping):
        return None
    for raw in state.get("overlays") or []:
        if isinstance(raw, dict) and str(raw.get("key") or "") == overlay_key:
            return raw
    return None


def world_xf_for_freeze(
    *,
    parent_device: str | None,
    local_xf: Mapping[str, Any] | None,
    spatial_state: Mapping[str, Any] | None,
    overlay_key: str | None = None,
) -> dict[str, Any]:
    """Plan a standing-space xfTransform for freeze() without writing CDP.

    Already-world windows (``sParentDevice == ""``) return ``needs_write=False``
    so freeze does not clobber the current ``xfTransform``.
    """
    parent = str(parent_device or "").strip()
    local = local_xf if isinstance(local_xf, Mapping) else None
    world_position = xf_vec3((local or {}).get("translation")) if local else dict(IDENTITY_TRANSLATION)
    result: dict[str, Any] = {
        "previous_parent_device": parent,
        "needs_write": bool(parent),
        "world_pose_snapshotted": False,
        "world_pose_source": WORLD_POSE_UNCHANGED if not parent else WORLD_POSE_PARENT_CLEARED_ONLY,
        "xfTransform": dict(local) if local else None,
        "world_position": world_position,
        "warning": None,
    }
    if not parent:
        return result

    scale = xf_scale((local or {}).get("scale") if local else None)
    parent_mat = parent_device_pose_mat34(spatial_state, parent)
    if parent_mat is not None and xf_has_pose(local):
        world = compose_world_xf(parent_mat, local)
        result["xfTransform"] = world
        result["world_position"] = world["translation"]
        result["world_pose_snapshotted"] = True
        result["world_pose_source"] = WORLD_POSE_PARENT_TIMES_LOCAL
        return result

    overlay = find_overlay_in_state(spatial_state, overlay_key)
    overlay_xf = overlay_world_xf(overlay, scale)
    if overlay_xf is not None:
        result["xfTransform"] = overlay_xf
        result["world_position"] = overlay_xf["translation"]
        result["world_pose_snapshotted"] = True
        result["world_pose_source"] = WORLD_POSE_OVERLAY_UNSCALED
        if parent_mat is None:
            result["warning"] = (
                "parent device pose unavailable; used unscaled overlay world pose"
            )
        elif not xf_has_pose(local):
            result["warning"] = (
                "local xfTransform missing; used unscaled overlay world pose"
            )
        return result

    result["warning"] = (
        "parent device pose unavailable; xfTransform left in parent space"
        if parent_mat is None
        else "local xfTransform missing and overlay world pose unavailable"
    )
    return result


def hmd_axes(pose_matrix: Sequence[Sequence[float]] | None) -> tuple[Vec3, Vec3, Vec3]:
    """Return (right, up, forward) from an OpenVR 3x4 matrix. Forward is local -Z."""
    if not pose_matrix:
        return Vec3(1, 0, 0), Vec3(0, 1, 0), Vec3(0, 0, -1)
    m = pose_matrix
    right = Vec3(m[0][0], m[1][0], m[2][0])
    up = Vec3(m[0][1], m[1][1], m[2][1])
    forward = Vec3(-m[0][2], -m[1][2], -m[2][2])
    return right, up, forward


def chaperone_from_play_area(width: float, depth: float) -> Chaperone:
    return Chaperone(
        min_x=-width * 0.5,
        max_x=width * 0.5,
        min_z=-depth * 0.5,
        max_z=depth * 0.5,
        play_width=width,
        play_depth=depth,
        valid=width > 0.05 and depth > 0.05,
    )


def panel_keepout_radius(panel: Panel, clearance_m: float) -> float:
    half = max(0.15, panel.width_m * 0.5)
    return min(half + clearance_m, MAX_KEEPOUT_RADIUS_M)


def point_overlaps_panel(point: Vec3, panel: Panel, clearance_m: float) -> bool:
    return (point - panel.position).length() < panel_keepout_radius(panel, clearance_m)


def clamp_to_chaperone(
    point: Vec3, bounds: Chaperone, inset_m: float
) -> tuple[Vec3, bool]:
    if not bounds.valid:
        return point, False
    clamped = False
    min_x, max_x = bounds.min_x + inset_m, bounds.max_x - inset_m
    min_z, max_z = bounds.min_z + inset_m, bounds.max_z - inset_m
    x, y, z = point.x, point.y, point.z
    if min_x <= max_x:
        nx = _clamp(x, min_x, max_x)
        clamped = clamped or nx != x
        x = nx
    if min_z <= max_z:
        nz = _clamp(z, min_z, max_z)
        clamped = clamped or nz != z
        z = nz
    ny = _clamp(y, bounds.floor_y + 0.35, bounds.floor_y + 2.2)
    clamped = clamped or ny != y
    return Vec3(x, ny, z), clamped


def _min_panel_distance(point: Vec3, panels: Sequence[Panel], clearance_m: float) -> float:
    if not panels:
        return 1e9
    best = 1e9
    for panel in panels:
        gap = (point - panel.position).length() - panel_keepout_radius(panel, clearance_m)
        if gap < best:
            best = gap
    return best


def compute_staging_point(
    hmd_position: Vec3,
    panels: Iterable[Panel],
    chaperone: Chaperone,
    hmd_matrix: Sequence[Sequence[float]] | None = None,
    preferred_distance_m: float = 1.0,
    height_offset_m: float = -0.12,
    clearance_m: float = 0.22,
    inset_m: float = 0.25,
) -> StagingResult:
    """Pick a nearby point in front of the wearer that avoids panels and stays in bounds."""
    right, _up_hmd, forward = hmd_axes(hmd_matrix)
    up = Vec3(0.0, 1.0, 0.0)
    panel_list = list(panels)
    step = NEIGHBOR_SPACING_M
    distances = (preferred_distance_m, 0.85, 1.15, 0.7)
    laterals = (0.0, -step, step, -2 * step, 2 * step, -3 * step, 3 * step)
    verticals = (
        height_offset_m,
        height_offset_m + 0.18,
        height_offset_m - 0.16,
    )

    fallback, fallback_clamped = clamp_to_chaperone(
        hmd_position + forward.scale(preferred_distance_m) + up.scale(height_offset_m),
        chaperone,
        inset_m,
    )
    best_fallback = fallback
    best_fallback_clamped = fallback_clamped
    best_gap = _min_panel_distance(fallback, panel_list, clearance_m)

    for dist in distances:
        for lat in laterals:
            for vert in verticals:
                candidate = (
                    hmd_position
                    + forward.scale(dist)
                    + right.scale(lat)
                    + up.scale(vert)
                )
                candidate, clamped = clamp_to_chaperone(candidate, chaperone, inset_m)
                gap = _min_panel_distance(candidate, panel_list, clearance_m)
                if gap > best_gap:
                    best_gap = gap
                    best_fallback = candidate
                    best_fallback_clamped = clamped
                if any(
                    point_overlaps_panel(candidate, panel, clearance_m)
                    for panel in panel_list
                ):
                    continue
                return StagingResult(
                    point=candidate,
                    avoided_panels=True,
                    clamped=clamped,
                    reason="clear HMD-relative staging point",
                    sequence=["compute_staging_point", "cursor_glide", "spawn"],
                )

    return StagingResult(
        point=best_fallback,
        avoided_panels=best_gap >= 0.0,
        clamped=best_fallback_clamped,
        reason="fallback in front of HMD after panel search",
        sequence=["compute_staging_point", "cursor_glide", "spawn"],
    )


OPEN_AIR_AIM_DISTANCE_M = 1.0

CURSOR_STATUS = {
    "launch": "launching",
    "close": "closing",
    "click": "clicking",
    "move": "clicking",
    "move_abs": "clicking",
    "scroll": "scrolling",
    "key": "typing",
    "type_text": "typing",
    "draw": "drawing",
    "spawn": "spawning 3D",
    "clear": "clearing",
    "record": "recording",
}


def park_beside_panel(
    position: Vec3,
    width_m: float,
    hmd_position: Vec3,
    hmd_matrix: Sequence[Sequence[float]] | None = None,
) -> Vec3:
    """Park the avatar cursor beside a panel instead of covering its center."""
    right, _up, _forward = hmd_axes(hmd_matrix)
    to_hmd = hmd_position - position
    length = to_hmd.length()
    if length > 1e-4:
        to_hmd = to_hmd.scale(1.0 / length)
    else:
        to_hmd = Vec3(0.0, 0.0, 1.0)
    return position + right.scale(max(0.15, width_m * 0.55)) + Vec3(0.0, -0.10, 0.0) + to_hmd.scale(
        0.03
    )

_DISCONNECTED_CONTROLLER = {
    "role": "",
    "connected": False,
    "valid": False,
    "tracking_result": 1,
    "tracking_result_name": "Uninitialized",
    "origin": None,
    "direction": None,
    "hit": None,
    "aim_point": None,
    "buttons": {
        "trigger": False,
        "grip": False,
        "grip_touched": False,
        "menu": False,
        "trigger_value": 0.0,
        "grip_value": 0.0,
    },
}


def _vec3_from_mapping(value: dict | None, default: Vec3 | None = None) -> Vec3 | None:
    if not isinstance(value, dict):
        return default
    return Vec3(float(value.get("x", 0.0)), float(value.get("y", 0.0)), float(value.get("z", 0.0)))


def controller_aim_point(
    controller: dict | None, fallback_distance_m: float = OPEN_AIR_AIM_DISTANCE_M
) -> Vec3 | None:
    """Hit point on an overlay, or a point along the laser if aiming into open air."""
    if not controller or not controller.get("connected") or not controller.get("valid"):
        return None
    hit = controller.get("hit")
    if isinstance(hit, dict) and isinstance(hit.get("point"), dict):
        return _vec3_from_mapping(hit.get("point"))
    origin = _vec3_from_mapping(controller.get("origin"))
    direction = _vec3_from_mapping(controller.get("direction"), Vec3(0.0, 0.0, -1.0))
    if origin is None or direction is None:
        return None
    length = direction.length()
    if length < 1e-8:
        return origin
    return origin + direction.scale(fallback_distance_m / length)


def _controller_entry(raw: dict | None, role: str) -> dict:
    if not isinstance(raw, dict):
        entry = dict(_DISCONNECTED_CONTROLLER)
        entry["role"] = role
        entry["buttons"] = dict(_DISCONNECTED_CONTROLLER["buttons"])
        return entry
    entry = dict(raw)
    entry["role"] = str(raw.get("role") or role)
    entry["connected"] = bool(raw.get("connected", False))
    pose = raw.get("pose") if isinstance(raw.get("pose"), dict) else {}
    entry["valid"] = bool(raw.get("valid", pose.get("valid", False)))
    if "tracking_result" in raw:
        entry["tracking_result"] = int(raw.get("tracking_result") or 0)
    else:
        entry["tracking_result"] = 200 if entry["valid"] else 1
    if "tracking_result_name" in raw:
        entry["tracking_result_name"] = str(raw.get("tracking_result_name") or "Unknown")
    else:
        entry["tracking_result_name"] = "Running_OK" if entry["valid"] else "Uninitialized"
    if "origin" not in entry:
        pos = pose.get("position") if isinstance(pose, dict) else None
        entry["origin"] = pos
    hit = entry.get("hit")
    entry["hit"] = hit if isinstance(hit, dict) else None
    buttons = raw.get("buttons") if isinstance(raw.get("buttons"), dict) else {}
    entry["buttons"] = {
        "trigger": bool(buttons.get("trigger", raw.get("trigger", False))),
        "grip": bool(buttons.get("grip", False)),
        "grip_touched": bool(buttons.get("grip_touched", False)),
        "menu": bool(buttons.get("menu", False)),
        "trigger_value": float(buttons.get("trigger_value", 0.0)),
        "grip_value": float(buttons.get("grip_value", 0.0)),
    }
    aim = controller_aim_point(entry)
    entry["aim_point"] = aim.as_dict() if aim is not None else None
    return entry


def normalize_controllers(raw: dict | list | None) -> dict:
    """Always return {left, right} controller entries for get_spatial_state."""
    left: dict | None = None
    right: dict | None = None
    if isinstance(raw, dict):
        left_raw = raw.get("left")
        right_raw = raw.get("right")
        if isinstance(left_raw, dict) or isinstance(right_raw, dict) or "left" in raw or "right" in raw:
            left = left_raw if isinstance(left_raw, dict) else None
            right = right_raw if isinstance(right_raw, dict) else None
        elif raw.get("role") in {"left", "right"}:
            if raw.get("role") == "left":
                left = raw
            else:
                right = raw
    elif isinstance(raw, list):
        for item in raw:
            if not isinstance(item, dict):
                continue
            role = str(item.get("role") or "")
            if role == "left":
                left = item
            elif role == "right":
                right = item
    return {
        "left": _controller_entry(left, "left"),
        "right": _controller_entry(right, "right"),
    }


def cursor_first_sequence(
    explicit_xyz: Vec3 | None,
    hmd_position: Vec3,
    panels: Iterable[Panel],
    chaperone: Chaperone,
    hmd_matrix: Sequence[Sequence[float]] | None = None,
) -> StagingResult:
    """Resolve a spawn point. Explicit XYZ skips auto-staging but still records cursor-first."""
    if explicit_xyz is not None:
        point, clamped = clamp_to_chaperone(explicit_xyz, chaperone, 0.0)
        return StagingResult(
            point=point,
            avoided_panels=False,
            clamped=clamped,
            reason="explicit XYZ",
            sequence=["cursor_glide", "spawn"],
        )
    return compute_staging_point(hmd_position, panels, chaperone, hmd_matrix)
