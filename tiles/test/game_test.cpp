// The rules of Tiles on the build machine:
//     c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined test/game_test.cpp -o /tmp/tiles-test && /tmp/tiles-test
// Fixed lines in every direction, the slides a move reports, scoring, the
// end of a game, the kept text, and random games checked against a second,
// plainer implementation of a move.
#include <cstdio>
#include <cstring>

#include "../src/game.hpp"

using namespace game;

static int passed = 0;
static int failed = 0;

static void check(bool ok, const char* what) {
    if (ok) {
        ++passed;
    } else {
        ++failed;
        std::printf("FAIL %s\n", what);
    }
}

// A 4x4 board from 16 tile values (0 empty).
static Board board4(const int values[16]) {
    Board board;
    board.size = 4;
    for (int i = 0; i < 16; ++i) {
        int level = 0;
        for (int v = values[i]; v > 1; v >>= 1) ++level;
        board.cells[i] = static_cast<unsigned char>(level);
    }
    return board;
}

static bool same(const Board& board, const int values[16]) {
    const Board want = board4(values);
    return std::memcmp(board.cells, want.cells, 16) == 0;
}

// A move done the plain way: each line copied out, squeezed, joined, squeezed.
static bool plain_slide(Board& board, Dir dir, unsigned* gained) {
    bool changed = false;
    *gained = 0;
    for (int line = 0; line < board.size; ++line) {
        unsigned char row[kMaxSize] = {};
        int count = 0;
        for (int step = 0; step < board.size; ++step) {
            const unsigned char level = board.cells[cell_at(board, dir, line, step)];
            if (level) row[count++] = level;
        }
        unsigned char out[kMaxSize] = {};
        int n = 0;
        for (int i = 0; i < count; ++i) {
            if (i + 1 < count && row[i] == row[i + 1]) {
                out[n++] = static_cast<unsigned char>(row[i] + 1);
                *gained += 1u << (row[i] + 1);
                ++i;
            } else {
                out[n++] = row[i];
            }
        }
        for (int step = 0; step < board.size; ++step) {
            const int cell = cell_at(board, dir, line, step);
            if (board.cells[cell] != out[step]) changed = true;
            board.cells[cell] = out[step];
        }
    }
    return changed;
}

