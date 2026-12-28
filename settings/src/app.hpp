#pragma once
// The Settings window: the shell (nav pane, header, search, history) in
// main.cpp, the pages in pages.cpp.
#include "settings.hpp"
#include <ui/menu.hpp>

#include <instantos/audio.h>

namespace settings {

class NavList;
class SearchResults;

// A dialog of up to four labelled fields (passwords as dots), an optional
// Standard/Administrator choice, an error line, Cancel and OK.
// Text that wraps to its width (a dialog's description).
class WrapLabel : public ui::Control {
public:
    explicit WrapLabel(ui::Control* parent) : ui::Control(parent) {}
    WrapLabel& set_text(const char* text);
    // The height the text needs at `width`.
    int height_for(int width) const;

protected:
    void paint(ui::Canvas& canvas) override;

private:
    char text_[200] = {};
};

// A field's help or error under it: an alert icon when it's an error.
class FieldNote : public ui::Control {
public:
    explicit FieldNote(ui::Control* parent) : ui::Control(parent) {}
    void set(const char* text, bool error);
    bool empty() const { return !text_[0]; }

protected:
    void paint(ui::Canvas& canvas) override;

private:
    char text_[120] = {};
    bool error_ = false;
};

// The design's form dialog (Figma Settings 07 "Add a user"): a title, a
// description, fields with their help or error, two password fields side by
// side, the account type, the actions in their band.
class FormSheet : public ui::Sheet {
public:
    explicit FormSheet(ui::Window* window);
    void begin(const char* title, const char* subtitle, const char* ok);
    void add_field(const char* label, bool password, const char* text = "");
    // The last two fields side by side (a password and its confirmation).
    void pair_last_two() { paired_ = count_ - 2; }
    void add_type_choice(bool admin);
    void show();
    // Keeps it open with `text` under `field` (or under the last, -1) in red.
    void set_error(const char* text, int field);
    // Help under a field (dim), or nothing.
    void set_help(int field, const char* text);
    void set_ok_enabled(bool enabled) { ok_.set_enabled(enabled); }
    void close();
    const char* field(int i) const;
    bool admin() const;

    ui::Callback<void()> on_ok;
    // A field changed (the page checks it as it's typed).
    ui::Callback<void(int)> on_edit;

protected:
    void place() override;

private:
    int height() const;
    int field_height(int i) const;

    ui::Label title_;
    WrapLabel subtitle_;
    ui::Label labels_[4];
    ui::TextBox boxes_[4];
    FieldNote notes_[4];
    ui::Label typeLabel_;
    ui::RadioButton standard_;
    ui::RadioButton admin_;
    ui::Label standardNote_;
    ui::Label adminNote_;
    ui::Button cancel_;
    ui::Button ok_;
    int count_ = 0;
    int paired_ = -1;
    bool withType_ = false;
};

class SettingsApp : public ui::Window {
public:
    SettingsApp();
    ~SettingsApp() override;

    // Goes to a page (by id; an unknown one opens Home with a note).
    // `remember`: put the current one on the back stack.
    void navigate(const char* id, bool remember = true, const char* highlight = nullptr);
    void back();
    void forward();
    // Builds the current page again (after a change), keeping the scroll.
    void rebuild();
    const PageInfo* current() const { return page_; }

    // ---- the pages (pages.cpp) ----
    void build_home();
    void build_category();
    void build_unavailable();
    void build_display();
    void build_sound();
    void build_power();
    void build_storage();
    void build_clipboard();
    void build_about();
    void build_network();
    void build_ethernet();
    void build_wifi();
    void build_devices();
    void build_appearance();
    void build_updates();
    void build_privacy();
    void build_accessibility();
    void build_search();
    // A switch row for a per-account setting (on by default when `fallback`).
    ui::Switch* user_toggle(Row* r, const char* key, bool fallback, bool invert = false);
    void reset_password(std::uint32_t uid, const char* name);
    void build_network_advanced();
    void build_background();
    void build_colors();
    void build_start();
    void build_visual_effects();
    void build_screen_capture();
    void build_apps();
    void build_your_info();
    void build_signin();
    void build_users();
    // A setting's key for this account ("user.NAME.KEY"; KEY for root).
    void user_key(char* out, std::size_t size, const char* key);
    void build_datetime();

