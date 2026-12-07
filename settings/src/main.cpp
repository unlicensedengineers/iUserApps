// Settings' shell (plans/settings-app.md §2, §5, §7): the nav pane, the
// header, search, history and the page builder the pages use.
//
//   settings.app [PAGE]   opens at PAGE (display, sound, ethernet, ...)
//
// A second launch while it runs goes through the compositor, which focuses
// this window and leaves the page in /tmp/settings.open (read on focus).
#include "app.hpp"

#include <instantos/accounts.h>
#include <instantos/paths.h>
#include <stdlib.h>

namespace settings {

namespace {

constexpr const char* kOpenFile = "/tmp/settings.open";
constexpr int kNavRow = 36;    // a 34 px row and a 2 px gap (Zandex design)
constexpr int kNavTop = 118;
constexpr int kResultRow = 52;
constexpr int kMaxResults = 6;
constexpr int kPendingNone = 0;

// The nav pane's categories, in order (§2.5).
const char* const kCategories[] = { "home", "system", "network", "devices", "personalization", "apps",
                                    "accounts", "time", "accessibility", "privacy", "update" };
constexpr int kCategoryCount = sizeof(kCategories) / sizeof(kCategories[0]);

const char* category_of(const PageInfo* page) {
    return page ? (page->parent ? page->parent : page->id) : "home";
}

}  // namespace

// ---- the nav pane -----------------------------------------------------------------

// The account card at the top, then the categories (rows of 40 px; the
// selected one white with the accent marker, as in the Figma frames).
class NavList : public ui::Control {
public:
    NavList(ui::Window* window, SettingsApp* app) : ui::Control(window), app_(app) {}

    int selected() const {
        const char* category = category_of(app_->current());
        for (int i = 0; i < kCategoryCount; ++i) {
            if (std::strcmp(kCategories[i], category) == 0) return i;
        }
        return 0;
    }

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        // The account card: who this runs as.
        ac_account me = {};
        if (ac_me(&me) != 0) {
            copy(me.name, sizeof(me.name), "root");
            copy(me.display_name, sizeof(me.display_name), "root");
            me.flags = AC_ADMIN;
        }
        const Rect account = { 12, 10, bounds().width - 24, 56 };
        if (hot_ == -2) canvas.fill_rounded(account, t.radius, t.subtle);
        canvas.fill_circle({ account.x + 28, account.y + 28 }, 20, t.accentSoft);
        const char initial[2] = { ac_initial(&me), '\0' };
        canvas.text({ account.x + 8, account.y + 8, 40, 40 }, initial, t.fontTitle(), t.accent, ui::AlignCenter | ui::AlignMiddle);
        canvas.text({ account.x + 60, account.y + 9, account.width - 64, 20 }, me.display_name, t.fontTitle(), t.text);
        canvas.text({ account.x + 60, account.y + 29, bounds().width - account.x - 66, 18 },
                    (me.flags & AC_ADMIN) ? "Administrator \xC2\xB7 local account" : "Standard user \xC2\xB7 local account",
                    t.fontSmall(), t.textDim);
        const int selected = this->selected();
        for (int i = 0; i < kCategoryCount; ++i) {
            const PageInfo* page = find_page(kCategories[i]);
            // Zandex: the selected row in the soft selection colour with the
            // text in ink and the icon in the deep accent; the others in the
            // strong secondary ink.
            const Rect row = { 12, kNavTop + i * kNavRow, bounds().width - 24, kNavRow - 2 };
            const bool on = i == selected;
            const ui::Color rest = t.color("text/strong", t.text);
            if (on) {
                canvas.fill_rounded(row, t.rowRadius, t.selection);
            } else if (i == hot_) {
                canvas.fill_rounded(row, t.rowRadius, t.subtle);
            }
            if (const ui::Image* image = icon(page->icon, on ? t.color("accent/soft-text", t.accent) : rest, 16)) {
                canvas.image(*image, ui::Point { row.x + 10, row.y + (row.height - 16) / 2 });
            }
            canvas.text({ row.x + 34, row.y, row.width - 42, row.height }, page->title, on ? t.fontMedium() : t.font(),
                        on ? t.text : rest);
            if (focused() && i == cursor_ && showCursor_) {
                canvas.frame(row.inset(-2), t.focus, 2, t.radius + 2);
            }
        }
    }

