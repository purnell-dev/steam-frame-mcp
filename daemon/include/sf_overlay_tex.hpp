#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sf {

// Directory holding per-upload overlay PNGs consumed by SetOverlayFromFile.
std::string overlay_texture_dir();

// Unique PNG path for one upload: <dir>/<pid>_<safe key>_<seq>.png.
// `seq` must increase on every upload so SteamVR's path-keyed file texture
// cache never serves a stale image (the old scheme alternated only 2 paths).
std::string overlay_texture_png_path(const std::string& key, long pid, std::uint64_t seq);

// Tracks the files written for one overlay. Keeps the current upload plus one
// previous upload on disk (1-file lag, in case the compositor still reads the
// prior file) and returns older files that are safe to unlink.
class OverlayTextureFiles {
 public:
  // Next unique sequence number for this overlay.
  std::uint64_t next_seq() { return seq_++; }
  // Record a successfully uploaded path; returns paths that may now be unlinked.
  std::vector<std::string> commit(const std::string& path);
  // Forget a failed upload path (caller unlinks it).
  // All tracked paths, for cleanup on destroy/shutdown.
  std::vector<std::string> release_all();
  const std::string& current() const { return current_; }
  const std::string& previous() const { return previous_; }

 private:
  std::uint64_t seq_ = 0;
  std::string current_;
  std::string previous_;
};

}  // namespace sf
