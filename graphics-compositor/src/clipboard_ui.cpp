// The clipboard's history (Super+V), as Windows 11's: a card above the
// taskbar, centred, listing what was copied, newest first: texts by their
// first lines, images (screenshots) by a thumbnail. Up/Down or the pointer
// choose, Enter or a click pastes (the entry goes on top of the clipboard and
// the focused window gets Ctrl+V), Delete or the row's x forgets one, "Clear
// all" every one, Escape or a click elsewhere closes it. The kernel keeps the
// clipboard (<instantos/clipboard.h>); while the card is open the compositor
// holds the keyboard (GrabKeyboard), so the keys do not reach the window.
#include "common.hpp"

#include <instantos/clipboard.h>

namespace {

constexpr int kCardWidth = 400;
constexpr int kHeaderHeight = 48;
constexpr int kRowHeight = 64;
constexpr int kMaxVisible = 6;
constexpr int kThumbWidth = 80;
constexpr int kThumbHeight = 48;

bool gOpen = false;
ic_entry gEntries[IC_MAX_HISTORY];
int gCount = 0;
int gSelected = 0;        // the row Enter pastes
int gHover = -1;          // the row under the pointer
bool gHoverClear = false; // "Clear all" under the pointer
bool gHoverRemove = false;// the hovered row's x under the pointer
int gTop = 0;             // the first row shown
std::uint64_t gSequence = 0;
std::uint64_t gGeneration = 1;
std::uint64_t gPasteId = 0;

// Thumbnails of the image entries, made when first drawn.
struct Thumb {
    std::uint64_t id = 0;
    int width = 0, height = 0;  // the image's own size
    bool failed = false;
    ui::Image image;
};
Thumb gThumbs[IC_MAX_HISTORY];
int gNextThumb = 0;
ui::Image gCloseIcon;

bool is_image(const ic_entry& e) {
    for (std::uint32_t i = 0; i < e.format_count; ++i) {
        if (std::strncmp(e.mimes[i], "image/", 6) == 0) return true;
    }
    return false;
}
bool has_text(const ic_entry& e) {
    for (std::uint32_t i = 0; i < e.format_count; ++i) {
        if (std::strncmp(e.mimes[i], "text/plain", 10) == 0) return true;
    }
    return false;
}

void changed() { ++gGeneration; }

void reload() {
    const std::int64_t n = ic_list(gEntries, IC_MAX_HISTORY);
    gCount = n < 0 ? 0 : (n > IC_MAX_HISTORY ? IC_MAX_HISTORY : static_cast<int>(n));
    gSequence = ic_sequence();
    if (gSelected >= gCount) gSelected = gCount ? gCount - 1 : 0;
    if (gTop > gSelected) gTop = gSelected;
    if (gTop > 0 && gTop > gCount - kMaxVisible) gTop = gCount > kMaxVisible ? gCount - kMaxVisible : 0;
    changed();
}

void keep_selected_visible() {
    if (gSelected < gTop) gTop = gSelected;
    if (gSelected >= gTop + kMaxVisible) gTop = gSelected - kMaxVisible + 1;
}

int visible_rows() {
    if (gCount == 0) return 1;   // the empty message
    return gCount < kMaxVisible ? gCount : kMaxVisible;
}

Rect card_rect(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH) {
    const int height = kHeaderHeight + visible_rows() * kRowHeight + 8;
    const int bottom = layout.bar.height > 0 ? layout.bar.y - 8 : static_cast<int>(screenH) - 24;
    return { (static_cast<int>(screenW) - kCardWidth) / 2, bottom - height, kCardWidth, height };
}

Rect row_rect(const Rect& card, int visibleIndex) {
    return { card.x + 8, card.y + kHeaderHeight + visibleIndex * kRowHeight, card.width - 16, kRowHeight };
}
Rect remove_rect(const Rect& row) { return { row.right() - 36, row.y + (row.height - 28) / 2, 28, 28 }; }
Rect clear_rect(const Rect& card) { return { card.right() - 16 - 72, card.y + 10, 72, 28 }; }

void grab(bool on) {
    std::compositor_control_window(0, on ? std::WindowControlAction::GrabKeyboard
                                         : std::WindowControlAction::ReleaseKeyboard);
}

void open_popup() {
    gOpen = true;
    gSelected = 0;
    gTop = 0;
    gHover = -1;
    gHoverClear = gHoverRemove = false;
    reload();
    grab(true);
    write_str("[graphics.compositor] clipboard history: ");
    write_u64(static_cast<std::uint64_t>(gCount));
    write_str(" entries\n");
    if (!gCloseIcon.valid() && gCloseIcon.load_svg(INSTANTOS_ICONS_DIR "close.svg", 16, 16)) {
        gCloseIcon.tint(ui::theme().textDim);
    }
}

void close_popup() {
    gOpen = false;
    grab(false);
    changed();
}

void paste(int index) {
    if (index < 0 || index >= gCount) return;
    if (index > 0) ic_select(gEntries[index].id);
    gPasteId = gEntries[index].id;
    close_popup();
}

void remove(int index) {
    if (index < 0 || index >= gCount) return;
    ic_remove(gEntries[index].id);
    reload();
}

// The image's size from its PNG header (IHDR), without decoding it.
bool png_size(std::uint64_t id, int* width, int* height) {
    std::uint8_t head[24];
    if (ic_get(id, "image/png", head, sizeof(head)) < 24) return false;
    *width = (head[16] << 24) | (head[17] << 16) | (head[18] << 8) | head[19];
    *height = (head[20] << 24) | (head[21] << 16) | (head[22] << 8) | head[23];
    return *width > 0 && *height > 0;
}

Thumb* thumb_for(std::uint64_t id) {
    for (Thumb& t : gThumbs) {
        if (t.id == id) return &t;
    }
    Thumb& t = gThumbs[gNextThumb];
    gNextThumb = (gNextThumb + 1) % IC_MAX_HISTORY;
    t.id = id;
    t.failed = true;
    t.image.reset();
    t.width = t.height = 0;
    const std::int64_t size = ic_get(id, "image/png", nullptr, 0);
    if (size <= 0) return &t;
    auto* bytes = new unsigned char[static_cast<std::size_t>(size)];
    if (!bytes) return &t;
    ui::Image full;
    if (ic_get(id, "image/png", bytes, static_cast<std::uint64_t>(size)) == size &&
        full.load_memory(bytes, static_cast<std::size_t>(size))) {
        t.width = full.width();
        t.height = full.height();
        // Fitted in the thumbnail's box, the aspect kept.
        int w = kThumbWidth, h = full.height() * kThumbWidth / full.width();
        if (h > kThumbHeight) {
            h = kThumbHeight;
            w = full.width() * kThumbHeight / full.height();
        }
        t.failed = !t.image.scaled_from(full, w > 0 ? w : 1, h > 0 ? h : 1);
    }
    delete[] bytes;
    return &t;
}

void append(char* out, std::size_t size, const char* text) {
    std::size_t n = std::strlen(out);
    while (*text && n + 1 < size) out[n++] = *text++;
    out[n] = '\0';
}
void append_number(char* out, std::size_t size, std::uint64_t v) {
    char digits[24];
    int k = 0;
    do { digits[k++] = static_cast<char>('0' + v % 10); v /= 10; } while (v && k < 23);
    char text[24];
    for (int i = 0; i < k; ++i) text[i] = digits[k - 1 - i];
    text[k] = '\0';
    append(out, size, text);
}

// "terminal" from "terminal.app", "Screenshot" for the compositor's.
void source_name(const ic_entry& e, char* out, std::size_t size) {
    out[0] = '\0';
    if (std::strcmp(e.source, "graphics-compositor") == 0) {
        append(out, size, is_image(e) ? "Screenshot" : "Desktop");
        return;
    }
    append(out, size, e.source);
    const std::size_t n = std::strlen(out);
    if (n > 4 && std::strcmp(out + n - 4, ".app") == 0) out[n - 4] = '\0';
}

void age(const ic_entry& e, char* out, std::size_t size) {
    const std::uint64_t now = std::Time::unix_seconds();
    const std::uint64_t then = e.time_ns / 1000000000ull;
    const std::uint64_t s = now > then ? now - then : 0;
    if (s < 60) {
        append(out, size, "just now");
    } else if (s < 3600) {
        append_number(out, size, s / 60);
        append(out, size, " min ago");
    } else if (s < 86400) {
        append_number(out, size, s / 3600);
        append(out, size, " h ago");
    } else {
        append_number(out, size, s / 86400);
        append(out, size, " d ago");
    }
}

// Line `which` (0 or 1) of the preview, without the newline; tabs as spaces.
void preview_line(const ic_entry& e, int which, char* out, std::size_t size) {
    const char* p = e.preview;
    // Leading blank lines are skipped, so the first shown line has text.
    while (*p == '\n' || *p == '\r') ++p;
    for (int line = 0; line < which && *p; ++line) {
        while (*p && *p != '\n') ++p;
        if (*p == '\n') ++p;
    }
    std::size_t n = 0;
    while (*p && *p != '\n' && *p != '\r' && n + 1 < size) {
        out[n++] = *p == '\t' ? ' ' : *p;
        ++p;
    }
    out[n] = '\0';
}

}  // namespace