    bool key_down(const ui::KeyEvent& key) override {
        if (key.ctrl() || key.alt()) return false;
        int at = showCursor_ ? cursor_ : selected();
        if (key.key == std::KeyUp && at > 0) {
            --at;
        } else if (key.key == std::KeyDown && at + 1 < kCategoryCount) {
            ++at;
        } else if (key.key == std::KeyHome) {
            at = 0;
        } else if (key.key == std::KeyEnd) {
            at = kCategoryCount - 1;
        } else if (key.key == std::KeyEnter || key.key == std::KeypadEnter || key.key == std::KeySpace) {
            app_->navigate(kCategories[at]);
            return true;
        } else {
            return false;
        }
        cursor_ = at;
        showCursor_ = true;
        // The page follows the selection (§7).
        app_->navigate(kCategories[at]);
        invalidate();
        return true;
    }

    void mouse_move(const ui::MouseEvent& mouse) override {
        const int hot = hit(mouse.x, mouse.y);
        if (hot != hot_) {
            hot_ = hot;
            invalidate();
        }
    }
    void mouse_leave() override {
        hot_ = -1;
        invalidate();
    }
    void mouse_up(const ui::MouseEvent& mouse) override {
        if (mouse.button != ui::MouseLeft) return;
        const int at = hit(mouse.x, mouse.y);
        showCursor_ = false;
        if (at == -2) {
            app_->navigate("your-info");
        } else if (at >= 0) {
            cursor_ = at;
            app_->navigate(kCategories[at]);
        }
    }
    bool focusable() const override { return true; }
    void focus_changed(bool focused) override {
        if (focused) cursor_ = selected();
        invalidate();
    }

private:
    int hit(int x, int y) const {
        if (x < 12 || x >= bounds().width - 12) return -1;
        if (y >= 10 && y < 66) return -2;
        if (y < kNavTop) return -1;
        const int i = (y - kNavTop) / kNavRow;
        return i < kCategoryCount ? i : -1;
    }

    SettingsApp* app_;
    int hot_ = -1;
    int cursor_ = 0;
    bool showCursor_ = false;
};

// ---- search results ----------------------------------------------------------------

// Drops down under the search box (§5): up to 6 rows, the matched part of
// each title in Medium, the page under it.
class SearchResults : public ui::Control {
public:
    SearchResults(ui::Window* window, SettingsApp* app) : ui::Control(window), app_(app) {}

