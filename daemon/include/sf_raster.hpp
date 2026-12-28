#pragma once

#include "sf_math.hpp"
#include "sf_vr.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace sf {

struct Color {
  uint8_t r = 255, g = 255, b = 255, a = 255;
};

class Canvas {
 public:
  Canvas(int width, int height);
  int width() const { return width_; }
  int height() const { return height_; }
  OverlayTexture texture() const;
  void clear(Color c);
  void set_clip(int x, int y, int w, int h);
  void clear_clip();
  void set_pixel(int x, int y, Color c);
  void blend_pixel(int x, int y, Color c);
  void fill_rect(int x, int y, int w, int h, Color c);
  void fill_round_rect(int x, int y, int w, int h, int radius, Color c);
  void fill_circle(int cx, int cy, int radius, Color c);
  void stroke_circle(int cx, int cy, int radius, int thickness, Color c);
  void draw_line(int x0, int y0, int x1, int y1, Color c);
  void draw_text(int x, int y, const std::string& text, Color c, int scale = 2);
  int text_width(const std::string& text, int scale = 2) const;

 private:
  bool in_clip(int x, int y) const;

  int width_;
  int height_;
  std::vector<uint8_t> rgba_;
  bool clip_ = false;
  int clip_x0_ = 0;
  int clip_y0_ = 0;
  int clip_x1_ = 0;
  int clip_y1_ = 0;
};

std::string sanitize_overlay_text(const std::string& text);
OverlayTexture render_cursor_orb(int size = 320, const std::string& status = "",
                                 float marquee_elapsed_s = 0.f);
std::string cursor_label();
// Runtime agent name for the cursor name pill (empty clears back to env/default).
void set_cursor_label(const std::string& label);
std::string sanitize_cursor_status(const std::string& status);
std::string format_cursor_label(const std::string& status = "");
constexpr int kCalloutCanvasW = 960;
constexpr int kCalloutMinH = 480;
constexpr int kCalloutMaxH = 1024;
constexpr int kCalloutMaxVisibleLines = 16;
constexpr int kCalloutBodyPx = 28;
constexpr int kCalloutScrollColW = 16;
constexpr int kCalloutMinThumbH = 24;

struct CalloutMetrics {
  int canvas_w = kCalloutCanvasW;
  int canvas_h = kCalloutMinH;
  int body_x = 52;
  int body_y = 0;
  int body_w = 0;
  int body_h = 0;
  int text_w = 0;
  int line_h = 36;
  int content_h = 0;
  int max_scroll = 0;
  int scroll_offset = 0;
  bool overflowing = false;
  float thumb_frac = 1.f;
  float thumb_t = 0.f;
  int track_x = 0;
  int track_y = 0;
  int track_w = 6;
  int track_h = 0;
  int thumb_y = 0;
  int thumb_h = 0;
  std::vector<std::string> lines;
};

std::string sanitize_callout_text(const std::string& text);
std::vector<std::string> wrap_callout_text(const std::string& text, int max_width_px,
                                           int body_px = kCalloutBodyPx);
int clamp_callout_scroll(int scroll_offset, int max_scroll);
CalloutMetrics measure_callout(const std::string& title, const std::string& body,
                               const std::string& badge, int scroll_offset = 0);
OverlayTexture render_callout(const std::string& title, const std::string& body,
                              const std::string& badge, Color accent, int scroll_offset = 0);
OverlayTexture render_primitive(const std::string& kind, Color color);

