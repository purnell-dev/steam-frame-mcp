#include "sf_raster.hpp"

#include "sf_font.hpp"
#include "sf_math.hpp"
#include "sf_type.hpp"
#include "sf_xcursor.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace sf {

Canvas::Canvas(int width, int height) : width_(width), height_(height) {
  rgba_.assign(static_cast<size_t>(width * height * 4), 0);
}

OverlayTexture Canvas::texture() const {
  OverlayTexture t;
  t.width = width_;
  t.height = height_;
  t.rgba = rgba_;
  return t;
}

void Canvas::clear(Color c) {
  for (int i = 0; i < width_ * height_; ++i) {
    rgba_[i * 4 + 0] = c.r;
    rgba_[i * 4 + 1] = c.g;
    rgba_[i * 4 + 2] = c.b;
    rgba_[i * 4 + 3] = c.a;
  }
}

void Canvas::set_clip(int x, int y, int w, int h) {
  clip_ = true;
  clip_x0_ = x;
  clip_y0_ = y;
  clip_x1_ = x + w;
  clip_y1_ = y + h;
  if (clip_x0_ > clip_x1_) std::swap(clip_x0_, clip_x1_);
  if (clip_y0_ > clip_y1_) std::swap(clip_y0_, clip_y1_);
}

void Canvas::clear_clip() { clip_ = false; }

bool Canvas::in_clip(int x, int y) const {
  if (x < 0 || y < 0 || x >= width_ || y >= height_) return false;
  if (clip_ && (x < clip_x0_ || y < clip_y0_ || x >= clip_x1_ || y >= clip_y1_)) return false;
  return true;
}

void Canvas::set_pixel(int x, int y, Color c) {
  if (!in_clip(x, y)) return;
  const int i = (y * width_ + x) * 4;
  rgba_[i + 0] = c.r;
  rgba_[i + 1] = c.g;
  rgba_[i + 2] = c.b;
  rgba_[i + 3] = c.a;
}

void Canvas::blend_pixel(int x, int y, Color c) {
  if (!in_clip(x, y)) return;
  const int i = (y * width_ + x) * 4;
  const float src_a = c.a / 255.f;
  const float dst_a = rgba_[i + 3] / 255.f;
  const float out_a = src_a + dst_a * (1.f - src_a);
  if (out_a <= 1e-6f) {
    rgba_[i + 0] = 0;
    rgba_[i + 1] = 0;
    rgba_[i + 2] = 0;
    rgba_[i + 3] = 0;
    return;
  }
  // Straight (non-premultiplied) RGBA for SetOverlayRaw. Premultiplying here would
  // darken overlays a second time in the SteamVR compositor.
  auto mix = [&](uint8_t src, uint8_t dst) {
    const float out = (src * src_a + dst * dst_a * (1.f - src_a)) / out_a;
    return static_cast<uint8_t>(clampf(out, 0.f, 255.f) + 0.5f);
  };
  rgba_[i + 0] = mix(c.r, rgba_[i + 0]);
  rgba_[i + 1] = mix(c.g, rgba_[i + 1]);
  rgba_[i + 2] = mix(c.b, rgba_[i + 2]);
  rgba_[i + 3] = static_cast<uint8_t>(clampf(out_a * 255.f, 0.f, 255.f) + 0.5f);
}

void Canvas::fill_rect(int x, int y, int w, int h, Color c) {
  for (int yy = y; yy < y + h; ++yy) {
    for (int xx = x; xx < x + w; ++xx) {
      blend_pixel(xx, yy, c);
    }
  }
}

void Canvas::fill_round_rect(int x, int y, int w, int h, int radius, Color c) {
  radius = std::max(0, std::min(radius, std::min(w, h) / 2));
  for (int yy = 0; yy < h; ++yy) {
    for (int xx = 0; xx < w; ++xx) {
      const int px = x + xx;
      const int py = y + yy;
      bool inside = true;
      auto corner = [&](int cx, int cy) {
        const int dx = px - cx;
        const int dy = py - cy;
        return dx * dx + dy * dy <= radius * radius;
      };
      if (xx < radius && yy < radius) inside = corner(x + radius, y + radius);
      else if (xx >= w - radius && yy < radius) inside = corner(x + w - radius - 1, y + radius);
      else if (xx < radius && yy >= h - radius) inside = corner(x + radius, y + h - radius - 1);
      else if (xx >= w - radius && yy >= h - radius)
        inside = corner(x + w - radius - 1, y + h - radius - 1);
      if (inside) blend_pixel(px, py, c);
    }
  }
}

void Canvas::fill_circle(int cx, int cy, int radius, Color c) {
  const int r2 = radius * radius;
  for (int y = -radius; y <= radius; ++y) {
    for (int x = -radius; x <= radius; ++x) {
      if (x * x + y * y <= r2) blend_pixel(cx + x, cy + y, c);
    }
  }
}

void Canvas::stroke_circle(int cx, int cy, int radius, int thickness, Color c) {
  const int r_out = radius;
  const int r_in = std::max(0, radius - thickness);
  const int o2 = r_out * r_out;
  const int i2 = r_in * r_in;
  for (int y = -r_out; y <= r_out; ++y) {
    for (int x = -r_out; x <= r_out; ++x) {
      const int d = x * x + y * y;
      if (d <= o2 && d >= i2) blend_pixel(cx + x, cy + y, c);
    }
  }
}

