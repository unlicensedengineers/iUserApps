// Screenshots, screen sharing and recording are left to Windows (PrintScreen,
// Win+Shift+S, Win+Alt+R): what capture.cpp and screenshot.cpp would do.
#include "capture.hpp"

void capture_start(std::Handle, std::uint32_t, std::uint32_t) {}
bool capture_handle_request(const std::IPCMessage&, const std::WindowInfo*, std::uint64_t) { return false; }
void capture_note_damage(const Rect&) {}
void capture_note_surface(const std::SurfaceInfo&) {}
void capture_after_pass(const CaptureSource&) {}
bool capture_active() { return false; }
std::uint64_t capture_generation() { return 0; }
Rect capture_tray_button(const TaskbarLayout&) { return {}; }
void draw_capture_tray(ui::Canvas&, const TaskbarLayout&) {}
bool capture_prompt_open() { return false; }
Rect capture_prompt_rect(std::uint32_t, std::uint32_t) { return {}; }
void draw_capture_prompt(ui::Canvas&, std::uint32_t, std::uint32_t) {}
bool capture_prompt_key(const std::Event&, const std::WindowInfo*, std::uint64_t, Rect*, std::uint32_t, std::uint32_t) { return false; }
bool capture_prompt_pointer(const std::Event&, std::uint16_t, const std::WindowInfo*, std::uint64_t, Rect*, std::uint32_t,
                            std::uint32_t) { return false; }
void capture_cancel_questions(const std::WindowInfo*, std::uint64_t) {}
bool capture_toggle_recording() { return false; }
Rect capture_recording_bar_rect() { return {}; }
std::uint64_t capture_recording_bar_key() { return 0; }
void draw_capture_recording_bar(ui::Canvas&) {}
bool capture_bar_pointer(const std::Event&, std::uint16_t) { return false; }
Rect capture_take_dirty() { return {}; }
bool capture_popup_open() { return false; }
Rect capture_popup_rect(const TaskbarLayout&) { return {}; }
void draw_capture_popup(ui::Canvas&, const TaskbarLayout&) {}
void capture_toggle_popup() {}
bool capture_popup_key(const std::Event&, Rect*, const TaskbarLayout&) { return false; }
bool capture_popup_pointer(const std::Event&, std::uint16_t, const TaskbarLayout&, Rect*) { return false; }

void screenshot_init(std::uint32_t, std::uint32_t) {}
bool screenshot_key(const std::Event&, ScreenCapture, void*, bool*) { return false; }
bool screenshot_pointer(const std::Event&, std::uint16_t, Rect*, bool*) { return false; }
bool screenshot_selecting() { return false; }
const std::uint32_t* screenshot_frozen() { return nullptr; }
std::uint32_t screenshot_frozen_generation() { return 0; }
Rect screenshot_selection() { return {}; }
Rect screenshot_hint_rect() { return {}; }
void draw_screenshot_hint(ui::Canvas&) {}
void draw_screenshot_overlay(ui::Canvas&, const Rect&) {}
