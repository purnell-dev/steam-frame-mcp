"""SteamVR vrwebhelper CEF DevTools (loopback CDP) for floating Gamescope windows.

When VRWebHelper.DebuggerEnabled is set, vrwebhelper listens on 127.0.0.1:8089
and exposes systemui.html (vrwebui_dashboard). Floating window pose lives in
React state as xfTransform; writing it through CDP is the hardware-verified
way to place a window in standing space without SteamVR's float nudge.

This module is stdlib-only (socket, urllib.request, hashlib, base64, struct).
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import socket
import struct
import threading
import time
import urllib.error
import urllib.request
from collections.abc import Mapping, Sequence
from math import isfinite, sqrt
from pathlib import Path
from typing import Any
from urllib.parse import urlparse

from steam_frame_mcp.parsers import is_gamescope_window_overlay
from steam_frame_mcp.spatial import (
    Vec3,
    as_mat34,
    mat34_to_quat,
    quat_normalize,
    quat_rotate,
    unscale_mat34,
)

DEFAULT_PORT = 8089
ENV_PORT = "STEAM_FRAME_VRWEBHELPER_PORT"
LOOPBACK = "127.0.0.1"
JSON_LIST_PATH = "/json/list"
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

OP_CONT = 0x0
OP_TEXT = 0x1
OP_BINARY = 0x2
OP_CLOSE = 0x8
OP_PING = 0x9
OP_PONG = 0xA

POSITIONS = ("right", "left", "above", "below")
DEFAULT_GAP_M = 0.20
# DashboardTab Gamescope windows under-report visual width via OpenVR overlay
# width_m; keep a floor so relative left/right placement does not overlap.
MIN_DOCKED_HORIZONTAL_SHIFT_M = 1.15
DEFAULT_ASPECT_H_OVER_W = 9.0 / 16.0
PLACEMENT_RETRY_S = 2.0
PLACEMENT_POLL_S = 0.04
# SteamVR Frame <frame-node> sizes Gamescope windows via override-pre-resize-main-panel-height
# (driven by frame.size.mainPanelHeightOverride, default forcedUniformDashboardHeight = 1.5 m).
# UndockedOverlay's xfTransform.scale is ignored by the panel's <vsg-transform ignore_parent_scale>.
DEFAULT_WINDOW_BASE_HEIGHT_M = 1.5
MIN_WINDOW_SCALE = 0.15
MAX_WINDOW_SCALE = 3.0
MIN_WINDOW_WIDTH_M = 0.25
MAX_WINDOW_WIDTH_M = 6.0

_IDENTITY_ROTATION = {"w": 1.0, "x": 0.0, "y": 0.0, "z": 0.0}
_IDENTITY_SCALE = {"x": 1.0, "y": 1.0, "z": 1.0}
_IDENTITY_TRANSLATION = {"x": 0.0, "y": 0.0, "z": 0.0}
PARENT_HEAD = "/user/head"
PARENT_LEFT_HAND = "/user/hand/left"
PARENT_RIGHT_HAND = "/user/hand/right"

HINT_DEBUGGER_OFF = (
    "vrwebhelper DevTools is not listening on 127.0.0.1:{port}. "
    "Set VRWebHelper.DebuggerEnabled in ~/.config/openvr/config/steamvr.vrsettings "
    "(loopback-only) and restart SteamVR."
)

# Fiber walk + MobX nudge-race fix. SetJustFloatedFromDashboard(false) and
# switchToOverlayInternal(ref, false) MUST run before setState(xfTransform).
# If switchToOverlayInternal runs after setState, m_NudgeReactionHandle reads
# stale state.xfTransform and overwrites the pose with (0, +0.06, -0.06).
_MOVE_JS = """(function(p) {
  var rootEl = document.getElementById('root');
  if (!rootEl) return {ok: false, error: 'no dashboard root'};
  var fiberKey = null;
  var keys = Object.keys(rootEl);
  for (var i = 0; i < keys.length; i++) {
    var k = keys[i];
    if (k.indexOf('__reactContainer$') === 0 || k.indexOf('__reactFiber$') === 0) {
      fiberKey = k;
      break;
    }
  }
  if (!fiberKey) return {ok: false, error: 'no react fiber on dashboard root'};
  var fiber = rootEl[fiberKey];
  if (fiber && fiber.current) fiber = fiber.current;
  var targetKey = p.targetKey;
  var targetComp = null;
  var dashInst = null;
  var seen = [];
  function seenHas(n) {
    for (var s = 0; s < seen.length; s++) { if (seen[s] === n) return true; }
    return false;
  }
  function walk(node) {
    if (!node || seenHas(node)) return;
    seen.push(node);
    var sn = node.stateNode;
    if (sn) {
      if (!targetComp && sn.state && ('xfTransform' in sn.state) && sn.props && sn.props.frame &&
          (sn.props.frame.associatedSummonOverlayKeys || []).indexOf(targetKey) !== -1) {
        targetComp = sn;
      }
      if (!dashInst && typeof sn.switchToOverlayInternal === 'function') {
        dashInst = sn;
      }
    }
    walk(node.child);
    walk(node.sibling);
  }
  walk(fiber);
  if (!targetComp) return {ok: false, error: 'floating component not found'};
  var oldXf = targetComp.state.xfTransform || {};
  var translation = {
    x: (oldXf.translation && oldXf.translation.x) || 0,
    y: (oldXf.translation && oldXf.translation.y) || 0,
    z: (oldXf.translation && oldXf.translation.z) || 0
  };
  if (p.delta) {
    translation.x += p.delta.x || 0;
    translation.y += p.delta.y || 0;
    translation.z += p.delta.z || 0;
  }
  if (p.translation) {
    translation.x = p.translation.x;
    translation.y = p.translation.y;
    translation.z = p.translation.z;
  }
  var newXf = {
    rotation: p.rotation || oldXf.rotation || {w: 1, x: 0, y: 0, z: 0},
    scale: oldXf.scale || {x: 1, y: 1, z: 1},
    translation: translation
  };
  var docking = targetComp.props.frame.docking;
  if (docking && typeof docking.SetJustFloatedFromDashboard === 'function') {
    docking.SetJustFloatedFromDashboard(false);
  }
  if (p.refKey && dashInst && typeof dashInst.switchToOverlayInternal === 'function') {
    dashInst.switchToOverlayInternal(p.refKey, false);
  }
  targetComp.setState({ xfTransform: newXf });
  return {
    ok: true,
    old_xf: oldXf,
    new_xf: newXf,
    restored_overlay_key: p.refKey || null
  };
})"""

_INSPECT_JS = """(function(p) {
  var rootEl = document.getElementById('root');
  if (!rootEl) return {ok: false, error: 'no dashboard root'};
  var fiberKey = null;
  var keys = Object.keys(rootEl);
  for (var i = 0; i < keys.length; i++) {
    var k = keys[i];
    if (k.indexOf('__reactContainer$') === 0 || k.indexOf('__reactFiber$') === 0) {
      fiberKey = k;
      break;
    }
  }
  if (!fiberKey) return {ok: false, error: 'no react fiber on dashboard root'};
  var fiber = rootEl[fiberKey];
  if (fiber && fiber.current) fiber = fiber.current;
  var targetComp = null;
  var seen = [];
  function seenHas(n) {
    for (var s = 0; s < seen.length; s++) { if (seen[s] === n) return true; }
    return false;
  }
  function walk(node) {
    if (!node || seenHas(node)) return;
    seen.push(node);
    var sn = node.stateNode;
    if (sn && sn.state && ('xfTransform' in sn.state) && sn.props && sn.props.frame &&
        (sn.props.frame.associatedSummonOverlayKeys || []).indexOf(p.targetKey) !== -1) {
      targetComp = sn;
      return;
    }
    walk(node.child);
    walk(node.sibling);
  }
  walk(fiber);
  if (!targetComp) return {ok: false, error: 'floating component not found'};
  var docking = targetComp.props.frame.docking || {};
  var loc = docking.location;
  if (loc === undefined || loc === null) loc = docking.m_eLocation;
  if (loc === undefined || loc === null) loc = docking.eLocation;
  return {
    ok: true,
    xf: targetComp.state.xfTransform || {},
    sParentDevice: targetComp.state.sParentDevice || '',
    dock_location: (loc === undefined || loc === null) ? 4 : loc
  };
})"""

# Native HMD weld: one setState of sParentDevice + xfTransform (always with scale).
# Omitting scale makes SteamVR MultiplyTransforms() fail (TransformTRS required).
# When xfTransform is missing (re-float), clear stuck beingDragged / justFloated.
_PARENT_JS = """(function(p) {
  var rootEl = document.getElementById('root');
  if (!rootEl) return {ok: false, error: 'no dashboard root'};
  var fiberKey = null;
  var keys = Object.keys(rootEl);
  for (var i = 0; i < keys.length; i++) {
    var k = keys[i];
    if (k.indexOf('__reactContainer$') === 0 || k.indexOf('__reactFiber$') === 0) {
      fiberKey = k;
      break;
    }
  }
  if (!fiberKey) return {ok: false, error: 'no react fiber on dashboard root'};
  var fiber = rootEl[fiberKey];
  if (fiber && fiber.current) fiber = fiber.current;
  var targetKey = p.targetKey;
  var targetComp = null;
  var seen = [];
  function seenHas(n) {
    for (var s = 0; s < seen.length; s++) { if (seen[s] === n) return true; }
    return false;
  }
  function walk(node) {
    if (!node || seenHas(node)) return;
    seen.push(node);
    var sn = node.stateNode;
    if (sn && sn.state && ('xfTransform' in sn.state) && sn.props && sn.props.frame &&
        (sn.props.frame.associatedSummonOverlayKeys || []).indexOf(targetKey) !== -1) {
      targetComp = sn;
      return;
    }
    walk(node.child);
    walk(node.sibling);
  }
  walk(fiber);
  if (!targetComp) return {ok: false, error: 'floating component not found'};
  var oldXf = targetComp.state.xfTransform || {};
  var oldParent = targetComp.state.sParentDevice || '';
  var translation = {
    x: (oldXf.translation && oldXf.translation.x) || 0,
    y: (oldXf.translation && oldXf.translation.y) || 0,
    z: (oldXf.translation && oldXf.translation.z) || 0
  };
  if (p.delta) {
    translation.x += p.delta.x || 0;
    translation.y += p.delta.y || 0;
    translation.z += p.delta.z || 0;
  }
  if (p.translation) {
    translation.x = p.translation.x;
    translation.y = p.translation.y;
    translation.z = p.translation.z;
  }
  var newXf = {
    rotation: p.rotation || oldXf.rotation || {w: 1, x: 0, y: 0, z: 0},
    scale: p.scale || oldXf.scale || {x: 1, y: 1, z: 1},
    translation: translation
  };
  var docking = (targetComp.props.frame && targetComp.props.frame.docking) || {};
  var xfMissing = !oldXf.translation;
  if (xfMissing && typeof docking.SetBeingDragged === 'function') {
    docking.SetBeingDragged(false);
  }
  if (xfMissing && typeof docking.SetJustFloatedFromDashboard === 'function') {
    docking.SetJustFloatedFromDashboard(false);
  }
  var parentDevice = (p.parentDevice == null) ? '' : p.parentDevice;
  targetComp.setState({ sParentDevice: parentDevice, xfTransform: newXf });
  return {
    ok: true,
    sParentDevice: parentDevice,
    old_parent: oldParent,
    old_xf: oldXf,
    xfTransform: newXf,
    new_xf: newXf
  };
})"""


# Native SteamVR three-dot-menu curvature toggle. Every window frame (docked
# dashboard tabs AND floating windows) owns frame.curvature.ToggleCurvature.
# Docked tabs do not mount xfTransform, so the fiber walk must NOT require it.
_CURVATURE_JS = """(function(p) {
  var rootEl = document.getElementById('root');
  if (!rootEl) return {ok: false, error: 'no dashboard root'};
  var fiberKey = null;
  var keys = Object.keys(rootEl);
  for (var i = 0; i < keys.length; i++) {
    var k = keys[i];
    if (k.indexOf('__reactContainer$') === 0 || k.indexOf('__reactFiber$') === 0) {
      fiberKey = k;
      break;
    }
  }
  if (!fiberKey) return {ok: false, error: 'no react fiber on dashboard root'};
  var fiber = rootEl[fiberKey];
  if (fiber && fiber.current) fiber = fiber.current;
  var targetKey = p.targetKey;
  var frame = null;
  var seen = [];
  function seenHas(n) {
    for (var s = 0; s < seen.length; s++) { if (seen[s] === n) return true; }
    return false;
  }
  function frameMatches(f) {
    if (!f || !f.curvature || typeof f.curvature.ToggleCurvature !== 'function') return false;
    var associated = f.associatedSummonOverlayKeys || [];
    if (associated.indexOf(targetKey) !== -1) return true;
    if (f.overlayKey === targetKey || f.sOverlayKey === targetKey) return true;
    return false;
  }
  function considerFrame(f) {
    if (!frame && frameMatches(f)) frame = f;
  }
  function walk(node) {
    if (!node || seenHas(node) || frame) return;
    seen.push(node);
    var sn = node.stateNode;
    if (sn && sn.props && sn.props.frame) considerFrame(sn.props.frame);
    if (node.memoizedProps && node.memoizedProps.frame) considerFrame(node.memoizedProps.frame);
    walk(node.child);
    walk(node.sibling);
  }
  walk(fiber);
  if (!frame) return {ok: false, error: 'curvature frame not found'};
  var before = Boolean(frame.curvature.shouldCurve);
  if (p.reset && typeof frame.curvature.ClearCurveOverride === 'function') {
    frame.curvature.ClearCurveOverride();
  } else if (p.curved == null) {
    frame.curvature.ToggleCurvature();
  } else if (before !== Boolean(p.curved)) {
    frame.curvature.ToggleCurvature();
  }
  var after = Boolean(frame.curvature.shouldCurve);
  return {
    ok: true,
    overlay_key: targetKey,
    before: before,
    after: after,
    curved: after,
    toggled: before !== after
  };
})"""


# Native SteamVR window sizing via frame.size.mainPanelHeightOverride, which feeds
# <frame-node override-pre-resize-main-panel-height> in SteamVR's scenegraph.
# xfTransform.scale on UndockedOverlay is ignored because Frame mounts the panel
# under <vsg-transform ignore_parent_scale: true>. mainPanelHeightOverride is a
# non-configurable MobX computed that reads componentProps.forcedUniformDashboardHeight,
# so the height is set through componentProps (never by redefining the getter). The target
# is stored on size.defaultComponentProps, which React never rewrites, because the React
# Frame wrapper reassigns frame.props from its own props after every render.
_RESIZE_JS = """(function(p) {
  var rootEl = document.getElementById('root');
  if (!rootEl) return {ok: false, error: 'no dashboard root'};
  var fiberKey = null;
  var keys = Object.keys(rootEl);
  for (var i = 0; i < keys.length; i++) {
    var k = keys[i];
    if (k.indexOf('__reactContainer$') === 0 || k.indexOf('__reactFiber$') === 0) {
      fiberKey = k;
      break;
    }
  }
  if (!fiberKey) return {ok: false, error: 'no react fiber on dashboard root'};
  var fiber = rootEl[fiberKey];
  if (fiber && fiber.current) fiber = fiber.current;
  var targetKey = p.targetKey;
  var frame = null;
  var seen = [];
  function seenHas(n) {
    for (var s = 0; s < seen.length; s++) { if (seen[s] === n) return true; }
    return false;
  }
  function frameMatches(f) {
    if (!f || !f.size) return false;
    var associated = f.associatedSummonOverlayKeys || [];
    if (associated.indexOf(targetKey) !== -1) return true;
    if (f.overlayKey === targetKey || f.sOverlayKey === targetKey) return true;
    return false;
  }
  function considerFrame(f) {
    if (!frame && frameMatches(f)) frame = f;
  }
  function walk(node) {
    if (!node || seenHas(node) || frame) return;
    seen.push(node);
    var sn = node.stateNode;
    if (sn && sn.props && sn.props.frame) considerFrame(sn.props.frame);
    if (node.memoizedProps && node.memoizedProps.frame) considerFrame(node.memoizedProps.frame);
    walk(node.child);
    walk(node.sibling);
  }
  walk(fiber);
  if (!frame) return {ok: false, error: 'window frame not found'};
  var sizeObj = frame.size;
  function isPos(v) { return typeof v === 'number' && isFinite(v) && v > 0; }
  function readOverride() {
    var v = sizeObj.mainPanelHeightOverride;
    return isPos(v) ? v : null;
  }
  function hasOwn(o, k) { return !!o && Object.prototype.hasOwnProperty.call(o, k); }
  // frame.size.mainPanelHeightOverride is a non-configurable MobX @computed own getter:
  //   visualDockLocation == Theater ? 2
  //     : componentProps.forcedUniformDashboardHeight ?? undefined
  // and size.componentProps = { ...size.defaultComponentProps, ...frame.props.componentProps.size }.
  // Redefining it throws TypeError: Cannot redefine property on live frames.
  // The React Frame wrapper runs useLayoutEffect(() => C.props = e) after every render, so a
  // value written only into frame.props is wiped on the next render (moves, dashboard updates).
  // size.defaultComponentProps is a plain object React never rewrites, so the target height is
  // stored there (durable) and frame.props is re-assigned (cloned) to make MobX recompute now.
  var props = frame.props && typeof frame.props === 'object' ? frame.props : {};
  var cp = props.componentProps && typeof props.componentProps === 'object' ? props.componentProps : {};
  var cpSize = cp.size && typeof cp.size === 'object' ? cp.size : {};
  var dcp = sizeObj.defaultComponentProps && typeof sizeObj.defaultComponentProps === 'object'
    ? sizeObj.defaultComponentProps
    : {};
  if (!sizeObj._sfOrigSaved) {
    var origForced = null;
    var origInProps = false;
    var origInDefault = false;
    if (hasOwn(cpSize, 'forcedUniformDashboardHeight') && cpSize.forcedUniformDashboardHeight != null) {
      origForced = cpSize.forcedUniformDashboardHeight;
      origInProps = true;
    } else if (hasOwn(dcp, 'forcedUniformDashboardHeight') && dcp.forcedUniformDashboardHeight != null) {
      origForced = dcp.forcedUniformDashboardHeight;
      origInDefault = true;
    }
    sizeObj._sfOrigForcedHeight = origForced;
    sizeObj._sfOrigInProps = origInProps;
    sizeObj._sfOrigInDefault = origInDefault;
    var curBase = readOverride();
    if (!isPos(sizeObj._sfBaseHeight)) {
      sizeObj._sfBaseHeight = isPos(origForced) ? origForced : (curBase !== null ? curBase : 1.5);
    }
    sizeObj._sfOrigSaved = true;
  }
  var baseHeight = sizeObj._sfBaseHeight;
  var beforeRaw = readOverride();
  var beforeHeight = beforeRaw !== null ? beforeRaw : baseHeight;
  var beforeScale = beforeHeight / baseHeight;
  var targetHeight = baseHeight;
  var restore = Boolean(p.reset);
  if (!restore) {
    if (typeof p.widthM === 'number' && p.widthM > 0) {
      var aspect = 16 / 9;
      var content = frame.activePage && frame.activePage.size && frame.activePage.size.latestContentSize;
      if (content && content.unWidth > 0 && content.unHeight > 0) {
        aspect = content.unWidth / content.unHeight;
      }
      var dashScale = 1.0;
      if (typeof DashboardStore !== 'undefined' && DashboardStore && typeof DashboardStore.dashboardScale === 'number' && DashboardStore.dashboardScale > 0) {
        dashScale = DashboardStore.dashboardScale;
      }
      targetHeight = p.widthM / (aspect * dashScale);
      var minH = baseHeight * 0.15;
      var maxH = baseHeight * 3.0;
      if (targetHeight < minH) targetHeight = minH;
      if (targetHeight > maxH) targetHeight = maxH;
    } else if (typeof p.scale === 'number' && p.scale > 0) {
      targetHeight = baseHeight * p.scale;
    }
    if (Math.abs(targetHeight - baseHeight) < 1e-6) restore = true;
  }
  var origForcedHeight = sizeObj._sfOrigForcedHeight;
  var origIsNumber = typeof origForcedHeight === 'number';
  var nextDefault = Object.assign({}, dcp);
  var nextSize = Object.assign({}, cpSize);
  if (restore) {
    if (sizeObj._sfOrigInDefault && origIsNumber) {
      nextDefault.forcedUniformDashboardHeight = origForcedHeight;
    } else {
      delete nextDefault.forcedUniformDashboardHeight;
    }
    if (sizeObj._sfOrigInProps && origIsNumber) {
      nextSize.forcedUniformDashboardHeight = origForcedHeight;
    } else {
      delete nextSize.forcedUniformDashboardHeight;
    }
    targetHeight = isPos(origForcedHeight) ? origForcedHeight : baseHeight;
    try { delete sizeObj._sfScaleOverride; } catch (e) {}
  } else {
    nextDefault.forcedUniformDashboardHeight = targetHeight;
    // frame.props.componentProps.size wins over defaultComponentProps, so keep it in sync
    // when React supplied its own size props.
    if (hasOwn(cpSize, 'forcedUniformDashboardHeight') || sizeObj._sfOrigInProps) {
      nextSize.forcedUniformDashboardHeight = targetHeight;
    }
    sizeObj._sfScaleOverride = targetHeight / baseHeight;
  }
  sizeObj.defaultComponentProps = nextDefault;
  var nextCp = Object.assign({}, cp);
  if (Object.keys(nextSize).length > 0 || hasOwn(cp, 'size')) {
    nextCp.size = nextSize;
  }
  frame.props = Object.assign({}, props, {componentProps: nextCp});
  var afterRaw = readOverride();
  var applied;
  var afterHeight;
  if (restore && !isPos(origForcedHeight)) {
    // Vanilla Gamescope frames report undefined here; that is the restored native size.
    applied = afterRaw === null || Math.abs(afterRaw - targetHeight) < 1e-6;
    afterHeight = afterRaw !== null ? afterRaw : targetHeight;
  } else {
    applied = afterRaw !== null && Math.abs(afterRaw - targetHeight) < 1e-6;
    afterHeight = afterRaw !== null ? afterRaw : targetHeight;
  }
  var payload = {
    ok: applied,
    overlay_key: targetKey,
    frame_id: frame.frameID || null,
    base_height_m: baseHeight,
    before_height_m: beforeHeight,
    after_height_m: afterHeight,
    new_height_m: afterHeight,
    before_scale: beforeScale,
    scale: afterHeight / baseHeight,
    reset: Boolean(p.reset)
  };
  if (!applied) {
    payload.error = 'mainPanelHeightOverride did not reflect the requested height';
  }
  return payload;
})"""


_SWITCH_JS = """(function(p) {
  var rootEl = document.getElementById('root');
  if (!rootEl) return {ok: false, error: 'no dashboard root'};
  var fiberKey = null;
  var keys = Object.keys(rootEl);
  for (var i = 0; i < keys.length; i++) {
    var k = keys[i];
    if (k.indexOf('__reactContainer$') === 0 || k.indexOf('__reactFiber$') === 0) {
      fiberKey = k;
      break;
    }
  }
  if (!fiberKey) return {ok: false, error: 'no react fiber on dashboard root'};
  var fiber = rootEl[fiberKey];
  if (fiber && fiber.current) fiber = fiber.current;
  var dashInst = null;
  var seen = [];
  function seenHas(n) {
    for (var s = 0; s < seen.length; s++) { if (seen[s] === n) return true; }
    return false;
  }
  function walk(node) {
    if (!node || seenHas(node)) return;
    seen.push(node);
    var sn = node.stateNode;
    if (sn && typeof sn.switchToOverlayInternal === 'function') {
      dashInst = sn;
      return;
    }
    walk(node.child);
    walk(node.sibling);
  }
  walk(fiber);
  if (!dashInst) return {ok: false, error: 'dashboard instance not found'};
  dashInst.switchToOverlayInternal(p.overlayKey, false);
  return {ok: true, overlay_key: p.overlayKey};
})"""

# SteamVR dashboard dock (systemui window.Dashboard / DashboardStore).
# dashboard_visibility_action: 2=show, 3=hide, 4=toggle (Steam/guide button).
# relatch_dashboard.condition: 0=When Shown, 1=Always (force recenter even if open).
DASHBOARD_VISIBILITY_SHOW = 2
DASHBOARD_VISIBILITY_HIDE = 3
DASHBOARD_VISIBILITY_TOGGLE = 4
DASHBOARD_RELATCH_WHEN_SHOWN = 0
DASHBOARD_RELATCH_ALWAYS = 1
DASHBOARD_RELATCH_DEADZONE_SMALL = 8
DASHBOARD_REASON = "steam-frame-mcp"
DASHBOARD_ACTIONS = ("open", "close", "toggle", "recenter", "status")

_DASHBOARD_STATUS_JS = """(function() {
  var store = (typeof DashboardStore !== 'undefined') ? DashboardStore : null;
  var dash = (typeof window !== 'undefined' && window.Dashboard)
    ? window.Dashboard
    : (typeof Dashboard !== 'undefined' ? Dashboard : null);
  var compositor = (typeof VRHTML !== 'undefined' && VRHTML.VRCompositor)
    ? VRHTML.VRCompositor
    : null;
  var visible = null;
  var visibilityState = null;
  var diminished = null;
  if (store) {
    if (typeof store.isFullyVisible !== 'undefined') {
      visible = !!store.isFullyVisible;
    }
    if (typeof store.visibilityState !== 'undefined') {
      visibilityState = store.visibilityState;
    }
    if (typeof store.isDashboardDiminished !== 'undefined') {
      diminished = !!store.isDashboardDiminished;
    }
  }
  if (visible === null && compositor && typeof compositor.IsDashboardVisibleInternal === 'function') {
    try { visible = !!compositor.IsDashboardVisibleInternal(); } catch (e) {}
  }
  return {
    ok: true,
    visible: visible,
    visibility_state: visibilityState,
    diminished: diminished,
    has_store: !!store,
    has_dashboard: !!(dash && typeof dash.showOrHideDashboardOrFrameInternal === 'function')
  };
})"""

_DASHBOARD_SHOW_JS = """(function(p) {
  var dash = (typeof window !== 'undefined' && window.Dashboard)
    ? window.Dashboard
    : (typeof Dashboard !== 'undefined' ? Dashboard : null);
  if (!dash || typeof dash.showOrHideDashboardOrFrameInternal !== 'function') {
    return {ok: false, error: 'window.Dashboard.showOrHideDashboardOrFrameInternal is unavailable'};
  }
  var request = {
    dashboard_visibility_action: p.dashboard_visibility_action,
    reason: p.reason || 'steam-frame-mcp'
  };
  if (p.relatch_dashboard) {
    request.relatch_dashboard = {
      condition: p.relatch_dashboard.condition,
      deadzone: p.relatch_dashboard.deadzone
    };
  }
  dash.showOrHideDashboardOrFrameInternal(request);
  return {ok: true, requested: request};
})"""

_DASHBOARD_RELATCH_JS = """(function() {
  var store = (typeof DashboardStore !== 'undefined') ? DashboardStore : null;
  if (!store || typeof store.ForceRelatchDashboard !== 'function') {
    return {ok: false, error: 'DashboardStore.ForceRelatchDashboard is unavailable'};
  }
  store.ForceRelatchDashboard();
  return {ok: true};
})"""


def steamvr_vrsettings_path() -> Path:
    xdg = os.environ.get("XDG_CONFIG_HOME")
    if xdg:
        return Path(xdg) / "openvr" / "config" / "steamvr.vrsettings"
    return Path.home() / ".config" / "openvr" / "config" / "steamvr.vrsettings"


def _debugger_port_from_vrsettings(path: Path | None = None) -> int | None:
    settings_path = path or steamvr_vrsettings_path()
    try:
        raw = json.loads(settings_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError, UnicodeDecodeError):
        return None
    if not isinstance(raw, dict):
        return None
    helper = raw.get("VRWebHelper")
    if not isinstance(helper, dict):
        return None
    port = helper.get("DebuggerPort")
    try:
        value = int(port)
    except (TypeError, ValueError):
        return None
    if 1 <= value <= 65535:
        return value
    return None


def resolve_vrwebhelper_port(port: int | None = None) -> int:
    """Explicit port > STEAM_FRAME_VRWEBHELPER_PORT > vrsettings > 8089."""
    if port is not None:
        return int(port)
    env = os.environ.get(ENV_PORT)
    if env is not None and str(env).strip() != "":
        try:
            return int(env)
        except ValueError:
            pass
    from_settings = _debugger_port_from_vrsettings()
    if from_settings is not None:
        return from_settings
    return DEFAULT_PORT


def debugger_unavailable_hint(port: int) -> str:
    return HINT_DEBUGGER_OFF.format(port=int(port))


def _vec3(value: Mapping[str, Any] | Sequence[Any] | None) -> dict[str, float] | None:
    if value is None:
        return None
    if isinstance(value, Mapping):
        return {
            "x": float(value.get("x", 0.0)),
            "y": float(value.get("y", 0.0)),
            "z": float(value.get("z", 0.0)),
        }
    if isinstance(value, Sequence) and len(value) >= 3:
        return {"x": float(value[0]), "y": float(value[1]), "z": float(value[2])}
    raise TypeError("translation/delta must be a mapping or a 3-sequence")


def _quat(value: Mapping[str, Any] | Sequence[Any] | None) -> dict[str, float] | None:
    if value is None:
        return None
    if isinstance(value, Mapping):
        return {
            "w": float(value.get("w", 1.0)),
            "x": float(value.get("x", 0.0)),
            "y": float(value.get("y", 0.0)),
            "z": float(value.get("z", 0.0)),
        }
    if isinstance(value, Sequence) and len(value) >= 4:
        return {
            "w": float(value[0]),
            "x": float(value[1]),
            "y": float(value[2]),
            "z": float(value[3]),
        }
    raise TypeError("rotation must be a mapping or a 4-sequence {w,x,y,z}")


def _scale(value: Mapping[str, Any] | Sequence[Any] | None) -> dict[str, float] | None:
    if value is None:
        return None
    if isinstance(value, Mapping):
        return {
            "x": float(value.get("x", 1.0)),
            "y": float(value.get("y", 1.0)),
            "z": float(value.get("z", 1.0)),
        }
    if isinstance(value, Sequence) and len(value) >= 3:
        return {"x": float(value[0]), "y": float(value[1]), "z": float(value[2])}
    raise TypeError("scale must be a mapping or a 3-sequence")


def normalize_window_scale(scale: float | None) -> float | None:
    if scale is None:
        return None
    try:
        value = float(scale)
    except (TypeError, ValueError) as exc:
        raise ValueError("scale must be a number") from exc
    if not isfinite(value) or value < MIN_WINDOW_SCALE or value > MAX_WINDOW_SCALE:
        raise ValueError(
            f"scale must be between {MIN_WINDOW_SCALE} and {MAX_WINDOW_SCALE} (got {scale})"
        )
    return value


def normalize_window_width_m(width_m: float | None) -> float | None:
    if width_m is None:
        return None
    try:
        value = float(width_m)
    except (TypeError, ValueError) as exc:
        raise ValueError("width_m must be a number") from exc
    if not isfinite(value) or value < MIN_WINDOW_WIDTH_M or value > MAX_WINDOW_WIDTH_M:
        raise ValueError(
            f"width_m must be between {MIN_WINDOW_WIDTH_M} and {MAX_WINDOW_WIDTH_M} (got {width_m})"
        )
    return value


def normalize_position(position: str | None) -> str | None:
    if position is None or str(position).strip() == "":
        return None
    value = str(position).strip().lower()
    if value not in POSITIONS:
        raise ValueError(f"position must be one of {', '.join(POSITIONS)}")
    return value


def is_docked_desktop_overlay(overlay: Mapping[str, Any] | None) -> bool:
    if not overlay:
        return False
    ttype = str(overlay.get("transform_type") or "")
    if ttype == "DashboardTab":
        return True
    flags = overlay.get("flags")
    try:
        return bool(int(flags) & 0x8000)
    except (TypeError, ValueError):
        return False


def overlay_axis_scale(pose: Mapping[str, Any] | None) -> float:
    """Length of the pose matrix X axis; 1.0 when orthonormal / missing."""
    if not pose:
        return 1.0
    matrix = pose.get("matrix")
    if isinstance(matrix, list) and len(matrix) >= 3:
        try:
            rx = float(matrix[0][0])
            ry = float(matrix[1][0])
            rz = float(matrix[2][0])
        except (TypeError, ValueError, IndexError):
            return 1.0
        length = sqrt(rx * rx + ry * ry + rz * rz)
        return length if length > 1e-4 else 1.0
    return 1.0


def effective_overlay_width_m(overlay: Mapping[str, Any] | None) -> float:
    if not overlay:
        return 1.0
    try:
        width = float(overlay.get("width_m") or 0.0)
    except (TypeError, ValueError):
        width = 0.0
    scale = overlay_axis_scale(overlay.get("pose") if isinstance(overlay.get("pose"), dict) else None)
    effective = width * scale if width > 0.0 else 0.0
    return effective if effective > 1e-4 else 1.0


def _matrix_orientation(pose: Mapping[str, Any]) -> dict[str, float] | None:
    """Orientation from the pose matrix with each rotation column normalized."""
    matrix = as_mat34(pose.get("matrix"))
    if matrix is None:
        return None
    lengths = [
        sqrt(sum(matrix[r][c] * matrix[r][c] for r in range(3))) for c in range(3)
    ]
    if min(lengths) <= 1e-4:
        return None
    unscaled, _scale_x = unscale_mat34(matrix)
    return quat_normalize(mat34_to_quat(unscaled))


def overlay_orientation(pose: Mapping[str, Any] | None) -> dict[str, float] | None:
    """Live OpenVR orientation from the normalized pose matrix.

    ``pose.orientation`` is derived by the daemon from the scaled matrix and can
    carry a skewed yaw, so it is only a fallback when the matrix is missing or
    degenerate.
    """
    if not isinstance(pose, Mapping):
        return None
    from_matrix = _matrix_orientation(pose)
    if from_matrix is not None:
        return from_matrix
    orientation = pose.get("orientation")
    if orientation is not None:
        try:
            parsed = _quat(orientation)
        except (TypeError, ValueError):
            parsed = None
        if parsed is not None:
            return quat_normalize(parsed)
    return None


def overlay_local_axes(pose: Mapping[str, Any] | None) -> tuple[Vec3, Vec3]:
    orientation = overlay_orientation(pose)
    right = quat_rotate(orientation, Vec3(1.0, 0.0, 0.0))
    up = quat_rotate(orientation, Vec3(0.0, 1.0, 0.0))
    return right, up


def overlay_translation(overlay: Mapping[str, Any] | None) -> dict[str, float]:
    pose = overlay.get("pose") if isinstance(overlay, Mapping) else None
    pos = pose.get("position") if isinstance(pose, dict) else None
    if isinstance(pos, dict):
        return {
            "x": float(pos.get("x", 0.0)),
            "y": float(pos.get("y", 1.4)),
            "z": float(pos.get("z", -1.0)),
        }
    return dict(_IDENTITY_TRANSLATION)


def overlay_rotation(overlay: Mapping[str, Any] | None) -> dict[str, float]:
    pose = overlay.get("pose") if isinstance(overlay, Mapping) else None
    resolved = overlay_orientation(pose if isinstance(pose, dict) else None)
    return resolved or dict(_IDENTITY_ROTATION)


def find_overlay(state: Mapping[str, Any] | None, overlay_key: str | None) -> dict[str, Any] | None:
    if not overlay_key or not state:
        return None
    for raw in state.get("overlays") or []:
        if isinstance(raw, dict) and str(raw.get("key") or "") == overlay_key:
            return raw
    return None


def pick_visible_gamescope_overlay(
    state: Mapping[str, Any] | None,
    windows: Sequence[Mapping[str, Any]] | None = None,
    relative_to: str | None = None,
) -> dict[str, Any] | None:
    """Currently visible Gamescope window, preferring the focused docked desktop."""
    if relative_to:
        found = find_overlay(state, relative_to)
        if found is not None:
            return found
        return {"key": relative_to}

    focused_key: str | None = None
    for window in windows or []:
        key = window.get("overlay_key")
        if window.get("focused") and isinstance(key, str) and is_gamescope_window_overlay(key):
            focused_key = key
            break

    gamescope: list[dict[str, Any]] = []
    for raw in (state or {}).get("overlays") or []:
        if not isinstance(raw, dict):
            continue
        key = str(raw.get("key") or "")
        if not is_gamescope_window_overlay(key):
            continue
        if raw.get("visible", True) is False:
            continue
        gamescope.append(raw)

    if focused_key:
        for item in gamescope:
            if str(item.get("key") or "") == focused_key:
                return item
        return {"key": focused_key}

    for item in gamescope:
        if is_docked_desktop_overlay(item):
            return item
    return gamescope[0] if gamescope else None


def compute_relative_translation(
    ref_overlay: Mapping[str, Any],
    position: str,
    gap_m: float = DEFAULT_GAP_M,
    target_overlay: Mapping[str, Any] | None = None,
) -> dict[str, float]:
    """Standing-space translation sitting beside a reference overlay, no overlap.

    Uses the reference overlay's live OpenVR origin and right/up axes. Center
    separation is (dw + nw) / 2 + gap, where dw/nw are the effective widths of
    the reference and target overlays (nw defaults to dw when unknown).
    """
    pos = normalize_position(position)
    if pos is None:
        raise ValueError("position is required")
    origin = overlay_translation(ref_overlay)
    right, up = overlay_local_axes(ref_overlay.get("pose") if isinstance(ref_overlay.get("pose"), dict) else None)
    width = effective_overlay_width_m(ref_overlay)
    target_width = width
    if target_overlay:
        target_width = effective_overlay_width_m(target_overlay)
        ref_scale = overlay_axis_scale(
            ref_overlay.get("pose") if isinstance(ref_overlay.get("pose"), dict) else None
        )
        target_scale = overlay_axis_scale(
            target_overlay.get("pose") if isinstance(target_overlay.get("pose"), dict) else None
        )
        # A newly floated Gamescope overlay can still report an identity (scale
        # 1.0) pose matrix; borrow the scaled reference's dashboard scale.
        if (
            abs(target_scale - 1.0) < 1e-3
            and abs(ref_scale - 1.0) >= 1e-3
            and is_gamescope_window_overlay(str(target_overlay.get("key") or ""))
        ):
            try:
                raw = float(target_overlay.get("width_m") or 0.0)
            except (TypeError, ValueError):
                raw = 0.0
            if raw * ref_scale > 1e-4:
                target_width = raw * ref_scale
    gap = float(gap_m)
    if pos in {"right", "left"}:
        shift = (width + target_width) / 2.0 + gap
        if is_docked_desktop_overlay(ref_overlay):
            shift = max(shift, MIN_DOCKED_HORIZONTAL_SHIFT_M)
        axis = right if pos == "right" else Vec3(-right.x, -right.y, -right.z)
    else:
        height = width * DEFAULT_ASPECT_H_OVER_W
        shift = (height + target_width * DEFAULT_ASPECT_H_OVER_W) / 2.0 + gap
        axis = up if pos == "above" else Vec3(-up.x, -up.y, -up.z)
    delta = axis.scale(shift)
    return {"x": origin["x"] + delta.x, "y": origin["y"] + delta.y, "z": origin["z"] + delta.z}


def ws_accept_key(sec_websocket_key: str) -> str:
    digest = hashlib.sha1((sec_websocket_key + WS_GUID).encode("ascii")).digest()
    return base64.b64encode(digest).decode("ascii")


def encode_ws_frame(payload: bytes, opcode: int = OP_TEXT, *, mask: bool = True) -> bytes:
    """RFC 6455 frame. Clients must mask; servers must not."""
    header = bytearray()
    header.append(0x80 | (opcode & 0x0F))
    length = len(payload)
    mask_bit = 0x80 if mask else 0x00
    if length < 126:
        header.append(mask_bit | length)
    elif length < 65536:
        header.append(mask_bit | 126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(mask_bit | 127)
        header.extend(struct.pack("!Q", length))
    if mask:
        key = os.urandom(4)
        header.extend(key)
        masked = bytes(b ^ key[i % 4] for i, b in enumerate(payload))
        return bytes(header) + masked
    return bytes(header) + payload


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < n:
        piece = sock.recv(n - len(chunks))
        if not piece:
            raise ConnectionError("websocket closed while reading")
        chunks.extend(piece)
    return bytes(chunks)


def _decode_ws_frame(recv_exact: Any) -> tuple[int, bytes]:
    header = recv_exact(2)
    opcode = header[0] & 0x0F
    masked = bool(header[1] & 0x80)
    length = header[1] & 0x7F
    if length == 126:
        length = struct.unpack("!H", recv_exact(2))[0]
    elif length == 127:
        length = struct.unpack("!Q", recv_exact(8))[0]
    mask_key = recv_exact(4) if masked else b""
    payload = recv_exact(length) if length else b""
    if masked:
        payload = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    return opcode, payload


def decode_ws_frame(sock: socket.socket) -> tuple[int, bytes]:
    return _decode_ws_frame(lambda n: _recv_exact(sock, n))


def _loopback_ws_addr(ws_url: str) -> tuple[str, int, str]:
    parsed = urlparse(ws_url)
    host = parsed.hostname or LOOPBACK
    if host not in {LOOPBACK, "localhost", "::1"}:
        raise ValueError("DevTools is loopback-only")
    port = parsed.port or DEFAULT_PORT
    path = parsed.path or "/"
    if parsed.query:
        path = path + "?" + parsed.query
    return LOOPBACK, int(port), path


def fetch_devtools_targets(
    port: int,
    timeout_s: float = 1.5,
    paths: Sequence[str] = (JSON_LIST_PATH,),
) -> list[Any]:
    """GET Chromium /json or /json/list from a loopback DevTools port."""
    last: list[Any] = []
    for path in paths:
        suffix = path if str(path).startswith("/") else f"/{path}"
        url = f"http://{LOOPBACK}:{int(port)}{suffix}"
        req = urllib.request.Request(url, method="GET")
        try:
            with urllib.request.urlopen(req, timeout=timeout_s) as resp:
                raw = resp.read().decode("utf-8", "replace")
        except (OSError, urllib.error.URLError, TimeoutError, ValueError):
            continue
        try:
            pages = json.loads(raw)
        except json.JSONDecodeError:
            continue
        if isinstance(pages, dict):
            pages = [pages]
        if not isinstance(pages, list):
            continue
        last = pages
        if pages:
            return pages
    return last


def get_systemui_ws_url(port: int | None = None, timeout_s: float = 1.5) -> str | None:
    resolved = resolve_vrwebhelper_port(port)
    pages = fetch_devtools_targets(resolved, timeout_s=timeout_s, paths=(JSON_LIST_PATH,))
    if not pages:
        return None

    def ws_of(page: Any) -> str | None:
        if not isinstance(page, dict):
            return None
        ws = page.get("webSocketDebuggerUrl")
        return str(ws) if ws else None

    for page in pages:
        if isinstance(page, dict) and "systemui.html" in str(page.get("url") or ""):
            found = ws_of(page)
            if found:
                return found
    for page in pages:
        if not isinstance(page, dict):
            continue
        blob = str(page.get("url") or "") + " " + str(page.get("title") or "")
        if "vrwebui_dashboard" in blob:
            found = ws_of(page)
            if found:
                return found
    return None


class CDPClient:
    """Minimal Chromium DevTools Protocol client over a loopback WebSocket."""

    def __init__(self, ws_url: str, timeout_s: float = 3.0) -> None:
        self.ws_url = ws_url
        self.timeout_s = timeout_s
        self._sock: socket.socket | None = None
        self._buf = bytearray()
        self._next_id = 1
        self._connect()

    def _connect(self) -> None:
        host, port, path = _loopback_ws_addr(self.ws_url)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        sock = socket.create_connection((host, port), timeout=self.timeout_s)
        sock.settimeout(self.timeout_s)
        request = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "\r\n"
        )
        sock.sendall(request.encode("ascii"))
        buf = bytearray()
        while b"\r\n\r\n" not in buf:
            chunk = sock.recv(4096)
            if not chunk:
                sock.close()
                raise ConnectionError("websocket handshake closed")
            buf.extend(chunk)
        header, rest = bytes(buf).split(b"\r\n\r\n", 1)
        status_line = header.split(b"\r\n", 1)[0].decode("ascii", "replace")
        if "101" not in status_line:
            sock.close()
            raise ConnectionError(f"websocket handshake failed: {status_line}")
        expected = ws_accept_key(key)
        accept = ""
        for line in header.decode("iso-8859-1").split("\r\n")[1:]:
            if line.lower().startswith("sec-websocket-accept:"):
                accept = line.split(":", 1)[1].strip()
                break
        if accept != expected:
            sock.close()
            raise ConnectionError("websocket accept mismatch")
        self._sock = sock
        self._buf = bytearray(rest)

    def _send(self, opcode: int, payload: bytes) -> None:
        if self._sock is None:
            raise ConnectionError("websocket is closed")
        self._sock.sendall(encode_ws_frame(payload, opcode, mask=True))

    def _recv_exact(self, n: int) -> bytes:
        if self._sock is None:
            raise ConnectionError("websocket is closed")
        while len(self._buf) < n:
            piece = self._sock.recv(max(4096, n - len(self._buf)))
            if not piece:
                raise ConnectionError("websocket closed while reading")
            self._buf.extend(piece)
        data = bytes(self._buf[:n])
        del self._buf[:n]
        return data

    def _recv(self) -> tuple[int, bytes]:
        return _decode_ws_frame(self._recv_exact)

    def eval_js(
        self,
        expression: str,
        timeout_s: float | None = None,
        *,
        await_promise: bool = False,
    ) -> Any:
        if self._sock is None:
            raise ConnectionError("websocket is closed")
        if timeout_s is not None:
            self._sock.settimeout(timeout_s)
        msg_id = self._next_id
        self._next_id += 1
        params: dict[str, Any] = {"expression": expression, "returnByValue": True}
        if await_promise:
            params["awaitPromise"] = True
        payload = json.dumps(
            {
                "id": msg_id,
                "method": "Runtime.evaluate",
                "params": params,
            }
        )
        self._send(OP_TEXT, payload.encode("utf-8"))
        deadline = time.monotonic() + (timeout_s if timeout_s is not None else self.timeout_s)
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("cdp evaluate timed out")
            self._sock.settimeout(remaining)
            opcode, data = self._recv()
            if opcode == OP_PING:
                self._send(OP_PONG, data)
                continue
            if opcode == OP_PONG:
                continue
            if opcode == OP_CLOSE:
                raise ConnectionError("cdp websocket closed")
            if opcode in {OP_CONT, OP_BINARY}:
                continue
            if opcode != OP_TEXT:
                continue
            try:
                message = json.loads(data.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                continue
            if not isinstance(message, dict) or message.get("id") != msg_id:
                continue
            return _cdp_eval_value(message)

    def close(self) -> None:
        sock = self._sock
        self._sock = None
        if sock is None:
            return
        try:
            sock.sendall(encode_ws_frame(b"", OP_CLOSE, mask=True))
        except OSError:
            pass
        try:
            sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        sock.close()

    def __enter__(self) -> CDPClient:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()


def _cdp_eval_value(message: Mapping[str, Any]) -> Any:
    if message.get("error"):
        err = message["error"]
        if isinstance(err, dict):
            return {"ok": False, "error": str(err.get("message") or err)}
        return {"ok": False, "error": str(err)}
    result = message.get("result")
    if not isinstance(result, dict):
        return None
    if result.get("exceptionDetails"):
        details = result["exceptionDetails"]
        text = ""
        if isinstance(details, dict):
            text = str(details.get("text") or details.get("exception") or details)
        return {"ok": False, "error": text or "Runtime.evaluate exception"}
    inner = result.get("result")
    if isinstance(inner, dict):
        if "value" in inner:
            return inner.get("value")
        if inner.get("type") == "undefined":
            return None
    return inner


def _unavailable_result(port: int, exc: BaseException) -> dict[str, Any]:
    why = str(exc) or exc.__class__.__name__
    return {
        "ok": False,
        "error": why,
        "hint": debugger_unavailable_hint(port),
        "port": port,
    }


def _is_unavailable_error(exc: BaseException) -> bool:
    if isinstance(exc, (ConnectionRefusedError, TimeoutError, socket.timeout)):
        return True
    if isinstance(exc, ConnectionError):
        return True
    if isinstance(exc, OSError):
        return True
    return False


class PersistentCDPSession:
    """Reuse one loopback CDP WebSocket across many Runtime.evaluate calls."""

    def __init__(self, port: int | None = None, timeout_s: float = 3.0) -> None:
        self.port = port
        self.timeout_s = timeout_s
        self._lock = threading.Lock()
        self._client: CDPClient | None = None
        self._ws_url: str | None = None
        self.connects = 0

    def eval(self, expression: str, timeout_s: float | None = None) -> dict[str, Any]:
        wait = timeout_s if timeout_s is not None else self.timeout_s
        resolved = resolve_vrwebhelper_port(self.port)
        with self._lock:
            try:
                value = self._eval_locked(expression, wait)
            except Exception:
                self._drop_locked()
                try:
                    value = self._eval_locked(expression, wait)
                except Exception as exc:
                    if _is_unavailable_error(exc):
                        return _unavailable_result(resolved, exc)
                    return {"ok": False, "error": str(exc), "port": resolved}
            if isinstance(value, dict):
                value.setdefault("ok", "error" not in value)
                return value
            return {"ok": False, "error": "unexpected cdp result", "result": value, "port": resolved}

    def _eval_locked(self, expression: str, timeout_s: float) -> Any:
        client = self._ensure_locked(timeout_s)
        return client.eval_js(expression, timeout_s=timeout_s)

    def _ensure_locked(self, timeout_s: float) -> CDPClient:
        ws_url = get_systemui_ws_url(port=self.port, timeout_s=min(1.5, timeout_s))
        if not ws_url:
            resolved = resolve_vrwebhelper_port(self.port)
            raise ConnectionRefusedError(f"no systemui.html page on {LOOPBACK}:{resolved}")
        if self._client is None or self._ws_url != ws_url:
            self._drop_locked()
            self._client = CDPClient(ws_url, timeout_s=timeout_s)
            self._ws_url = ws_url
            self.connects += 1
        return self._client

    def _drop_locked(self) -> None:
        if self._client is not None:
            try:
                self._client.close()
            except OSError:
                pass
        self._client = None
        self._ws_url = None

    def close(self) -> None:
        with self._lock:
            self._drop_locked()

    def move_floating_window(
        self,
        overlay_key: str,
        *,
        translation: Mapping[str, Any] | Sequence[Any] | None = None,
        rotation: Mapping[str, Any] | Sequence[Any] | None = None,
        restore_overlay_key: str | None = None,
    ) -> dict[str, Any]:
        if not overlay_key:
            return {"ok": False, "error": "overlay_key is required"}
        expression = _build_move_expression(
            overlay_key,
            translation=translation,
            rotation=rotation,
            restore_overlay_key=restore_overlay_key,
        )
        result = self.eval(expression)
        if result.get("ok"):
            result.setdefault("restored_overlay_key", restore_overlay_key)
        return result

    def inspect_floating_window(self, overlay_key: str) -> dict[str, Any]:
        if not overlay_key:
            return {"ok": False, "error": "overlay_key is required"}
        expression = _INSPECT_JS + "(" + json.dumps({"targetKey": overlay_key}, separators=(",", ":")) + ")"
        return self.eval(expression)

    def set_floating_parent(
        self,
        overlay_key: str,
        parent_device: str,
        *,
        translation: Mapping[str, Any] | Sequence[Any] | None = None,
        rotation: Mapping[str, Any] | Sequence[Any] | None = None,
        scale: Mapping[str, Any] | Sequence[Any] | None = None,
    ) -> dict[str, Any]:
        if not overlay_key:
            return {"ok": False, "error": "overlay_key is required"}
        expression = _build_parent_expression(
            overlay_key,
            parent_device,
            translation=translation,
            rotation=rotation,
            scale=scale,
        )
        return self.eval(expression)


def _eval_on_systemui(expression: str, port: int | None = None, timeout_s: float = 3.0) -> dict[str, Any]:
    resolved = resolve_vrwebhelper_port(port)
    try:
        ws_url = get_systemui_ws_url(port=resolved, timeout_s=min(1.5, timeout_s))
    except Exception as exc:
        if _is_unavailable_error(exc):
            return _unavailable_result(resolved, exc)
        raise
    if not ws_url:
        return _unavailable_result(
            resolved,
            ConnectionRefusedError(f"no systemui.html page on {LOOPBACK}:{resolved}"),
        )
    try:
        with CDPClient(ws_url, timeout_s=timeout_s) as client:
            value = client.eval_js(expression, timeout_s=timeout_s)
    except Exception as exc:
        if _is_unavailable_error(exc):
            return _unavailable_result(resolved, exc)
        return {"ok": False, "error": str(exc), "port": resolved}
    if isinstance(value, dict):
        value.setdefault("ok", "error" not in value)
        return value
    return {"ok": False, "error": "unexpected cdp result", "result": value, "port": resolved}


def _build_move_expression(
    overlay_key: str,
    *,
    translation: Mapping[str, Any] | Sequence[Any] | None = None,
    delta: Mapping[str, Any] | Sequence[Any] | None = None,
    rotation: Mapping[str, Any] | Sequence[Any] | None = None,
    restore_overlay_key: str | None = None,
) -> str:
    payload = {
        "targetKey": overlay_key,
        "refKey": restore_overlay_key or None,
        "translation": _vec3(translation),
        "delta": _vec3(delta),
        "rotation": quat_normalize(_quat(rotation)) if rotation is not None else None,
    }
    return _MOVE_JS + "(" + json.dumps(payload, separators=(",", ":")) + ")"


def _build_resize_expression(
    overlay_key: str,
    *,
    scale: float | None = None,
    width_m: float | None = None,
    reset: bool = False,
) -> str:
    payload = {
        "targetKey": overlay_key,
        "scale": None if scale is None else float(scale),
        "widthM": None if width_m is None else float(width_m),
        "reset": bool(reset),
    }
    return _RESIZE_JS + "(" + json.dumps(payload, separators=(",", ":")) + ")"


def _build_curvature_expression(
    overlay_key: str,
    *,
    curved: bool | None = None,
    reset: bool = False,
) -> str:
    payload = {
        "targetKey": overlay_key,
        "curved": None if curved is None else bool(curved),
        "reset": bool(reset),
    }
    return _CURVATURE_JS + "(" + json.dumps(payload, separators=(",", ":")) + ")"


def _build_parent_expression(
    overlay_key: str,
    parent_device: str,
    *,
    translation: Mapping[str, Any] | Sequence[Any] | None = None,
    delta: Mapping[str, Any] | Sequence[Any] | None = None,
    rotation: Mapping[str, Any] | Sequence[Any] | None = None,
    scale: Mapping[str, Any] | Sequence[Any] | None = None,
) -> str:
    payload = {
        "targetKey": overlay_key,
        "parentDevice": "" if parent_device is None else str(parent_device),
        "translation": _vec3(translation),
        "delta": _vec3(delta),
        "rotation": _quat(rotation),
        "scale": _scale(scale),
    }
    return _PARENT_JS + "(" + json.dumps(payload, separators=(",", ":")) + ")"


def move_js_nudge_order(expression: str) -> dict[str, int]:
    """Indexes of the MobX-nudge-critical *calls* in evaluated JS. For tests."""
    return {
        "set_just_floated": expression.find("SetJustFloatedFromDashboard(false)"),
        "switch_overlay": expression.find("switchToOverlayInternal(p.refKey"),
        "set_state": expression.find("targetComp.setState"),
    }


def parent_js_scale_guard(expression: str) -> dict[str, int]:
    """Indexes of scale / stuck-drag guards in the parent-attach JS. For tests."""
    return {
        "scale_in_xf": expression.find("scale: p.scale || oldXf.scale"),
        "set_being_dragged": expression.find("SetBeingDragged(false)"),
        "set_just_floated": expression.find("SetJustFloatedFromDashboard(false)"),
        "set_state": expression.find("targetComp.setState({ sParentDevice"),
    }


def resize_js_guards(expression: str) -> dict[str, int]:
    """Indexes of the frame.size.mainPanelHeightOverride resize guards in JS. For tests."""
    return {
        "memoized_props": expression.find("node.memoizedProps"),
        "state_node_props": expression.find("sn.props && sn.props.frame"),
        "define_property": expression.find("Object.defineProperty"),
        "delete_override": expression.find("delete sizeObj.mainPanelHeightOverride"),
        "forced_height": expression.find("forcedUniformDashboardHeight"),
        "default_component_props": expression.find("sizeObj.defaultComponentProps = nextDefault"),
        "props_rerender": expression.find("frame.props = Object.assign({}, props, {componentProps: nextCp})"),
        "associated_keys": expression.find("associatedSummonOverlayKeys"),
        "overlay_key_fallback": expression.find("f.overlayKey === targetKey"),
        "xf_transform_gate": expression.find("'xfTransform' in sn.state"),
    }


def curvature_js_guards(expression: str) -> dict[str, int]:
    """Indexes of the docked+floating curvature fiber-walk in evaluated JS. For tests."""
    return {
        "memoized_props": expression.find("node.memoizedProps"),
        "state_node_props": expression.find("sn.props && sn.props.frame"),
        "toggle": expression.find("frame.curvature.ToggleCurvature()"),
        "clear": expression.find("frame.curvature.ClearCurveOverride()"),
        "associated_keys": expression.find("associatedSummonOverlayKeys"),
        "overlay_key_fallback": expression.find("f.overlayKey === targetKey"),
        "xf_transform_gate": expression.find("'xfTransform' in sn.state"),
    }


def move_floating_window(
    overlay_key: str,
    *,
    translation: Mapping[str, Any] | Sequence[Any] | None = None,
    delta: Mapping[str, Any] | Sequence[Any] | None = None,
    rotation: Mapping[str, Any] | Sequence[Any] | None = None,
    restore_overlay_key: str | None = None,
    port: int | None = None,
) -> dict[str, Any]:
    """Set a floating Gamescope window xfTransform via systemui CDP.

    Returns {ok, old_xf, new_xf, restored_overlay_key} or {ok: False, error, hint}.
    """
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    expression = _build_move_expression(
        overlay_key,
        translation=translation,
        delta=delta,
        rotation=rotation,
        restore_overlay_key=restore_overlay_key,
    )
    result = _eval_on_systemui(expression, port=port)
    if result.get("ok"):
        result.setdefault("restored_overlay_key", restore_overlay_key)
    return result


def inspect_floating_window(overlay_key: str, *, port: int | None = None) -> dict[str, Any]:
    """Read the live xfTransform and dock enum for a floating Gamescope window."""
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    expression = _INSPECT_JS + "(" + json.dumps({"targetKey": overlay_key}, separators=(",", ":")) + ")"
    return _eval_on_systemui(expression, port=port)


def set_floating_parent(
    overlay_key: str,
    parent_device: str,
    translation: Mapping[str, Any] | Sequence[Any] | None = None,
    rotation: Mapping[str, Any] | Sequence[Any] | None = None,
    scale: Mapping[str, Any] | Sequence[Any] | None = None,
    *,
    delta: Mapping[str, Any] | Sequence[Any] | None = None,
    port: int | None = None,
    retry_s: float = 0.0,
    poll_s: float = PLACEMENT_POLL_S,
) -> dict[str, Any]:
    """Set sParentDevice and xfTransform in a single dashboard CDP setState.

    parent_device="/user/head" welds the window to the HMD; "" un-welds to world.
    xfTransform always includes scale (preserved if present, else {x:1,y:1,z:1}).
    Omitting scale makes SteamVR MultiplyTransforms() reject the pose.
    """
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    expression = _build_parent_expression(
        overlay_key,
        parent_device,
        translation=translation,
        delta=delta,
        rotation=rotation,
        scale=scale,
    )
    last: dict[str, Any] = {"ok": False, "error": "parent attach not attempted"}
    deadline = time.monotonic() + max(0.0, retry_s)
    while True:
        last = _eval_on_systemui(expression, port=port)
        if last.get("ok"):
            return last
        if last.get("hint"):
            return last
        error = str(last.get("error") or "")
        if "floating component not found" not in error and "no react fiber" not in error:
            return last
        if time.monotonic() >= deadline:
            return last
        time.sleep(poll_s)


def switch_dashboard_overlay(overlay_key: str, *, port: int | None = None) -> dict[str, Any]:
    """Show a docked overlay on the dashboard tab bar via switchToOverlayInternal."""
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    expression = _SWITCH_JS + "(" + json.dumps({"overlayKey": overlay_key}, separators=(",", ":")) + ")"
    return _eval_on_systemui(expression, port=port)


def resize_floating_window(
    overlay_key: str,
    *,
    scale: float | None = None,
    width_m: float | None = None,
    reset: bool = False,
    port: int | None = None,
) -> dict[str, Any]:
    """Resize a SteamVR Gamescope window via frame.size.mainPanelHeightOverride.

    scale is a multiplier relative to the window's vanilla default size (1.0 = default,
    0.5 = half size, 0.25 = quarter size; range 0.15..3.0). Alternatively pass width_m
    (target world width in meters, 0.25..6.0) or reset=True to restore vanilla size.
    """
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    if not reset:
        if scale is not None and width_m is not None:
            return {"ok": False, "error": "pass either scale or width_m, not both"}
        if scale is None and width_m is None:
            return {"ok": False, "error": "scale, width_m, or reset=True is required"}
    try:
        norm_scale = None if reset else normalize_window_scale(scale)
        norm_width = None if reset else normalize_window_width_m(width_m)
    except ValueError as exc:
        return {"ok": False, "error": str(exc)}
    expression = _build_resize_expression(
        overlay_key, scale=norm_scale, width_m=norm_width, reset=reset
    )
    result = _eval_on_systemui(expression, port=port)
    if result.get("ok"):
        result.setdefault("overlay_key", overlay_key)
    return result


def resize_window_with_retry(
    overlay_key: str,
    *,
    scale: float | None = None,
    width_m: float | None = None,
    reset: bool = False,
    port: int | None = None,
    retry_s: float = PLACEMENT_RETRY_S,
    poll_s: float = PLACEMENT_POLL_S,
) -> dict[str, Any]:
    """Retry resize_floating_window until the React Frame component mounts."""
    last: dict[str, Any] = {"ok": False, "error": "resize not attempted"}
    deadline = time.monotonic() + max(0.0, retry_s)
    while True:
        last = resize_floating_window(
            overlay_key,
            scale=scale,
            width_m=width_m,
            reset=reset,
            port=port,
        )
        if last.get("ok") or last.get("hint"):
            return last
        error = str(last.get("error") or "")
        if "window frame not found" not in error and "no react fiber" not in error:
            return last
        if time.monotonic() >= deadline:
            return last
        time.sleep(poll_s)


def toggle_window_curvature(
    overlay_key: str,
    *,
    curved: bool | None = None,
    reset: bool = False,
    port: int | None = None,
) -> dict[str, Any]:
    """Invoke SteamVR's native frame.curvature.ToggleCurvature on a docked or floating window.

    curved=None toggles. True/False is idempotent (toggles only when shouldCurve differs).
    reset=True calls ClearCurveOverride to restore the dock-location default.
    Works for dashboard-tab windows that have no xfTransform state.
    """
    if not overlay_key:
        return {"ok": False, "error": "overlay_key is required"}
    expression = _build_curvature_expression(overlay_key, curved=curved, reset=reset)
    result = _eval_on_systemui(expression, port=port)
    if result.get("ok"):
        result.setdefault("overlay_key", overlay_key)
    return result


def _relatch_payload(condition: int) -> dict[str, int]:
    return {"condition": int(condition), "deadzone": DASHBOARD_RELATCH_DEADZONE_SMALL}


def get_dashboard_visibility(*, port: int | None = None) -> dict[str, Any]:
    """Read SteamVR dashboard dock visibility from DashboardStore / VRCompositor."""
    return _eval_on_systemui(_DASHBOARD_STATUS_JS + "()", port=port)


def show_or_hide_dashboard(
    visibility_action: int,
    *,
    relatch_condition: int | None = None,
    reason: str = DASHBOARD_REASON,
    port: int | None = None,
) -> dict[str, Any]:
    """Invoke window.Dashboard.showOrHideDashboardOrFrameInternal (show/hide/toggle)."""
    payload: dict[str, Any] = {
        "dashboard_visibility_action": int(visibility_action),
        "reason": reason,
    }
    if relatch_condition is not None:
        payload["relatch_dashboard"] = _relatch_payload(relatch_condition)
    expression = _DASHBOARD_SHOW_JS + "(" + json.dumps(payload, separators=(",", ":")) + ")"
    result = _eval_on_systemui(expression, port=port)
    result.setdefault("requested", payload)
    return result


def force_relatch_dashboard(*, port: int | None = None) -> dict[str, Any]:
    """Call DashboardStore.ForceRelatchDashboard() to snap the open dock in front of the wearer."""
    return _eval_on_systemui(_DASHBOARD_RELATCH_JS + "()", port=port)


def _visibility_fields(sample: Mapping[str, Any] | None) -> dict[str, Any]:
    if not isinstance(sample, Mapping):
        return {"visible": None, "visibility_state": None, "diminished": None}
    return {
        "visible": sample.get("visible"),
        "visibility_state": sample.get("visibility_state"),
        "diminished": sample.get("diminished"),
    }


def _cdp_unavailable(result: Mapping[str, Any]) -> bool:
    return bool(result.get("hint")) and not result.get("ok")


def control_dashboard(
    action: str = "open",
    *,
    recenter: bool = True,
    port: int | None = None,
) -> dict[str, Any]:
    """Open, close, toggle, recenter, or read the SteamVR dashboard dock.

    open    — show (action 2); recenter=True uses relatch condition Always so the
              dock appears in front of the wearer even if it is already open.
    close   — hide (action 3).
    toggle  — Steam/guide-button equivalent (action 4).
    recenter — ForceRelatchDashboard when already visible, otherwise show with
               Always-relatch (or When Shown if recenter=False).
    status  — read-only visibility check.
    """
    action_n = str(action or "open").strip().lower()
    notes: list[str] = []
    if action_n not in DASHBOARD_ACTIONS:
        allowed = ", ".join(DASHBOARD_ACTIONS)
        return {
            "ok": False,
            "action": action_n,
            "visible_before": None,
            "visible_after": None,
            "visibility_state": None,
            "diminished": None,
            "error": f"action must be one of {allowed}",
        }

    before = get_dashboard_visibility(port=port)
    vis_before = _visibility_fields(before)
    visible_before = vis_before["visible"]

    def _finish(
        *,
        ok: bool,
        after: Mapping[str, Any] | None = None,
        error: str | None = None,
        hint: str | None = None,
        extra: Mapping[str, Any] | None = None,
    ) -> dict[str, Any]:
        vis_after = _visibility_fields(after if after is not None else before)
        out: dict[str, Any] = {
            "ok": ok,
            "action": action_n,
            "visible_before": visible_before,
            "visible_after": vis_after["visible"],
            "visibility_state": vis_after["visibility_state"],
            "diminished": vis_after["diminished"],
        }
        if notes:
            out["notes"] = list(notes)
        if error:
            out["error"] = error
        if hint:
            out["hint"] = hint
            if after is None and "port" in before:
                out["port"] = before["port"]
            elif after is not None and "port" in after:
                out["port"] = after["port"]
        if extra:
            out.update(dict(extra))
        return out

    if _cdp_unavailable(before):
        return _finish(
            ok=False,
            after=before,
            error=str(before.get("error") or "vrwebhelper DevTools unavailable"),
            hint=str(before.get("hint") or ""),
        )

    if before.get("has_store") is False and before.get("has_dashboard") is False:
        notes.append("DashboardStore and window.Dashboard are unavailable")
    elif before.get("has_store") is False:
        notes.append("DashboardStore is unavailable")
    elif before.get("has_dashboard") is False:
        notes.append("window.Dashboard is unavailable")

    if action_n == "status":
        if visible_before is None and not before.get("ok"):
            return _finish(
                ok=False,
                after=before,
                error=str(before.get("error") or "dashboard visibility unavailable"),
            )
        return _finish(ok=True, after=before)

    invoked: dict[str, Any]
    relatch_condition: int | None = None
    used_force_relatch = False

    if action_n == "open":
        relatch_condition = DASHBOARD_RELATCH_ALWAYS if recenter else DASHBOARD_RELATCH_WHEN_SHOWN
        invoked = show_or_hide_dashboard(
            DASHBOARD_VISIBILITY_SHOW, relatch_condition=relatch_condition, port=port
        )
    elif action_n == "close":
        invoked = show_or_hide_dashboard(DASHBOARD_VISIBILITY_HIDE, port=port)
    elif action_n == "toggle":
        invoked = show_or_hide_dashboard(DASHBOARD_VISIBILITY_TOGGLE, port=port)
    else:
        # recenter: dedicated bring-dock-here. If already open, ForceRelatchDashboard
        # snaps it in front of the wearer without a hide/show flicker.
        if visible_before is True:
            invoked = force_relatch_dashboard(port=port)
            used_force_relatch = True
            if not invoked.get("ok"):
                notes.append(str(invoked.get("error") or "ForceRelatchDashboard failed"))
                relatch_condition = (
                    DASHBOARD_RELATCH_ALWAYS if recenter else DASHBOARD_RELATCH_WHEN_SHOWN
                )
                invoked = show_or_hide_dashboard(
                    DASHBOARD_VISIBILITY_SHOW, relatch_condition=relatch_condition, port=port
                )
                used_force_relatch = False
        else:
            relatch_condition = (
                DASHBOARD_RELATCH_ALWAYS if recenter else DASHBOARD_RELATCH_WHEN_SHOWN
            )
            invoked = show_or_hide_dashboard(
                DASHBOARD_VISIBILITY_SHOW, relatch_condition=relatch_condition, port=port
            )

    if _cdp_unavailable(invoked):
        return _finish(
            ok=False,
            after=invoked,
            error=str(invoked.get("error") or "vrwebhelper DevTools unavailable"),
            hint=str(invoked.get("hint") or ""),
        )

    after = get_dashboard_visibility(port=port)
    if _cdp_unavailable(after):
        notes.append(str(after.get("error") or "visibility re-read failed"))
        after = invoked

    extra = {
        "relatch": bool(used_force_relatch or relatch_condition == DASHBOARD_RELATCH_ALWAYS),
    }
    requested = invoked.get("requested")
    if isinstance(requested, dict):
        extra["requested"] = requested
    if used_force_relatch:
        extra["force_relatch"] = True

    if not invoked.get("ok"):
        return _finish(
            ok=False,
            after=after,
            error=str(invoked.get("error") or "dashboard control failed"),
            extra=extra,
        )
    return _finish(ok=True, after=after, extra=extra)


def live_overlay_position(
    state: Mapping[str, Any] | None, overlay_key: str | None
) -> dict[str, float] | None:
    """Live OpenVR overlay center (pose.position) from frame-vr-daemon state."""
    overlay = find_overlay(state, overlay_key)
    pose = overlay.get("pose") if isinstance(overlay, Mapping) else None
    pos = pose.get("position") if isinstance(pose, Mapping) else None
    if not isinstance(pos, Mapping):
        return None
    try:
        return {"x": float(pos["x"]), "y": float(pos["y"]), "z": float(pos["z"])}
    except (KeyError, TypeError, ValueError):
        return None


def verify_live_placement(
    state: Mapping[str, Any] | None,
    overlay_key: str,
    reference_key: str | None = None,
) -> dict[str, Any]:
    """Live OpenVR readback; stored xfTransform can drift from the settled pose."""
    live = live_overlay_position(state, overlay_key)
    out: dict[str, Any] = {}
    if live is None:
        return out
    out["live_position"] = live
    if reference_key and reference_key != overlay_key:
        ref = live_overlay_position(state, reference_key)
        if ref is not None:
            out["separation_from_reference_m"] = sqrt(
                (live["x"] - ref["x"]) ** 2
                + (live["y"] - ref["y"]) ** 2
                + (live["z"] - ref["z"]) ** 2
            )
    return out


def place_floated_window(
    overlay_key: str,
    *,
    translation: Mapping[str, Any] | Sequence[Any] | None = None,
    delta: Mapping[str, Any] | Sequence[Any] | None = None,
    rotation: Mapping[str, Any] | Sequence[Any] | None = None,
    restore_overlay_key: str | None = None,
    port: int | None = None,
    retry_s: float = PLACEMENT_RETRY_S,
    poll_s: float = PLACEMENT_POLL_S,
) -> dict[str, Any]:
    """Retry move_floating_window until the React float component mounts."""
    last: dict[str, Any] = {"ok": False, "error": "placement not attempted"}
    deadline = time.monotonic() + max(0.0, retry_s)
    while True:
        last = move_floating_window(
            overlay_key,
            translation=translation,
            delta=delta,
            rotation=rotation,
            restore_overlay_key=restore_overlay_key,
            port=port,
        )
        if last.get("ok"):
            return last
        if last.get("hint"):
            return last
        error = str(last.get("error") or "")
        if "floating component not found" not in error and "no react fiber" not in error:
            return last
        if time.monotonic() >= deadline:
            return last
        time.sleep(poll_s)


def resolve_placement_pose(
    *,
    state: Mapping[str, Any] | None,
    position: str | None = None,
    relative_to: str | None = None,
    gap_m: float = DEFAULT_GAP_M,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    dx: float | None = None,
    dy: float | None = None,
    dz: float | None = None,
    windows: Sequence[Mapping[str, Any]] | None = None,
    default_ref: Mapping[str, Any] | None = None,
    target_overlay_key: str | None = None,
) -> dict[str, Any]:
    """Resolve MCP placement args into CDP translation/delta/rotation + restore key."""
    explicit = x is not None and y is not None and z is not None
    pos = normalize_position(position)
    ref = None
    if relative_to:
        ref = find_overlay(state, relative_to) or {"key": relative_to}
    elif default_ref is not None:
        ref = dict(default_ref)
    elif pos or not explicit:
        ref = pick_visible_gamescope_overlay(state, windows)
    restore_key = None
    if isinstance(ref, dict):
        key = ref.get("key")
        restore_key = str(key) if key else None

    out: dict[str, Any] = {
        "relative_to": restore_key,
        "translation": None,
        "delta": None,
        "rotation": None,
    }
    if explicit:
        out["translation"] = {"x": float(x), "y": float(y), "z": float(z)}
        if ref is not None:
            out["rotation"] = overlay_rotation(ref)
        return out
    if pos:
        if ref is None:
            raise ValueError("relative_to overlay not found for position placement")
        target = find_overlay(state, target_overlay_key)
        out["translation"] = compute_relative_translation(
            ref, pos, gap_m=gap_m, target_overlay=target
        )
        out["rotation"] = overlay_rotation(ref)
        out["position"] = pos
        return out
    if dx is not None or dy is not None or dz is not None:
        out["delta"] = {
            "x": float(dx or 0.0),
            "y": float(dy or 0.0),
            "z": float(dz or 0.0),
        }
        return out
    if ref is not None:
        out["rotation"] = overlay_rotation(ref)
    return out
