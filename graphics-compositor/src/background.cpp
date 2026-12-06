#include "common.hpp"
#include <svg_renderer.hpp>

namespace {

bool ensure_background_storage(DesktopBackground* background, std::uint32_t width, std::uint32_t height) {
    if (!background || width == 0 || height == 0) {
        return false;
    }

    if (background->pixels && background->width == width && background->height == height) {
        return true;
    }

    delete[] background->pixels;
    background->pixels = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(width) * static_cast<std::size_t>(height)];
    if (!background->pixels) {
        background->width = 0;
        background->height = 0;
        background->ready = false;
        background->currentPath[0] = '\0';
        return false;
    }

    background->width = width;
    background->height = height;
    background->ready = false;
    background->currentPath[0] = '\0';
    return true;
}

ui::Color mix(ui::Color a, ui::Color b, int weight, int total) {
    auto channel = [&](std::uint8_t x, std::uint8_t y) {
        return static_cast<std::uint8_t>((x * (total - weight) + y * weight) / total);
    };
    return { channel(a.b, b.b), channel(a.g, b.g), channel(a.r, b.r), 255 };
}

// The Zandex mark as drawn on the wallpaper (Figma "Screens · Shell",
// "Wallpaper mark"): its two halves in the coordinates of the 1440x900
// frame, less 460 in x (the part right of x = 460 holds all of it).
constexpr char kWallMarkTop[] =
    "M1125.34 -0.834564C878.122 -190.311 526.237 -166.852 304.279 55.1062C84.1251 275.26 66.0797 625.341 253.752 "
    "870.758C266.985 888.803 281.421 890.006 297.061 874.367L500.974 670.454C513.004 658.424 514.808 644.589 506.387 "
    "628.95C414.356 464.737 464.883 269.846 620.073 177.815C753.609 98.4151 910.604 103.829 1044.14 150.747C1060.98 "
    "156.762 1075.42 153.754 1087.45 141.724L1128.95 49.6926C1143.39 30.4441 1142.19 13.6017 1125.34 -0.834564Z";
constexpr char kWallMarkBottom[] =
    "M374.656 980.835C621.878 1170.31 973.763 1146.85 1195.72 924.894C1415.88 704.74 1433.92 354.66 1246.25 "
    "109.242C1233.02 91.1969 1218.58 89.9939 1202.94 105.633L999.027 309.546C986.996 321.576 985.192 335.411 993.613 "
    "351.051C1085.64 515.264 1035.12 710.154 879.927 802.185C746.391 881.585 589.396 876.171 455.86 829.253C439.018 "
    "823.238 424.582 826.246 412.551 838.276L371.047 930.308C356.611 949.556 357.814 966.398 374.656 980.835Z";

