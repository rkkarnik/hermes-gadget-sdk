#include "hg/clock_font.hpp"

namespace hg::clock_font {

const Glyph* find(const Face& f, char ch) {
  for (int i = 0; i < f.count; ++i)
    if (f.glyphs[i].ch == ch) return &f.glyphs[i];
  return nullptr;
}

bool covers(const Face& f, std::string_view text) {
  for (char ch : text)
    if (!find(f, ch)) return false;
  return !text.empty();
}

int width(const Face& f, std::string_view text) {
  int w = 0;
  for (char ch : text)
    if (const Glyph* g = find(f, ch)) w += g->adv;
  return w;
}

uint16_t blend(uint16_t fg, uint16_t bg, int a) {
  if (a <= 0) return bg;
  if (a >= 15) return fg;
  const int fr = fg >> 11, fgn = (fg >> 5) & 63, fb = fg & 31;
  const int br = bg >> 11, bgn = (bg >> 5) & 63, bb = bg & 31;
  const int r = (fr * a + br * (15 - a) + 7) / 15;
  const int g = (fgn * a + bgn * (15 - a) + 7) / 15;
  const int b = (fb * a + bb * (15 - a) + 7) / 15;
  return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

void draw(Canvas& c, const Face& f, int x, int y, std::string_view text, uint16_t fg, uint16_t bg) {
  uint16_t ramp[16];
  for (int a = 0; a < 16; ++a) ramp[a] = blend(fg, bg, a);
  int pen = x;
  for (char ch : text) {
    const Glyph* g = find(f, ch);
    if (!g) continue;
    if (g->bits) {
      const int gx = pen + g->x, gy = y + g->y;
      for (int r = 0; r < g->h; ++r)
        for (int col = 0; col < g->w; ++col) {
          const int i = r * g->w + col;
          const uint8_t byte = g->bits[i / 2];
          const int a = (i % 2) ? (byte & 15) : (byte >> 4);
          if (a) c.pixel(gx + col, gy + r, ramp[a]);
        }
    }
    pen += g->adv;
  }
}

}  // namespace hg::clock_font