bool clipboard_popup_open() { return gOpen; }

void clipboard_theme_changed() {
    if (gCloseIcon.load_svg(INSTANTOS_ICONS_DIR "close.svg", 16, 16)) {
        gCloseIcon.tint(ui::theme().textDim);
    }
}
std::uint64_t clipboard_popup_generation() { return gGeneration; }

bool clipboard_take_paste() {
    const bool paste = gPasteId != 0;
    gPasteId = 0;
    return paste;
}

Rect clipboard_popup_rect(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH) {
    return card_rect(layout, screenW, screenH);
}

bool clipboard_refresh(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH, Rect* dirty) {
    if (!gOpen || ic_sequence() == gSequence) return false;
    const Rect before = card_rect(layout, screenW, screenH);
    reload();
    *dirty = dirty->unite(before).unite(card_rect(layout, screenW, screenH));
    return true;
}

bool clipboard_key(const std::Event& event, const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH,
                   Rect* dirty) {
    if (event.type != std::EventType::Key) return false;
    const bool press = event.key.action != std::KeyEventAction::Release;
    const bool super = (event.key.modifiers & std::KeyModifierSuper) != 0;
    const std::uint16_t key = event.key.keycode;
    const Rect before = card_rect(layout, screenW, screenH);
    if (!gOpen) {
        if (!(press && event.key.action == std::KeyEventAction::Press && super && key == std::KeyV)) return false;
        open_popup();
        *dirty = dirty->unite(card_rect(layout, screenW, screenH));
        return true;
    }
    // Open: every key is ours (the keyboard is grabbed anyway).
    if (!press) return true;
    switch (key) {
    case std::KeyEscape: close_popup(); break;
    case std::KeyV:
        if (super) close_popup();
        break;
    case std::KeyUp:
        if (gSelected > 0) --gSelected;
        break;
    case std::KeyDown:
        if (gSelected + 1 < gCount) ++gSelected;
        break;
    case std::KeyPageUp: gSelected = gSelected > kMaxVisible ? gSelected - kMaxVisible : 0; break;
    case std::KeyPageDown:
        gSelected = gSelected + kMaxVisible < gCount ? gSelected + kMaxVisible : (gCount ? gCount - 1 : 0);
        break;
    case std::KeyHome: gSelected = 0; break;
    case std::KeyEnd: gSelected = gCount ? gCount - 1 : 0; break;
    case std::KeyEnter:
    case std::KeypadEnter:
        if (event.key.action == std::KeyEventAction::Press) paste(gSelected);
        break;
    case std::KeyDelete:
        if (event.key.action == std::KeyEventAction::Press) remove(gSelected);
        break;
    default: break;
    }
    keep_selected_visible();
    changed();
    *dirty = dirty->unite(before).unite(card_rect(layout, screenW, screenH));
    return true;
}