void Canvas::draw_line(int x0, int y0, int x1, int y1, Color c) {
  int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  while (true) {
    blend_pixel(x0, y0, c);
    if (x0 == x1 && y0 == y1) break;
    const int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

int Canvas::text_width(const std::string& text, int scale) const {
  return static_cast<int>(sanitize_overlay_text(text).size()) * 6 * scale;
}

void Canvas::draw_text(int x, int y, const std::string& text, Color c, int scale) {
  int cx = x;
  for (unsigned char ch : sanitize_overlay_text(text)) {
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t* glyph = kFont5x7[ch - 32];
    for (int row = 0; row < 7; ++row) {
      for (int col = 0; col < 5; ++col) {
        if (glyph[row] & (1 << (4 - col))) {
          fill_rect(cx + col * scale, y + row * scale, scale, scale, c);
        }
      }
    }
    cx += 6 * scale;
  }
}

std::string sanitize_overlay_text(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  const auto* p = reinterpret_cast<const unsigned char*>(text.data());
  const auto* end = p + text.size();
  while (p < end) {
    const unsigned char c = *p;
    if (c < 0x80) {
      if (c == '\t') {
        out.push_back(' ');
      } else if (c == '\n' || (c >= 32 && c <= 126)) {
        out.push_back(static_cast<char>(c));
      }
      ++p;
      continue;
    }
    uint32_t cp = 0;
    int extra = 0;
    if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      extra = 2;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07;
      extra = 3;
    } else {
      ++p;
      continue;
    }
    bool ok = p + extra < end;
    for (int i = 1; ok && i <= extra; ++i) {
      if ((p[i] & 0xC0) != 0x80) ok = false;
      else cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (!ok) {
      ++p;
      continue;
    }
    p += 1 + extra;
    switch (cp) {
      case 0x00B7:  // middle dot
      case 0x2010:
      case 0x2011:
      case 0x2012:
      case 0x2013:  // en dash
      case 0x2014:  // em dash
      case 0x2212:
        out.push_back('-');
        break;
      case 0x2026:
        out += "...";
        break;
      case 0x2018:
      case 0x2019:
      case 0x201A:
        out.push_back('\'');
        break;
      case 0x201C:
      case 0x201D:
      case 0x201E:
        out.push_back('"');
        break;
      case 0x2022:
        out.push_back('*');
        break;
      case 0x00A0:
        out.push_back(' ');
        break;
      default:
        if (cp > 127) out.push_back('?');
        break;
    }
  }
  return out;
}

namespace {
std::mutex g_cursor_label_mu;
std::string g_cursor_label_override;
}  // namespace

void set_cursor_label(const std::string& label) {
  std::string cleaned = sanitize_overlay_text(label);
  // The name pill is name-only: never carry a " - <status>" suffix.
  const size_t sep = cleaned.find(kCursorLabelSep);
  if (sep != std::string::npos) cleaned = cleaned.substr(0, sep);
  while (!cleaned.empty() && cleaned.back() == ' ') cleaned.pop_back();
  if (cleaned.size() > 32) cleaned.resize(32);
  std::lock_guard<std::mutex> lock(g_cursor_label_mu);
  g_cursor_label_override = cleaned;
}

std::string cursor_label() {
  {
    std::lock_guard<std::mutex> lock(g_cursor_label_mu);
    if (!g_cursor_label_override.empty()) return g_cursor_label_override;
  }
  if (const char* env = std::getenv("SF_CURSOR_LABEL")) {
    const std::string cleaned = sanitize_overlay_text(env);
    if (!cleaned.empty()) return cleaned;
  }
  return "MCP";
}

std::string sanitize_cursor_status(const std::string& status) {
  std::string out;
  for (unsigned char c : sanitize_overlay_text(status)) {
    if (std::isalnum(c) || c == ' ' || c == '-' || c == '_') {
      out.push_back(static_cast<char>(c));
    }
  }
  while (!out.empty() && out.front() == ' ') out.erase(out.begin());
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string format_cursor_label(const std::string& status) {
  // The pill under the cursor shows only the agent name; status belongs in the
  // speech bubbles. The status argument is kept for API compatibility.
  (void)status;
  return cursor_label();
}

// Arrow bottom-left tip and pill gap on the 320 px cursor canvas (cursor_grok.png).
constexpr int kCursorPillTuckTipX = 52;
constexpr int kCursorPillTuckTipY = 214;
constexpr int kCursorPillTuckGapX = 14;

CursorPillLayout cursor_pill_layout(int size, const std::string& status) {
  CursorPillLayout L;
  L.size = std::max(32, size);
  type_init();
  // Name-only pill: status text is never appended (it goes to speech bubbles).
  (void)status;
  L.status.clear();
  const std::string base = cursor_label();
  L.prefix = base;
  L.text_px = L.size >= 280 ? 32 : (L.size >= 160 ? 20 : 13);
  L.max_pill_w = L.size - 16;
  L.pad_x = std::max(8, L.size / 28);
  L.pad_y = std::max(5, L.size / 48);
  const int min_px = L.size >= 280 ? 18 : (L.size >= 160 ? 14 : 11);
  const std::string full = L.prefix + L.status;
  while (L.text_px > min_px &&
         type_text_width(full, L.text_px, true) + L.pad_x * 2 > L.max_pill_w) {
    L.text_px -= 1;
  }
  L.prefix_w = type_text_width(L.prefix, L.text_px, true);
  L.status_w = type_text_width(L.status, L.text_px, true);
  const int th = type_line_height(L.text_px, true);
  L.pill_h = th + L.pad_y * 2;
  const int inner_max = std::max(0, L.max_pill_w - L.pad_x * 2);
  const int full_w = L.prefix_w + L.status_w;
  if (full_w <= inner_max) {
    L.marquee = false;
    L.overflow_px = 0;
    L.pill_w = std::min(L.max_pill_w, full_w + L.pad_x * 2);
    L.status_window_w = L.status_w;
  } else {
    L.marquee = !L.status.empty();
    L.pill_w = L.max_pill_w;
    L.status_window_w = std::max(0, inner_max - L.prefix_w);
    L.overflow_px = std::max(0, L.status_w - L.status_window_w);
  }
  // Tucked name pill (approved mockup, 320 px canvas): the pill's top edge sits
  // on the arrow's bottom-left tip row (tip at (52, 214)), and its left edge is
  // anchored 14 px right of that tip (pill_x = 66). The pill grows to the right
  // as the agent name gets longer; it is never re-centered. Scaled with size.
  const auto scaled = [&](int px_at_320) { return (px_at_320 * L.size + 160) / 320; };
  L.pill_x = scaled(kCursorPillTuckTipX + kCursorPillTuckGapX);
  L.pill_y = scaled(kCursorPillTuckTipY);
  // Keep the pill (plus its 1 px outline) inside the texture's right edge with
  // the same 8 px margin the old bottom-centered pill kept.
  const int right_limit = L.size - scaled(8) - 1;
  const int tucked_max_w = std::max(1, right_limit - L.pill_x);
  if (L.pill_w > tucked_max_w) {
    // Longer names shrink (below the usual minimum if needed) until the whole
    // name fits to the right of the anchor instead of being clipped.
    const int fit_floor_px = std::max(6, L.size / 40);
    while (L.text_px > fit_floor_px &&
           type_text_width(full, L.text_px, true) + L.pad_x * 2 > tucked_max_w) {
      L.text_px -= 1;
    }
    L.prefix_w = type_text_width(L.prefix, L.text_px, true);
    L.status_w = type_text_width(L.status, L.text_px, true);
    L.pill_h = type_line_height(L.text_px, true) + L.pad_y * 2;
    L.pill_w = std::min(tucked_max_w, L.prefix_w + L.status_w + L.pad_x * 2);
  }
  L.max_pill_w = tucked_max_w;
  L.status_x = L.pill_x + L.pad_x + L.prefix_w;
  return L;
}

float cursor_marquee_offset_px(float elapsed_s, int overflow_px) {
  if (overflow_px <= 0) return 0.f;
  const float travel = static_cast<float>(overflow_px) / kCursorMarqueePxPerS;
  const float cycle = 2.f * (kCursorMarqueePauseS + travel);
  if (cycle <= 1e-6f) return 0.f;
  float t = std::fmod(std::max(0.f, elapsed_s), cycle);
  if (t < 0.f) t += cycle;
  if (t < kCursorMarqueePauseS) return 0.f;
  t -= kCursorMarqueePauseS;
  if (t < travel) return t * kCursorMarqueePxPerS;
  t -= travel;
  if (t < kCursorMarqueePauseS) return static_cast<float>(overflow_px);
  t -= kCursorMarqueePauseS;
  return std::max(0.f, static_cast<float>(overflow_px) - t * kCursorMarqueePxPerS);
}

namespace {

void blit_bilinear(Canvas& canvas, const OverlayTexture& src, int dst_x, int dst_y, int dst_w,
                   int dst_h) {
  if (src.width <= 0 || src.height <= 0 || dst_w <= 0 || dst_h <= 0) return;
  for (int y = 0; y < dst_h; ++y) {
    const float v = (static_cast<float>(y) + 0.5f) * static_cast<float>(src.height) /
                        static_cast<float>(dst_h) -
                    0.5f;
    const int y0 = std::max(0, std::min(src.height - 1, static_cast<int>(std::floor(v))));
    const int y1 = std::min(src.height - 1, y0 + 1);
    const float fy = clampf(v - static_cast<float>(y0), 0.f, 1.f);
    for (int x = 0; x < dst_w; ++x) {
      const float u = (static_cast<float>(x) + 0.5f) * static_cast<float>(src.width) /
                          static_cast<float>(dst_w) -
                      0.5f;
      const int x0 = std::max(0, std::min(src.width - 1, static_cast<int>(std::floor(u))));
      const int x1 = std::min(src.width - 1, x0 + 1);
      const float fx = clampf(u - static_cast<float>(x0), 0.f, 1.f);
      auto sample = [&](int sx, int sy, int channel) {
        return static_cast<float>(src.rgba[(sy * src.width + sx) * 4 + channel]);
      };
      Color c;
      for (int ch = 0; ch < 4; ++ch) {
        const float top = sample(x0, y0, ch) * (1.f - fx) + sample(x1, y0, ch) * fx;
        const float bot = sample(x0, y1, ch) * (1.f - fx) + sample(x1, y1, ch) * fx;
        const float value = top * (1.f - fy) + bot * fy;
        const uint8_t packed = static_cast<uint8_t>(clampf(value, 0.f, 255.f) + 0.5f);
        if (ch == 0) c.r = packed;
        if (ch == 1) c.g = packed;
        if (ch == 2) c.b = packed;
        if (ch == 3) c.a = packed;
      }
      if (c.a > 0) canvas.blend_pixel(dst_x + x, dst_y + y, c);
    }
  }
}

bool point_in_poly(float x, float y, const float* pts, int n) {
  bool inside = false;
  for (int i = 0, j = n - 1; i < n; j = i++) {
    const float xi = pts[i * 2], yi = pts[i * 2 + 1];
    const float xj = pts[j * 2], yj = pts[j * 2 + 1];
    const bool intersect = ((yi > y) != (yj > y)) &&
                           (x < (xj - xi) * (y - yi) / ((yj - yi) + 1e-6f) + xi);
    if (intersect) inside = !inside;
  }
  return inside;
}

OverlayTexture fallback_breeze_pointer(int size) {
  Canvas c(size, size);
  c.clear({0, 0, 0, 0});
  const float s = static_cast<float>(size);
  // Classic left_ptr silhouette: tip at upper left, tail toward lower right.
  const float poly[] = {
      0.10f * s, 0.08f * s, 0.10f * s, 0.70f * s, 0.28f * s, 0.54f * s, 0.40f * s, 0.86f * s,
      0.52f * s, 0.80f * s, 0.38f * s, 0.48f * s, 0.62f * s, 0.48f * s,
  };
  const int n = 7;
  const Color fill{28, 30, 36, 245};
  const Color outline{255, 255, 255, 255};
  const int stroke = std::max(2, size / 28);
  for (int y = 0; y < size; ++y) {
    for (int x = 0; x < size; ++x) {
      const float px = static_cast<float>(x) + 0.5f;
      const float py = static_cast<float>(y) + 0.5f;
      if (point_in_poly(px, py, poly, n)) {
        c.set_pixel(x, y, fill);
        continue;
      }
      bool near = false;
      for (int oy = -stroke; oy <= stroke && !near; ++oy) {
        for (int ox = -stroke; ox <= stroke; ++ox) {
          if (ox * ox + oy * oy > stroke * stroke) continue;
          if (point_in_poly(px + static_cast<float>(ox), py + static_cast<float>(oy), poly, n)) {
            near = true;
            break;
          }
        }
      }
      if (near) c.set_pixel(x, y, outline);
    }
  }
  return c.texture();
}

}  // namespace

OverlayTexture render_cursor_orb(int size, const std::string& status, float marquee_elapsed_s) {
  if (size < 32) size = 32;
  type_init();
  Canvas canvas(size, size);
  canvas.clear({0, 0, 0, 0});

  OverlayTexture pointer;
  XcursorImage loaded;
  if (load_system_cursor(&loaded, nullptr)) {
    pointer = std::move(loaded.texture);
  } else {
    pointer = fallback_breeze_pointer(std::max(64, size * 3 / 4));
  }

  const CursorPillLayout pill = cursor_pill_layout(size, status);
  const bool has_label = !pill.prefix.empty();
  // Arrow placement keeps the pre-tuck label band, derived from the pill height
  // the name would have had in the old bottom-centered layout, so the arrow
  // (and its tip) never moves because of the tucked pill or its text shrink.
  int band_text_px = size >= 280 ? 32 : (size >= 160 ? 20 : 13);
  {
    const int legacy_max_pill_w = size - 16;
    const int legacy_min_px = size >= 280 ? 18 : (size >= 160 ? 14 : 11);
    while (band_text_px > legacy_min_px &&
           type_text_width(pill.prefix + pill.status, band_text_px, true) + pill.pad_x * 2 >
               legacy_max_pill_w) {
      band_text_px -= 1;
    }
  }
  const int label_band =
      has_label ? std::max(24, type_line_height(band_text_px, true) + pill.pad_y * 2 + 10) : 0;
  const int avail_h = std::max(8, size - label_band - 8);
  const int avail_w = size - 12;
  float scale = std::min(static_cast<float>(avail_w) / static_cast<float>(std::max(1, pointer.width)),
                         static_cast<float>(avail_h) / static_cast<float>(std::max(1, pointer.height)));
  if (pointer.width == size * 4 / 5 && pointer.height <= avail_h) {
    scale = 1.f;
  }
  const int dst_w = std::max(1, static_cast<int>(pointer.width * scale + 0.5f));
  const int dst_h = std::max(1, static_cast<int>(pointer.height * scale + 0.5f));
  const int dst_x = std::max(4, (size - dst_w) / 2 - size / 16);
  const int dst_y = 6;
  blit_bilinear(canvas, pointer, dst_x, dst_y, dst_w, dst_h);

  if (has_label) {
    canvas.fill_round_rect(pill.pill_x - 1, pill.pill_y - 1, pill.pill_w + 2, pill.pill_h + 2,
                           pill.pill_h / 2 + 1, {84, 105, 130, 255});
    canvas.fill_round_rect(pill.pill_x, pill.pill_y, pill.pill_w, pill.pill_h, pill.pill_h / 2,
                           {23, 29, 37, 235});
    const Color label_color{242, 245, 249, 255};
    const int text_y = pill.pill_y + pill.pad_y;
    canvas.set_clip(pill.pill_x + pill.pad_x, pill.pill_y, pill.pill_w - pill.pad_x * 2, pill.pill_h);
    if (!pill.marquee) {
      type_draw_text(canvas, pill.pill_x + pill.pad_x, text_y, pill.prefix + pill.status, label_color,
                     pill.text_px, true);
    } else {
      type_draw_text(canvas, pill.pill_x + pill.pad_x, text_y, pill.prefix, label_color, pill.text_px,
                     true);
      const int offset = static_cast<int>(cursor_marquee_offset_px(marquee_elapsed_s, pill.overflow_px) + 0.5f);
      canvas.set_clip(pill.status_x, pill.pill_y, pill.status_window_w, pill.pill_h);
      type_draw_text(canvas, pill.status_x - offset, text_y, pill.status, label_color, pill.text_px,
                     true);
    }
    canvas.clear_clip();
  }
  return canvas.texture();
}

namespace {

Color scale_alpha(Color c, float dim) {
  dim = clampf(dim, 0.f, 1.f);
  c.a = static_cast<uint8_t>(clampf(static_cast<float>(c.a) * dim, 0.f, 255.f) + 0.5f);
  return c;
}

void fill_triangle(Canvas& canvas, int x0, int y0, int x1, int y1, int x2, int y2, Color c) {
  const int minx = std::max(0, std::min(x0, std::min(x1, x2)));
  const int maxx = std::max(x0, std::max(x1, x2));
  const int miny = std::max(0, std::min(y0, std::min(y1, y2)));
  const int maxy = std::max(y0, std::max(y1, y2));
  auto sign = [](int ax, int ay, int bx, int by, int cx, int cy) {
    return (ax - cx) * (by - cy) - (bx - cx) * (ay - cy);
  };
  for (int y = miny; y <= maxy; ++y) {
    for (int x = minx; x <= maxx; ++x) {
      const int d0 = sign(x, y, x0, y0, x1, y1);
      const int d1 = sign(x, y, x1, y1, x2, y2);
      const int d2 = sign(x, y, x2, y2, x0, y0);
      const bool has_neg = (d0 < 0) || (d1 < 0) || (d2 < 0);
      const bool has_pos = (d0 > 0) || (d1 > 0) || (d2 > 0);
      if (!(has_neg && has_pos)) canvas.blend_pixel(x, y, c);
    }
  }
}

void outlined_round_rect(Canvas& canvas, int x, int y, int w, int h, int radius, Color fill,
                         Color border, int border_w = 2) {
  canvas.fill_round_rect(x, y, w, h, radius, border);
  const int inset = std::max(1, border_w);
  if (w > inset * 2 && h > inset * 2) {
    canvas.fill_round_rect(x + inset, y + inset, w - inset * 2, h - inset * 2,
                           std::max(0, radius - inset), fill);
  }
}

}  // namespace

std::vector<std::string> wrap_bubble_text(const std::string& text, int max_chars, int max_lines) {
  max_chars = std::max(4, max_chars);
  max_lines = std::max(1, max_lines);
  const std::string clean = sanitize_overlay_text(text);
  std::vector<std::string> lines;
  std::string line;
  std::string word;
  auto flush_line = [&]() {
    if (line.empty()) return;
    lines.push_back(std::move(line));
    line.clear();
  };
  auto take_word = [&](std::string w) {
    while (!w.empty()) {
      if (line.empty()) {
        if (static_cast<int>(w.size()) <= max_chars) {
          line = std::move(w);
          return;
        }
        lines.push_back(w.substr(0, static_cast<size_t>(max_chars)));
        w = w.substr(static_cast<size_t>(max_chars));
        continue;
      }
      if (static_cast<int>(line.size() + 1 + w.size()) <= max_chars) {
        line.push_back(' ');
        line += w;
        return;
      }
      flush_line();
    }
  };
  for (char ch : clean) {
    if (ch == '\n') {
      take_word(word);
      word.clear();
      flush_line();
    } else if (ch == ' ' || ch == '\t') {
      take_word(word);
      word.clear();
    } else {
      word.push_back(ch);
    }
  }
  take_word(word);
  flush_line();
  if (lines.empty()) return lines;
  if (static_cast<int>(lines.size()) > max_lines) {
    lines.resize(static_cast<size_t>(max_lines));
    std::string& last = lines.back();
    const std::string ellipsis = "...";
    if (static_cast<int>(last.size()) + 3 > max_chars) {
      const int keep = std::max(0, max_chars - 3);
      last = last.substr(0, static_cast<size_t>(keep)) + ellipsis;
    } else {
      last += ellipsis;
    }
  }
  return lines;
}

std::vector<std::string> wrap_bubble_text_to_width(const std::string& text, int max_width_px,
                                                   int font_px, bool bold, int max_lines) {
  type_init();
  max_width_px = std::max(4, max_width_px);
  max_lines = std::max(1, max_lines);
  const std::string clean = sanitize_overlay_text(text);
  auto width_of = [&](const std::string& s) { return type_text_width(s, font_px, bold); };
  auto fit_prefix = [&](const std::string& w) -> size_t {
    if (w.empty()) return 0;
    if (width_of(w) <= max_width_px) return w.size();
    size_t lo = 1, hi = w.size(), best = 1;
    while (lo <= hi) {
      const size_t mid = (lo + hi) / 2;
      if (width_of(w.substr(0, mid)) <= max_width_px) {
        best = mid;
        lo = mid + 1;
      } else {
        hi = mid - 1;
      }
    }
    return std::max<size_t>(1, best);
  };

  std::vector<std::string> lines;
  std::string line;
  std::string word;
  auto flush_line = [&]() {
    if (line.empty()) return;
    lines.push_back(std::move(line));
    line.clear();
  };
  auto take_word = [&](std::string w) {
    while (!w.empty()) {
      if (line.empty()) {
        if (width_of(w) <= max_width_px) {
          line = std::move(w);
          return;
        }
        const size_t n = fit_prefix(w);
        lines.push_back(w.substr(0, n));
        w = w.substr(n);
        continue;
      }
      const std::string trial = line + " " + w;
      if (width_of(trial) <= max_width_px) {
        line = trial;
        return;
      }
      flush_line();
    }
  };
  for (char ch : clean) {
    if (ch == '\n') {
      take_word(word);
      word.clear();
      flush_line();
    } else if (ch == ' ' || ch == '\t') {
      take_word(word);
      word.clear();
    } else {
      word.push_back(ch);
    }
  }
  take_word(word);
  flush_line();
  if (lines.empty()) return lines;
  if (static_cast<int>(lines.size()) > max_lines) {
    lines.resize(static_cast<size_t>(max_lines));
    std::string& last = lines.back();
    const std::string ellipsis = "...";
    while (!last.empty() && width_of(last + ellipsis) > max_width_px) last.pop_back();
    last += ellipsis;
  }
  return lines;
}

namespace {
int bubble_line_height(int font_px, bool bold, bool newest) {
  // Tight leading for multi-line bubbles (Style C).
  const int lh = type_line_height(font_px, bold);
  return newest ? std::max(font_px + 4, lh - 4) : std::max(font_px + 2, lh - 2);
}
}  // namespace

std::vector<BubbleLayout> layout_cursor_bubbles(const std::vector<BubbleDrawItem>& items, int width,
                                                int height) {
  if (width < 64) width = 64;
  if (height < 64) height = 64;
  type_init();
  const int left_pad = kBubbleLeftPadPx;
  const int right_pad = 16;
  const int bottom_pad = 18;
  // Style C: tight vertical stack, like the mockup.
  const int gap = kBubbleStackGapPx;
  std::vector<BubbleLayout> laid;
  laid.reserve(items.size());
  int y = height - bottom_pad;
  for (int i = static_cast<int>(items.size()) - 1; i >= 0; --i) {
    const BubbleDrawItem& item = items[static_cast<size_t>(i)];
    BubbleLayout L;
    L.kind = item.kind;
    L.newest = item.newest;
    L.dim = clampf(item.dim, 0.35f, 1.f);
    L.stack_index = static_cast<int>(items.size()) - 1 - i;  // 0 = newest
    const bool typing = item.kind == "typing";
    if (item.newest) {
      // Primary (newest, bottom-most) bubble: regular-weight dark ink on crisp
      // white, compact padding so the pill hugs its text.
      L.font_px = 50;
      L.bold = false;
      L.pad_x = 28;
      L.pad_y = 18;
    } else {
      // Older stacked bubbles: smaller translucent white pills, regular weight.
      L.font_px = typing ? 26 : 28;
      L.bold = false;
      L.pad_x = 18;
      L.pad_y = 9;
    }
    const std::string raw =
        typing ? std::string("* * *") : (item.text.empty() ? std::string(" ") : item.text);
    int max_w = std::max(32, width - left_pad - right_pad);
    if (item.newest) {
      // Keep a long primary phrase from becoming a screen-wide banner: wrap it
      // onto extra lines past ~62% of the canvas instead.
      max_w = std::min(max_w, std::max(240, width * 62 / 100));
    }
    const int inner_w = std::max(8, max_w - L.pad_x * 2);
    L.lines = wrap_bubble_text_to_width(raw, inner_w, L.font_px, L.bold, kBubbleMaxLines);
    if (L.lines.empty()) L.lines.emplace_back(typing ? "* * *" : " ");
    const int line_h = bubble_line_height(L.font_px, L.bold, L.newest);
    int text_w = 0;
    for (const std::string& line : L.lines) {
      text_w = std::max(text_w, type_text_width(line, L.font_px, L.bold));
    }
    const int min_w = item.newest ? 120 : (typing ? 64 : 72);
    L.w = std::min(max_w, std::max(min_w, text_w + L.pad_x * 2));
    L.h = L.pad_y * 2 + line_h * static_cast<int>(L.lines.size());
    // Left-aligned with the primary bubble body.
    L.x = left_pad;
    y -= L.h;
    L.y = y;
    y -= gap;
    if (item.newest) {
      L.fill = {255, 255, 255, 252};
      L.border = {255, 255, 255, 0};
      L.text = {20, 24, 32, 255};
    } else if (L.stack_index <= 1) {
      L.fill = {255, 255, 255, 205};
      L.border = {255, 255, 255, 0};
      L.text = {24, 28, 36, 245};
    } else {
      L.fill = {255, 255, 255, 155};
      L.border = {255, 255, 255, 0};
      L.text = {24, 28, 36, 195};
    }
    laid.push_back(std::move(L));
  }
  return laid;
}

OverlayTexture render_cursor_bubbles(const std::vector<BubbleDrawItem>& items, int width,
                                     int height) {
  if (width < 64) width = 64;
  if (height < 64) height = 64;
  type_init();
  Canvas canvas(width, height);
  canvas.clear({0, 0, 0, 0});
  if (items.empty()) return canvas.texture();
  std::vector<BubbleLayout> laid = layout_cursor_bubbles(items, width, height);

  // Draw oldest first so the newest (with tail) sits on top.
  for (int i = static_cast<int>(laid.size()) - 1; i >= 0; --i) {
    BubbleLayout& L = laid[static_cast<size_t>(i)];
    // Style C alphas are explicit per stack slot (older pills are already
    // translucent white), so the caller's age dim is not applied again.
    const Color fill = L.fill;
    const Color text = L.text;
    const int radius = L.newest ? std::min(kBubblePrimaryRadiusPx, std::min(L.w / 2, L.h / 2))
                                : std::min(L.w / 2, L.h / 2);
    // Subtle soft drop shadow underneath.
    const int shadow_a = L.newest ? 26 : 16;
    for (int s = 3; s >= 1; --s) {
      const int grow = s * 3;
      canvas.fill_round_rect(L.x - grow, L.y - grow + 4 + s, L.w + grow * 2, L.h + grow * 2,
                             radius + grow, {15, 18, 24, static_cast<uint8_t>(shadow_a)});
    }
    if (L.newest) {
      // Smooth tucked left pointer: same crisp white as the body, no outline.
      // Drawn before the body so the base is buried inside the rounded rect.
      const int mid_y = L.y + L.h / 2;
      const int tip_x = std::max(2, L.x - kBubblePrimaryTailPx);
      const int base_x = L.x + radius + 6;
      const int half = std::min(18, std::max(11, L.h / 7));
      fill_triangle(canvas, tip_x, mid_y, base_x, mid_y - half, base_x, mid_y + half, fill);
    }
    canvas.fill_round_rect(L.x, L.y, L.w, L.h, radius, fill);
    const int line_h = bubble_line_height(L.font_px, L.bold, L.newest);
    canvas.set_clip(L.x, L.y, L.w, L.h);
    int ty = L.y + L.pad_y;
    for (const std::string& line : L.lines) {
      // Left-aligned text, matching tile C.
      const int tx = L.x + L.pad_x;
      type_draw_text(canvas, tx, ty, line, text, L.font_px, L.bold);
      ty += line_h;
    }
    canvas.clear_clip();
  }
  return canvas.texture();
}

namespace {

float sd_round_rect(float px, float py, float x, float y, float w, float h, float r) {
  const float cx = std::fabs(px - (x + w * 0.5f)) - (w * 0.5f - r);
  const float cy = std::fabs(py - (y + h * 0.5f)) - (h * 0.5f - r);
  const float ox = std::max(cx, 0.f);
  const float oy = std::max(cy, 0.f);
  return std::sqrt(ox * ox + oy * oy) + std::min(std::max(cx, cy), 0.f) - r;
}

Color lerp_color(Color a, Color b, float t) {
  t = clampf(t, 0.f, 1.f);
  Color o;
  o.r = static_cast<uint8_t>(a.r + (b.r - a.r) * t);
  o.g = static_cast<uint8_t>(a.g + (b.g - a.g) * t);
  o.b = static_cast<uint8_t>(a.b + (b.b - a.b) * t);
  o.a = static_cast<uint8_t>(a.a + (b.a - a.a) * t);
  return o;
}

}  // namespace

std::string sanitize_callout_text(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  const auto u8 = [&](size_t i) -> unsigned char {
    return static_cast<unsigned char>(text[i]);
  };
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = u8(i);
    if (c < 0x80) {
      if (c == '\r') {
        ++i;
        continue;
      }
      out.push_back(static_cast<char>(c));
      ++i;
      continue;
    }
    int n = 0;
    uint32_t cp = 0;
    if ((c & 0xE0) == 0xC0 && i + 1 < text.size() && (u8(i + 1) & 0xC0) == 0x80) {
      n = 2;
      cp = (static_cast<uint32_t>(c & 0x1F) << 6) | (u8(i + 1) & 0x3F);
    } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size() && (u8(i + 1) & 0xC0) == 0x80 &&
               (u8(i + 2) & 0xC0) == 0x80) {
      n = 3;
      cp = (static_cast<uint32_t>(c & 0x0F) << 12) | (static_cast<uint32_t>(u8(i + 1) & 0x3F) << 6) |
           (u8(i + 2) & 0x3F);
    } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size() && (u8(i + 1) & 0xC0) == 0x80 &&
               (u8(i + 2) & 0xC0) == 0x80 && (u8(i + 3) & 0xC0) == 0x80) {
      n = 4;
      cp = (static_cast<uint32_t>(c & 0x07) << 18) | (static_cast<uint32_t>(u8(i + 1) & 0x3F) << 12) |
           (static_cast<uint32_t>(u8(i + 2) & 0x3F) << 6) | (u8(i + 3) & 0x3F);
    }
    if (n == 0) {
      out.push_back('?');
      ++i;
      continue;
    }
    switch (cp) {
      case 0x00B7:  // ·
        out.push_back('.');
        break;
      case 0x2013:  // –
      case 0x2010:
      case 0x2011:
        out.push_back('-');
        break;
      case 0x2014:  // —
      case 0x2015:
        out.append("--");
        break;
      case 0x2026:  // …
        out.append("...");
        break;
      case 0x2018:
      case 0x2019:
      case 0x201A:
      case 0x2032:
        out.push_back('\'');
        break;
      case 0x201C:
      case 0x201D:
      case 0x201E:
      case 0x2033:
        out.push_back('"');
        break;
      case 0x00A0:
        out.push_back(' ');
        break;
      default:
        out.append(text, i, static_cast<size_t>(n));
        break;
    }
    i += static_cast<size_t>(n);
  }
  return out;
}