int main() {
    // One row, every case of joining.
    {
        const int start[16] = { 2, 2, 2, 2,  2, 2, 4, 0,  4, 0, 0, 4,  2, 4, 8, 16 };
        const int left[16] = { 4, 4, 0, 0,  4, 4, 0, 0,  8, 0, 0, 0,  2, 4, 8, 16 };
        const int right[16] = { 0, 0, 4, 4,  0, 0, 4, 4,  0, 0, 0, 8,  2, 4, 8, 16 };
        Board a = board4(start);
        Move move;
        check(slide(a, Dir::Left, &move) && same(a, left), "left");
        check(move.gained == 4 + 4 + 4 + 8 && a.score == 20 && a.moves == 1, "left scores what it made");
        check(move.merged[0] && move.merged[1] && move.merged[4] && !move.merged[5] && move.merged[8] && !move.merged[12],
              "left marks the joined cells");
        Board b = board4(start);
        check(slide(b, Dir::Right) && same(b, right), "right");
    }
    {
        const int start[16] = { 2, 0, 4, 2,  2, 0, 4, 2,  2, 8, 0, 4,  2, 8, 0, 4 };
        const int up[16] = { 4, 16, 8, 4,  4, 0, 0, 8,  0, 0, 0, 0,  0, 0, 0, 0 };
        const int down[16] = { 0, 0, 0, 0,  0, 0, 0, 0,  4, 0, 0, 4,  4, 16, 8, 8 };
        Board a = board4(start);
        check(slide(a, Dir::Up) && same(a, up), "up");
        Board b = board4(start);
        check(slide(b, Dir::Down) && same(b, down), "down");
    }
    // A tile joins once a move: 4 4 8 does not become 16.
    {
        const int start[16] = { 4, 4, 8, 0,  0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0 };
        const int left[16] = { 8, 8, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0 };
        Board a = board4(start);
        check(slide(a, Dir::Left) && same(a, left), "one join per tile");
    }
    // Nothing to do is not a move.
    {
        const int start[16] = { 2, 4, 0, 0,  8, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0 };
        Board a = board4(start);
        Move move;
        check(!slide(a, Dir::Left, &move) && !move.changed && a.moves == 0 && a.score == 0 && same(a, start),
              "a move that changes nothing");
        check(slide(a, Dir::Right), "the other way moves");
    }
    // The slides: every tile once, from where it was to where it is.
    {
        const int start[16] = { 0, 2, 0, 2,  0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0 };
        Board a = board4(start);
        Move move;
        slide(a, Dir::Left, &move);
        check(move.slideCount == 2 && move.slides[0].from == 1 && move.slides[0].to == 0 && move.slides[0].merges &&
              move.slides[1].from == 3 && move.slides[1].to == 0 && move.slides[1].merges && move.slides[0].level == 1,
              "slides of a join");
    }
    // The end of a game.
    {
        const int full[16] = { 2, 4, 2, 4,  4, 2, 4, 2,  2, 4, 2, 4,  4, 2, 4, 2 };
        Board a = board4(full);
        check(!can_move(a), "a full board without pairs is over");
        check(!slide(a, Dir::Left) && !slide(a, Dir::Up), "and nothing moves");
        a.cells[15] = a.cells[14];
        check(can_move(a), "a pair is a move");
        a = board4(full);
        a.cells[5] = 0;
        check(can_move(a), "a hole is a move");
        Random random;
        a = board4(full);
        check(spawn(a, random) == -1, "no tile fits a full board");
    }
    // New games and new tiles.
    {
        Random random;
        random.seed(7);
        int twos = 0, fours = 0;
        for (int size = kMinSize; size <= kMaxSize; ++size) {
            for (int round = 0; round < 500; ++round) {
                Board a;
                start(a, size, random);
                bool ok = a.size == size && empty_cells(a) == size * size - 2 && a.score == 0 && a.moves == 0;
                for (int i = 0; i < a.count(); ++i) {
                    if (a.cells[i] == 1) ++twos;
                    else if (a.cells[i] == 2) ++fours;
                    else if (a.cells[i] != 0) ok = false;
                }
                for (int i = a.count(); i < kMaxCells; ++i) {
                    if (a.cells[i] != 0) ok = false;
                }
                if (!ok) { check(false, "a new game has two small tiles"); break; }
            }
        }
        check(twos > fours * 5 && fours > 50, "mostly twos, some fours");
        Board a, b;
        Random r1, r2;
        r1.seed(1234);
        r2.seed(1234);
        start(a, 4, r1);
        start(b, 4, r2);
        check(std::memcmp(a.cells, b.cells, sizeof(a.cells)) == 0, "the same seed gives the same game");
        start(a, 9, r1);
        check(a.size == kMaxSize, "sizes are kept in range");
    }
    // The kept text.
    {
        const int cells[16] = { 2, 0, 4, 2048,  0, 0, 0, 0,  8, 0, 0, 0,  0, 0, 0, 131072 };
        Board a = board4(cells);
        a.score = 123456;
        a.moves = 789;
        char text[96];
        encode(a, text, sizeof(text));
        check(std::strcmp(text, "123456,789,bacl" "aaaa" "daaa" "aaar") == 0, "encode");
        Board b;
        check(decode(text, 4, b) && b.score == 123456 && b.moves == 789 && b.size == 4 &&
              std::memcmp(a.cells, b.cells, sizeof(a.cells)) == 0, "decode");
        Board keep = b;
        check(!decode(text, 5, b), "the wrong size is refused");
        check(!decode("", 4, b) && !decode(nullptr, 4, b) && !decode("12,3", 4, b) && !decode("x,1,bbbbbbbbbbbbbbbb", 4, b),
              "broken text is refused");
        check(!decode("1,1,bbbbbbbbbbbbbbbbb", 4, b) && !decode("1,1,bbbbbbbbbbbbbbb", 4, b), "too long or too short");
        check(!decode("1,1,bbbbbbbbbbbbbbb!", 4, b) && !decode("1,1,bbbbbbbbbbbbbbbB", 4, b), "cells out of range");
        check(!decode("0,0,aaaaaaaaaaaaaaaa", 4, b), "an empty board is no game");
        check(!decode("99999999999,1,bbbbbbbbbbbbbbbb", 4, b), "a score that does not fit");
        check(std::memcmp(&keep, &b, sizeof(Board)) == 0, "a refused text changes nothing");
        Board five;
        Random random;
        start(five, 5, random);
        encode(five, text, sizeof(text));
        Board back;
        check(decode(text, 5, back) && std::memcmp(five.cells, back.cells, sizeof(five.cells)) == 0, "5x5 round trip");
    }
    // Random games to their end, each move against the plain one.
    {
        Random random;
        random.seed(20261204);
        bool agree = true, slidesRight = true, endsRight = true;
        unsigned games = 0, moves = 0;
        int highest = 0;
        for (int round = 0; round < 400 && agree; ++round) {
            Board board;
            start(board, round % 2 ? 5 : 4, random);
            while (can_move(board)) {
                bool any = false;
                const int first = static_cast<int>(random.below(4));
                for (int k = 0; k < 4 && !any; ++k) {
                    const Dir dir = static_cast<Dir>((first + k) % 4);
                    Board want = board;
                    unsigned gained = 0;
                    const bool wantChanged = plain_slide(want, dir, &gained);
                    const Board before = board;
                    Move move;
                    const bool changed = slide(board, dir, &move);
                    if (changed != wantChanged || std::memcmp(board.cells, want.cells, sizeof(board.cells)) != 0 ||
                        (changed && (move.gained != gained || board.score != before.score + gained ||
                                     board.moves != before.moves + 1))) {
                        agree = false;
                    }
                    // Every tile of the old board slides once, and what
                    // arrives at a cell makes what is there.
                    int arrivals[kMaxCells] = {};
                    int tiles = 0;
                    for (int i = 0; i < before.count(); ++i) tiles += before.cells[i] != 0;
                    if (move.slideCount != tiles) slidesRight = false;
                    for (int i = 0; i < move.slideCount; ++i) {
                        const Slide& s = move.slides[i];
                        if (before.cells[s.from] != s.level) slidesRight = false;
                        ++arrivals[s.to];
                        const int now = changed ? board.cells[s.to] : before.cells[s.to];
                        if (now != s.level + (s.merges ? 1 : 0)) slidesRight = false;
                    }
                    for (int i = 0; i < before.count(); ++i) {
                        const int now = changed ? board.cells[i] : before.cells[i];
                        const int want2 = now == 0 ? 0 : move.merged[i] ? 2 : 1;
                        if (arrivals[i] != want2) slidesRight = false;
                    }
                    if (changed) {
                        any = true;
                        ++moves;
                        if (spawn(board, random) < 0) endsRight = false;
                    }
                }
                if (!any) { endsRight = false; break; }
            }
            Board over = board;
            for (int d = 0; d < 4; ++d) {
                if (slide(over, static_cast<Dir>(d))) endsRight = false;
            }
            if (highest_level(board) > highest) highest = highest_level(board);
            ++games;
        }
        check(agree, "moves agree with the plain implementation");
        check(slidesRight, "slides account for every tile");
        check(endsRight, "can_move agrees with the moves");
        std::printf("%u games, %u moves, highest tile %u\n", games, moves, value_of(highest));
    }

    std::printf("TILES SCORE pass=%d fail=%d\n", passed, failed);
    return failed ? 1 : 0;
}