void append_number(char* out, std::size_t size, int value) {
    char digits[16];
    int n = 0;
    const bool negative = value < 0;
    unsigned v = negative ? static_cast<unsigned>(-value) : static_cast<unsigned>(value);
    do {
        digits[n++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v != 0 && n < 15);
    char text[18];
    int at = 0;
    if (negative) {
        text[at++] = '-';
    }
    while (n > 0) {
        text[at++] = digits[--n];
    }
    text[at] = '\0';
    append_text(out, size, text);
}

void append_colour(char* out, std::size_t size, ui::Color c) {
    static const char kHex[] = "0123456789abcdef";
    const char text[8] = { '#', kHex[c.r >> 4], kHex[c.r & 15], kHex[c.g >> 4], kHex[c.g & 15],
                           kHex[c.b >> 4], kHex[c.b & 15], '\0' };
    append_text(out, size, text);
}

// A circle as a path of four cubic quarters: the renderer flattens curves by
// their length on screen, but a <circle> always into 48 lines, which shows
// on one this large.
void append_circle_path(char* out, std::size_t size, int cx, int cy, int r) {
    const int k = r * 5523 / 10000;   // the control points' distance for a quarter
    const int points[] = {
        cx + r, cy,
        cx + r, cy + k, cx + k, cy + r, cx, cy + r,
        cx - k, cy + r, cx - r, cy + k, cx - r, cy,
        cx - r, cy - k, cx - k, cy - r, cx, cy - r,
        cx + k, cy - r, cx + r, cy - k, cx + r, cy,
    };
    append_text(out, size, "M");
    for (int i = 0; i < 26; ++i) {
        if (i == 2 || i == 8 || i == 14 || i == 20) {
            append_text(out, size, "C");
        } else if (i > 0) {
            append_text(out, size, " ");
        }
        append_number(out, size, points[i]);
    }
    append_text(out, size, "Z");
}

// The theme's wallpaper (Zandex: Figma "Screens · Shell"'s), at any size: the
// wallpaper colour, two thin orbits around the right half and the mark,
// large, in a shade of it. The 1440x900 frame is scaled to cover the screen;
// what is cut off is cut on the left, or evenly at the top and bottom, so the
// mark stays whole. False when the SVG renderer fails.
bool draw_mark_wallpaper(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const int w = canvas.width();
    const int h = canvas.height();
    if (w <= 0 || h <= 0 || canvas.pitch() <= 0) {
        return false;
    }
    // The part of the frame shown, in frame units.
    int viewW = 1440, viewH = 900, viewX = 0, viewY = 0;
    if (w * 900 > h * 1440) {        // wider than 16:10: cut the top and bottom
        viewH = 1440 * h / w;
        viewY = (900 - viewH) / 2;
    } else {                          // narrower: cut the left
        viewW = 900 * w / h;
        viewX = 1440 - viewW;
    }
    canvas.fill({ 0, 0, w, h }, t.color("wallpaper/base", t.wallpaperTop));

    static char svg[2048];
    svg[0] = '\0';
    const std::size_t size = sizeof(svg);
    append_text(svg, size, "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"");
    append_number(svg, size, viewX - 460);
    append_text(svg, size, " ");
    append_number(svg, size, viewY);
    append_text(svg, size, " ");
    append_number(svg, size, viewW);
    append_text(svg, size, " ");
    append_number(svg, size, viewH);
    append_text(svg, size, "\"><path fill=\"none\" stroke-width=\"2\" stroke=\"");
    append_colour(svg, size, t.wallpaperArc);
    append_text(svg, size, "\" d=\"");
    append_circle_path(svg, size, 750, 490, 949);
    append_text(svg, size, "\"/><path fill=\"none\" stroke-width=\"1\" stroke=\"");
    append_colour(svg, size, t.wallpaperArc);
    append_text(svg, size, "\" d=\"");
    append_circle_path(svg, size, 750, 490, 1249);
    append_text(svg, size, "\"/><path fill=\"");
    append_colour(svg, size, t.wallpaperFold);
    append_text(svg, size, "\" d=\"");
    append_text(svg, size, kWallMarkTop);
    append_text(svg, size, "\"/><path fill=\"");
    append_colour(svg, size, t.wallpaperFold);
    append_text(svg, size, "\" d=\"");
    append_text(svg, size, kWallMarkBottom);
    append_text(svg, size, "\"/></svg>");

    const std::SvgRenderer::PixelBuffer target = { canvas.pixels(), w, h, canvas.pitch() };
    std::SvgRenderer::RenderOptions options = std::SvgRenderer::default_options();
    options.width = w;
    options.height = h;
    return std::SvgRenderer::render(svg, target, options);
}

void draw_theme_wallpaper(ui::Canvas& canvas) {
    if (draw_mark_wallpaper(canvas)) {
        return;
    }
    const ui::Theme& t = ui::theme();
    const int w = canvas.width();
    const int h = canvas.height();
    // Top-left to bottom-right: the middle stop at 55%.
    const int span = w + h;
    const int middle = span * 55 / 100;
    // A pixel's colour depends on x + y alone: one table, each row a slice.
    std::uint32_t* ramp = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(span)];
    if (!ramp) {
        canvas.gradient({ 0, 0, w, h }, t.wallpaperTop, t.wallpaperBottom);
    } else {
        for (int d = 0; d < span; ++d) {
            const ui::Color c = d < middle ? mix(t.wallpaperTop, t.wallpaperMiddle, d, middle)
                                           : mix(t.wallpaperMiddle, t.wallpaperBottom, d - middle, span - middle);
            ramp[d] = c.word();
        }
        for (int y = 0; y < h; ++y) {
            canvas.copy(ramp, span, { y, 0, w, 1 }, { 0, y });
        }
        delete[] ramp;
    }
    auto shape = [&](int x, int y, int width, int height, int radius, ui::Color colour) {
        const Rect r = { x * w / 1440, y * h / 1000, width * w / 1440, height * h / 1000 };
        const int scaledRadius = radius * (w < h * 1440 / 1000 ? w * 1000 / 1440 : h) / 1000;
        canvas.fill_rounded(r, scaledRadius, colour);
    };
    shape(-260, 380, 1860, 900, 450, t.wallpaperArc);
    shape(-80, 560, 1720, 520, 260, t.wallpaperFold);
}

// The image fitted into the screen (nearest pixel, aspect kept) over the
// theme's wallpaper, which shows in the bars it leaves.
void scale_background_image(DesktopBackground* background, const ui::Image& image) {
    ui::Canvas canvas(background->pixels, static_cast<int>(background->width),
                      static_cast<int>(background->height), static_cast<int>(background->width));
    draw_theme_wallpaper(canvas);

    const int imageWidth = image.width();
    const int imageHeight = image.height();
    std::uint32_t drawWidth = background->width;
    std::uint32_t drawHeight = static_cast<std::uint32_t>((static_cast<std::uint64_t>(imageHeight) * background->width) / imageWidth);
    if (drawHeight > background->height) {
        drawHeight = background->height;
        drawWidth = static_cast<std::uint32_t>((static_cast<std::uint64_t>(imageWidth) * background->height) / imageHeight);
    }
    if (drawWidth == 0 || drawHeight == 0) {
        return;
    }

    const int offsetX = static_cast<int>((background->width - drawWidth) / 2U);
    const int offsetY = static_cast<int>((background->height - drawHeight) / 2U);
    for (std::uint32_t y = 0; y < drawHeight; ++y) {
        const int srcY = static_cast<int>((static_cast<std::uint64_t>(y) * imageHeight) / drawHeight);
        for (std::uint32_t x = 0; x < drawWidth; ++x) {
            const int srcX = static_cast<int>((static_cast<std::uint64_t>(x) * imageWidth) / drawWidth);
            ui::Color pixel = image.pixels()[srcY * imageWidth + srcX];
            const std::uint8_t alpha = pixel.a;
            pixel.a = 0xFF;
            std::uint32_t& dst = background->pixels[(offsetY + static_cast<int>(y)) * background->width + offsetX + static_cast<int>(x)];
            dst = alpha == 255 ? pixel.word() : ui::blend(ui::Color::from_word(dst), pixel, alpha).word();
        }
    }
}

// Three box blurs (close to a Gaussian) of the wallpaper under the taskbar,
// kept so the bar can show it without blurring on every redraw.
void blur_bar_backdrop(DesktopBackground* background) {
    const Rect bar = taskbar_bar_rect(background->width, background->height);
    const int reach = 3 * kBarBlurRadius;
    const Rect source = Rect { bar.x - reach, bar.y - reach, bar.width + 2 * reach, bar.height + 2 * reach }
        .intersect({ 0, 0, static_cast<int>(background->width), static_cast<int>(background->height) });
    delete[] background->barBlur;
    background->barBlur = nullptr;
    if (source.empty() || bar.empty()) {
        return;
    }
    const int w = source.width;
    const int h = source.height;
    std::uint32_t* work = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(w) * h];
    std::uint32_t* temp = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(w) * h];
    std::uint32_t* out = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(bar.width) * bar.height];
    if (!work || !temp || !out) {
        delete[] work;
        delete[] temp;
        delete[] out;
        return;
    }
    for (int y = 0; y < h; ++y) {
        std::memcpy(&work[y * w], &background->pixels[(source.y + y) * background->width + source.x],
                    static_cast<std::size_t>(w) * 4);
    }
    // One pass along rows (step 1) or columns (step w) of `count` lines.
    auto box = [&](const std::uint32_t* from, std::uint32_t* to, int length, int lines, int step, int lineStep) {
        const int r = kBarBlurRadius;
        for (int line = 0; line < lines; ++line) {
            const std::uint32_t* in = from + line * lineStep;
            std::uint32_t* res = to + line * lineStep;
            int sum[3] = { 0, 0, 0 };
            for (int k = -r; k <= r; ++k) {
                const int at = k < 0 ? 0 : k >= length ? length - 1 : k;
                const std::uint32_t p = in[at * step];
                sum[0] += p & 0xFF;
                sum[1] += (p >> 8) & 0xFF;
                sum[2] += (p >> 16) & 0xFF;
            }
            const int span = 2 * r + 1;
            for (int i = 0; i < length; ++i) {
                res[i * step] = 0xFF000000u | static_cast<std::uint32_t>(sum[0] / span) |
                                (static_cast<std::uint32_t>(sum[1] / span) << 8) |
                                (static_cast<std::uint32_t>(sum[2] / span) << 16);
                const int addAt = i + r + 1 >= length ? length - 1 : i + r + 1;
                const int dropAt = i - r < 0 ? 0 : i - r;
                const std::uint32_t add = in[addAt * step];
                const std::uint32_t drop = in[dropAt * step];
                sum[0] += static_cast<int>(add & 0xFF) - static_cast<int>(drop & 0xFF);
                sum[1] += static_cast<int>((add >> 8) & 0xFF) - static_cast<int>((drop >> 8) & 0xFF);
                sum[2] += static_cast<int>((add >> 16) & 0xFF) - static_cast<int>((drop >> 16) & 0xFF);
            }
        }
    };
    for (int pass = 0; pass < 3; ++pass) {
        box(work, temp, w, h, 1, w);
        box(temp, work, h, w, w, 1);
    }
    for (int y = 0; y < bar.height; ++y) {
        std::memcpy(&out[y * bar.width], &work[(bar.y - source.y + y) * w + (bar.x - source.x)],
                    static_cast<std::size_t>(bar.width) * 4);
    }
    delete[] work;
    delete[] temp;
    background->barBlur = out;
    background->barBlurRect = bar;
}

}  // namespace

