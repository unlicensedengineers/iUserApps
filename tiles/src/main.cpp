// Tiles: slide the numbered tiles; two equal ones that meet become one of
// twice the value. The rules are game.hpp; this is the window: a toolbar
// (New game, Undo, the board's size), the score and the best one, the board
// and a status line. Arrow keys or W/A/S/D slide, as does dragging on the
// board; Ctrl+Z, U or Backspace take a move back; N starts again.
//
// Kept in the settings store, per account and board size: the best score
// (tiles.best.N) and the game as it stands (tiles.game.N), so the next start
// goes on where this one ended; tiles.size is the size shown.
#include <cstdint.hpp>
#include <cstdio.hpp>
#include <cstring.hpp>
#include <instantos/paths.h>
#include <instantos/settings.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <ui/ui.hpp>

#include "game.hpp"

namespace {

constexpr int kMargin = 24;         // around the board and its header
constexpr int kHeaderHeight = 56;   // the score cards
constexpr int kHeaderGap = 16;
constexpr int kScoreCardWidth = 124;
constexpr int kSwipe = 24;          // a drag this long is a move
constexpr int kSlideMs = 90;        // tiles travelling
constexpr int kPopMs = 110;         // then joined tiles swell and the new one grows
constexpr int kFrameMs = 15;
constexpr int kHistory = 32;        // moves Undo can take back

void append(char* buffer, std::size_t capacity, const char* text) {
    std::size_t length = std::strlen(buffer);
    while (*text && length + 1 < capacity) {
        buffer[length++] = *text++;
    }
    buffer[length] = '\0';
}

void log(const char* text) {
    char line[160] = "[tiles] ";
    append(line, sizeof(line), text);
    append(line, sizeof(line), "\n");
    std::serial_write(line, std::strlen(line));
}

// The store's key of `name` for the account this runs as (USER, set by
// runas): "user.NAME.name", or the plain key for root.
void user_key(char* out, std::size_t size, const char* name) {
    out[0] = '\0';
    const char* user = getenv("USER");
    if (user && user[0] && std::strcmp(user, "root") != 0) {
        append(out, size, "user.");
        append(out, size, user);
        append(out, size, ".");
    }
    append(out, size, name);
}

void sized_key(char* out, std::size_t size, const char* name, int boardSize) {
    char full[48];
    std::snprintf(full, sizeof(full), "%s.%d", name, boardSize);
    user_key(out, size, full);
}

bool animations_enabled() {
    char key[96];
    user_key(key, sizeof(key), "desktop.animations");
    return is_get_int(key, 1) != 0;
}

int luminance(ui::Color color) {
    return (color.r * 299 + color.g * 587 + color.b * 114) / 1000;
}

int clamp(int value, int low, int high) {
    return value < low ? low : value > high ? high : value;
}

// The board and its header: the game itself, drawn and played.
class BoardView : public ui::Control {
public:
    using ui::Control::Control;

    // After anything changed (the status line and Undo follow).
    ui::Callback<void()> on_changed;
    // An animation began: the window calls step() until it returns false.
    ui::Callback<void()> on_animate;
    // No move is left.
    ui::Callback<void()> on_over;
    // N was pressed (the window asks before dropping a game).
    ui::Callback<void()> on_new_request;

    const game::Board& board() const { return board_; }
    unsigned best() const { return best_; }
    bool over() const { return over_; }
    bool can_undo() const { return historyCount_ > 0; }

    // The size last played, with its game if one was kept.
    void open() {
        random_.seed((std::gettime() << 20) ^ (std::getpid() << 44) ^ std::getunixtime());
        char key[96];
        user_key(key, sizeof(key), "tiles.size");
        show_size(clamp(static_cast<int>(is_get_int(key, game::kMinSize)), game::kMinSize, game::kMaxSize));
    }

    // Another board size: its kept game, or a new one.
    void set_size(int size) {
        if (size == board_.size) return;
        show_size(size);
        char key[96];
        user_key(key, sizeof(key), "tiles.size");
        is_set_int(key, size);
    }

    void new_game() {
        end_animation(false);
        game::start(board_, board_.size, random_);
        historyCount_ = 0;
        over_ = false;
        save();
        log_new_game();
        changed();
    }

    void undo() {
        if (historyCount_ == 0) return;
        end_animation(false);
        board_ = history_[--historyCount_];
        over_ = false;
        save();
        changed();
    }

