#pragma once
// The rules of Tiles, with nothing of the window in them (test/game_test.cpp
// runs them on the build machine): a square board of numbered tiles; a move
// slides every tile as far as it goes one way, and two equal tiles that meet
// become one of twice the value, once per tile and move. Each move that
// changes the board adds a tile; the game ends when nothing can move. There
// is no tile to reach: the score is what counts.
//
// A cell holds a level: 0 is empty, n is the tile 2^n.

namespace game {

constexpr int kMinSize = 4;
constexpr int kMaxSize = 5;
constexpr int kMaxCells = kMaxSize * kMaxSize;
constexpr int kTopLevel = 11;       // the tile whose face ends the colour ramp

enum class Dir : unsigned char { Left, Right, Up, Down };

struct Board {
    int size = kMinSize;
    unsigned char cells[kMaxCells] = {};
    unsigned score = 0;
    unsigned moves = 0;

    int count() const { return size * size; }
};

// One tile's way in a move (also the tiles that stay).
struct Slide {
    unsigned char from;
    unsigned char to;
    unsigned char level;            // before the move
    bool merges;                    // it joins another tile at `to`
};

struct Move {
    bool changed = false;
    unsigned gained = 0;
    int slideCount = 0;
    Slide slides[kMaxCells] = {};
    bool merged[kMaxCells] = {};    // the cells that hold a joined tile now
};

// xorshift64: the same seed gives the same game.
struct Random {
    unsigned long long state = 0x9E3779B97F4A7C15ull;

    void seed(unsigned long long value) { state = value ? value : 0x9E3779B97F4A7C15ull; }
    unsigned next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return static_cast<unsigned>(state >> 32);
    }
    // 0 .. below-1.
    unsigned below(unsigned limit) { return limit ? next() % limit : 0; }
};

inline unsigned value_of(int level) { return level > 0 ? 1u << level : 0; }

inline int highest_level(const Board& board) {
    int highest = 0;
    for (int i = 0; i < board.count(); ++i) {
        if (board.cells[i] > highest) highest = board.cells[i];
    }
    return highest;
}

inline int empty_cells(const Board& board) {
    int empty = 0;
    for (int i = 0; i < board.count(); ++i) {
        if (board.cells[i] == 0) ++empty;
    }
    return empty;
}

// The cell `step` places from the edge the tiles slide to, in line `line`.
inline int cell_at(const Board& board, Dir dir, int line, int step) {
    const int last = board.size - 1;
    switch (dir) {
    case Dir::Left: return line * board.size + step;
    case Dir::Right: return line * board.size + (last - step);
    case Dir::Up: return step * board.size + line;
    default: return (last - step) * board.size + line;
    }
}

// Slides the board. `move` (may be null) says what went where. The score
// grows by the value of every tile made; moves counts moves that changed
// the board.
inline bool slide(Board& board, Dir dir, Move* move = nullptr) {
    Move local;
    Move& out = move ? *move : local;
    out = Move {};
    unsigned char next[kMaxCells] = {};

    for (int line = 0; line < board.size; ++line) {
        int target = 0;             // the next free place from the edge
        int openSlide = -1;         // the slide of the tile at target-1, while it can still join
        for (int step = 0; step < board.size; ++step) {
            const int from = cell_at(board, dir, line, step);
            const unsigned char level = board.cells[from];
            if (level == 0) continue;

            if (openSlide >= 0 && out.slides[openSlide].level == level) {
                const int to = out.slides[openSlide].to;
                next[to] = static_cast<unsigned char>(level + 1);
                out.merged[to] = true;
                out.gained += value_of(level + 1);
                out.slides[openSlide].merges = true;
                out.slides[out.slideCount++] = { static_cast<unsigned char>(from), static_cast<unsigned char>(to), level, true };
                openSlide = -1;
                out.changed = true;
                continue;
            }
            const int to = cell_at(board, dir, line, target++);
            next[to] = level;
            openSlide = out.slideCount;
            out.slides[out.slideCount++] = { static_cast<unsigned char>(from), static_cast<unsigned char>(to), level, false };
            if (to != from) out.changed = true;
        }
    }

    if (!out.changed) return false;
    for (int i = 0; i < board.count(); ++i) {
        board.cells[i] = next[i];
    }
    board.score += out.gained;
    ++board.moves;
    return true;
}

// Puts a new tile on a free cell: a 2 nine times in ten, else a 4. Returns
// the cell, or -1 when the board is full.
inline int spawn(Board& board, Random& random) {
    const int empty = empty_cells(board);
    if (empty == 0) return -1;
    int pick = static_cast<int>(random.below(static_cast<unsigned>(empty)));
    const unsigned char level = random.below(10) == 0 ? 2 : 1;
    for (int i = 0; i < board.count(); ++i) {
        if (board.cells[i] != 0) continue;
        if (pick-- == 0) {
            board.cells[i] = level;
            return i;
        }
    }
    return -1;
}

// Whether any move would change the board.
inline bool can_move(const Board& board) {
    for (int row = 0; row < board.size; ++row) {
        for (int column = 0; column < board.size; ++column) {
            const unsigned char level = board.cells[row * board.size + column];
            if (level == 0) return true;
            if (column + 1 < board.size && board.cells[row * board.size + column + 1] == level) return true;
            if (row + 1 < board.size && board.cells[(row + 1) * board.size + column] == level) return true;
        }
    }
    return false;
}

// A fresh game: an empty board of `size` with two tiles.
inline void start(Board& board, int size, Random& random) {
    board = Board {};
    board.size = size < kMinSize ? kMinSize : size > kMaxSize ? kMaxSize : size;
    spawn(board, random);
    spawn(board, random);
}

// A game as text, to keep between runs: "score,moves,cells", the cells
// one letter each ('a' is empty, 'b' the tile 2 ...). `size` of at least 64.
inline void encode(const Board& board, char* out, int size) {
    int at = 0;
    auto put = [&](char c) { if (at + 1 < size) out[at++] = c; };
    auto number = [&](unsigned value) {
        char digits[12];
        int count = 0;
        do { digits[count++] = static_cast<char>('0' + value % 10); value /= 10; } while (value);
        while (count) put(digits[--count]);
    };
    number(board.score);
    put(',');
    number(board.moves);
    put(',');
    for (int i = 0; i < board.count(); ++i) put(static_cast<char>('a' + board.cells[i]));
    out[at] = '\0';
}

// The reverse, for a board of `size`. False (and `board` untouched) when the
// text is not a game of that size.
inline bool decode(const char* text, int size, Board& board) {
    if (!text || size < kMinSize || size > kMaxSize) return false;
    Board read;
    read.size = size;
    const char* p = text;
    auto number = [&](unsigned& value) {
        if (*p < '0' || *p > '9') return false;
        unsigned long long sum = 0;
        while (*p >= '0' && *p <= '9') {
            sum = sum * 10 + static_cast<unsigned>(*p++ - '0');
            if (sum > 0xFFFFFFFFull) return false;
        }
        value = static_cast<unsigned>(sum);
        return *p++ == ',';
    };
    if (!number(read.score) || !number(read.moves)) return false;
    for (int i = 0; i < read.count(); ++i) {
        if (p[i] < 'a' || p[i] > 'a' + kMaxCells + 1) return false;
        read.cells[i] = static_cast<unsigned char>(p[i] - 'a');
    }
    if (p[read.count()] != '\0' || empty_cells(read) == read.count()) return false;
    board = read;
    return true;
}

}  // namespace game
