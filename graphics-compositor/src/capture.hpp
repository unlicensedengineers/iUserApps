// Screen capture sessions (<instantos/capture.h>), the question the user is
// asked, the taskbar's sharing button and its popup (capture.cpp).
#pragma once

#include "common.hpp"

// What a frame is made from, at the end of a pass.
struct CaptureSource {
    const ui::Canvas* scene;              // the scene buffer (software and flip backends), else null
    // The GL backend: draws and reads `area` of the frame into `out` (the
    // screen's size, rows its width apart) at its place.
    bool (*readScreen)(std::uint32_t* out, const Rect& area, void* context);
    void* context;
    CursorState cursor;
    const CursorImage* cursorImage;
    const std::WindowInfo* windows;
    std::uint64_t windowCount;
    SurfaceCacheEntry* cache;
};

// Starts the ticker that wakes `wakeQueue` when a held-back frame is due.
void capture_start(std::Handle wakeQueue, std::uint32_t screenWidth, std::uint32_t screenHeight);
// A graphics.compositor request with a capture opcode (true: it was one; it
// is answered now, or once the user has).
bool capture_handle_request(const std::IPCMessage& message, const std::WindowInfo* windows, std::uint64_t count);
// What changed on screen in this pass.
void capture_note_damage(const Rect& rect);
// A surface was committed (window sessions).
void capture_note_surface(const std::SurfaceInfo& surface);
// After the pass is drawn: due frames are made.
void capture_after_pass(const CaptureSource& source);

bool capture_active();
// Moves when the tray button, its popup or the question change.
std::uint64_t capture_generation();

// The sharing button (left of the network button; empty without a session).
Rect capture_tray_button(const TaskbarLayout& layout);
void draw_capture_tray(ui::Canvas& canvas, const TaskbarLayout& layout);

// "Allow X to see your screen?": modal, over everything.
bool capture_prompt_open();
Rect capture_prompt_rect(std::uint32_t screenW, std::uint32_t screenH);
void draw_capture_prompt(ui::Canvas& canvas, std::uint32_t screenW, std::uint32_t screenH);
bool capture_prompt_key(const std::Event& event, const std::WindowInfo* windows, std::uint64_t count, Rect* dirty,
                        std::uint32_t screenW, std::uint32_t screenH);
bool capture_prompt_pointer(const std::Event& event, std::uint16_t previousButtons, const std::WindowInfo* windows,
                            std::uint64_t count, Rect* dirty, std::uint32_t screenW, std::uint32_t screenH);
// Denies (without remembering) every question waiting: the screen locked.
void capture_cancel_questions(const std::WindowInfo* windows, std::uint64_t count);

// Recording (Win+Alt+R): starts /bin/screenrec (allowed without a question)
// or stops it. The bar at the top shows the time and Stop, then "saved".
bool capture_toggle_recording();
Rect capture_recording_bar_rect();
std::uint64_t capture_recording_bar_key();   // changes when the bar's picture does
void draw_capture_recording_bar(ui::Canvas& canvas);
bool capture_bar_pointer(const std::Event& event, std::uint16_t previousButtons);
// What changed on screen of ours since last asked (the bar's clock).
Rect capture_take_dirty();

// The sharing popup: who sees the screen, with Stop.
bool capture_popup_open();
Rect capture_popup_rect(const TaskbarLayout& layout);
void draw_capture_popup(ui::Canvas& canvas, const TaskbarLayout& layout);
void capture_toggle_popup();
bool capture_popup_key(const std::Event& event, Rect* dirty, const TaskbarLayout& layout);
// A press on the sharing button, or anything while the popup is open.
bool capture_popup_pointer(const std::Event& event, std::uint16_t previousButtons, const TaskbarLayout& layout,
                           Rect* dirty);