    int indices[kMaxResults] = {};
    int count = 0;
    int selected = 0;
    char query[64] = {};

protected:
    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        const Rect all = { 0, 0, bounds().width, bounds().height };
        canvas.fill_rounded(all, t.cardRadius, t.window);
        canvas.frame(all, t.border, 1, t.cardRadius);
        if (count == 0) {
            char line[120] = "No settings match \xE2\x80\x9C";
            append(line, sizeof(line), query);
            append(line, sizeof(line), "\xE2\x80\x9D.");
            canvas.text({ 16, 0, all.width - 32, all.height }, line, t.font(), t.textDim);
            return;
        }
        int n = 0;
        const SearchEntry* entries = search_entries(&n);
        for (int i = 0; i < count; ++i) {
            const SearchEntry& e = entries[indices[i]];
            const Rect row = { 6, 6 + i * kResultRow, all.width - 12, kResultRow - 4 };
            if (i == selected) {
                canvas.fill_rounded(row, t.rowRadius, t.selection);
            } else if (i == hot_) {
                canvas.fill_rounded(row, t.radius, t.subtle);
            }
            if (const ui::Image* image = icon(e.icon, t.text, 20)) {
                canvas.image(*image, ui::Point { row.x + 12, row.y + (row.height - 20) / 2 });
            }
            // The title, the matched part stronger.
            const int at = find_ci(e.title, query);
            const int qn = static_cast<int>(std::strlen(query));
            int x = row.x + 44;
            const int y = row.y + 6;
            auto piece = [&](int from, int length, const ui::Font& font) {
                if (length <= 0) return;
                char part[96];
                const int n2 = length < 95 ? length : 95;
                std::memcpy(part, e.title + from, static_cast<std::size_t>(n2));
                part[n2] = '\0';
                canvas.text({ x, y, row.right() - x - 8, 20 }, part, font, t.text);
                x += font.width(part);
            };
            const int length = static_cast<int>(std::strlen(e.title));
            if (at >= 0 && qn > 0) {
                piece(0, at, t.font());
                piece(at, qn, t.fontMedium());
                piece(at + qn, length - at - qn, t.font());
            } else {
                piece(0, length, t.font());
            }
            const PageInfo* page = find_page(e.page);
            char sub[128] = {};
            copy(sub, sizeof(sub), page ? page->title : "");
            if (at < 0 && e.words[0]) {
                // Found by another word: say which.
                const char* w = e.words;
                while (*w) {
                    const char* end = w;
                    while (*end && *end != ',') ++end;
                    char word[48] = {};
                    const int wl = static_cast<int>(end - w) < 47 ? static_cast<int>(end - w) : 47;
                    std::memcpy(word, w, static_cast<std::size_t>(wl));
                    if (find_ci(word, query) >= 0) {
                        append(sub, sizeof(sub), " \xC2\xB7 \xE2\x80\x9C");
                        append(sub, sizeof(sub), word);
                        append(sub, sizeof(sub), "\xE2\x80\x9D");
                        break;
                    }
                    w = *end ? end + 1 : end;
                    while (*w == ' ') ++w;
                }
            }
            canvas.text({ row.x + 44, row.y + 26, row.width - 52, 18 }, sub, t.fontSmall(), t.textDim);
        }
    }

    void mouse_move(const ui::MouseEvent& mouse) override {
        const int i = row_at(mouse.y);
        if (i != hot_) {
            hot_ = i;
            invalidate();
        }
    }
    void mouse_leave() override {
        hot_ = -1;
        invalidate();
    }
    void mouse_up(const ui::MouseEvent& mouse) override {
        const int i = row_at(mouse.y);
        if (mouse.button == ui::MouseLeft && i >= 0) app_->open_result(i);
    }

private:
    int row_at(int y) const {
        const int i = (y - 6) / kResultRow;
        return y >= 6 && i < count ? i : -1;
    }

    SettingsApp* app_;
    int hot_ = -1;
};

// ---- the window -------------------------------------------------------------------

namespace {
int gPendingTimer = 0;
const char* gPendingPage = nullptr;
bool gPendingRemember = true;
bool gPendingRebuild = false;
char gPendingHighlight[96] = {};
char gStartPage[48] = {};
}  // namespace

SettingsApp::SettingsApp()
    : search_(this), backButton_(this), crumb_(this), headerSwitch_(this, "Off"), headerButton_(this, ""), title_(this),
      view_(this), form_(this),
      sheet_(this) {}

SettingsApp::~SettingsApp() {
    clear_page();
}

void SettingsApp::on_create() {
    const ui::Theme& t = ui::theme();
    titleFont_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 24);
    clockFont_.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 44);
    nav_ = new NavList(this, this);
    search_.bring_to_front();
    search_.set_placeholder("Find a setting");
    search_.set_icon(icon("search", t.textDim, 16));
    search_.on_change = [this](const char* text) { run_search(text); };
    search_.on_enter = [this](const char*) {
        if (results_ && results_->visible() && results_->count > 0) open_result(results_->selected);
    };
    search_.on_focus_change = [this](bool focused) {
        if (!focused) show_search(false);
    };
    backButton_.set_style(ui::Button::Style::Ghost);
    backButton_.set_icon(icon("back", t.text, 16));
    backButton_.on_click = [this] { back(); };
    crumb_.set_style(ui::Button::Style::Ghost);
    crumb_.on_click = [this] {
        if (page_ && page_->parent) navigate(page_->parent);
    };
    title_.set_font(titleFont_.valid() ? &titleFont_ : &t.fontHeading());
    results_ = new SearchResults(this, this);
    results_->set_visible(false);
    sheet_.bring_to_front();
    sheet_.on_choice = [this](int choice) {
        if (revertTimer_) {
            kill_timer(revertTimer_);
            revertTimer_ = 0;
        }
        if (sheetThen_) sheetThen_(choice);
        sheetThen_.reset();
    };
    layout_shell();
    liveTimer_ = set_timer(1000);
    navigate(gStartPage[0] ? gStartPage : "home", false);
}