bool load_background(DesktopBackground* background, std::uint32_t width, std::uint32_t height, const char* path) {
    if (!background || !path || path[0] == '\0' || !ensure_background_storage(background, width, height)) {
        return false;
    }

    if (std::strcmp(path, kThemeWallpaper) == 0) {
        ui::Canvas canvas(background->pixels, static_cast<int>(width), static_cast<int>(height), static_cast<int>(width));
        draw_theme_wallpaper(canvas);
    } else {
        ui::Image image;
        if (!image.load(path)) {
            return false;
        }
        scale_background_image(background, image);
    }

    std::strncpy(background->currentPath, path, sizeof(background->currentPath) - 1);
    background->currentPath[sizeof(background->currentPath) - 1] = '\0';
    background->ready = true;
    blur_bar_backdrop(background);
    return true;
}

void load_session_background(DesktopBackground* background, std::uint32_t width, std::uint32_t height) {
    char key[96];
    user_key(key, sizeof(key), "desktop.wallpaper");
    char saved[IS_VALUE_MAX] = {};
    if (is_get(key, saved, sizeof(saved)) > 0 && load_background(background, width, height, saved)) {
        write_str("[graphics.compositor] wallpaper: restored ");
        write_str(saved);
        write_str("\n");
        return;
    }
    if (!load_background(background, width, height, kThemeWallpaper)) {
        load_background(background, width, height, kDefaultBackground);
    }
}

