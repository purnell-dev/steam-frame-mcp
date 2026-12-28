#include "sf_overlay_tex.hpp"

#include <cstdlib>
#include <filesystem>

namespace sf {

std::string overlay_texture_dir() {
  if (const char* runtime = std::getenv("XDG_RUNTIME_DIR")) {
    return (std::filesystem::path(runtime) / "steam-frame-mcp" / "overlay-tex").string();
  }
  return "/tmp/steam-frame-mcp/overlay-tex";
}

std::string overlay_texture_png_path(const std::string& key, long pid, std::uint64_t seq) {
  std::string safe;
  for (char c : key) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_';
    safe.push_back(ok ? c : '_');
  }
  const std::string name =
      std::to_string(pid) + "_" + safe + "_" + std::to_string(seq) + ".png";
  return (std::filesystem::path(overlay_texture_dir()) / name).string();
}

std::vector<std::string> OverlayTextureFiles::commit(const std::string& path) {
  std::vector<std::string> stale;
  if (!previous_.empty() && previous_ != path && previous_ != current_) stale.push_back(previous_);
  previous_ = current_;
  current_ = path;
  return stale;
}

std::vector<std::string> OverlayTextureFiles::release_all() {
  std::vector<std::string> all;
  if (!previous_.empty()) all.push_back(previous_);
  if (!current_.empty() && current_ != previous_) all.push_back(current_);
  previous_.clear();
  current_.clear();
  return all;
}

}  // namespace sf