void SettingsApp::on_size(ui::Size) {
    layout_shell();
    if (page_) rebuild();
}

void SettingsApp::layout_shell() {
    const ui::Size size = client_size();
    if (nav_) nav_->set_bounds({ 0, 0, kNavWidth, size.height });
    search_.set_bounds({ 12, 74, kNavWidth - 24, 32 });
    const int viewWidth = size.width - kNavWidth;
    // 40 px from the nav pane, as in the design; centred once the column
    // reaches its widest.
    columnWidth_ = viewWidth - 80 < 960 ? viewWidth - 80 : 960;
    if (columnWidth_ < 200) columnWidth_ = viewWidth - 16;
    columnX_ = (viewWidth - columnWidth_) / 2;
    view_.set_bounds({ kNavWidth, header_height(), viewWidth, size.height - header_height() });
    update_header();
}

void SettingsApp::update_header() {
    const int left = kNavWidth + columnX_;
    const bool hasBack = historyCount_ > 0;
    const bool hasParent = page_ && page_->parent;
    // The design: no back button (Alt+Left and the breadcrumb go back); a
    // sub-page's parent as a breadcrumb at 24, the title at 42 (24 on a top
    // page).
    (void)hasBack;
    backButton_.set_visible(false);
    if (hasParent) {
        const PageInfo* parent = find_page(page_->parent);
        crumb_.set_text(parent ? parent->title : "");
        crumb_.set_style(ui::Button::Style::Crumb);
        const int w = ui::theme().fontSmallMedium().width(crumb_.text());
        crumb_.set_bounds({ left, 24, w, 16 });
        crumb_.set_visible(true);
        title_.set_bounds({ left, 42, columnWidth_, 32 });
    } else {
        crumb_.set_visible(false);
        title_.set_bounds({ left, 24, columnWidth_, 32 });
    }
    title_.set_text(page_ ? page_->title : "");
    Rect tb = title_.bounds();
    // Room for the page's switch or button at the right (the label would
    // take their clicks).
    if (headerSwitch_.visible() || headerButton_.visible()) {
        title_.set_bounds({ tb.x, tb.y, tb.width - 200, tb.height });
    }
    headerSwitch_.set_bounds({ tb.x + columnWidth_ - 68, tb.y + 6, 68, 20 });
    const int hbw = ui::theme().fontMedium().width(headerButton_.text()) + 46;
    headerButton_.set_bounds({ tb.x + columnWidth_ - hbw, tb.y, hbw, 32 });
    invalidate({ kNavWidth, 0, client_size().width - kNavWidth, kHeaderHeight });
    view_.set_bounds({ kNavWidth, header_height(), client_size().width - kNavWidth, client_size().height - header_height() });
}

// Light/dark changed: the header's icons in the new colours, the page again.
void SettingsApp::on_theme_changed() {
    const ui::Theme& t = ui::theme();
    search_.set_icon(icon("search", t.textDim, 16));
    backButton_.set_icon(icon("back", t.text, 16));
    rebuild();
}

void SettingsApp::on_paint(ui::Canvas& canvas, const Rect& dirty) {
    const ui::Theme& t = ui::theme();
    // Zandex: the page on the window colour, the nav pane on the sidebar
    // colour with a quiet line on its right.
    const ui::Size size = client_size();
    canvas.fill(dirty, t.window);
    canvas.fill({ 0, 0, kNavWidth - 1, size.height }, t.canvas);
    canvas.fill({ kNavWidth - 1, 0, 1, size.height }, t.divider);
    // The breadcrumb's chevron.
    if (crumb_.visible()) {
        if (const ui::Image* chevron = icon("chevron-right", t.textDisabled, 12)) {
            const Rect b = crumb_.bounds();
            canvas.image(*chevron, ui::Point { b.right() + 4, b.y + 2 });
        }
    }
}

// ---- navigation -------------------------------------------------------------------

