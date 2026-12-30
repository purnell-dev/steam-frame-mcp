#pragma once

#include "ivrmailbox.hpp"
#include "sf_json.hpp"
#include "sf_math.hpp"
#include "sf_vr.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace sf {

constexpr const char* kSceneGraphOverlayKey = "steam.frame.mcp.scenegraph";
constexpr const char* kSceneGraphOverlayName = "Frame MCP SceneGraph";
constexpr const char* kSceneGraphMailboxName = "steam_frame_mcp_sg";
constexpr const char* kSceneGraphCompositorMailbox = "vrcompositor_systemlayer";
constexpr int kSceneGraphRootSgid = 910001;

constexpr const char* kAnchorWorld = "world";
constexpr const char* kAnchorHmd = "hmd";
constexpr const char* kAnchorHmdLazy = "hmd_lazy";
constexpr const char* kAnchorLeftController = "left_controller";
constexpr const char* kAnchorRightController = "right_controller";
constexpr const char* kParentPathHead = "/user/head";
constexpr const char* kParentPathHandLeft = "/user/hand/left";
constexpr const char* kParentPathHandRight = "/user/hand/right";
constexpr float kElasticStartAngleDeg = 30.f;
constexpr float kElasticStopAngleDeg = 10.f;
constexpr float kLazyHeadTauS = 0.18f;
constexpr float kLazyPosDeadzoneM = 0.30f;
constexpr Vec3 kDefaultHmdHudOffset{0.f, -0.12f, -0.55f};
constexpr Vec3 kDefaultControllerOffset{0.f, 0.f, -0.05f};

inline bool anchor_is_world(const std::string& anchor) {
  return anchor.empty() || anchor == kAnchorWorld;
}

inline const char* parent_path_for_anchor(const std::string& anchor) {
  if (anchor == kAnchorHmd || anchor == kAnchorHmdLazy) return kParentPathHead;
  if (anchor == kAnchorLeftController) return kParentPathHandLeft;
  if (anchor == kAnchorRightController) return kParentPathHandRight;
  return nullptr;
}

inline Vec3 default_offset_for_anchor(const std::string& anchor) {
  if (anchor == kAnchorHmd || anchor == kAnchorHmdLazy) return kDefaultHmdHudOffset;
  if (anchor == kAnchorLeftController || anchor == kAnchorRightController) {
    return kDefaultControllerOffset;
  }
  return {0.f, 1.4f, -1.f};
}

bool parse_model_anchor(const std::string& raw, std::string* out, std::string* error);
bool elastic_head_transform_enabled();

struct LazyHeadState {
  bool initialized = false;
  float yaw = 0.f;
  Vec3 origin{};
};

struct Model3D {
  std::string id;
  std::string source;
  Vec3 position{0.f, 1.4f, -1.f};
  Vec3 scale{0.2f, 0.2f, 0.2f};
  Quat rotation{};
  std::string anchor{kAnchorWorld};
  Vec3 world_position{};
  Quat world_rotation{};
  bool world_pose_valid = false;
  LazyHeadState lazy;
  int elastic_sgid = 0;
  int tint_sgid = 0;
  int opacity_sgid = 0;
  std::string color;
  bool solid = false;
  float opacity = 1.f;
  bool wireframe = false;
  bool helper = false;
  bool frozen = false;
  bool physics = false;
  float mass = 1.f;
  float restitution = 0.45f;
  float friction = 0.6f;
  Vec3 velocity{};
  bool sleeping = false;
  std::string grabbed_by;
  Vec3 grab_local_pos;
  Quat grab_local_rot{};
  Vec3 grab_vel_smooth;
  bool ray_grabbed = false;
  Vec3 half_extents{0.1f, 0.1f, 0.1f};
  float bottom_offset_y = 0.1f;
  bool has_bounds = false;
  Vec3 published_position;
  Quat published_rotation{};
  bool published_pose_valid = false;
  int transform_sgid = 0;
  int rendermodel_sgid = 0;
};

struct ModelSpawnSpec {
  std::string id;
  std::string source;
  Vec3 position{0.f, 1.4f, -1.f};
  Vec3 scale{0.2f, 0.2f, 0.2f};
  Quat rotation{};
  std::string anchor{kAnchorWorld};
  std::string color;
  bool solid = false;
  float opacity = 1.f;
  bool wireframe = false;
  bool helper = false;
  bool physics = false;
  float mass = 1.f;
  float restitution = 0.45f;
  float friction = 0.6f;
  Vec3 velocity{};
  bool has_position = false;
  bool has_scale = false;
  bool has_rotation = false;
  bool has_color = false;
  bool has_solid = false;
  bool has_opacity = false;
  bool has_wireframe = false;
  bool has_source = false;
  bool has_helper = false;
  bool has_anchor = false;
  bool has_physics = false;
  bool has_mass = false;
  bool has_restitution = false;
  bool has_friction = false;
  bool has_velocity = false;
};