constexpr const char* kCursorLabelSep = " - ";
constexpr float kCursorMarqueePauseS = 0.7f;
constexpr float kCursorMarqueePxPerS = 40.f;
constexpr const char* kCursorBubblesOverlayKey = "steam.frame.mcp.cursor_bubbles";
constexpr int kBubbleMaxVisible = 3;
constexpr int kBubbleWrapChars = 36;
constexpr int kBubbleMaxLines = 4;
// Wider canvas than the original 512 px so the enlarged primary bubble can keep
// typical status phrases on one line. Overlay width in meters scales with it, so
// one canvas pixel covers the same world distance as before.
constexpr int kBubbleCanvasW = 1280;
constexpr int kBubbleCanvasH = 640;
constexpr float kBubbleTtlReplyS = 12.f;
constexpr float kBubbleTtlThoughtS = 5.f;
constexpr float kBubbleTtlTypingS = 15.f;
constexpr float kBubbleFadeS = 0.8f;
// Horizontal offset from the cursor overlay center to the primary bubble's tail
// tip. The visible pointer arrow sits left of the overlay center and ends near
// +0.01 m, so the tail lands just beside the arrow body without overlapping it.
constexpr float kBubbleTailAnchorXM = 0.020f;
// Primary bubble vertical center relative to the cursor overlay center.
constexpr float kBubblePrimaryCenterYM = 0.0f;
// Tail length of the primary bubble, canvas px (kept in sync with the rasterizer).
constexpr int kBubblePrimaryTailPx = 22;
constexpr int kBubbleLeftPadPx = 40;
// Style C corner radius of the primary bubble (rounded rect, not a capsule).
constexpr int kBubblePrimaryRadiusPx = 26;
// Vertical gap between stacked bubbles, canvas px.
constexpr int kBubbleStackGapPx = 8;
constexpr float kBubbleFollowHz = 12.f;
constexpr float kBubbleCanvasScale = static_cast<float>(kBubbleCanvasW) / 512.f;
constexpr float kBubbleWidthPerMeter = 0.24f * kBubbleCanvasScale;
constexpr float kBubbleWidthMinM = 0.22f * kBubbleCanvasScale;
constexpr float kBubbleWidthMaxM = 0.55f * kBubbleCanvasScale;

inline bool is_bubble_kind(const std::string& kind) {
  return kind == "reply" || kind == "thought" || kind == "typing";
}

inline float bubble_default_ttl_s(const std::string& kind) {
  if (kind == "thought") return kBubbleTtlThoughtS;
  if (kind == "typing") return kBubbleTtlTypingS;
  return kBubbleTtlReplyS;
}

inline float bubble_fade_alpha(float remaining_s, float fade_s = kBubbleFadeS) {
  if (remaining_s <= 0.f) return 0.f;
  if (remaining_s >= fade_s) return 1.f;
  return remaining_s / fade_s;
}

inline float bubble_overlay_width_m(float dist_to_hmd) {
  return clampf(dist_to_hmd * kBubbleWidthPerMeter, kBubbleWidthMinM, kBubbleWidthMaxM);
}

struct BubbleDrawItem {
  std::string text;
  std::string kind;  // reply, thought, typing
  bool newest = false;
  float dim = 1.f;
};

struct BubbleLayout {
  int x = 0, y = 0, w = 0, h = 0;
  int pad_x = 0, pad_y = 0;
  int font_px = 22;
  bool bold = true;
  std::vector<std::string> lines;
  std::string kind;
  bool newest = false;
  float dim = 1.f;
  int stack_index = 0;  // 0 = newest (primary), 1 = 2nd newest, 2 = 3rd newest
  Color fill{};
  Color border{};
  Color text{};
};

struct CursorPillLayout {
  int size = 0;
  int text_px = 0;
  int pad_x = 0;
  int pad_y = 0;
  int max_pill_w = 0;
  int pill_x = 0;
  int pill_y = 0;
  int pill_w = 0;
  int pill_h = 0;
  int prefix_w = 0;
  int status_w = 0;
  int status_x = 0;
  int status_window_w = 0;
  int overflow_px = 0;
  bool marquee = false;
  std::string prefix;
  std::string status;
};

std::vector<std::string> wrap_bubble_text(const std::string& text, int max_chars = kBubbleWrapChars,
                                          int max_lines = kBubbleMaxLines);
std::vector<std::string> wrap_bubble_text_to_width(const std::string& text, int max_width_px,
                                                   int font_px, bool bold,
                                                   int max_lines = kBubbleMaxLines);
std::vector<BubbleLayout> layout_cursor_bubbles(const std::vector<BubbleDrawItem>& items,
                                                int width = kBubbleCanvasW,
                                                int height = kBubbleCanvasH);
OverlayTexture render_cursor_bubbles(const std::vector<BubbleDrawItem>& items,
                                     int width = kBubbleCanvasW, int height = kBubbleCanvasH);
CursorPillLayout cursor_pill_layout(int size, const std::string& status);
float cursor_marquee_offset_px(float elapsed_s, int overflow_px);

}  // namespace sf