void SettingsApp::navigate(const char* id, bool remember, const char* highlight) {
    // Copied: the id may be in a buffer that is gone by the time it is used.
    static char wanted[48];
    copy(wanted, sizeof(wanted), id);
    gPendingPage = wanted;
    gPendingRemember = remember;
    gPendingRebuild = false;
    copy(gPendingHighlight, sizeof(gPendingHighlight), highlight ? highlight : "");
    if (gPendingTimer) kill_timer(gPendingTimer);
    gPendingTimer = set_timer(1, false);   // after the event that asked (its control may go)
}

void SettingsApp::rebuild() {
    if (gPendingPage) return;   // a navigation is on its way
    gPendingRebuild = true;
    if (gPendingTimer) kill_timer(gPendingTimer);
    gPendingTimer = set_timer(1, false);
}

void SettingsApp::back() {
    if (historyCount_ == 0) return;
    const char* to = history_[--historyCount_];
    if (page_ && futureCount_ < 32) future_[futureCount_++] = page_->id;
    navigate(to, false);
}

void SettingsApp::forward() {
    if (futureCount_ == 0) return;
    const char* to = future_[--futureCount_];
    if (page_ && historyCount_ < 32) history_[historyCount_++] = page_->id;
    navigate(to, false);
}

void SettingsApp::clear_page() {
    for (int i = ownedCount_ - 1; i >= 0; --i) {
        delete owned_[i];
    }
    ownedCount_ = 0;
    rowCount_ = 0;
    card_ = nullptr;
    lastRow_ = nullptr;
    flashed_ = nullptr;
    clock_ = clockDate_ = volumeText_ = nullptr;
    volume_ = nullptr;
}

ui::Control* SettingsApp::content() { return view_.content(); }

void SettingsApp::on_timer(int id) {
    if (id == identifyTimer_) {
        identifyTimer_ = 0;
        identifyStage_ = nullptr;   // a rebuild drew it afresh
        if (page_ && std::strcmp(page_->id, "display") == 0) rebuild();
        return;
    }
    if (id == gPendingTimer) {
        gPendingTimer = 0;
        const bool rebuildOnly = gPendingRebuild && !gPendingPage;
        const int scroll = view_.scroll();
        if (!rebuildOnly) {
            const char* id2 = gPendingPage;
            gPendingPage = nullptr;
            const PageInfo* to = find_page(id2);
            pageArg_[0] = '\0';
            if (!to) {
                copy(pageArg_, sizeof(pageArg_), id2);
                to = find_page("home");
            }
            if (to != page_) {
                if (gPendingRemember && page_ && historyCount_ < 32) {
                    history_[historyCount_++] = page_->id;
                    futureCount_ = 0;
                }
                editingIp_ = editingDns_ = false;
                formError_[0] = saveError_[0] = '\0';
            }
            page_ = to;
            copy(pendingFlash_, sizeof(pendingFlash_), gPendingHighlight);
        }
        gPendingRebuild = false;
        show_search(false);
        clear_page();
        headerSwitch_.set_visible(false);
        headerSwitch_.on_change = [](bool) {};
        headerButton_.set_visible(false);
        headerButton_.on_click = [] {};
        y_ = 8;
        if (page_->build) {
            (this->*(page_->build))();
        } else {
            build_unavailable();
        }
        view_.set_content_height(y_ + 32);
        view_.scroll_to(rebuildOnly ? scroll : 0);
        update_header();
        if (nav_) nav_->invalidate();
        stamp_ = page_stamp();
        invalidate();
        // For the checks (tools/settings-check): which page is shown.
        char line[96] = "[settings] page ";
        append(line, sizeof(line), page_->id);
        append(line, sizeof(line), rebuildOnly ? " (rebuilt)\n" : "\n");
        std::serial_write(line, std::strlen(line));
        if (pendingFlash_[0]) {
            flash(pendingFlash_);
            pendingFlash_[0] = '\0';
        }
        return;
    }
    if (id == liveTimer_) {
        page_tick();
        // Rebuilt when what it shows changed, unless the user is in the
        // middle of something there.
        const bool busy = popup() || sheet_.is_open() || (volume_ && volume_->dragging()) ||
                          (focused_control() && focused_control() != &search_ &&
                           focused_control()->parent() && focused_control()->parent() != root() &&
                           (editingIp_ || editingDns_));
        if (!busy && !gPendingTimer) {
            const std::uint64_t now = page_stamp();
            if (now != stamp_) {
                stamp_ = now;
                rebuild();
            }
        }
        return;
    }
    if (id == flashTimer_) {
        flashTimer_ = 0;
        if (flashed_) flashed_->set_highlight(false);
        flashed_ = nullptr;
        return;
    }
    if (id == revertTimer_) {
        if (--revertSeconds_ <= 0) {
            kill_timer(revertTimer_);
            revertTimer_ = 0;
            // No answer: the old configuration comes back (§3.9).
            sheet_.on_choice(1);
            return;
        }
        char message[160] = "Your address changes back in ";
        append_u64(message, sizeof(message), static_cast<std::uint64_t>(revertSeconds_));
        append(message, sizeof(message), " s unless you keep it.");
        sheet_.show("Keep these network settings?", message, "Keep changes", "Revert");
        return;
    }
}