bool clipboard_pointer(const std::Event& event, std::uint16_t previousButtons, const TaskbarLayout& layout,
                       std::uint32_t screenW, std::uint32_t screenH, Rect* dirty) {
    if (!gOpen || event.type != std::EventType::Pointer) return false;
    const Rect card = card_rect(layout, screenW, screenH);
    const int x = event.pointer.x, y = event.pointer.y;
    const bool pressed = (event.pointer.buttons & ~previousButtons) != 0;

    int hover = -1;
    bool hoverRemove = false;
    for (int i = 0; i < visible_rows() && gCount; ++i) {
        const Rect row = row_rect(card, i);
        if (row.contains(x, y)) {
            hover = gTop + i;
            hoverRemove = remove_rect(row).contains(x, y);
        }
    }
    const bool hoverClear = gCount > 0 && clear_rect(card).contains(x, y);
    if (hover != gHover || hoverRemove != gHoverRemove || hoverClear != gHoverClear) {
        gHover = hover;
        gHoverRemove = hoverRemove;
        gHoverClear = hoverClear;
        changed();
        *dirty = dirty->unite(card);
    }
    if (event.pointer.action == std::PointerEventAction::Scroll) {
        const int delta = event.pointer.deltaY > 0 ? -1 : event.pointer.deltaY < 0 ? 1 : 0;
        const int top = gTop + delta;
        if (delta && top >= 0 && top <= gCount - kMaxVisible) {
            gTop = top;
            changed();
            *dirty = dirty->unite(card);
        }
        return true;
    }
    if (!pressed) return true;
    if (!card.contains(x, y)) {
        close_popup();   // a click elsewhere closes it (and goes nowhere else)
    } else if (hoverClear) {
        ic_clear();
        reload();
    } else if (hover >= 0) {
        if (hoverRemove) remove(hover); else paste(hover);
    }
    *dirty = dirty->unite(card).unite(card_rect(layout, screenW, screenH));
    return true;
}