    // A number that changes when what the current page shows does (polled
    // each second; the page is built again when it moves).
    std::uint64_t page_stamp();
    // Each second: what changes without a rebuild (the clock).
    void page_tick();

protected:
    void on_create() override;
    void on_size(ui::Size size) override;
    void on_paint(ui::Canvas& canvas, const Rect& dirty) override;
    bool on_key_down(const ui::KeyEvent& key) override;
    void on_mouse_down(const ui::MouseEvent& mouse) override;
    void on_timer(int id) override;
    void on_focus(bool focused) override;
    bool on_close() override;
    void on_theme_changed() override;

private:
    friend class NavList;
    friend class SearchResults;

    // ---- the page builder ----
    void clear_page();
    template <class T> T* own(T* control) {
        if (ownedCount_ < kMaxOwned) {
            owned_[ownedCount_++] = control;
        }
        return control;
    }
    ui::Control* content();
    int column_x() const { return columnX_; }
    int column_width() const { return columnWidth_; }
    void space(int px) { y_ += px; }
    void heading(const char* text);
    void note(const char* text, Color color);
    void banner(const char* text, const char* icon, Color fill, Color edge, Color ink);
    StatusCard* status(const char* iconName, Color tile, Color glyph, const char* headline, const char* detail,
                       int height = 96);
    Card* begin_card();
    Row* row(const char* iconName, const char* title, const char* description = nullptr, int height = 0);
    void end_card();
    // Puts `control` at the right of `row` (width x height), centred.
    ui::Switch* toggle(Row* r, bool on);
    // The page's own on/off beside its title; hidden unless a page asks.
    ui::Switch* header_toggle(bool on, bool enabled);
    ui::Button* header_button(const char* text, const char* iconName);
    // A group's heading with a link at its right (Rescan, Reset): 28 tall.
    ui::Button* heading_link(const char* text, const char* linkText, const char* linkIcon = nullptr);
    template <class T> T* at_right(Row* row, T* control, int width, int height) {
        place_right(row, control, width, height);
        return control;
    }
    void place_right(Row* row, ui::Control* control, int width, int height);
    // Rows of the right side, from the right: the next control goes left of it.
    void reset_right() { rightEdge_ = 0; }
    ui::Button* button(Row* row, const char* text, ui::Button::Style style = ui::Button::Style::Standard);
    ui::Select* select(Row* row, int width = 240);
    void link(Row* row, const char* page);
    void unavailable(Row* row, const char* reason);
    void finish_page();
    void layout_shell();
    void update_header();
    void show_search(bool show);
    void run_search(const char* query);
    void open_result(int index);
    void show_all_results();
    int rank_search(const char* query, int* out, int max);
    char searchQuery_[64] = {};
    void flash(const char* title);
    // A question in a sheet; `then` gets the button (0: yes).
    template <class F> void ask(const char* title, const char* message, const char* yes, const char* no, F then) {
        sheetThen_ = then;
        sheet_.show(title, message, yes, no);
    }
    // The same with three answers (the last cancels).
    template <class F> void ask3(const char* title, const char* message, const char* a, const char* b, const char* c, F then) {
        sheetThen_ = then;
        sheet_.show(title, message, a, b, c);
    }

    // Pages' own helpers (pages.cpp).
    void read_sound();
    void set_volume(int volume, int mute);
    void read_network();
    bool apply_static(std::uint32_t address, std::uint32_t netmask, std::uint32_t gateway);
    void start_sync();
    void check_sync();

    static constexpr int kMaxOwned = 320;
    static constexpr int kNavWidth = 256;
    static constexpr int kHeaderHeight = 86;   // with a breadcrumb (Figma 02: the page 94 down)
    static constexpr int kHeaderPlain = 68;    // a top page (Figma 01: the title 24 down, the page 76)
    int header_height() const { return page_ && page_->parent ? kHeaderHeight : kHeaderPlain; }