void SettingsApp::on_focus(bool focused) {
    if (!focused) return;
    // A second launch asked for a page (the compositor left it here).
    char page[64] = {};
    if (read_file(kOpenFile, page, sizeof(page)) > 0) {
        std::unlink(kOpenFile);
        for (char* c = page; *c; ++c) {
            if (*c == '\n' || *c == '\r' || *c == ' ') *c = '\0';
        }
        if (page[0]) navigate(page);
    }
}

// A search result or deep link landed on this setting: tinted for 1.5 s and
// scrolled into view (§6.9).
void SettingsApp::flash(const char* title) {
    for (int i = 0; i < rowCount_; ++i) {
        Row* row = rows_[i];
        if (std::strcmp(row->title(), title) != 0) continue;
        Rect at = row->bounds();
        for (const ui::Control* up = row->parent(); up && up != content(); up = up->parent()) {
            at = at.offset(up->bounds().x, up->bounds().y);
        }
        view_.ensure_visible({ at.x, at.y - 16, at.width, at.height + 32 });
        row->set_highlight(true);
        flashed_ = row;
        if (flashTimer_) kill_timer(flashTimer_);
        flashTimer_ = set_timer(1500, false);
        return;
    }
}

// ---- the page builder -------------------------------------------------------------

// A group's heading (Figma: SemiBold 14, 8 above its card).
void SettingsApp::heading(const char* text) {
    if (y_ > 8) y_ += 14;   // none above the page's first group
    ui::Label* label = own(new ui::Label(content(), text));
    label->set_font(&ui::theme().fontTitle());
    label->set_bounds({ columnX_, y_, columnWidth_, 20 });
    y_ += 28;
}

void SettingsApp::note(const char* text, Color color) {
    ui::Label* label = own(new ui::Label(content(), text));
    label->set_font(&ui::theme().fontSmall());
    label->set_color(color);
    label->set_bounds({ columnX_ + 4, y_, columnWidth_ - 8, 20 });
    y_ += 28;
}

void SettingsApp::banner(const char* text, const char* iconName, Color fill, Color edge, Color ink) {
    Card* card = own(new Card(content()));
    card->set_fill(fill).set_edge(edge);
    card->set_bounds({ columnX_, y_, columnWidth_, 44 });
    if (iconName) {
        ui::ImageView* image = own(new ui::ImageView(card));
        image->set_image(icon(iconName, ink, 18));
        image->set_bounds({ 14, 13, 18, 18 });
    }
    ui::Label* label = own(new ui::Label(card, text));
    label->set_color(ink);
    label->set_bounds({ iconName ? 44 : 16, 0, columnWidth_ - 60, 44 });
    y_ += 44 + 12;
}

StatusCard* SettingsApp::status(const char* iconName, Color tile, Color glyph, const char* headline,
                                const char* detail, int height) {
    StatusCard* card = own(new StatusCard(content()));
    card->set_icon(iconName, tile, glyph).set_headline(headline).set_detail(detail);
    card->set_bounds({ columnX_, y_, columnWidth_, height });
    y_ += height + 16;
    return card;
}

Card* SettingsApp::begin_card() {
    card_ = own(new Card(content()));
    card_->set_bounds({ columnX_, y_, columnWidth_, 0 });
    cardY_ = 0;
    cardRows_ = 0;
    return card_;
}