int clamp_callout_scroll(int scroll_offset, int max_scroll) {
  if (max_scroll < 0) max_scroll = 0;
  if (scroll_offset < 0) return 0;
  if (scroll_offset > max_scroll) return max_scroll;
  return scroll_offset;
}

std::vector<std::string> wrap_callout_text(const std::string& text, int max_width_px, int body_px) {
  type_init();
  max_width_px = std::max(8, max_width_px);
  body_px = std::max(8, body_px);
  const std::string clean = sanitize_callout_text(text);
  auto width_of = [&](const std::string& s) { return type_text_width(s, body_px, false); };
  auto split_word = [&](std::string w, std::vector<std::string>& lines, std::string& line) {
    while (!w.empty()) {
      const std::string trial = line.empty() ? w : line + " " + w;
      if (width_of(trial) <= max_width_px) {
        line = trial;
        return;
      }
      if (!line.empty()) {
        lines.push_back(std::move(line));
        line.clear();
        continue;
      }
      size_t lo = 1, hi = w.size(), fit = 1;
      while (lo <= hi) {
        const size_t mid = (lo + hi) / 2;
        if (width_of(w.substr(0, mid)) <= max_width_px) {
          fit = mid;
          lo = mid + 1;
        } else {
          hi = mid - 1;
        }
      }
      lines.push_back(w.substr(0, fit));
      w = w.substr(fit);
    }
  };

  std::vector<std::string> lines;
  std::string line;
  std::string word;
  auto flush_word = [&]() {
    if (word.empty()) return;
    split_word(std::move(word), lines, line);
    word.clear();
  };
  for (char ch : clean) {
    if (ch == '\n') {
      flush_word();
      lines.push_back(std::move(line));
      line.clear();
    } else if (ch == ' ' || ch == '\t') {
      flush_word();
    } else {
      word.push_back(ch);
    }
  }
  flush_word();
  if (!line.empty()) lines.push_back(std::move(line));
  return lines;
}

