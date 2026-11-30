#pragma once
#include <cstdint>

namespace glui {

struct Color {
    float r, g, b, a;
};
inline constexpr Color rgb(uint32_t hex, float a = 1.0f)
{
    return {((hex >> 16) & 255) / 255.0f, ((hex >> 8) & 255) / 255.0f, (hex & 255) / 255.0f, a};
}

enum class Weight { Regular, Semibold };
enum class Align { Left, Center, Right };

bool begin(int window_width, int window_height); // false if GL isn't usable (the reason is logged once)
void end();

// Clip subsequent primitives to a rectangle in window pixels. Ends at clear_clip() or end().
void set_clip(float x, float y, float w, float h);
void clear_clip();

struct ImagePoint { float x, y; };
struct ImageRegion { float u0 = 0, v0 = 0, u1 = 1, v1 = 1; };
// Upload and draw an RGBA image in the current OpenGL context, between begin() and end().
uint32_t upload_image(int width, int height, const uint8_t* rgba, bool repeat = false);
void image_quad(uint32_t texture, ImagePoint top_left, ImagePoint top_right, ImagePoint bottom_left, ImagePoint bottom_right,
                ImageRegion region = {}, Color tint = rgb(0xffffff));
void image(uint32_t texture, float x, float y, float w, float h, ImageRegion region = {}, Color tint = rgb(0xffffff));

// A rounded rectangle, with an optional inner border.
void rect(float x, float y, float w, float h, float radius, Color fill, float border = 0.0f, Color border_color = {});
// A soft shadow around a rounded rectangle, blurred over `blur` pixels.
void shadow(float x, float y, float w, float h, float radius, float blur, Color color);
void triangle(float x0, float y0, float x1, float y1, float x2, float y2, Color color);
// An area graph filling a rounded rectangle from side to side: `count` values spread evenly over its width, `lo` at its
// bottom and `hi` at its top. At most kGraphMaxValues values.
inline constexpr int kGraphMaxValues = 96;
void area_graph(float x, float y, float w, float h, float radius, const float* values, int count, float lo, float hi, Color fill, Color line);

// `baseline` is the y of the text's baseline, so different sizes on one line stay aligned. UTF-8.
void text(const char* s, float x, float baseline, float size_px, Weight weight, Color color, Align align = Align::Left);
float text_width(const char* s, float size_px, Weight weight);

} // namespace glui
