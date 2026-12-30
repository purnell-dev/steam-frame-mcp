#include "sf_rpc.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace sf {

std::string default_socket_path() {
  if (const char* env = std::getenv("STEAM_FRAME_MCP_VR_SOCK")) {
    return env;
  }
  if (const char* runtime = std::getenv("XDG_RUNTIME_DIR")) {
    return std::string(runtime) + "/steam-frame-mcp-vr.sock";
  }
  return "/tmp/steam-frame-mcp-vr.sock";
}

RpcServer::RpcServer(Scene* scene, std::string socket_path)
    : scene_(scene), socket_path_(std::move(socket_path)) {}

RpcServer::~RpcServer() {
  request_stop();
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
  if (!socket_path_.empty()) {
    unlink(socket_path_.c_str());
  }
}

bool RpcServer::start(std::string* error) {
  unlink(socket_path_.c_str());
  listen_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    if (error) *error = "socket() failed";
    return false;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (socket_path_.size() >= sizeof(addr.sun_path)) {
    if (error) *error = "socket path too long";
    return false;
  }
  std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path_.c_str());
  if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    if (error) *error = std::string("bind failed: ") + std::strerror(errno);
    return false;
  }
  chmod(socket_path_.c_str(), 0600);
  if (listen(listen_fd_, 8) < 0) {
    if (error) *error = "listen failed";
    return false;
  }
  running_ = true;
  return true;
}

void RpcServer::request_stop() { running_ = false; }

Json RpcServer::dispatch(const Json& request) {
  const Json id = request.has("id") ? request.at("id") : Json(nullptr);
  if (!request.is_object() || !request.at("method").is_string()) {
    return json_rpc_error(id, -32600, "invalid request");
  }
  const std::string method = request.at("method").as_string();
  const Json params = request.has("params") ? request.at("params") : Json::object();

  if (method == "ping" || method == "health") {
    return json_rpc_result(id, scene_->ping());
  }
  if (method == "get_spatial_state") {
    return json_rpc_result(id, scene_->spatial_state());
  }
  if (method == "capture_headset_view") {
    return json_rpc_result(id, scene_->capture_headset_view(params));
  }
  if (method == "capture_vr_screenshot") {
    return json_rpc_result(id, scene_->capture_vr_screenshot(params));
  }
  if (method == "cursor_glide") {
    return json_rpc_result(id, scene_->cursor_glide(params));
  }
  if (method == "cursor_hide") {
    return json_rpc_result(id, scene_->cursor_hide());
  }
  if (method == "cursor_bubble") {
    return json_rpc_result(id, scene_->cursor_bubble(params));
  }
  if (method == "cursor_set_label") {
    return json_rpc_result(id, scene_->cursor_set_label(params));
  }
  if (method == "cursor_state") {
    return json_rpc_result(id, scene_->cursor_state());
  }
  if (method == "stage_point") {
    return json_rpc_result(id, scene_->stage_point(params));
  }
  if (method == "draw_callout") {
    return json_rpc_result(id, scene_->draw_callout(params));
  }
  if (method == "scroll_callout") {
    return json_rpc_result(id, scene_->scroll_callout(params));
  }
  if (method == "draw_3d_object") {
    return json_rpc_result(id, scene_->draw_3d_object(params));
  }
  if (method == "clear_drawings") {
    return json_rpc_result(id, scene_->clear_drawings(params));
  }
  if (method == "spawn_3d_model" || method == "spawn_3d_object") {
    return json_rpc_result(id, scene_->spawn_3d_model(params));
  }
  if (method == "update_3d_model") {
    return json_rpc_result(id, scene_->update_3d_model(params));
  }
  if (method == "remove_3d_model") {
    return json_rpc_result(id, scene_->remove_3d_model(params));
  }
  if (method == "clear_3d_models") {
    return json_rpc_result(id, scene_->clear_3d_models(params));
  }
  if (method == "list_3d_models") {
    return json_rpc_result(id, scene_->list_3d_models());
  }
  if (method == "trigger_haptic") {
    return json_rpc_result(id, scene_->trigger_haptic(params));
  }
  if (method == "show_toast") {
    return json_rpc_result(id, scene_->show_toast(params));
  }
  if (method == "mark_surface") {
    return json_rpc_result(id, scene_->mark_surface(params));
  }
  if (method == "remove_surface") {
    return json_rpc_result(id, scene_->remove_surface(params));
  }
  if (method == "set_resting_surface") {
    return json_rpc_result(id, scene_->set_resting_surface(params));
  }
  if (method == "list_surfaces") {
    return json_rpc_result(id, scene_->list_surfaces());
  }
  if (method == "show_surface_outline") {
    return json_rpc_result(id, scene_->show_surface_outline_for(params));
  }
  if (method == "set_surface_color") {
    return json_rpc_result(id, scene_->set_surface_color(params));
  }
  if (method == "toggle_surfaces_hidden") {
    return json_rpc_result(id, scene_->toggle_surfaces_hidden(params));
  }
  if (method == "apply_impulse") {
    return json_rpc_result(id, scene_->apply_impulse(params));
  }
  if (method == "set_object_physics") {
    return json_rpc_result(id, scene_->set_object_physics(params));
  }
  if (method == "set_frozen" || method == "freeze" || method == "unfreeze") {
    Json p = params;
    if (!p.has("frozen")) {
      p.set("frozen", Json(method != "unfreeze"));
    }
    return json_rpc_result(id, scene_->set_frozen(p));
  }
  if (method == "list_frozen") {
    return json_rpc_result(id, scene_->list_frozen());
  }
  return json_rpc_error(id, -32601, "method not found: " + method);
}

void RpcServer::handle_client(int fd) {
  std::string buf;
  char tmp[1024];
  while (running_) {
    const ssize_t n = read(fd, tmp, sizeof(tmp));
    if (n <= 0) break;
    buf.append(tmp, static_cast<size_t>(n));
    size_t nl;
    while ((nl = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      if (line.empty()) continue;
      std::string err;
      Json req = Json::parse(line, &err);
      Json resp;
      if (!err.empty() && req.is_null()) {
        resp = json_rpc_error(Json(nullptr), -32700, err);
      } else {
        resp = dispatch(req);
      }
      std::string out = resp.dump();
      out.push_back('\n');
      if (write(fd, out.data(), out.size()) < 0) {
        return;
      }
    }
  }
}

void RpcServer::serve_forever() {
  // After serving a client, wait briefly for a follow-up request before ticking, so
  // deferred work (e.g. cursor bubble raster) does not block the next RPC in a burst.
  constexpr int kTickMs = 16;
  constexpr int kFollowUpGraceMs = 8;
  bool served = false;
  auto last_tick = std::chrono::steady_clock::now();
  while (running_) {
    pollfd pfd{};
    pfd.fd = listen_fd_;
    pfd.events = POLLIN;
    const int pr = poll(&pfd, 1, served ? kFollowUpGraceMs : kTickMs);
    served = false;
    if (pr > 0) {
      const int client = accept(listen_fd_, nullptr, nullptr);
      if (client >= 0) {
        handle_client(client);
        close(client);
        served = true;
        // Never starve the tick: a steady stream of requests still ticks every ~16 ms.
        if (std::chrono::steady_clock::now() - last_tick < std::chrono::milliseconds(kTickMs)) {
          continue;
        }
      }
    }
    scene_->tick();
    last_tick = std::chrono::steady_clock::now();
  }
}

}  // namespace sf