CalloutMetrics measure_callout(const std::string& title, const std::string& body,
                               const std::string& badge, int scroll_offset) {
  (void)title;
  type_init();
  CalloutMetrics m;
  m.canvas_w = kCalloutCanvasW;
  m.line_h = std::max(36, type_line_height(kCalloutBodyPx, false) + 8);
  m.body_x = 52;
  const int inner_right = 52;
  m.body_w = m.canvas_w - m.body_x - inner_right;
  m.text_w = std::max(8, m.body_w - kCalloutScrollColW);
  m.lines = wrap_callout_text(body, m.text_w, kCalloutBodyPx);
  m.content_h = static_cast<int>(m.lines.size()) * m.line_h;

  int y = 56;
  if (!sanitize_callout_text(badge).empty()) y += 34;
  y += 52;
  y += 22;
  m.body_y = y;

  const int bottom = 40;
  const int max_body = kCalloutMaxVisibleLines * m.line_h;
  int desired_body = m.content_h;
  if (desired_body < m.line_h * 2) desired_body = m.line_h * 2;
  if (desired_body > max_body) desired_body = max_body;

  int canvas_h = m.body_y + desired_body + bottom;
  if (canvas_h < kCalloutMinH) canvas_h = kCalloutMinH;
  if (canvas_h > kCalloutMaxH) canvas_h = kCalloutMaxH;
  m.canvas_h = canvas_h;
  m.body_h = m.canvas_h - m.body_y - bottom;
  if (m.body_h < m.line_h) m.body_h = m.line_h;

  m.max_scroll = std::max(0, m.content_h - m.body_h);
  m.scroll_offset = clamp_callout_scroll(scroll_offset, m.max_scroll);
  m.overflowing = m.max_scroll > 0;
  m.track_w = 6;
  m.track_h = m.body_h;
  m.track_x = m.body_x + m.body_w - m.track_w - 2;
  m.track_y = m.body_y;
  if (m.overflowing) {
    m.thumb_frac = clampf(static_cast<float>(m.body_h) / static_cast<float>(std::max(1, m.content_h)),
                          0.08f, 1.f);
    m.thumb_t = static_cast<float>(m.scroll_offset) / static_cast<float>(m.max_scroll);
    m.thumb_h = std::max(kCalloutMinThumbH, static_cast<int>(m.track_h * m.thumb_frac + 0.5f));
    if (m.thumb_h > m.track_h) m.thumb_h = m.track_h;
    m.thumb_y = m.track_y + static_cast<int>((m.track_h - m.thumb_h) * m.thumb_t + 0.5f);
  } else {
    m.thumb_frac = 1.f;
    m.thumb_t = 0.f;
    m.thumb_h = m.track_h;
    m.thumb_y = m.track_y;
  }
  return m;
}

