// The compositor as a desktop on another system (ZANDEX_HOSTED; the Windows
// one is windows/compositor in the main repository): that system puts the
// programs' windows on its screen itself, so only the desktop under them (the
// wallpaper and its icons) and what lies over them (the taskbar, the menus)
// are drawn here, each into a layer of its own.
#pragma once
#ifdef ZANDEX_HOSTED

#include "backend.hpp"

CompositorBackend* hosted_backend_start();
void hosted_backend_set_scene(const std::WindowInfo* windows, const std::uint64_t* count, SurfaceCacheEntry* cache,
                              const DesktopBackground* background, const TaskbarAssets* taskbar,
                              const WindowControlAssets* controls);
// Something the event loop cannot see changed (a window's icon came in, a
// file on the desktop): true once, and everything is drawn again.
bool hosted_take_changed();
// The icon of a window's program at the taskbar's size, or null.
const ui::Image* hosted_window_icon(std::uint64_t windowId);
// The icon of a file on the desktop at 32 px, or null.
const ui::Image* hosted_file_icon(const char* path);
// The system's own lock screen, and signing out of it.
void hosted_lock();
void hosted_sign_out();

// scene.cpp: the two layers.
void draw_desktop_layer(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                        const DesktopBackground* background);
void draw_overlay_layer(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount,
                        SurfaceCacheEntry* cache, const DesktopBackground* background, const TaskbarAssets* taskbar);

#endif
