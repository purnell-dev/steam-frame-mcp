#include "scenegraph.hpp"
#include "sf_physics.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace sf {
namespace {

Json jnum(float v) { return Json(static_cast<double>(v)); }

Json vec3_array(Vec3 v) {
  Json a = Json::array();
  a.push(jnum(v.x));
  a.push(jnum(v.y));
  a.push(jnum(v.z));
  return a;
}

Json quat_array(Quat q) {
  Json a = Json::array();
  a.push(jnum(q.w));
  a.push(jnum(q.x));
  a.push(jnum(q.y));
  a.push(jnum(q.z));
  return a;
}

std::string normalize_hex_color(std::string s) {
  if (s.empty()) return {};
  if (s[0] != '#') s = "#" + s;
  for (size_t i = 1; i < s.size(); ++i) {
    const char c = s[i];
    if (c >= 'A' && c <= 'F') s[i] = static_cast<char>(c - 'A' + 'a');
  }
  if (s.size() == 4) {
    // #rgb -> #rrggbb
    std::string out = "#";
    for (size_t i = 1; i < 4; ++i) {
      out.push_back(s[i]);
      out.push_back(s[i]);
    }
    return out;
  }
  if (s.size() != 7) return {};
  for (size_t i = 1; i < 7; ++i) {
    const char c = s[i];
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!ok) return {};
  }
  return s;
}

}  // namespace

bool is_scenegraph_overlay_key(const std::string& key) { return key == kSceneGraphOverlayKey; }

bool parse_model_anchor(const std::string& raw, std::string* out, std::string* error) {
  std::string a = raw;
  for (char& c : a) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (a.empty()) a = kAnchorWorld;
  if (a == "head") a = kAnchorHmd;
  if (a == kAnchorWorld || a == kAnchorHmd || a == kAnchorHmdLazy || a == kAnchorLeftController ||
      a == kAnchorRightController) {
    if (out) *out = a;
    return true;
  }
  if (error) {
    *error =
        "anchor must be one of world, hmd, hmd_lazy, left_controller, right_controller";
  }
  return false;
}

bool elastic_head_transform_enabled() {
  // Compositor elasticheadtransform is opt-in. Default is the daemon's own
  // yaw-only lazy pose published under parent-origin Standing.
  const char* env = std::getenv("SF_ELASTIC_HEAD_TRANSFORM");
  if (!env || !*env) return false;
  if (env[0] == '0' && env[1] == '\0') return false;
  if (env[0] == 'f' || env[0] == 'F' || env[0] == 'n' || env[0] == 'N') return false;
  return true;
}

int MockMailbox::RegisterMailbox(const char* name, uint64_t* handleOut, char* resolvedNameOut,
                                 uint32_t len) {
  if (!name || !handleOut) return kMailboxNullPtr;
  if (resolvedNameOut && len <= 84) return kMailboxBadParam;
  last_name_ = name;
  last_handle_ = next_handle_++;
  *handleOut = last_handle_;
  if (resolvedNameOut && len > 0) {
    std::snprintf(resolvedNameOut, len, "%s", name);
  }
  registered_ = true;
  return kMailboxOk;
}

int MockMailbox::UnregisterMailbox(uint64_t handle) {
  if (!registered_ || handle != last_handle_) return kMailboxInvalidHandle;
  registered_ = false;
  last_handle_ = 0;
  return kMailboxOk;
}

int MockMailbox::SendMessage(uint64_t senderHandle, const char* destMailbox, const char* payload) {
  if (!destMailbox || !payload) return kMailboxNullPtr;
  if (!registered_ || senderHandle != last_handle_) return kMailboxInvalidHandle;
  last_dest_ = destMailbox;
  last_payload_ = payload;
  pending_message_.clear();
  ++send_count_;
  return kMailboxOk;
}

int MockMailbox::GetNextMessage(uint64_t handle, char* buf, uint32_t bufLen, uint32_t* sizeOut) {
  if (!sizeOut) return kMailboxNullPtr;
  if (!registered_ || handle != last_handle_) return kMailboxInvalidHandle;
  if (pending_message_.empty()) return kMailboxNoMessage;
  *sizeOut = static_cast<uint32_t>(pending_message_.size());
  if (!buf || bufLen < pending_message_.size() + 1) return kMailboxBadParam;
  std::memcpy(buf, pending_message_.c_str(), pending_message_.size() + 1);
  pending_message_.clear();
  return kMailboxOk;
}

SceneGraphManager::SceneGraphManager(VrBackend* backend) : backend_(backend) {
  mailbox_ = &mock_;
}

SceneGraphManager::~SceneGraphManager() { shutdown(); }