bool load_first_available_background(DesktopBackground* background, std::uint32_t width, std::uint32_t height) {
    // The one chosen before the last restart (settings-manager).
    char saved[IS_VALUE_MAX] = {};
    if (is_get("desktop.wallpaper", saved, sizeof(saved)) > 0) {
        if (load_background(background, width, height, saved)) {
            write_str("[graphics.compositor] wallpaper: restored ");
            write_str(saved);
            write_str("\n");
            return true;
        }
    }
    if (load_background(background, width, height, kThemeWallpaper) ||
        load_background(background, width, height, kDefaultBackground)) {
        return true;
    }

    std::DirEntry entries[32] = {};
    const std::uint64_t found = std::readdir(kBackgroundDirectory, entries, 32);
    if (found == fail) {
        return false;
    }

    for (std::uint64_t index = 0; index < found; ++index) {
        if (entries[index].type != std::FileType::Regular || !has_png_suffix(entries[index].name)) {
            continue;
        }

        char path[192] = {};
        append_text(path, sizeof(path), kBackgroundDirectory);
        append_text(path, sizeof(path), "/");
        append_text(path, sizeof(path), entries[index].name);
        if (load_background(background, width, height, path)) {
            return true;
        }
    }

    return false;
}

// The wallpaper, or the default gradient without one, over the canvas's clip.
void draw_background(ui::Canvas& canvas, const DesktopBackground* background) {
    const Rect screen = { 0, 0, canvas.width(), canvas.height() };
    if (!background || !background->pixels || !background->ready ||
        background->width != static_cast<std::uint32_t>(canvas.width()) ||
        background->height != static_cast<std::uint32_t>(canvas.height())) {
        canvas.gradient(screen, ui::theme().wallpaperTop, ui::theme().wallpaperBottom);
        return;
    }
    canvas.copy(background->pixels, static_cast<int>(background->width), screen, { 0, 0 });
}
