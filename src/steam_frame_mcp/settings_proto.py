"""Protobuf helpers for Steam client setting field 22010 (performance profile).

Steam Quick Access writes `steamos_platform_performance_profile` through
`SteamClient.Settings.SetSetting` as a protobuf with a single length-delimited
string field 22010. Encoding is stdlib-only (varint + length prefix).
"""

from __future__ import annotations

import base64
from collections.abc import Mapping, Sequence
from typing import Any

# Steam client setting steamos_platform_performance_profile.
PROFILE_FIELD = 22010
_WIRE_TYPE_LEN = 2
_PROFILE_TAG = (PROFILE_FIELD << 3) | _WIRE_TYPE_LEN

POWERSAVE_B64 = "0t8KCVBvd2Vyc2F2ZQ=="
PERFORMANCE_B64 = "0t8KC1BlcmZvcm1hbmNl"

_WIRE_VARINT = 0
_WIRE_64BIT = 1
_WIRE_LEN = 2
_WIRE_32BIT = 5


def encode_varint(value: int) -> bytes:
    """Unsigned protobuf varint."""
    if value < 0:
        raise ValueError("varint must be non-negative")
    out = bytearray()
    remaining = int(value)
    while remaining > 0x7F:
        out.append((remaining & 0x7F) | 0x80)
        remaining >>= 7
    out.append(remaining & 0x7F)
    return bytes(out)


def decode_varint(data: bytes, offset: int = 0) -> tuple[int, int]:
    """Return (value, new_offset) for an unsigned protobuf varint."""
    shift = 0
    result = 0
    index = offset
    while index < len(data):
        byte = data[index]
        index += 1
        result |= (byte & 0x7F) << shift
        if byte & 0x80 == 0:
            return result, index
        shift += 7
        if shift > 70:
            raise ValueError("varint too long")
    raise ValueError("truncated varint")


def encode_profile_setting(profile: str) -> bytes:
    """Encode a performance-profile string as the field-22010 protobuf payload."""
    name = str(profile).encode("utf-8")
    return encode_varint(_PROFILE_TAG) + encode_varint(len(name)) + name


def encode_profile_setting_b64(profile: str) -> str:
    """Base64 (standard, with padding) of encode_profile_setting."""
    return base64.b64encode(encode_profile_setting(profile)).decode("ascii")


def decode_profile_field(data: bytes, field: int = PROFILE_FIELD) -> str | None:
    """Extract a UTF-8 string field from a protobuf message, or None."""
    offset = 0
    wanted = int(field)
    while offset < len(data):
        try:
            tag, offset = decode_varint(data, offset)
        except ValueError:
            return None
        field_no = tag >> 3
        wire = tag & 0x07
        if wire == _WIRE_VARINT:
            try:
                _, offset = decode_varint(data, offset)
            except ValueError:
                return None
            continue
        if wire == _WIRE_64BIT:
            offset += 8
            if offset > len(data):
                return None
            continue
        if wire == _WIRE_32BIT:
            offset += 4
            if offset > len(data):
                return None
            continue
        if wire != _WIRE_LEN:
            return None
        try:
            length, offset = decode_varint(data, offset)
        except ValueError:
            return None
        end = offset + length
        if end > len(data):
            return None
        blob = data[offset:end]
        offset = end
        if field_no != wanted:
            continue
        try:
            text = blob.decode("utf-8")
        except UnicodeDecodeError:
            return None
        if text:
            return text
    return None


def decode_profile_setting_b64(payload: str) -> str | None:
    """Decode a SetSetting base64 blob and return field 22010, if present."""
    try:
        raw = base64.b64decode(payload, validate=False)
    except (ValueError, TypeError):
        return None
    return decode_profile_field(raw)


_PLAIN_PROFILES = frozenset({"powersave", "performance", "balanced", "playtime"})


def _maybe_b64_profile(value: str) -> str | None:
    text = value.strip()
    if not text:
        return None
    try:
        raw = base64.b64decode(text, validate=False)
    except (ValueError, TypeError):
        return None
    return decode_profile_field(raw)


def extract_profile_from_settings(payload: Any) -> str | None:
    """Walk a RegisterForSettingsArrayChanges payload for field 22010."""
    protobuf: list[str] = []
    named: list[str] = []

    def consider(value: Any) -> None:
        if value is None:
            return
        if isinstance(value, bytes):
            name = decode_profile_field(value)
            if name:
                protobuf.append(name)
            return
        if isinstance(value, str):
            name = _maybe_b64_profile(value)
            if name:
                protobuf.append(name)
                return
            stripped = value.strip()
            if stripped.lower() in _PLAIN_PROFILES:
                named.append(stripped)
            return
        if isinstance(value, Mapping):
            for key in (PROFILE_FIELD, str(PROFILE_FIELD), "steamos_platform_performance_profile"):
                if key in value:
                    consider(value[key])
            for item in value.values():
                consider(item)
            return
        if isinstance(value, Sequence) and not isinstance(value, (str, bytes, bytearray)):
            for item in value:
                consider(item)

    consider(payload)
    if protobuf:
        return protobuf[0]
    if named:
        return named[0]
    return None