    void move(game::Dir dir) {
        end_animation(true);
        if (over_ || pending_ != Pending::None) return;

        const game::Board before = board_;
        game::Move move;
        if (!game::slide(board_, dir, &move)) return;

        if (historyCount_ == kHistory) {
            for (int i = 1; i < kHistory; ++i) history_[i - 1] = history_[i];
            --historyCount_;
        }
        history_[historyCount_++] = before;
        spawned_ = game::spawn(board_, random_);
        if (board_.score > best_) {
            best_ = board_.score;
            char key[96];
            sized_key(key, sizeof(key), "tiles.best", board_.size);
            is_set_int(key, static_cast<long>(best_));
        }
        save();

        if (!game::can_move(board_)) {
            over_ = true;
            pending_ = Pending::Over;
        }

        if (animations_enabled()) {
            before_ = before;
            move_ = move;
            phase_ = Phase::Slide;
            phaseStart_ = std::gettime();
            if (on_animate) on_animate();
        } else {
            deliver();
        }
        changed();
    }

    // One frame of the animation. False once it is over.
    bool step() {
        if (phase_ == Phase::None) return false;
        const std::uint64_t now = std::gettime();
        if (phase_ == Phase::Slide && now - phaseStart_ >= kSlideMs) {
            phase_ = Phase::Pop;
            phaseStart_ = now;
        } else if (phase_ == Phase::Pop && now - phaseStart_ >= kPopMs) {
            end_animation(true);
            return false;
        }
        invalidate(boardRect_.inset(-8));
        return true;
    }

protected:
    bool focusable() const override { return true; }

    ui::Rect focus_ring(int* radius) const override {
        *radius = ui::theme().cardRadius;
        return boardRect_;
    }

    void resized() override { place(); }

    bool key_down(const ui::KeyEvent& key) override {
        if (key.alt()) return false;
        if (key.ctrl()) {
            if (key.key == std::KeyZ) { undo(); return true; }
            if (key.key == std::KeyN) { if (on_new_request) on_new_request(); return true; }
            return false;
        }
        switch (key.key) {
        case std::KeyLeft: case std::KeyA: move(game::Dir::Left); return true;
        case std::KeyRight: case std::KeyD: move(game::Dir::Right); return true;
        case std::KeyUp: case std::KeyW: move(game::Dir::Up); return true;
        case std::KeyDown: case std::KeyS: move(game::Dir::Down); return true;
        case std::KeyU: case std::KeyBackspace: undo(); return true;
        case std::KeyN:
            if (!key.repeat && on_new_request) on_new_request();
            return true;
        default: return false;
        }
    }

    void mouse_down(const ui::MouseEvent& mouse) override {
        focus();
        dragging_ = mouse.button == ui::MouseLeft;
        dragX_ = mouse.x;
        dragY_ = mouse.y;
    }

    void mouse_up(const ui::MouseEvent& mouse) override {
        if (!dragging_ || mouse.button != ui::MouseLeft) return;
        dragging_ = false;
        const int dx = mouse.x - dragX_;
        const int dy = mouse.y - dragY_;
        const int ax = dx < 0 ? -dx : dx;
        const int ay = dy < 0 ? -dy : dy;
        if (ax < kSwipe && ay < kSwipe) return;
        if (ax >= ay) {
            move(dx < 0 ? game::Dir::Left : game::Dir::Right);
        } else {
            move(dy < 0 ? game::Dir::Up : game::Dir::Down);
        }
    }

    void paint(ui::Canvas& canvas) override {
        const ui::Theme& t = ui::theme();
        // The theme's tiles/* tokens, looked up once a paint.
        low_ = t.color("tiles/low", t.accentSoft);
        high_ = t.color("tiles/high", t.accent);
        top_ = t.color("tiles/top", t.text);
        inkLow_ = t.color("tiles/text-low", t.text);
        inkHigh_ = t.color("tiles/text-high", t.accentText);

        canvas.fill({ 0, 0, bounds().width, bounds().height }, t.canvas);
        if (boardRect_.empty()) place();
        paint_header(canvas);

        canvas.fill_rounded(boardRect_, t.cardRadius, t.color("tiles/board", t.subtle));
        const ui::Color cellColour = t.color("tiles/cell", t.canvas);
        for (int i = 0; i < board_.count(); ++i) {
            canvas.fill_rounded(cell_rect(i), cellRadius_, cellColour);
        }

        const int progress = phase_progress();
        if (phase_ == Phase::Slide) {
            // The tiles of the board before the move, on their way; the ones
            // that join another go under it.
            const int eased = 1000 - (1000 - progress) * (1000 - progress) / 1000;
            for (int pass = 0; pass < 2; ++pass) {
                for (int i = 0; i < move_.slideCount; ++i) {
                    const game::Slide& slide = move_.slides[i];
                    if (slide.merges != (pass == 0)) continue;
                    const ui::Rect from = cell_rect(slide.from);
                    const ui::Rect to = cell_rect(slide.to);
                    const ui::Rect at = { from.x + (to.x - from.x) * eased / 1000,
                                          from.y + (to.y - from.y) * eased / 1000, from.width, from.height };
                    paint_tile(canvas, at, slide.level, 1000);
                }
            }
            return;
        }
        for (int i = 0; i < board_.count(); ++i) {
            if (board_.cells[i] == 0) continue;
            int scale = 1000;
            if (phase_ == Phase::Pop) {
                if (i == spawned_) {
                    scale = 500 + progress / 2;
                } else if (move_.merged[i]) {
                    scale = 1000 + 120 * (progress < 500 ? progress : 1000 - progress) / 500;
                }
            }
            paint_tile(canvas, cell_rect(i), board_.cells[i], scale);
        }
    }

private:
    enum class Phase : std::uint8_t { None, Slide, Pop };
    enum class Pending : std::uint8_t { None, Over };

