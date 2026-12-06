#include "common.hpp"

bool has_png_suffix(const char* name) {
    const std::size_t length = std::strlen(name);
    if (length < 4) {
        return false;
    }

    const char* suffix = name + length - 4;
    return (suffix[0] == '.' &&
            (suffix[1] == 'p' || suffix[1] == 'P') &&
            (suffix[2] == 'n' || suffix[2] == 'N') &&
            (suffix[3] == 'g' || suffix[3] == 'G'));
}

void append_text(char* buffer, std::size_t capacity, const char* text) {
    if (!buffer || capacity == 0 || !text) {
        return;
    }

    std::size_t length = std::strlen(buffer);
    std::size_t index = 0;
    while (text[index] != '\0' && length + 1 < capacity) {
        buffer[length++] = text[index++];
    }
    buffer[length] = '\0';
}

// Scene pixels (B,G,R,A) to the framebuffer, which has no alpha byte.
void present_texel_row_to_framebuffer(const std::uint32_t* srcWords, std::uint32_t* dst, std::uint32_t count) {
    std::uint32_t index = 0;
    const __m128i rgbMask = _mm_set1_epi32(0x00FFFFFF);
    for (; index + 4 <= count; index += 4) {
        const __m128i pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&srcWords[index]));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst[index]), _mm_and_si128(pixels, rgbMask));
    }
    for (; index < count; ++index) {
        dst[index] = srcWords[index] & 0x00FFFFFFU;
    }
}

// A drop shadow as Figma draws one: `rect` moved down by dy, its rounded
// shape blurred by `blur` (a Gaussian of sigma blur / 2, its edge followed
// by a smootherstep over +-1.8 sigma), `alpha` (0..1) of `color` inside.
// Only what lies outside `rect` is drawn: the surface covers the rest.
void draw_drop_shadow(ui::Canvas& canvas, const Rect& rect, int radius, int blur, int dy, ui::Color color, float alpha) {
    if (blur <= 0 || alpha <= 0.0f) return;
    const float sigma = static_cast<float>(blur) * 0.5f;
    const float reach = 1.8f * sigma;
    const int margin = static_cast<int>(reach + 1.0f);
    const Rect shape = rect.offset(0, dy);
    const Rect area = { shape.x - margin, shape.y - margin, shape.width + 2 * margin, shape.height + 2 * margin };
    const float cx = static_cast<float>(shape.x) + static_cast<float>(shape.width) * 0.5f;
    const float cy = static_cast<float>(shape.y) + static_cast<float>(shape.height) * 0.5f;
    const float r = static_cast<float>(radius);
    const float hx = static_cast<float>(shape.width) * 0.5f - r;
    const float hy = static_cast<float>(shape.height) * 0.5f - r;
    for (int y = area.y; y < area.bottom(); ++y) {
        for (int x = area.x; x < area.right(); ++x) {
            if (rect.contains(x, y)) {
                x = rect.right() - 1;   // the surface's rows: skip to its right
                continue;
            }
            float qx = static_cast<float>(x) + 0.5f - cx;
            float qy = static_cast<float>(y) + 0.5f - cy;
            qx = (qx < 0 ? -qx : qx) - hx;
            qy = (qy < 0 ? -qy : qy) - hy;
            const float ox = qx > 0 ? qx : 0.0f;
            const float oy = qy > 0 ? qy : 0.0f;
            const float inside = qx > qy ? (qx < 0 ? qx : 0.0f) : (qy < 0 ? qy : 0.0f);
            const float d = sqrtf(ox * ox + oy * oy) + inside - r;
            float t = (d + reach) / (2.0f * reach);
            if (t >= 1.0f) continue;
            if (t < 0.0f) t = 0.0f;
            const float edge = 1.0f - t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
            const int a = static_cast<int>(alpha * edge * 255.0f + 0.5f);
            if (a > 0) canvas.blend_pixel(x, y, color, static_cast<std::uint8_t>(a > 255 ? 255 : a));
        }
    }
}