// In-memory IVRMailbox_002 stand-in used when SF_MOCK_OPENVR=ON or the live
// interface is missing. Concrete type is destroyed directly (base has no
// virtual destructor).
class MockMailbox : public IVRMailbox {
 public:
  int RegisterMailbox(const char* name, uint64_t* handleOut, char* resolvedNameOut,
                      uint32_t len) override;
  int UnregisterMailbox(uint64_t handle) override;
  int SendMessage(uint64_t senderHandle, const char* destMailbox, const char* payload) override;
  int GetNextMessage(uint64_t handle, char* buf, uint32_t bufLen, uint32_t* sizeOut) override;

  const std::string& last_payload() const { return last_payload_; }
  const std::string& last_dest() const { return last_dest_; }
  const std::string& last_name() const { return last_name_; }
  uint64_t last_handle() const { return last_handle_; }
  int send_count() const { return send_count_; }
  bool registered() const { return registered_; }

 private:
  bool registered_ = false;
  uint64_t last_handle_ = 0;
  uint64_t next_handle_ = 1;
  std::string last_name_;
  std::string last_dest_;
  std::string last_payload_;
  std::string pending_message_;
  int send_count_ = 0;
};

class SceneGraphManager {
 public:
  explicit SceneGraphManager(VrBackend* backend = nullptr);
  ~SceneGraphManager();

  SceneGraphManager(const SceneGraphManager&) = delete;
  SceneGraphManager& operator=(const SceneGraphManager&) = delete;

  void bind_mailbox(IVRMailbox* mailbox);
  IVRMailbox* mailbox() const { return mailbox_; }
  MockMailbox& mock_mailbox() { return mock_; }
  const MockMailbox& mock_mailbox() const { return mock_; }

  Json spawn_3d_model(const Json& params);
  Json spawn_3d_model(const ModelSpawnSpec& spec);
  Json update_3d_model(const Json& params);
  Json remove_3d_model(const Json& params);
  Json remove_3d_model(const std::string& id);
  Json clear_3d_models();
  Json list_models() const;
  Json model_json(const Model3D& model) const;

  const std::vector<Model3D>& models() const { return models_; }
  std::vector<Model3D>& mutable_models() { return models_; }
  // force: send even if the payload is unchanged (play-space reset).
  bool publish_now(std::string* error = nullptr, bool force = false);
  // Batching: while deferred, mutations only mark the graph dirty; flush_publish()
  // sends at most one payload, and none if the payload is unchanged.
  void set_publish_deferred(bool deferred) { publish_deferred_ = deferred; }
  bool flush_publish(std::string* error = nullptr);
  void remove_helpers_with_prefix(const std::string& prefix);
  const std::string& last_payload() const { return last_payload_; }
  const std::vector<int>& last_retired_sgids() const { return last_retired_; }
  bool mailbox_available() const { return mailbox_ok_; }
  bool using_fallback() const { return !mailbox_ok_; }
  int last_send_rc() const { return last_send_rc_; }

  void resolve_anchor_world_poses(const PoseSample& hmd, const PoseSample& left,
                                  const PoseSample& right, float dt);
  bool detach_model_to_world(Model3D* model);
  bool has_anchored_models() const;
  void shutdown();

 private:
  ModelSpawnSpec parse_spawn(const Json& params, bool for_update) const;
  bool parse_scale(const Json& value, Vec3* out) const;
  bool parse_rotation(const Json& params, Quat* out) const;
  std::string parse_color(const Json& params) const;
  std::string next_id();
  Model3D* find_model(const std::string& id);
  const Model3D* find_model(const std::string& id) const;
  Json build_payload(const std::vector<int>& retired) const;
  Json transform_node(const Model3D& model) const;
  Json rendermodel_node(const Model3D& model) const;
  bool model_uses_elastic(const Model3D& model) const;
  bool model_uses_parent_path(const Model3D& model) const;
  void ensure_elastic_sgid(Model3D* model);
  void ensure_tint_sgid(Model3D* model);
  void ensure_opacity_sgid(Model3D* model);
  Json visual_node(const Model3D& model) const;
  bool ensure_ready(std::string* error);
  bool publish(std::string* error);
  bool send_publish(std::string* error, bool force = false);
  void retire_model_sgids(const Model3D& model);

  VrBackend* backend_ = nullptr;
  MockMailbox mock_;
  IVRMailbox* mailbox_ = nullptr;
  uint64_t mailbox_handle_ = 0;
  bool mailbox_ok_ = false;
  bool overlay_created_ = false;
  bool ever_published_ = false;
  bool shutdown_ = false;
  bool publish_deferred_ = false;
  bool publish_dirty_ = false;
  bool last_publish_ok_ = false;
  std::string sent_payload_;
  int next_sgid_ = kSceneGraphRootSgid + 1;
  int next_id_ = 1;
  std::vector<Model3D> models_;
  std::vector<int> pending_retired_;
  std::vector<int> last_retired_;
  std::string last_payload_;
  int last_send_rc_ = 0;
};

// Real OpenVR build: vr::VR_GetGenericInterface("IVRMailbox_002"). Stub returns nullptr.
IVRMailbox* openvr_mailbox_interface();

bool is_scenegraph_overlay_key(const std::string& key);

}  // namespace sf