OverlayTexture render_callout(const std::string& title, const std::string& body,
                              const std::string& badge, Color accent, int scroll_offset) {
  (void)accent;
  type_init();
  const CalloutMetrics m = measure_callout(title, body, badge, scroll_offset);
  const int w = m.canvas_w;
  const int h = m.canvas_h;
  Canvas c(w, h);
  c.clear({0, 0, 0, 0});
  const float card_x = 18.f;
  const float card_y = 18.f;
  const float card_w = static_cast<float>(w) - 36.f;
  const float card_h = static_cast<float>(h) - 36.f;
  const float radius = 24.f;
  const Color top{27, 35, 46, 238};
  const Color bottom{19, 25, 33, 238};
  const Color border{67, 86, 107, 255};
  const Color accent_line{102, 192, 244, 255};
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const float d = sd_round_rect(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f,
                                    card_x, card_y, card_w, card_h, radius);
      if (d > 1.6f) continue;
      const float t = (static_cast<float>(y) - card_y) / std::max(1.f, card_h);
      Color fill = lerp_color(top, bottom, t);
      if (d > -2.0f) {
        const float edge = clampf(1.6f - d, 0.f, 1.f);
        fill = lerp_color(fill, border, edge);
        fill.a = static_cast<uint8_t>(fill.a * clampf(1.6f - std::max(d, 0.f), 0.f, 1.f));
      } else {
        fill.a = static_cast<uint8_t>(fill.a * clampf(1.f - d - 0.2f, 0.f, 1.f) > 0.99f
                                          ? fill.a
                                          : fill.a);
      }
      if (d < 0.f) c.set_pixel(x, y, fill);
      else if (d < 1.6f) {
        fill.a = static_cast<uint8_t>(border.a * clampf(1.6f - d, 0.f, 1.f));
        c.blend_pixel(x, y, fill);
      }
    }
  }
  c.fill_rect(48, 40, w - 96, 2, accent_line);
  int y = 56;
  const std::string clean_badge = sanitize_callout_text(badge);
  if (!clean_badge.empty()) {
    type_draw_text(c, 52, y, clean_badge, {102, 192, 244, 255}, 22, true);
    y += 34;
  }
  const std::string heading = sanitize_callout_text(title.empty() ? "Callout" : title);
  type_draw_text(c, 52, y, heading, {243, 246, 250, 255}, 38, true);
  y += 52;
  c.fill_rect(52, y, w - 104, 1, {46, 60, 77, 255});

  c.set_clip(m.body_x, m.body_y, m.text_w, m.body_h);
  int ty = m.body_y - m.scroll_offset;
  const Color body_color{200, 211, 223, 255};
  for (const std::string& line : m.lines) {
    if (ty + m.line_h > m.body_y && ty < m.body_y + m.body_h) {
      type_draw_text(c, m.body_x, ty, line, body_color, kCalloutBodyPx, false);
    }
    ty += m.line_h;
  }
  c.clear_clip();

  if (m.overflowing) {
    c.fill_round_rect(m.track_x, m.track_y, m.track_w, m.track_h, 3, {40, 52, 66, 200});
    c.fill_round_rect(m.track_x, m.thumb_y, m.track_w, m.thumb_h, 3, {102, 192, 244, 230});
  }
  return c.texture();
}