    void changed() {
        invalidate();
        if (on_changed) on_changed();
    }

    // The animation's end. `tell`: what it held back (the end of the
    // game) is reported now; else dropped (the game it belonged to is
    // gone).
    void end_animation(bool tell) {
        if (phase_ != Phase::None) {
            phase_ = Phase::None;
            invalidate();
        }
        if (tell) {
            deliver();
        } else {
            pending_ = Pending::None;
        }
    }

    void deliver() {
        const Pending pending = pending_;
        pending_ = Pending::None;
        if (pending == Pending::Over) {
            char line[80];
            std::snprintf(line, sizeof(line), "no moves left: score %u, %u moves", board_.score, board_.moves);
            log(line);
            if (on_over) on_over();
        }
    }

    // 0-1000 through the current phase.
    int phase_progress() const {
        if (phase_ == Phase::None) return 1000;
        const std::uint64_t elapsed = std::gettime() - phaseStart_;
        const std::uint64_t length = phase_ == Phase::Slide ? kSlideMs : kPopMs;
        return elapsed >= length ? 1000 : static_cast<int>(elapsed * 1000 / length);
    }

    void show_size(int size) {
        end_animation(false);
        historyCount_ = 0;
        over_ = false;
        char key[96];
        char text[184] = {};
        sized_key(key, sizeof(key), "tiles.best", size);
        best_ = static_cast<unsigned>(is_get_int(key, 0));
        sized_key(key, sizeof(key), "tiles.game", size);
        if (is_get(key, text, sizeof(text)) > 0 && game::decode(text, size, board_)) {
            over_ = !game::can_move(board_);
        } else {
            game::start(board_, size, random_);
            save();
            log_new_game();
        }
        if (board_.score > best_) best_ = board_.score;
        place();
        changed();
    }

    void log_new_game() {
        char line[64];
        std::snprintf(line, sizeof(line), "new game %dx%d", board_.size, board_.size);
        log(line);
    }

    void save() {
        char key[96];
        char text[96];
        sized_key(key, sizeof(key), "tiles.game", board_.size);
        game::encode(board_, text, sizeof(text));
        is_set(key, text);
    }

    // The header and the square board, centred in the control.
    void place() {
        const int width = bounds().width;
        const int height = bounds().height;
        const int n = board_.size;
        int side = width - 2 * kMargin;
        const int room = height - 2 * kMargin - kHeaderHeight - kHeaderGap;
        if (room < side) side = room;
        if (side < 160) side = 160;
        gap_ = clamp(side / 40, 6, 14);
        cell_ = (side - gap_ * (n + 1)) / n;
        side = cell_ * n + gap_ * (n + 1);
        cellRadius_ = cell_ >= 56 ? ui::theme().radius : ui::theme().rowRadius;
        const int x = (width - side) / 2;
        int y = (height - (kHeaderHeight + kHeaderGap + side)) / 2;
        if (y < 8) y = 8;
        headerRect_ = { x, y, side, kHeaderHeight };
        boardRect_ = { x, y + kHeaderHeight + kHeaderGap, side, side };
    }

    ui::Rect cell_rect(int index) const {
        const int column = index % board_.size;
        const int row = index / board_.size;
        return { boardRect_.x + gap_ + column * (cell_ + gap_), boardRect_.y + gap_ + row * (cell_ + gap_), cell_, cell_ };
    }