void draw_clipboard_popup(ui::Canvas& canvas, const TaskbarLayout& layout, std::uint32_t screenW,
                          std::uint32_t screenH) {
    if (!gOpen) return;
    const ui::Theme& t = ui::theme();
    const Rect card = card_rect(layout, screenW, screenH);
    canvas.fill_rounded(card, t.cardRadius, t.window);
    canvas.frame(card, t.border, 1, t.cardRadius);
    canvas.text({ card.x + 16, card.y + 12, 200, 24 }, "Clipboard", t.fontTitle(), t.text,
                ui::AlignLeft | ui::AlignMiddle);
    if (gCount > 0) {
        const Rect clear = clear_rect(card);
        if (gHoverClear) canvas.fill_rounded(clear, t.radius, t.controlHover);
        canvas.text(clear, "Clear all", t.fontMedium(), gHoverClear ? t.accentHover : t.accent,
                    ui::AlignCenter | ui::AlignMiddle);
    }
    canvas.fill({ card.x + 1, card.y + kHeaderHeight - 1, card.width - 2, 1 }, t.divider);

    if (gCount == 0) {
        const Rect row = row_rect(card, 0);
        canvas.text({ row.x, row.y + 12, row.width, 20 }, "Nothing copied yet", t.fontMedium(), t.text,
                    ui::AlignCenter | ui::AlignMiddle);
        canvas.text({ row.x, row.y + 32, row.width, 18 }, "Copy text, or take a screenshot with PrintScreen",
                    t.fontSmall(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
        return;
    }

    for (int i = 0; i < visible_rows(); ++i) {
        const int index = gTop + i;
        if (index >= gCount) break;
        const ic_entry& e = gEntries[index];
        const Rect row = row_rect(card, i);
        const Rect band = { row.x, row.y + 2, row.width, row.height - 4 };
        if (index == gSelected) {
            canvas.fill_rounded(band, t.rowRadius, t.selection);
            canvas.fill_rounded({ band.x, band.y + (band.height - 16) / 2, 3, 16 }, 2, t.selectionMarker);
        } else if (index == gHover) {
            canvas.fill_rounded(band, t.rowRadius, t.controlHover);
        }

        char meta[96] = {};
        source_name(e, meta, sizeof(meta));
        // Two lines (a title and the source), or three for a text whose
        // second line shows too.
        int metaY = row.y + 34;
        int textX = row.x + 14;
        const int textRight = row.right() - 44;
        if (is_image(e)) {
            Thumb* thumb = thumb_for(e.id);
            const Rect box = { row.x + 12, row.y + (row.height - kThumbHeight) / 2, kThumbWidth, kThumbHeight };
            canvas.fill_rounded(box, t.rowRadius, t.subtle);
            if (thumb && !thumb->failed && thumb->image.valid()) {
                canvas.image(thumb->image, ui::Point { box.x + (box.width - thumb->image.width()) / 2,
                                                       box.y + (box.height - thumb->image.height()) / 2 });
            }
            textX = box.right() + 12;
            char title[64] = "Image";
            int w = 0, h = 0;
            if ((thumb && thumb->width > 0 && (w = thumb->width, h = thumb->height)) || png_size(e.id, &w, &h)) {
                append(title, sizeof(title), " \xC2\xB7 ");
                append_number(title, sizeof(title), static_cast<std::uint64_t>(w));
                append(title, sizeof(title), " \xC3\x97 ");
                append_number(title, sizeof(title), static_cast<std::uint64_t>(h));
            }
            canvas.text({ textX, row.y + 13, textRight - textX, 18 }, title, t.fontMedium(), t.text,
                        ui::AlignLeft | ui::AlignMiddle);
        } else {
            char first[160], second[160];
            preview_line(e, 0, first, sizeof(first));
            preview_line(e, 1, second, sizeof(second));
            const int top = second[0] ? row.y + 6 : row.y + 13;
            canvas.text({ textX, top, textRight - textX, 18 }, first[0] ? first : (has_text(e) ? "(blank)" : e.mimes[0]),
                        index == gSelected ? t.fontMedium() : t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
            if (second[0]) {
                canvas.text({ textX, row.y + 24, textRight - textX, 18 }, second, t.font(), t.textDim,
                            ui::AlignLeft | ui::AlignMiddle);
                metaY = row.y + 43;
            }
        }
        append(meta, sizeof(meta), " \xC2\xB7 ");
        age(e, meta, sizeof(meta));
        canvas.text({ textX, metaY, textRight - textX, 16 }, meta, t.fontSmall(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);

        if (index == gHover || index == gSelected) {
            const Rect x = remove_rect(row);
            if (index == gHover && gHoverRemove) canvas.fill_rounded(x, t.radius, t.controlHover);
            if (gCloseIcon.valid()) {
                canvas.image(gCloseIcon, ui::Point { x.x + 6, x.y + 6 });
            }
        }
    }
    if (gCount > kMaxVisible) {
        // Where the shown rows are in the history: a thin bar on the right.
        const int trackY = card.y + kHeaderHeight + 4;
        const int trackH = visible_rows() * kRowHeight - 8;
        const int thumbH = trackH * kMaxVisible / gCount;
        const int thumbY = trackY + (trackH - thumbH) * gTop / (gCount - kMaxVisible);
        canvas.fill_rounded({ card.right() - 6, thumbY, 3, thumbH }, 2, t.borderControl);
    }
}
