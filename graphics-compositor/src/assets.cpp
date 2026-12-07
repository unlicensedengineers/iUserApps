#include "common.hpp"

// Loads the pointer image and, when it is larger than kMaxCursorSize, scales
// it down by area averaging with the colours weighted by their alpha (so
// transparent pixels do not darken the edges).
bool CursorImage::loadFromFile(const char* path, int maxSize) {
    image.reset();
    hotspotX = 0;
    hotspotY = 0;

    ui::Image source;
    if (!path || path[0] == '\0' || !source.load(path)) {
        return false;
    }
    const int imageWidth = source.width();
    const int imageHeight = source.height();
    const ui::Color* imagePixels = source.pixels();

    int targetWidth = imageWidth;
    int targetHeight = imageHeight;
    if (targetWidth > maxSize || targetHeight > maxSize) {
        if (targetWidth >= targetHeight) {
            targetHeight = (targetHeight * maxSize) / targetWidth;
            targetWidth = maxSize;
        } else {
            targetWidth = (targetWidth * maxSize) / targetHeight;
            targetHeight = maxSize;
        }
        if (targetWidth < 1) {
            targetWidth = 1;
        }
        if (targetHeight < 1) {
            targetHeight = 1;
        }
    }

    if (!image.create(targetWidth, targetHeight)) {
        return false;
    }
    ui::Color* pixels = image.pixels();

    for (int y = 0; y < targetHeight; ++y) {
        const double srcTop = (static_cast<double>(y) * static_cast<double>(imageHeight)) / static_cast<double>(targetHeight);
        const double srcBottom = (static_cast<double>(y + 1) * static_cast<double>(imageHeight)) / static_cast<double>(targetHeight);
        int startY = static_cast<int>(std::floor(srcTop));
        int endY = static_cast<int>(std::ceil(srcBottom));
        if (startY < 0) {
            startY = 0;
        }
        if (endY > imageHeight) {
            endY = imageHeight;
        }

        for (int x = 0; x < targetWidth; ++x) {
            const double srcLeft = (static_cast<double>(x) * static_cast<double>(imageWidth)) / static_cast<double>(targetWidth);
            const double srcRight = (static_cast<double>(x + 1) * static_cast<double>(imageWidth)) / static_cast<double>(targetWidth);
            int startX = static_cast<int>(std::floor(srcLeft));
            int endX = static_cast<int>(std::ceil(srcRight));
            if (startX < 0) {
                startX = 0;
            }
            if (endX > imageWidth) {
                endX = imageWidth;
            }

            double totalWeight = 0.0;
            double alphaSum = 0.0;
            double redSum = 0.0;
            double greenSum = 0.0;
            double blueSum = 0.0;

            for (int sampleY = startY; sampleY < endY; ++sampleY) {
                const double overlapTop = srcTop > static_cast<double>(sampleY) ? srcTop : static_cast<double>(sampleY);
                const double overlapBottom = srcBottom < static_cast<double>(sampleY + 1) ? srcBottom : static_cast<double>(sampleY + 1);
                const double yWeight = overlapBottom - overlapTop;
                if (yWeight <= 0.0) {
                    continue;
                }

                for (int sampleX = startX; sampleX < endX; ++sampleX) {
                    const double overlapLeft = srcLeft > static_cast<double>(sampleX) ? srcLeft : static_cast<double>(sampleX);
                    const double overlapRight = srcRight < static_cast<double>(sampleX + 1) ? srcRight : static_cast<double>(sampleX + 1);
                    const double xWeight = overlapRight - overlapLeft;
                    if (xWeight <= 0.0) {
                        continue;
                    }

                    const double weight = xWeight * yWeight;
                    const ui::Color& src = imagePixels[sampleY * imageWidth + sampleX];
                    const double alpha = (static_cast<double>(src.a) / 255.0) * weight;
                    totalWeight += weight;
                    alphaSum += alpha;
                    redSum += static_cast<double>(src.r) * alpha;
                    greenSum += static_cast<double>(src.g) * alpha;
                    blueSum += static_cast<double>(src.b) * alpha;
                }
            }

            const double outAlpha = totalWeight > 0.0 ? (alphaSum / totalWeight) : 0.0;
            ui::Color& dst = pixels[y * targetWidth + x];
            if (outAlpha <= 0.0) {
                dst = {};
                continue;
            }

            dst.r = static_cast<std::uint8_t>((redSum / alphaSum) + 0.5);
            dst.g = static_cast<std::uint8_t>((greenSum / alphaSum) + 0.5);
            dst.b = static_cast<std::uint8_t>((blueSum / alphaSum) + 0.5);
            dst.a = static_cast<std::uint8_t>((outAlpha * 255.0) + 0.5);
        }
    }

    return true;
}