Row* SettingsApp::row(const char* iconName, const char* title, const char* description, int height) {
    if (!card_) begin_card();
    Row* r = own(new Row(card_));
    r->set_icon(iconName).set_title(title);
    if (description) r->set_description(description);
    r->set_divider(cardRows_ > 0);
    const int h = height > 0 ? height : description ? 59 : 52;   // the design's rows
    r->set_bounds({ 0, cardY_, columnWidth_, h });
    cardY_ += h;
    ++cardRows_;
    lastRow_ = r;
    if (rowCount_ < 160) rows_[rowCount_++] = r;
    rightEdge_ = 0;
    return r;
}

void SettingsApp::end_card() {
    if (!card_) return;
    Rect b = card_->bounds();
    b.height = cardY_;
    card_->set_bounds(b);
    y_ += cardY_ + 6;   // 20 to the next group's heading
    card_ = nullptr;
}

void SettingsApp::place_right(Row* r, ui::Control* control, int width, int height) {
    const Rect rb = r->bounds();
    const int right = rightEdge_ ? rightEdge_ - 8 : rb.width - 16;
    const int x = right - width;
    control->set_bounds({ x, (rb.height - height) / 2, width, height });
    rightEdge_ = x;
    r->set_value_right(x - 4);
}

ui::Button* SettingsApp::button(Row* r, const char* text, ui::Button::Style style) {
    ui::Button* b = own(new ui::Button(r, text));
    b->set_style(style);
    int width = ui::theme().fontMedium().width(text) + 32;
    if (width < 76) width = 76;
    place_right(r, b, width, 32);
    return b;
}

ui::Select* SettingsApp::select(Row* r, int width) {
    ui::Select* s = own(new ui::Select(r));
    place_right(r, s, width, 32);
    return s;
}

ui::Button* SettingsApp::heading_link(const char* text, const char* linkText, const char* linkIcon) {
    const ui::Theme& t = ui::theme();
    if (y_ > 8) y_ += 14;
    ui::Label* label = own(new ui::Label(content(), text));
    label->set_font(&t.fontTitle());
    label->set_bounds({ columnX_, y_ + 4, columnWidth_ - 160, 20 });
    ui::Button* link = own(new ui::Button(content(), linkText));
    link->set_style(ui::Button::Style::Link);
    int w = t.fontMedium().width(linkText);
    if (linkIcon) {
        link->set_icon(icon(linkIcon, t.color("accent/soft-text", t.accent), 16), icon(linkIcon, t.textDisabled, 16));
        w += 22;
    }
    link->set_bounds({ columnX_ + columnWidth_ - w, y_, w, 28 });
    y_ += 36;
    return link;
}

ui::Button* SettingsApp::header_button(const char* text, const char* iconName) {
    const ui::Theme& t = ui::theme();
    headerButton_.set_text(text);
    headerButton_.set_style(ui::Button::Style::Primary);
    headerButton_.set_icon(icon(iconName, t.accentText, 16), icon(iconName, t.textDim, 16));
    headerButton_.set_visible(true);
    return &headerButton_;
}

ui::Switch* SettingsApp::header_toggle(bool on, bool enabled) {
    headerSwitch_.on_change = [](bool) {};
    headerSwitch_.set_on(on);
    headerSwitch_.set_text(on ? "On" : "Off");
    headerSwitch_.set_enabled(enabled);
    headerSwitch_.set_visible(true);
    return &headerSwitch_;
}

// The design's toggle with its word ("On", "Off") to the left.
ui::Switch* SettingsApp::toggle(Row* r, bool on) {
    ui::Switch* sw = own(new ui::Switch(r, on ? "On" : "Off"));
    sw->set_on(on);
    place_right(r, sw, 36 + 10 + 22, 20);
    return sw;
}

void SettingsApp::link(Row* r, const char* page) {
    r->set_link(true);
    r->on_click = [this, page] { navigate(page); };
}

void SettingsApp::unavailable(Row* r, const char* reason) {
    r->set_unavailable(true);
    r->set_description(reason);
}

// ---- search -------------------------------------------------------------------------