    // ---- shell ----
    ui::Font titleFont_;        // the page title (SemiBold 24)
    ui::Font clockFont_;        // Date & time's clock (SemiBold 44)
    ui::TextBox search_;
    NavList* nav_ = nullptr;
    ui::Button backButton_;
    ui::Button crumb_;          // the parent page in the breadcrumb
    ui::Switch headerSwitch_;   // a page's switch beside its title (Wi-Fi, Bluetooth)
    ui::Button headerButton_;   // a page's action beside its title (Add user)
    ui::Label title_;
    ui::ScrollView view_;
    SearchResults* results_ = nullptr;
    FormSheet form_;
    ui::MessageSheet sheet_;    // last member: drawn over the rest

    const PageInfo* page_ = nullptr;
    char pageArg_[48] = {};     // the id asked for when it was unknown
    const char* history_[32] = {};
    int historyCount_ = 0;
    const char* future_[32] = {};
    int futureCount_ = 0;
    ui::Control* owned_[kMaxOwned] = {};
    int ownedCount_ = 0;
    Row* rows_[160] = {};        // every row of the page (search highlights one)
    int rowCount_ = 0;
    Card* card_ = nullptr;
    int cardY_ = 0;
    int cardRows_ = 0;
    int y_ = 0;
    int columnX_ = 0;
    int columnWidth_ = 0;
    int rightEdge_ = 0;
    Row* lastRow_ = nullptr;
    int liveTimer_ = 0;
    int flashTimer_ = 0;
    int identifyTimer_ = 0;               // Display's Identify, while the number shows
    char appFilter_[64] = {};             // Installed apps: the search
    int appSort_ = 0;                     // 0 name, 1 size
    bool appGrid_ = false;
    ui::Menu* appMenu_ = nullptr;          // the ⋮ menu (a popup over the window)
    ui::TextBox* appSearch_ = nullptr;
    ui::Control* identifyStage_ = nullptr;
    Row* flashed_ = nullptr;
    char pendingFlash_[96] = {};
    std::uint64_t stamp_ = 0;
    ui::Callback<void(int)> sheetThen_;
    bool restoringScroll_ = false;
    int savedScroll_ = 0;

    // ---- state the pages keep ----
public:
    struct SoundInfo {
        bool ok;
        ia_reply reply;
        char label[64];
        int count;                 // outputs
        std::uint32_t slots[8];
        char names[8][64];
    } sound_ = {};
    std::NetConfig net_ = {};
    bool netOk_ = false;
    std::NetLinkInfo link_ = {};   // the driver and the link's speed (NetLinkInfo)
    bool linkOk_ = false;
    std::uint8_t mac_[6] = {};
    bool hasMac_ = false;
    bool editingIp_ = false;
    bool editingDns_ = false;
    bool manualIp_ = false;
    bool manualDns_ = false;
    char ipText_[40] = {};
    char gatewayText_[20] = {};
    char dnsText_[64] = {};
    char formError_[96] = {};
    std::NetConfig revertTo_ = {};
    int revertSeconds_ = 0;
    char oldResolution_[24] = {};   // while a new one waits to be kept
    bool resolutionPending_ = false;
    std::uint32_t resolutions_[24][2] = {};   // the picker's choices
    int resolutionCount_ = 0;
    void try_resolution(const char* value);
    int revertTimer_ = 0;
    std::uint64_t syncPid_ = 0;
    char syncStatus_[96] = {};
    std::uint64_t syncStarted_ = 0;
    char wallpaper_[160] = {};
    ui::Control* clock_ = nullptr;
    ui::Label* clockDate_ = nullptr;
    ui::Label* volumeText_ = nullptr;
    ui::Slider* volume_ = nullptr;
    ui::Image thumbs_[12];
    char thumbPaths_[12][160] = {};
    int thumbCount_ = 0;
    char saveError_[128] = {};
};

}  // namespace settings