// An icon loaded and scaled to size x size; complains on the serial port.
static bool load_icon(ui::Image* icon, const char* path, int size, const char* name) {
    if (!icon->load(path)) {
        write_str("[graphics.compositor] ");
        write_str(name);
        write_str(" icon load failed\n");
        return false;
    }
    if (!icon->resize(size, size)) {
        write_str("[graphics.compositor] ");
        write_str(name);
        write_str(" icon resize failed\n");
        icon->reset();
        return false;
    }
    return true;
}


// A /System/Assets/icons line icon at `size`, in `color`.
const ui::Image& named_line_icon(const char* name, int size, ui::Color color) {
    struct Entry { char name[48]; int size; std::uint32_t colour; ui::Image image; bool used; };
    static Entry entries[64];
    static int next = 0;
    const std::uint32_t key = (static_cast<std::uint32_t>(color.r) << 16) | (color.g << 8) | color.b;
    for (Entry& e : entries) {
        if (e.used && e.size == size && e.colour == key && std::strcmp(e.name, name) == 0) return e.image;
    }
    Entry& e = entries[next++ % 64];
    std::size_t n = 0;
    for (; name[n] && n + 1 < sizeof(e.name); ++n) e.name[n] = name[n];
    e.name[n] = '\0';
    e.size = size;
    e.colour = key;
    e.used = true;
    e.image = ui::Image();
    load_line_icon(&e.image, name, size, color);
    return e.image;
}

bool load_line_icon(ui::Image* image, const char* name, int size, ui::Color color) {
    char path[96] = {};
    std::size_t length = 0;
    const char* const parts[3] = { kIconDirectory, name, ".svg" };
    for (const char* part : parts) {
        for (std::size_t i = 0; part[i] != '\0' && length + 1 < sizeof(path); ++i) {
            path[length++] = part[i];
        }
    }
    if (!image->load_svg(path, size, size)) {
        write_str("[graphics.compositor] icon load failed: ");
        write_str(path);
        write_str("\n");
        return false;
    }
    image->tint(color);
    return true;
}

bool IconPair::load(const char* name, int size) {
    const ui::Theme& t = ui::theme();
    return load_line_icon(&normal, name, size, t.color("text/strong", t.text)) &&
           load_line_icon(&accent, name, size, t.accent);
}

// terminal, folder, image, cube, globe, notepad, activity, settings, download, store, music, calendar,
// calculator, clock, mail, weather, app
ui::Color app_icon_color(int icon) {
    static const char* const kTokens[kTitleIconCount] = { "app/green", "app/blue", "app/orange", "app/violet",
                                                          "app/teal", "app/yellow", "app/green", "text/strong",
                                                          "app/blue", "app/violet", "app/coral", "app/coral",
                                                          "app/orange", "app/teal", "app/blue", "app/yellow", "text/secondary" };
    const ui::Theme& t = ui::theme();
    if (icon < 0 || icon >= kTitleIconCount) {
        return t.textDim;
    }
    return t.color(kTokens[icon], t.text);
}

const ui::Font& mono_small() {
    static ui::Font font;
    static bool tried = false;
    if (!tried) {
        tried = true;
        font.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf", 11.0f);
    }
    return font.valid() ? font : ui::theme().fontSmall();
}

const ui::Font& semi13_font() {
    static ui::Font font;
    static bool tried = false;
    if (!tried) {
        tried = true;
        font.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 13.0f);
    }
    return font.valid() ? font : ui::theme().fontTitle();
}

const ui::Font& semi18_font() {
    static ui::Font font;
    static bool tried = false;
    if (!tried) {
        tried = true;
        font.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 18.0f);
    }
    return font.valid() ? font : ui::theme().fontHeading();
}

const ui::Font& mono12() {
    static ui::Font font;
    static bool tried = false;
    if (!tried) {
        tried = true;
        font.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf", 12.0f);
    }
    return font.valid() ? font : ui::theme().fontSmall();
}

const ui::Font& mono_medium() {
    static ui::Font font;
    static bool tried = false;
    if (!tried) {
        tried = true;
        font.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Medium.ttf", 13.0f);
    }
    return font.valid() ? font : ui::theme().fontMono();
}