    void paint_header(ui::Canvas& canvas) {
        const ui::Theme& t = ui::theme();
        int cardWidth = (headerRect_.width - t.spacing) / 2;
        if (cardWidth > kScoreCardWidth) cardWidth = kScoreCardWidth;
        const char* const labels[2] = { "Score", "Best" };
        const unsigned values[2] = { board_.score, best_ };
        for (int i = 0; i < 2; ++i) {
            const ui::Rect card = { headerRect_.x + i * (cardWidth + t.spacing), headerRect_.y, cardWidth, kHeaderHeight };
            canvas.fill_rounded(card, t.radius, t.window);
            canvas.frame(card, t.border, 1, t.radius);
            canvas.text({ card.x + 12, card.y + 8, card.width - 24, 14 }, labels[i], t.fontLabel(), t.textDim);
            char number[16];
            std::snprintf(number, sizeof(number), "%u", values[i]);
            canvas.text({ card.x + 12, card.y + 24, card.width - 24, 26 }, number, t.fontHeading(), t.text);
        }
        // What is left of the row says what to do.
        const int used = 2 * cardWidth + t.spacing + t.gap;
        if (headerRect_.width - used >= 120) {
            const char* hint = over_ ? "No moves left" : "Join equal tiles";
            canvas.text({ headerRect_.x + used, headerRect_.y, headerRect_.width - used, kHeaderHeight }, hint,
                        t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        }
    }

    // A tile's face runs from tiles/low (the 2) to tiles/high (kTopLevel);
    // anything above is tiles/top. Its number takes whichever of
    // the two text colours stands out more.
    void paint_tile(ui::Canvas& canvas, const ui::Rect& cell, int level, int scale) {
        ui::Color face = top_;
        if (level <= game::kTopLevel) {
            face = ui::blend(low_, high_, static_cast<std::uint8_t>((level - 1) * 255 / (game::kTopLevel - 1)));
        }
        const int faceLight = luminance(face);
        const int a = luminance(inkLow_) - faceLight;
        const int b = luminance(inkHigh_) - faceLight;
        const ui::Color ink = (a < 0 ? -a : a) >= (b < 0 ? -b : b) ? inkLow_ : inkHigh_;

        const int grow = cell.width * (scale - 1000) / 2000;
        const ui::Rect rect = cell.inset(-grow);
        canvas.fill_rounded(rect, cellRadius_, face);

        char number[16];
        const int digits = std::snprintf(number, sizeof(number), "%u", game::value_of(level));
        canvas.text(rect, number, number_font(digits), ink, ui::AlignCenter | ui::AlignMiddle);
    }

    // Inter SemiBold sized to the cells (in steps of 8 px, so a resize does
    // not load fonts at every size): smaller for longer numbers.
    const ui::Font& number_font(int digits) {
        const int step = cell_ / 8 * 8;
        if (step != fontCell_) {
            fontCell_ = step;
            static constexpr int kPercent[kFonts] = { 46, 36, 29, 23 };
            for (int i = 0; i < kFonts; ++i) {
                fonts_[i].reset();
                const int pixels = step * kPercent[i] / 100;
                if (pixels >= 8) {
                    fonts_[i].load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", static_cast<std::uint32_t>(pixels));
                }
            }
        }
        const ui::Font& font = fonts_[digits <= 2 ? 0 : digits == 3 ? 1 : digits == 4 ? 2 : 3];
        return font.valid() ? font : ui::theme().fontMedium();
    }

    static constexpr int kFonts = 4;

    game::Board board_;
    game::Random random_;
    game::Board history_[kHistory];
    int historyCount_ = 0;
    unsigned best_ = 0;
    bool over_ = false;

    // The move being shown.
    Phase phase_ = Phase::None;
    Pending pending_ = Pending::None;
    std::uint64_t phaseStart_ = 0;
    game::Board before_;
    game::Move move_;
    int spawned_ = -1;

    ui::Rect headerRect_ = {};
    ui::Rect boardRect_ = {};
    int cell_ = 0;
    int gap_ = 0;
    int cellRadius_ = 0;
    ui::Color low_ = {}, high_ = {}, top_ = {}, inkLow_ = {}, inkHigh_ = {};
    ui::Font fonts_[kFonts];
    int fontCell_ = -1;

    bool dragging_ = false;
    int dragX_ = 0;
    int dragY_ = 0;
};

class TilesWindow : public ui::Window {
    // Docked in this order: the toolbar and its divider, the status line and
    // its divider, then the board. The sheet comes last, over everything.
    ui::Panel toolbar_{this};
    ui::Button new_{&toolbar_, "New game"};
    ui::Button undo_{&toolbar_, "Undo"};
    ui::Select size_{&toolbar_};
    ui::Panel toolbarLine_{this};
    ui::Panel statusBar_{this};
    ui::Label status_{&statusBar_};
    ui::Panel statusLine_{this};
    BoardView board_{this};
    ui::MessageSheet ask_{this};