void SettingsApp::show_search(bool show) {
    if (!results_) return;
    if (!show) {
        if (results_->visible()) {
            results_->set_visible(false);
            invalidate();
        }
        return;
    }
    const int rows = results_->count > 0 ? results_->count : 1;
    results_->set_bounds({ 12, 120, 340, rows * kResultRow + 8 });
    results_->bring_to_front();
    sheet_.bring_to_front();
    results_->set_visible(true);
    results_->invalidate();
}

void SettingsApp::run_search(const char* text) {
    char query[64] = {};
    std::size_t n = 0;
    while (*text == ' ') ++text;
    for (; text[n] && n + 1 < sizeof(query); ++n) query[n] = lower(text[n]);
    while (n > 0 && query[n - 1] == ' ') query[--n] = '\0';
    copy(results_->query, sizeof(results_->query), query);
    if (n == 0) {
        show_search(false);
        return;
    }
    // Ranked (§5): a title word's start > in the title > another word >
    // the page's name.
    int count = 0;
    const SearchEntry* entries = search_entries(&count);
    int scores[kMaxResults] = {};
    results_->count = 0;
    for (int i = 0; i < count; ++i) {
        const SearchEntry& e = entries[i];
        int score = 0;
        const int at = find_ci(e.title, query);
        if (at == 0 || (at > 0 && e.title[at - 1] == ' ')) score = 100;
        else if (at > 0) score = 80;
        else if (find_ci(e.words, query) >= 0) score = 60;
        else if (const PageInfo* page = find_page(e.page); page && find_ci(page->title, query) >= 0) score = 40;
        if (!score) continue;
        // Insert, keeping the best kMaxResults.
        int slot = results_->count;
        if (slot == kMaxResults) {
            if (score <= scores[kMaxResults - 1]) continue;
            slot = kMaxResults - 1;
        } else {
            ++results_->count;
        }
        while (slot > 0 && scores[slot - 1] < score) {
            scores[slot] = scores[slot - 1];
            results_->indices[slot] = results_->indices[slot - 1];
            --slot;
        }
        scores[slot] = score;
        results_->indices[slot] = i;
    }
    results_->selected = 0;
    show_search(true);
}

void SettingsApp::open_result(int index) {
    if (!results_ || index < 0 || index >= results_->count) return;
    int count = 0;
    const SearchEntry& e = search_entries(&count)[results_->indices[index]];
    show_search(false);
    search_.set_text("");
    navigate(e.page, true, e.title);
}

// ---- keys ---------------------------------------------------------------------------

bool SettingsApp::on_key_down(const ui::KeyEvent& key) {
    const bool inSearch = focused_control() == &search_;
    if (results_ && results_->visible()) {
        if (key.key == std::KeyDown || key.key == std::KeyUp) {
            if (results_->count > 0) {
                const int n = results_->count;
                results_->selected = (results_->selected + (key.key == std::KeyDown ? 1 : n - 1)) % n;
                results_->invalidate();
            }
            return true;
        }
        if (key.key == std::KeyEscape) {
            show_search(false);
            return true;
        }
    }
    if (inSearch && key.key == std::KeyEscape && search_.text()[0]) {
        search_.set_text("");
        return true;
    }
    if ((key.ctrl() && key.key == std::KeyF) || key.key == std::KeyF3) {
        search_.focus();
        search_.select_all();
        return true;
    }
    if (key.ctrl() && key.key == std::KeyW) {
        close();
        return true;
    }
    if (key.alt() && key.key == std::KeyLeft) {
        back();
        return true;
    }
    if (key.alt() && key.key == std::KeyRight) {
        forward();
        return true;
    }
    if (key.alt() && key.key == std::KeyUp) {
        if (page_ && page_->parent) navigate(page_->parent);
        return true;
    }
    if (key.key == std::KeyBackspace && !inSearch) {
        back();
        return true;
    }
    if (key.key == std::KeyF5) {
        rebuild();
        return true;
    }
    return false;
}

void SettingsApp::on_mouse_down(const ui::MouseEvent&) {
    show_search(false);
}

}  // namespace settings

int main(int argc, char** argv) {
    if (argc > 1 && argv[1]) {
        settings::copy(settings::gStartPage, sizeof(settings::gStartPage), argv[1]);
    }
    std::unlink("/tmp/settings.open");
    return ui::run<settings::SettingsApp>({ .width = 1158, .height = 742, .title = "Settings" });
}