bool TaskbarAssets::load() {
    const ui::Theme& t = ui::theme();
    static const char* const kApps[kTitleIconCount] = { "terminal", "folder", "image", "cube", "globe", "notepad", "activity", "settings", "download", "store", "music",
                                                        "calendar", "calculator", "clock", "mail", "cloud-sun", "app" };
    bool ok = true;
    // App icons keep their app colour, focused or not (the tile and the bar
    // under it say which is focused).
    for (int a = 0; a < kTitleIconCount; ++a) {
        ok = load_line_icon(&apps[a].normal, kApps[a], kTileIconSize, app_icon_color(a)) && ok;
        ok = load_line_icon(&apps[a].accent, kApps[a], kTileIconSize, app_icon_color(a)) && ok;
    }
    for (int slot = 0; slot < kPinnedCount; ++slot) {
        const char* path = taskbar_slot_icon(slot);
        pinnedValid[slot] = path[0] != '\0' && pinned[slot].normal.load_svg(path, kTileIconSize, kTileIconSize) &&
                            pinned[slot].accent.load_svg(path, kTileIconSize, kTileIconSize);
        if (pinnedValid[slot]) {
            pinned[slot].normal.tint(app_icon_color(taskbar_slot_icon_index(slot)));
            pinned[slot].accent.tint(app_icon_color(taskbar_slot_icon_index(slot)));
        }
    }
    ok = load_line_icon(&startMark, "zandex-mark", kStartMarkSize, t.startMark) && ok;
    ok = load_line_icon(&startMarkOpen, "zandex-mark", kStartMarkSize, t.accent) && ok;
    ok = load_line_icon(&search, "search", 14, t.textDim) && ok;
    ok = network.load("network", kTrayIconSize) && ok;
    ok = networkOff.load("network-off", kTrayIconSize) && ok;
    ok = volumeOff.load("volume-x", kTrayIconSize) && ok;
    ok = volumeLow.load("volume-1", kTrayIconSize) && ok;
    ok = volumeHigh.load("volume-2", kTrayIconSize) && ok;
    ok = battery.load("battery", kTrayIconSize) && ok;
    ok = load_line_icon(&bell, "bell", 16, t.color("text/strong", t.text)) && ok;
    ok = load_line_icon(&bellOn, "bell", 16, t.color("accent/soft-text", t.accent)) && ok;
    {
        const ui::Color strong = t.color("text/strong", t.text);
        static const char* const kTileIcons[kQuickTiles] = { "network", "bluetooth", "bell-off", "moon", "plane", "zap" };
        for (int i = 0; i < kQuickTiles; ++i) {
            ok = load_line_icon(&qsOn[i], kTileIcons[i], 18, t.accentText) && ok;
            ok = load_line_icon(&qsOff[i], kTileIcons[i], 18, strong) && ok;
        }
        ok = load_line_icon(&qsChevronOn, "chevron-right", 16, t.accentText) && ok;
        ok = load_line_icon(&qsChevron, "chevron-right", 16, strong) && ok;
        ok = load_line_icon(&qsSun, "sun", 16, strong) && ok;
        ok = load_line_icon(&qsVolume[0], "volume-x", 16, strong) && ok;
        ok = load_line_icon(&qsVolume[1], "volume-1", 16, strong) && ok;
        ok = load_line_icon(&qsVolume[2], "volume", 16, strong) && ok;
        ok = load_line_icon(&qsBattery, "battery", 16, strong) && ok;
        ok = load_line_icon(&qsEdit, "pencil", 16, strong) && ok;
        ok = load_line_icon(&qsSettings, "settings", 16, strong) && ok;
        ok = load_line_icon(&qsPower, "power", 16, strong) && ok;
    }
    ok = load_line_icon(&soundButton[0], "volume-x", 16, t.text) && ok;
    ok = load_line_icon(&soundButton[1], "volume-1", 16, t.text) && ok;
    ok = load_line_icon(&soundButton[2], "volume-2", 16, t.text) && ok;
    ok = speaker.load("speaker", 16) && ok;
    ok = headphones.load("headphones", 16) && ok;
    ok = headset.load("headset", 16) && ok;
    ok = plug.load("plug", 16) && ok;
    ok = load_line_icon(&chevronDown, "chevron-down", 16, t.textDim) && ok;
    ok = load_line_icon(&chevronUp, "chevron-up", 16, t.textDim) && ok;
    ok = load_line_icon(&chevronRight, "chevron", 16, t.textDim) && ok;
    ok = load_line_icon(&check, "check", 16, t.accent) && ok;
    ok = load_line_icon(&networkRow, "network", 16, t.accent) && ok;
    return ok;
}

bool WindowControlAssets::load() {
    const ui::Theme& t = ui::theme();
    static const char* const kGlyphs[4] = { "win-close", "win-maximize", "win-minimize", "win-restore" };
    static const char* const kApps[kTitleIconCount] = { "terminal", "folder", "image", "cube", "globe", "notepad", "activity", "settings", "download", "store", "music",
                                                        "calendar", "calculator", "clock", "mail", "cloud-sun", "app" };
    bool ok = true;
    for (int g = 0; g < 4; ++g) {
        ok = load_line_icon(&glyphs[g][0], kGlyphs[g], kControlGlyphSize, t.color("text/strong", t.textDim)) && ok;
        ok = load_line_icon(&glyphs[g][1], kGlyphs[g], kControlGlyphSize, t.text) && ok;
        ok = load_line_icon(&glyphs[g][2], kGlyphs[g], kControlGlyphSize, t.closeGlyph) && ok;
    }
    for (int a = 0; a < kTitleIconCount; ++a) {
        ok = load_line_icon(&apps[a][0], kApps[a], kTitleIconSize, app_icon_color(a)) && ok;
        ok = load_line_icon(&apps[a][1], kApps[a], kTitleIconSize, t.textDisabled) && ok;
    }
    return ok;
}