OverlayTexture render_primitive(const std::string& kind, Color color) {
  const int s = 384;
  Canvas c(s, s);
  c.clear({0, 0, 0, 0});
  const int cx = s / 2;
  const int cy = s / 2;
  Color fill = color;
  fill.a = 230;
  Color edge = color;
  edge.a = 255;
  const Color cyan{56, 189, 248, 255};
  const Color violet{167, 139, 250, 255};

  auto shade_poly_line = [&](int x0, int y0, int x1, int y1) { c.draw_line(x0, y0, x1, y1, edge); };

  if (kind == "sphere") {
    c.fill_circle(cx, cy, 120, fill);
    c.stroke_circle(cx, cy, 120, 4, edge);
    c.stroke_circle(cx, cy, 70, 2, edge);
    for (int i = -2; i <= 2; ++i) {
      c.stroke_circle(cx, cy + i * 18, 120 - std::abs(i) * 16, 1, edge);
    }
  } else if (kind == "pyramid") {
    const int topx = cx, topy = cy - 120;
    const int blx = cx - 120, bly = cy + 90;
    const int brx = cx + 120, bry = cy + 90;
    const int midx = cx + 20, midy = cy + 40;
    shade_poly_line(topx, topy, blx, bly);
    shade_poly_line(topx, topy, brx, bry);
    shade_poly_line(blx, bly, brx, bry);
    shade_poly_line(topx, topy, midx, midy);
    shade_poly_line(blx, bly, midx, midy);
    shade_poly_line(brx, bry, midx, midy);
    c.fill_circle(cx, cy + 20, 8, fill);
  } else if (kind == "ring") {
    c.stroke_circle(cx, cy, 120, 18, edge);
    c.stroke_circle(cx, cy, 78, 3, fill);
    c.stroke_circle(cx, cy - 10, 120, 2, {255, 255, 255, 80});
  } else {
    // cube (default): luminous cyan/violet edges with shaded faces
    const int a = 78;
    const int dx = 54, dy = -44;
    const int x0 = cx - a, y0 = cy - a + 24;
    const int x1 = cx + a, y1 = cy + a + 24;
    Color front{56, 189, 248, 235};
    Color side{109, 80, 220, 235};
    Color top{196, 181, 253, 235};
    c.fill_rect(x0, y0, x1 - x0, y1 - y0, front);
    for (int i = 0; i < dx; ++i) {
      const int yy0 = y0 + (dy * i) / dx;
      const int yy1 = y1 + (dy * i) / dx;
      c.draw_line(x1 + i, yy0, x1 + i, yy1, side);
    }
    for (int i = 0; i < -dy; ++i) {
      const int xx0 = x0 + (dx * i) / (-dy);
      const int xx1 = x1 + (dx * i) / (-dy);
      c.draw_line(xx0, y0 - i, xx1, y0 - i, top);
    }
    shade_poly_line(x0, y0, x1, y0);
    shade_poly_line(x1, y0, x1, y1);
    shade_poly_line(x1, y1, x0, y1);
    shade_poly_line(x0, y1, x0, y0);
    shade_poly_line(x0 + dx, y0 + dy, x1 + dx, y0 + dy);
    shade_poly_line(x1 + dx, y0 + dy, x1 + dx, y1 + dy);
    shade_poly_line(x1 + dx, y1 + dy, x0 + dx, y1 + dy);
    shade_poly_line(x0 + dx, y1 + dy, x0 + dx, y0 + dy);
    shade_poly_line(x0, y0, x0 + dx, y0 + dy);
    shade_poly_line(x1, y0, x1 + dx, y0 + dy);
    shade_poly_line(x1, y1, x1 + dx, y1 + dy);
    shade_poly_line(x0, y1, x0 + dx, y1 + dy);
    auto glow_edge = [&](int ax, int ay, int bx, int by) {
      c.draw_line(ax, ay, bx, by, cyan);
      c.draw_line(ax, ay + 1, bx, by + 1, violet);
    };
    glow_edge(x0, y0, x1, y0);
    glow_edge(x1, y0, x1, y1);
    glow_edge(x1, y1, x0, y1);
    glow_edge(x0, y1, x0, y0);
  }
  return c.texture();
}

}  // namespace sf