void SceneGraphManager::bind_mailbox(IVRMailbox* mailbox) {
  if (shutdown_) return;
  if (mailbox_ && mailbox_handle_ != 0) {
    mailbox_->UnregisterMailbox(mailbox_handle_);
    mailbox_handle_ = 0;
    mailbox_ok_ = false;
  }
  mailbox_ = mailbox ? mailbox : &mock_;
}

Model3D* SceneGraphManager::find_model(const std::string& id) {
  for (auto& m : models_) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

const Model3D* SceneGraphManager::find_model(const std::string& id) const {
  for (const auto& m : models_) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

std::string SceneGraphManager::next_id() { return "model-" + std::to_string(next_id_++); }

bool SceneGraphManager::parse_scale(const Json& value, Vec3* out) const {
  if (!out) return false;
  if (value.is_number()) {
    const float s = static_cast<float>(value.as_number(0.2));
    *out = {s, s, s};
    return true;
  }
  if (value.is_array() && value.items().size() == 1 && value.items()[0].is_number()) {
    const float s = static_cast<float>(value.items()[0].as_number(0.2));
    *out = {s, s, s};
    return true;
  }
  if (value.is_array() && value.items().size() >= 3) {
    out->x = static_cast<float>(value.items()[0].as_number(0.2));
    out->y = static_cast<float>(value.items()[1].as_number(0.2));
    out->z = static_cast<float>(value.items()[2].as_number(0.2));
    return true;
  }
  return false;
}

bool SceneGraphManager::parse_rotation(const Json& params, Quat* out) const {
  if (!out) return false;
  const Json& rot = params.at("rotation");
  if (rot.is_array() && rot.items().size() >= 4) {
    out->w = static_cast<float>(rot.items()[0].as_number(1.0));
    out->x = static_cast<float>(rot.items()[1].as_number(0.0));
    out->y = static_cast<float>(rot.items()[2].as_number(0.0));
    out->z = static_cast<float>(rot.items()[3].as_number(0.0));
    return true;
  }
  const Json& euler = params.at("euler_deg");
  if (euler.is_array() && euler.items().size() >= 3) {
    *out = quat_from_euler_deg(static_cast<float>(euler.items()[0].as_number()),
                               static_cast<float>(euler.items()[1].as_number()),
                               static_cast<float>(euler.items()[2].as_number()));
    return true;
  }
  return false;
}

std::string SceneGraphManager::parse_color(const Json& params) const {
  const Json& color = params.at("color");
  if (color.is_string()) {
    return normalize_hex_color(color.as_string());
  }
  if (color.is_object()) {
    const int r = static_cast<int>(color.at("r").as_number(0));
    const int g = static_cast<int>(color.at("g").as_number(0));
    const int b = static_cast<int>(color.at("b").as_number(0));
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", std::clamp(r, 0, 255), std::clamp(g, 0, 255),
                  std::clamp(b, 0, 255));
    return buf;
  }
  return {};
}

ModelSpawnSpec SceneGraphManager::parse_spawn(const Json& params, bool for_update) const {
  ModelSpawnSpec spec;
  if (params.at("id").is_string()) spec.id = params.at("id").as_string();
  if (params.at("source").is_string()) {
    spec.source = params.at("source").as_string();
    spec.has_source = true;
  }
  spec.has_position = params.has("x") || params.has("y") || params.has("z") ||
                      params.at("position").is_object();
  spec.position.x = static_cast<float>(params.at("x").as_number(spec.position.x));
  spec.position.y = static_cast<float>(params.at("y").as_number(spec.position.y));
  spec.position.z = static_cast<float>(params.at("z").as_number(spec.position.z));
  if (params.at("position").is_object()) {
    const Json& p = params.at("position");
    spec.position.x = static_cast<float>(p.at("x").as_number(spec.position.x));
    spec.position.y = static_cast<float>(p.at("y").as_number(spec.position.y));
    spec.position.z = static_cast<float>(p.at("z").as_number(spec.position.z));
    spec.has_position = true;
  }
  if (params.has("scale")) {
    spec.has_scale = parse_scale(params.at("scale"), &spec.scale);
  }
  spec.has_rotation = parse_rotation(params, &spec.rotation);
  if (params.has("color")) {
    spec.color = parse_color(params);
    spec.has_color = !spec.color.empty() || params.at("color").is_string();
  }
  if (params.has("solid")) {
    spec.solid = params.at("solid").as_bool(false);
    spec.has_solid = true;
  }
  if (params.has("opacity")) {
    spec.opacity = clampf(static_cast<float>(params.at("opacity").as_number(1.0)), 0.f, 1.f);
    spec.has_opacity = true;
  }
  if (params.has("wireframe")) {
    spec.wireframe = params.at("wireframe").as_bool(false);
    spec.has_wireframe = true;
  }
  if (params.has("helper")) {
    spec.helper = params.at("helper").as_bool(false);
    spec.has_helper = true;
  }
  if (params.has("anchor") && params.at("anchor").is_string()) {
    spec.anchor = params.at("anchor").as_string();
    spec.has_anchor = true;
  }
  if (params.has("physics")) {
    spec.physics = params.at("physics").as_bool(false);
    spec.has_physics = true;
  }
  if (params.has("mass")) {
    spec.mass = std::max(0.001f, static_cast<float>(params.at("mass").as_number(1.0)));
    spec.has_mass = true;
  }
  if (params.has("restitution")) {
    spec.restitution =
        clampf(static_cast<float>(params.at("restitution").as_number(0.45)), 0.f, 1.f);
    spec.has_restitution = true;
  }
  if (params.has("friction")) {
    spec.friction = clampf(static_cast<float>(params.at("friction").as_number(0.6)), 0.f, 2.f);
    spec.has_friction = true;
  }
  if (params.at("velocity").is_array() && params.at("velocity").items().size() >= 3) {
    const auto& v = params.at("velocity").items();
    spec.velocity.x = static_cast<float>(v[0].as_number());
    spec.velocity.y = static_cast<float>(v[1].as_number());
    spec.velocity.z = static_cast<float>(v[2].as_number());
    spec.has_velocity = true;
  }
  (void)for_update;
  return spec;
}

Json SceneGraphManager::model_json(const Model3D& model) const {
  Json o = Json::object();
  o.set("id", Json(model.id));
  o.set("source", Json(model.source));
  o.set("anchor", Json(model.anchor.empty() ? kAnchorWorld : model.anchor));
  o.set("x", jnum(model.position.x));
  o.set("y", jnum(model.position.y));
  o.set("z", jnum(model.position.z));
  o.set("scale", vec3_array(model.scale));
  o.set("rotation", quat_array(model.rotation));
  if (model.world_pose_valid && !anchor_is_world(model.anchor)) {
    o.set("world_x", jnum(model.world_position.x));
    o.set("world_y", jnum(model.world_position.y));
    o.set("world_z", jnum(model.world_position.z));
    o.set("world_rotation", quat_array(model.world_rotation));
  }
  o.set("solid", Json(model.solid));
  o.set("opacity", jnum(model.opacity));
  o.set("wireframe", Json(model.wireframe));
  o.set("helper", Json(model.helper));
  o.set("frozen", Json(model.frozen));
  o.set("physics", Json(model.physics));
  if (model.physics) {
    o.set("mass", jnum(model.mass));
    o.set("restitution", jnum(model.restitution));
    o.set("friction", jnum(model.friction));
    o.set("velocity", vec3_array(model.velocity));
    o.set("sleeping", Json(model.sleeping));
  }
  if (model.grabbed_by.empty())
    o.set("grabbed_by", Json(nullptr));
  else
    o.set("grabbed_by", Json(model.grabbed_by));
  o.set("ray_grabbed", Json(model.ray_grabbed));
  o.set("half_extents", vec3_array(model.half_extents));
  o.set("bottom_offset_y", jnum(model.bottom_offset_y));
  o.set("transform_sgid", Json(model.transform_sgid));
  o.set("rendermodel_sgid", Json(model.rendermodel_sgid));
  if (!model.color.empty()) o.set("color", Json(model.color));
  return o;
}

Json SceneGraphManager::list_models() const {
  Json arr = Json::array();
  for (const auto& m : models_) {
    if (m.helper) continue;
    arr.push(model_json(m));
  }
  return arr;
}

Json SceneGraphManager::rendermodel_node(const Model3D& model) const {
  Json props = Json::object();
  props.set("sgid", Json(model.rendermodel_sgid));
  props.set("source", Json(model.source));
  props.set("solid", Json(model.solid));
  props.set("opacity", jnum(model.opacity));
  props.set("wireframe", Json(model.wireframe));
  Json node = Json::object();
  node.set("type", Json("rendermodel"));
  node.set("properties", std::move(props));
  return node;
}

Json SceneGraphManager::visual_node(const Model3D& model) const {
  Json rm = rendermodel_node(model);
  Json visual = rm;
  if (!model.color.empty()) {
    Json props = Json::object();
    props.set("sgid", Json(model.tint_sgid));
    props.set("color", Json(model.color));
    Json children = Json::array();
    children.push(std::move(rm));
    Json node = Json::object();
    node.set("type", Json("tint"));
    node.set("properties", std::move(props));
    node.set("children", std::move(children));
    visual = std::move(node);
  }
  if (model.opacity_sgid == 0) return visual;
  Json oprops = Json::object();
  oprops.set("sgid", Json(model.opacity_sgid));
  oprops.set("opacity", jnum(model.opacity));
  Json ochildren = Json::array();
  ochildren.push(std::move(visual));
  Json onode = Json::object();
  onode.set("type", Json("opacity"));
  onode.set("properties", std::move(oprops));
  onode.set("children", std::move(ochildren));
  return onode;
}

void SceneGraphManager::ensure_opacity_sgid(Model3D* model) {
  if (!model) return;
  // SteamVR's rendermodel "opacity" property does not blend a tinted model (a
  // tinted unit_square fill renders fully opaque), but an "opacity" group node
  // multiplies the alpha of everything under it. Wrap translucent models in one.
  if (model->opacity < 0.999f) {
    if (model->opacity_sgid == 0) model->opacity_sgid = next_sgid_++;
  } else if (model->opacity_sgid != 0) {
    pending_retired_.push_back(model->opacity_sgid);
    model->opacity_sgid = 0;
  }
}

bool SceneGraphManager::model_uses_elastic(const Model3D& model) const {
  return model.anchor == kAnchorHmdLazy && elastic_head_transform_enabled() &&
         model.grabbed_by.empty() && !model.ray_grabbed;
}

bool SceneGraphManager::model_uses_parent_path(const Model3D& model) const {
  if (anchor_is_world(model.anchor) || !model.grabbed_by.empty() || model.ray_grabbed) return false;
  if (model.anchor == kAnchorHmdLazy) return model_uses_elastic(model);
  return parent_path_for_anchor(model.anchor) != nullptr;
}

void SceneGraphManager::ensure_elastic_sgid(Model3D* model) {
  if (!model) return;
  if (model_uses_elastic(*model)) {
    if (model->elastic_sgid == 0) model->elastic_sgid = next_sgid_++;
  } else if (model->elastic_sgid != 0) {
    pending_retired_.push_back(model->elastic_sgid);
    model->elastic_sgid = 0;
  }
}

void SceneGraphManager::ensure_tint_sgid(Model3D* model) {
  if (!model) return;
  if (!model->color.empty()) {
    if (model->tint_sgid == 0) model->tint_sgid = next_sgid_++;
  } else if (model->tint_sgid != 0) {
    pending_retired_.push_back(model->tint_sgid);
    model->tint_sgid = 0;
  }
}

Json SceneGraphManager::transform_node(const Model3D& model) const {
  const bool parent_path = model_uses_parent_path(model);
  const bool elastic = model_uses_elastic(model);
  const bool publish_world = !parent_path && !anchor_is_world(model.anchor) && model.world_pose_valid;
  const Vec3 translation = publish_world ? model.world_position : model.position;
  const Quat rotation = publish_world ? model.world_rotation : model.rotation;

  Json props = Json::object();
  props.set("sgid", Json(model.transform_sgid));
  props.set("translation", vec3_array(translation));
  props.set("rotation", quat_array(rotation));
  props.set("scale", vec3_array(model.scale));
  if (parent_path && !elastic) {
    const char* path = parent_path_for_anchor(model.anchor);
    if (path) props.set("parent-path", Json(path));
  } else if (!elastic) {
    props.set("parent-origin", Json("Standing"));
  }
  Json children = Json::array();
  children.push(visual_node(model));
  Json node = Json::object();
  node.set("type", Json("transform"));
  node.set("properties", std::move(props));
  node.set("children", std::move(children));
  if (!elastic) return node;

  Json eprops = Json::object();
  eprops.set("sgid", Json(model.elastic_sgid ? model.elastic_sgid : model.transform_sgid));
  eprops.set("parent-path", Json(kParentPathHead));
  eprops.set("lock-to-horizon", Json(true));
  eprops.set("rotation-start-angle-threshold", jnum(kElasticStartAngleDeg));
  eprops.set("rotation-stop-angle-threshold", jnum(kElasticStopAngleDeg));
  Json echildren = Json::array();
  echildren.push(std::move(node));
  Json elastic_node = Json::object();
  elastic_node.set("type", Json("elasticheadtransform"));
  elastic_node.set("properties", std::move(eprops));
  elastic_node.set("children", std::move(echildren));
  return elastic_node;
}

Json SceneGraphManager::build_payload(const std::vector<int>& retired) const {
  Json children = Json::array();
  for (const auto& m : models_) children.push(transform_node(m));
  Json props = Json::object();
  props.set("sgid", Json(kSceneGraphRootSgid));
  Json group = Json::object();
  group.set("type", Json("group"));
  group.set("properties", std::move(props));
  group.set("children", std::move(children));
  Json retired_json = Json::array();
  for (int id : retired) retired_json.push(Json(id));
  Json payload = Json::object();
  payload.set("type", Json("update_scene_graph"));
  payload.set("owning_overlay_key", Json(kSceneGraphOverlayKey));
  payload.set("scene_graph", std::move(group));
  payload.set("retired_sgids", std::move(retired_json));
  return payload;
}

bool SceneGraphManager::ensure_ready(std::string* error) {
  if (shutdown_) {
    if (error) *error = "scene graph shut down";
    return false;
  }
  if (!mailbox_) mailbox_ = &mock_;

  if (!mailbox_ok_) {
    uint64_t handle = 0;
    const int rc = mailbox_->RegisterMailbox(kSceneGraphMailboxName, &handle, nullptr, 0);
    mailbox_ok_ = (rc == kMailboxOk && handle != 0);
    mailbox_handle_ = mailbox_ok_ ? handle : 0;
    if (!mailbox_ok_ && mailbox_ != &mock_) {
      mailbox_ = &mock_;
      uint64_t mock_handle = 0;
      mock_.RegisterMailbox(kSceneGraphMailboxName, &mock_handle, nullptr, 0);
      mailbox_ok_ = (mock_handle != 0);
      mailbox_handle_ = mock_handle;
    }
  }

  if (backend_ && !overlay_created_) {
    std::string err;
    if (!backend_->create_overlay(kSceneGraphOverlayKey, kSceneGraphOverlayName, 0.001f, &err)) {
      if (error) *error = err.empty() ? "failed to create owning overlay" : err;
      return false;
    }
    Mat34 identity{};
    if (!backend_->set_overlay_transform(kSceneGraphOverlayKey, identity, &err)) {
      if (error) *error = err.empty() ? "failed to set overlay transform" : err;
      return false;
    }
    if (!backend_->show_overlay(kSceneGraphOverlayKey, true, &err)) {
      if (error) *error = err.empty() ? "failed to show owning overlay" : err;
      return false;
    }
    overlay_created_ = true;
  }
  return true;
}

bool SceneGraphManager::publish_now(std::string* error, bool force) {
  if (publish_deferred_ && !force) {
    publish_dirty_ = true;
    if (error) error->clear();
    return mailbox_ok_;
  }
  return send_publish(error, force);
}

bool SceneGraphManager::publish(std::string* error) {
  if (publish_deferred_) {
    publish_dirty_ = true;
    if (error) error->clear();
    return mailbox_ok_;
  }
  return send_publish(error);
}

bool SceneGraphManager::flush_publish(std::string* error) {
  if (!publish_dirty_) return true;
  publish_dirty_ = false;
  return send_publish(error);
}

bool SceneGraphManager::send_publish(std::string* error, bool force) {
  if (!ensure_ready(error)) return false;
  for (auto& model : models_) {
    ensure_elastic_sgid(&model);
    ensure_tint_sgid(&model);
    ensure_opacity_sgid(&model);
  }
  Json payload = build_payload(pending_retired_);
  std::string dumped = payload.dump();
  // Nothing changed since the last successful send: skip the compositor update.
  if (!force && last_publish_ok_ && pending_retired_.empty() && dumped == sent_payload_) {
    last_payload_ = std::move(dumped);
    if (error) error->clear();
    return true;
  }
  last_retired_ = pending_retired_;
  last_payload_ = std::move(dumped);
  pending_retired_.clear();
  last_send_rc_ = kMailboxBadParam;
  if (mailbox_ && mailbox_handle_ != 0) {
    last_send_rc_ =
        mailbox_->SendMessage(mailbox_handle_, kSceneGraphCompositorMailbox, last_payload_.c_str());
  }
  ever_published_ = true;
  last_publish_ok_ = last_send_rc_ == kMailboxOk;
  if (last_publish_ok_) sent_payload_ = last_payload_;
  if (last_send_rc_ != kMailboxOk) {
    if (error) *error = "IVRMailbox_002 SendMessage failed";
    return false;
  }
  return true;
}

void SceneGraphManager::retire_model_sgids(const Model3D& model) {
  if (model.elastic_sgid) pending_retired_.push_back(model.elastic_sgid);
  if (model.transform_sgid) pending_retired_.push_back(model.transform_sgid);
  if (model.tint_sgid) pending_retired_.push_back(model.tint_sgid);
  if (model.opacity_sgid) pending_retired_.push_back(model.opacity_sgid);
  if (model.rendermodel_sgid) pending_retired_.push_back(model.rendermodel_sgid);
}

namespace {

PoseSample pose_from_mat(const Mat34& m, bool valid) {
  PoseSample s;
  s.valid = valid;
  s.matrix = m;
  s.position = mat_translation(m);
  s.orientation = mat_to_quat(m);
  return s;
}

PoseSample parent_pose_for_anchor(const std::string& anchor, const PoseSample& hmd,
                                  const PoseSample& left, const PoseSample& right) {
  if (anchor == kAnchorHmd || anchor == kAnchorHmdLazy) return hmd;
  if (anchor == kAnchorLeftController) return left;
  if (anchor == kAnchorRightController) return right;
  PoseSample world;
  world.valid = true;
  world.matrix = identity_at({0.f, 0.f, 0.f});
  world.orientation = {};
  return world;
}

void step_lazy_head(LazyHeadState* lazy, const PoseSample& hmd, float dt) {
  if (!lazy || !hmd.valid) return;
  const float yaw = yaw_from_forward(hmd_forward(hmd.matrix));
  const Vec3 pos = hmd.position;
  if (!lazy->initialized) {
    lazy->initialized = true;
    lazy->yaw = yaw;
    lazy->origin = pos;
    return;
  }
  const float dyaw = std::fabs(angle_diff_rad(yaw, lazy->yaw));
  const float start = kElasticStartAngleDeg * kDegToRad;
  const float stop = kElasticStopAngleDeg * kDegToRad;
  const float a = 1.f - std::exp(-std::max(dt, 0.f) / std::max(kLazyHeadTauS, 1e-4f));
  if (dyaw >= start) {
    lazy->yaw = lerp_angle_rad(lazy->yaw, yaw, a);
  } else if (dyaw > stop) {
    const float t = (dyaw - stop) / std::max(start - stop, 1e-4f);
    lazy->yaw = lerp_angle_rad(lazy->yaw, yaw, a * clampf(t, 0.f, 1.f));
  }
  const Vec3 d = pos - lazy->origin;
  const float dxz = std::sqrt(d.x * d.x + d.z * d.z);
  if (dxz > kLazyPosDeadzoneM) {
    lazy->origin.x = lerpf(lazy->origin.x, pos.x, a);
    lazy->origin.z = lerpf(lazy->origin.z, pos.z, a);
  }
  lazy->origin.y = pos.y;
}

}  // namespace

void SceneGraphManager::resolve_anchor_world_poses(const PoseSample& hmd, const PoseSample& left,
                                                   const PoseSample& right, float dt) {
  for (auto& model : models_) {
    if (anchor_is_world(model.anchor) || !model.grabbed_by.empty() || model.ray_grabbed) {
      model.world_position = model.position;
      model.world_rotation = model.rotation;
      model.world_pose_valid = true;
      continue;
    }
    PoseSample parent = parent_pose_for_anchor(model.anchor, hmd, left, right);
    if (model.anchor == kAnchorHmdLazy) {
      step_lazy_head(&model.lazy, hmd, dt);
      if (model.lazy.initialized) {
        parent = pose_from_mat(yaw_horizon_mat(model.lazy.origin, model.lazy.yaw), true);
      }
    }
    if (!parent.valid) {
      model.world_pose_valid = false;
      continue;
    }
    const Mat34 local = quat_to_mat(model.rotation, model.position);
    const Mat34 world = mat_mul(parent.matrix, local);
    model.world_position = mat_translation(world);
    model.world_rotation = mat_to_quat(world);
    model.world_pose_valid = true;
  }
}

bool SceneGraphManager::detach_model_to_world(Model3D* model) {
  if (!model || anchor_is_world(model->anchor)) return false;
  if (model->world_pose_valid) {
    model->position = model->world_position;
    model->rotation = model->world_rotation;
  }
  model->anchor = kAnchorWorld;
  model->lazy = LazyHeadState{};
  if (model->elastic_sgid) {
    pending_retired_.push_back(model->elastic_sgid);
    model->elastic_sgid = 0;
  }
  model->world_position = model->position;
  model->world_rotation = model->rotation;
  model->world_pose_valid = true;
  return true;
}

bool SceneGraphManager::has_anchored_models() const {
  for (const auto& m : models_) {
    if (!m.helper && !anchor_is_world(m.anchor)) return true;
  }
  return false;
}

Json SceneGraphManager::spawn_3d_model(const ModelSpawnSpec& spec) {
  Json r = Json::object();
  if (spec.source.empty() && spec.id.empty()) {
    r.set("ok", Json(false));
    r.set("error", Json("source is required"));
    return r;
  }
  if (spec.source.empty() && !find_model(spec.id)) {
    r.set("ok", Json(false));
    r.set("error", Json("source is required"));
    return r;
  }

  std::string id = spec.id.empty() ? next_id() : spec.id;
  Model3D* existing = find_model(id);
  Model3D model;
  if (existing) {
    model = *existing;
  } else {
    model.id = id;
    model.transform_sgid = next_sgid_++;
    model.rendermodel_sgid = next_sgid_++;
  }
  if (!spec.source.empty()) model.source = spec.source;
  if (spec.has_anchor || !existing) {
    std::string anchor_err;
    if (!parse_model_anchor(spec.anchor, &model.anchor, &anchor_err)) {
      r.set("ok", Json(false));
      r.set("error", Json(anchor_err));
      return r;
    }
  }
  const bool use_hud_default = !spec.has_position && !existing && !anchor_is_world(model.anchor);
  if (spec.has_position || !existing) {
    model.position = use_hud_default ? default_offset_for_anchor(model.anchor) : spec.position;
  }
  if (spec.has_scale || !existing) model.scale = spec.scale;
  if (spec.has_rotation || !existing) model.rotation = spec.rotation;
  if (spec.has_color) model.color = spec.color;
  if (spec.has_solid || !existing) model.solid = spec.solid;
  if (spec.has_opacity || !existing) model.opacity = spec.opacity;
  if (spec.has_wireframe || !existing) model.wireframe = spec.wireframe;
  if (spec.has_helper || !existing) model.helper = spec.helper;
  if (spec.has_physics || !existing) model.physics = spec.physics;
  if (model.physics && !anchor_is_world(model.anchor)) {
    r.set("ok", Json(false));
    r.set("error", Json("physics is only supported for world-anchored models"));
    return r;
  }
  if (spec.has_mass || !existing) model.mass = spec.mass;
  if (spec.has_restitution || !existing) model.restitution = spec.restitution;
  if (spec.has_friction || !existing) model.friction = spec.friction;
  if (spec.has_velocity) {
    model.velocity = spec.velocity;
    if (length(spec.velocity) > 1e-5f) model.sleeping = false;
  } else if (!existing) {
    model.velocity = spec.velocity;
  }
  if (existing) {
    const bool position_changed = length(model.position - existing->position) > 1e-5f;
    const bool physics_newly_enabled = model.physics && !existing->physics;
    if (position_changed || physics_newly_enabled) {
      model.sleeping = false;
      if (!spec.has_velocity) model.velocity = {};
    }
  }
  if (model.source.empty()) {
    r.set("ok", Json(false));
    r.set("error", Json("source is required"));
    return r;
  }
  if (!existing || !spec.source.empty() || spec.has_scale || !model.has_bounds) {
    compute_model_collider(model.source, model.scale, &model.half_extents, &model.bottom_offset_y);
    model.has_bounds = true;
  }
  if (anchor_is_world(model.anchor)) {
    model.world_position = model.position;
    model.world_rotation = model.rotation;
    model.world_pose_valid = true;
    model.lazy = LazyHeadState{};
  }

  if (existing) {
    *existing = model;
    ensure_elastic_sgid(existing);
    ensure_tint_sgid(existing);
    ensure_opacity_sgid(existing);
  } else {
    models_.push_back(model);
    ensure_elastic_sgid(&models_.back());
    ensure_tint_sgid(&models_.back());
    ensure_opacity_sgid(&models_.back());
  }

  std::string err;
  const bool published = publish(&err);
  r.set("ok", Json(true));
  r.set("id", Json(id));
  r.set("model", model_json(existing ? *existing : models_.back()));
  r.set("published", Json(published && last_send_rc_ == kMailboxOk));
  r.set("mailbox", Json(mailbox_ok_ && mailbox_ != &mock_));
  if (!err.empty() && !published) r.set("warning", Json(err));
  return r;
}

Json SceneGraphManager::spawn_3d_model(const Json& params) {
  ModelSpawnSpec spec = parse_spawn(params, false);
  if (!params.has("x") && !params.has("y") && !params.has("z") &&
      !params.at("position").is_object()) {
    std::string anchor = kAnchorWorld;
    parse_model_anchor(spec.has_anchor ? spec.anchor : kAnchorWorld, &anchor, nullptr);
    // World keeps the standing-space default; device anchors use HUD/controller offsets.
    spec.has_position = anchor_is_world(anchor);
  }
  if (!params.has("scale")) spec.has_scale = true;
  if (!spec.has_rotation) spec.has_rotation = true;
  return spawn_3d_model(spec);
}

Json SceneGraphManager::update_3d_model(const Json& params) {
  Json r = Json::object();
  const std::string id = params.at("id").as_string();
  if (id.empty()) {
    r.set("ok", Json(false));
    r.set("error", Json("id is required"));
    return r;
  }
  Model3D* existing = find_model(id);
  if (!existing) {
    r.set("ok", Json(false));
    r.set("error", Json("unknown model id"));
    return r;
  }
  ModelSpawnSpec spec = parse_spawn(params, true);
  spec.id = id;
  if (!spec.has_source) spec.source = existing->source;
  if (!spec.has_position) spec.position = existing->position;
  if (!spec.has_scale) spec.scale = existing->scale;
  if (!spec.has_rotation) spec.rotation = existing->rotation;
  if (!spec.has_anchor) spec.anchor = existing->anchor;
  if (!spec.has_color) spec.color = existing->color;
  if (!spec.has_solid) spec.solid = existing->solid;
  if (!spec.has_opacity) spec.opacity = existing->opacity;
  if (!spec.has_wireframe) spec.wireframe = existing->wireframe;
  if (!spec.has_helper) spec.helper = existing->helper;
  if (!spec.has_physics) spec.physics = existing->physics;
  if (!spec.has_mass) spec.mass = existing->mass;
  if (!spec.has_restitution) spec.restitution = existing->restitution;
  if (!spec.has_friction) spec.friction = existing->friction;
  if (!spec.has_velocity) spec.velocity = existing->velocity;
  spec.has_helper = true;
  spec.has_anchor = true;
  spec.has_physics = true;
  spec.has_mass = true;
  spec.has_restitution = true;
  spec.has_friction = true;
  spec.has_position = true;
  spec.has_scale = true;
  spec.has_rotation = true;
  spec.has_solid = true;
  spec.has_opacity = true;
  spec.has_wireframe = true;
  spec.has_source = true;
  return spawn_3d_model(spec);
}

Json SceneGraphManager::remove_3d_model(const std::string& id) {
  Json r = Json::object();
  if (id.empty()) {
    r.set("ok", Json(false));
    r.set("error", Json("id is required"));
    return r;
  }
  auto it = std::find_if(models_.begin(), models_.end(),
                         [&](const Model3D& m) { return m.id == id; });
  if (it == models_.end()) {
    r.set("ok", Json(false));
    r.set("error", Json("unknown model id"));
    return r;
  }
  retire_model_sgids(*it);
  models_.erase(it);
  std::string err;
  const bool published = publish(&err);
  r.set("ok", Json(true));
  r.set("id", Json(id));
  r.set("removed", Json(true));
  r.set("published", Json(published && last_send_rc_ == kMailboxOk));
  return r;
}

Json SceneGraphManager::remove_3d_model(const Json& params) {
  return remove_3d_model(params.at("id").as_string());
}

void SceneGraphManager::remove_helpers_with_prefix(const std::string& prefix) {
  if (prefix.empty()) return;
  bool any = false;
  for (auto it = models_.begin(); it != models_.end();) {
    if (it->helper && it->id.rfind(prefix, 0) == 0) {
      retire_model_sgids(*it);
      it = models_.erase(it);
      any = true;
    } else {
      ++it;
    }
  }
  if (any) {
    std::string err;
    publish(&err);
  }
}

Json SceneGraphManager::clear_3d_models() {
  for (auto it = models_.begin(); it != models_.end();) {
    if (it->helper) {
      ++it;
      continue;
    }
    retire_model_sgids(*it);
    it = models_.erase(it);
  }
  std::string err;
  const bool published = publish(&err);
  Json r = Json::object();
  r.set("ok", Json(true));
  r.set("cleared", Json(true));
  r.set("published", Json(published && last_send_rc_ == kMailboxOk));
  return r;
}

void SceneGraphManager::shutdown() {
  if (shutdown_) return;
  shutdown_ = true;
  if (ever_published_ || !models_.empty() || !pending_retired_.empty()) {
    for (const auto& m : models_) retire_model_sgids(m);
    models_.clear();
    last_retired_ = pending_retired_;
    Json payload = build_payload(pending_retired_);
    last_payload_ = payload.dump();
    pending_retired_.clear();
    if (mailbox_ && mailbox_handle_ != 0) {
      last_send_rc_ = mailbox_->SendMessage(mailbox_handle_, kSceneGraphCompositorMailbox,
                                            last_payload_.c_str());
    }
  }
  if (mailbox_ && mailbox_handle_ != 0) {
    mailbox_->UnregisterMailbox(mailbox_handle_);
    mailbox_handle_ = 0;
    mailbox_ok_ = false;
  }
  if (backend_ && overlay_created_) {
    backend_->destroy_overlay(kSceneGraphOverlayKey);
    overlay_created_ = false;
  }
  mailbox_ = &mock_;
}

}  // namespace sf