    enum class Question : std::uint8_t { None, NewGame, Over };
    Question question_ = Question::None;
    int timer_ = 0;

    void on_create() override {
        const ui::Theme& t = ui::theme();
        const ui::Size size = client_size();

        toolbar_.set_bounds({ 0, 0, size.width, t.toolbarHeight }).set_dock(ui::Dock::Top);
        const int y = (t.toolbarHeight - t.controlHeight) / 2;
        new_.set_bounds({ 12, y, 96, t.controlHeight });
        undo_.set_bounds({ 12 + 96 + t.spacing, y, 72, t.controlHeight });
        size_.add("4 \xC3\x97 4").add("5 \xC3\x97 5");
        size_.set_bounds({ size.width - 12 - 88, y, 88, t.controlHeight }).set_anchor(ui::AnchorTop | ui::AnchorRight);
        toolbarLine_.set_bounds({ 0, 0, size.width, 1 }).set_dock(ui::Dock::Top);
        toolbarLine_.set_background(&ui::Theme::divider);

        statusBar_.set_bounds({ 0, 0, size.width, t.statusHeight - 1 }).set_dock(ui::Dock::Bottom);
        status_.set_font(&t.fontSmall()).set_color(&ui::Theme::textDim)
            .set_bounds({ 18, 0, size.width - 36, t.statusHeight - 1 })
            .set_anchor(ui::AnchorLeft | ui::AnchorTop | ui::AnchorRight);
        statusLine_.set_bounds({ 0, 0, size.width, 1 }).set_dock(ui::Dock::Bottom);
        statusLine_.set_background(&ui::Theme::divider);

        board_.set_dock(ui::Dock::Fill);

        // The toolbar hands the keyboard back to the board.
        new_.on_click = [this] { board_.focus(); request_new(); };
        undo_.on_click = [this] { board_.undo(); board_.focus(); };
        size_.on_change = [this](int index) { board_.set_size(game::kMinSize + index); board_.focus(); };
        board_.on_changed = [this] { refresh(); };
        board_.on_animate = [this] { if (timer_ == 0) timer_ = set_timer(kFrameMs); };
        board_.on_new_request = [this] { request_new(); };
        board_.on_over = [this] {
            char message[120];
            std::snprintf(message, sizeof(message), "Score %u \xC2\xB7 highest tile %u", board_.board().score,
                          game::value_of(game::highest_level(board_.board())));
            question_ = Question::Over;
            ask_.show("No moves left", message, "New game", "Undo", "Close");
        };
        ask_.on_choice = [this](int choice) { answered(choice); };

        board_.open();
        size_.set_selected(board_.board().size - game::kMinSize);
        board_.focus();
    }

    void on_timer(int id) override {
        if (id == timer_ && !board_.step()) {
            kill_timer(timer_);
            timer_ = 0;
        }
    }

    // A game under way is not dropped without a question.
    void request_new() {
        if (ask_.is_open()) return;
        if (board_.board().moves == 0 || board_.over()) {
            board_.new_game();
            return;
        }
        char message[120];
        std::snprintf(message, sizeof(message), "This game ends with a score of %u.", board_.board().score);
        question_ = Question::NewGame;
        ask_.show("Start a new game?", message, "New game", "Cancel");
    }

    void answered(int choice) {
        const Question question = question_;
        question_ = Question::None;
        if (question == Question::NewGame && choice == 0) {
            board_.new_game();
        } else if (question == Question::Over && choice == 0) {
            board_.new_game();
        } else if (question == Question::Over && choice == 1) {
            board_.undo();
        }
    }

    void refresh() {
        const game::Board& board = board_.board();
        char text[160];
        std::snprintf(text, sizeof(text), "%s \xC2\xB7 %u %s \xC2\xB7 highest tile %u",
                      board_.over() ? "No moves left" : "Arrow keys slide the tiles", board.moves,
                      board.moves == 1 ? "move" : "moves", game::value_of(game::highest_level(board)));
        status_.set_text(text);
        undo_.set_enabled(board_.can_undo());
        size_.set_selected(board.size - game::kMinSize);
    }
};

}  // namespace

int main(int, char**) {
    return ui::run<TilesWindow>({ .width = 460, .height = 600, .title = "Tiles" });
}
