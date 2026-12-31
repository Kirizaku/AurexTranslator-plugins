/******************************************************************************
    at-overlay - in-game overlay for AurexTranslator

    Copyright (C) 2026 by Daniil Nabiulin

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

// Feeds the mouse into Dear ImGui on Linux (X11, XWayland and Wayland), for the Vulkan layer
// and the OpenGL overlay alike (they are separate libraries, each carries its own copy)
//
// X11 focus is tracked even outside editing
// While editing, X11 uses an unconfined pointer grab and a system cursor
// Wayland uses an input subsurface and a cursor drawn by ImGui
// The overlay reports whether it acquired input to the app

#include <dlfcn.h>

#include "overlay_input.h"
#include "overlay_interact.h"
#include "overlay_zones.h"

#include "imgui.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <vector>

extern "C" {
#include "host/overlay_protocol.h"
#include "utils.h"
}

static std::atomic<unsigned> g_edit_shortcut{0};

namespace {

struct Buttons {
    uint32_t prev = 0;

    // the overlay gets the buttons as they are, and lets go of them when the mouse is the game's
    void feed(ImGuiIO& io, uint32_t now)
    {
        static const struct { uint32_t flag; int imgui; } map[] = {
            { AT_INPUT_BUTTON_LEFT,   0 },
            { AT_INPUT_BUTTON_RIGHT,  1 },
            { AT_INPUT_BUTTON_MIDDLE, 2 },
        };
        for (const auto& b : map) {
            const bool down = (now & b.flag) != 0;
            if (down != ((prev & b.flag) != 0))
                io.AddMouseButtonEvent(b.imgui, down);
        }
        prev = now;
    }
    void release(ImGuiIO& io) { feed(io, 0); }
};

// Each backend keeps one button state for both feeding and releasing events
Buttons g_x11_buttons;
Buttons g_wayland_buttons;

// The mouse is not the overlay's: nothing of it is in ImGui
void mouse_away(ImGuiIO& io, Buttons& buttons)
{
    buttons.release(io);
    io.MouseDrawCursor = false;
    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}

// ===============================================================
// Keyboard events
// ===============================================================

ImGuiKey imgui_key_of(uint8_t code)
{
    switch (code) {
    case 22: return ImGuiKey_Backspace;
    case 23: return ImGuiKey_Tab;
    case 36: return ImGuiKey_Enter;
    case 104: return ImGuiKey_KeypadEnter;
    case 9: return ImGuiKey_Escape;
    case 119: return ImGuiKey_Delete;
    case 118: return ImGuiKey_Insert;
    case 110: return ImGuiKey_Home;
    case 115: return ImGuiKey_End;
    case 112: return ImGuiKey_PageUp;
    case 117: return ImGuiKey_PageDown;
    case 113: return ImGuiKey_LeftArrow;
    case 114: return ImGuiKey_RightArrow;
    case 111: return ImGuiKey_UpArrow;
    case 116: return ImGuiKey_DownArrow;
    case 50: return ImGuiKey_LeftShift;
    case 62: return ImGuiKey_RightShift;
    case 37: return ImGuiKey_LeftCtrl;
    case 105: return ImGuiKey_RightCtrl;
    case 64: return ImGuiKey_LeftAlt;
    case 108: return ImGuiKey_RightAlt;
    case 133: return ImGuiKey_LeftSuper;
    case 134: return ImGuiKey_RightSuper;
    case 38: return ImGuiKey_A;
    case 54: return ImGuiKey_C;
    case 55: return ImGuiKey_V;
    case 53: return ImGuiKey_X;
    case 52: return ImGuiKey_Z;
    case 29: return ImGuiKey_Y;
    default: return ImGuiKey_None;
    }
}

std::vector<uint8_t> g_held; // the keys that are down in ImGui, to be let go of

void feed_modifiers(ImGuiIO& io, uint16_t modifiers)
{
    // ImGui shortcuts use aggregate modifier events, not LeftCtrl/RightCtrl alone
    io.AddKeyEvent(ImGuiMod_Shift, (modifiers & 1u) != 0);
    io.AddKeyEvent(ImGuiMod_Ctrl, (modifiers & 4u) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (modifiers & 8u) != 0);
    io.AddKeyEvent(ImGuiMod_Super, (modifiers & 64u) != 0);
}

void keys_off(ImGuiIO& io)
{
    for (uint8_t code : g_held) {
        const ImGuiKey key = imgui_key_of(code);
        if (key != ImGuiKey_None)
            io.AddKeyEvent(key, false);
    }
    g_held.clear();
    feed_modifiers(io, 0);
}

// What the keys that came do in ImGui: they go to a text field while one is in use (it said so last
// frame), and nowhere else; returns whether Esc went down with no field to take it
bool feed_key_events(ImGuiIO& io, bool typing, const at_key_event* events, int n)
{
    bool esc = false;
    for (int i = 0; i < n; ++i) {
        const at_key_event& e = events[i];
        if (!typing) {
            if (e.keycode == AT_KEYCODE_ESCAPE && e.down)
                esc = true;

            continue;
        }
        if (e.ch)
            io.AddInputCharacter(e.ch);
        const ImGuiKey key = imgui_key_of(e.keycode);
        if (key == ImGuiKey_None)
            continue;

        io.AddKeyEvent(key, e.down != 0);
        const auto it = std::find(g_held.begin(), g_held.end(), e.keycode);
        if (e.down && it == g_held.end())
            g_held.push_back(e.keycode);
        else if (!e.down && it != g_held.end())
            g_held.erase(it);
    }
    if (!typing)
        keys_off(io);

    return esc;
}

void feed_keys_x11(ImGuiIO& io)
{
    const bool typing = io.WantTextInput;
    at_key_event events[64];
    int n;
    bool any = false;
    while ((n = at_input_x11_keys(events, 64)) > 0) {
        feed_key_events(io, typing, events, n);
        any = true;
    }

    if (!any && !typing)
        keys_off(io);
}

// ===============================================================
// Wayland input
// ===============================================================

void* g_wl_resume_surface = nullptr;
void* g_wl_resume_display = nullptr;
bool g_wl_active = false; // the private queue / the cover exist and have to be taken down when not wanted
bool g_wl_virt_ready = false; // the cursor of the overlay has a place

void stop_wayland(ImGuiIO& io);

void feed_wayland(ImGuiIO& io, void* wl_display, void* wl_surface, unsigned width, unsigned height)
{
    Buttons& buttons = g_wayland_buttons;
    static bool no_surface_reported = false;

    if (!wl_surface) {
        if (!no_surface_reported) {
            no_surface_reported = true;
            hlog("input: the game's Wayland surface is not known to the hook");
        }
        at_interact_report(0, AT_OVERLAY_INTERACT_NO_WINDOW);
        return;
    }

    using InputReady = int (*)();
    static const auto input_ready = reinterpret_cast<InputReady>(
        dlsym(RTLD_DEFAULT, "at_overlay_wl_input_ready"));
    if (!g_wl_active && input_ready && !input_ready())
        return;

    at_input_state st{};
    if (!at_input_wl_poll(wl_display, &st)) {
        mouse_away(io, buttons);
        keys_off(io);
        at_interact_report(0, AT_OVERLAY_INTERACT_REFUSED);
        return;
    }
    g_wl_active = true;

    if (st.focus_lost) {
        g_wl_resume_surface = st.lost_focus_surface;
        g_wl_resume_display = wl_display;
        at_interact_park_panel();
        stop_wayland(io);
        return;
    }

    if (!st.keyboard_focused ||
        (!at_interact_is_active() && (st.buttons || (input_ready && !input_ready())))) {
        mouse_away(io, buttons);
        keys_off(io);
        return;
    }

    const float scale = at_input_wl_scale(wl_surface, width, height);
    const bool captured = at_input_wl_capture(wl_display, wl_surface,
                                               (int)((float)width / scale + 0.5f),
                                               (int)((float)height / scale + 0.5f));
    at_interact_report(captured, captured ? AT_OVERLAY_INTERACT_NONE : AT_OVERLAY_INTERACT_REFUSED);
    if (!captured) {
        mouse_away(io, buttons);
        at_input_wl_block_keys(false);
        keys_off(io);
        return;
    }
    io.MouseDrawCursor = true;
    if (st.same_screen && (st.wheel_x != 0.0f || st.wheel_y != 0.0f))
        io.AddMouseWheelEvent(st.wheel_x, st.wheel_y);

    at_input_wl_block_keys(true);
    {
        const bool typing = io.WantTextInput;
        feed_modifiers(io, typing ? st.modifiers : 0);
        at_key_event events[64];
        int n;
        bool esc = false;
        while ((n = at_input_wl_keys(wl_display, events, 64)) > 0)
            esc |= feed_key_events(io, typing, events, n);
        if (esc && !at_zones_cancel()) {
            at_interact_close(AT_OVERLAY_INTERACT_CLOSED);
            return;
        }
    }

    static bool prev_inside = false;
    static uint32_t prev_buttons = 0;
    if (st.same_screen != prev_inside) {
        prev_inside = st.same_screen;
        hlog("input: pointer %s at %d,%d logical, %.1f,%.1f pixels, frame %ux%u scale %.3f",
             st.same_screen ? "entered" : "left", st.x, st.y, st.x * scale, st.y * scale,
             width, height, scale);
    }
    if (st.buttons != prev_buttons) {
        prev_buttons = st.buttons;
        hlog("input: buttons 0x%x at %d,%d; feeding to ImGui", st.buttons, st.x, st.y);
    }

    if (!st.same_screen) {
        buttons.release(io);
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        return;
    }

    // Where the cursor is. The pointer's own position is right, unless the game has it locked (a
    // shooter): then none comes, the compositor sends only how far it moved, and the cursor of the
    // overlay is moved by that, within the window, on its own
    static double vx = 0.0, vy = 0.0;
    const double lw = width / (double)scale, lh = height / (double)scale;
    if (st.abs_moved || !g_wl_virt_ready) {
        vx = st.x;
        vy = st.y;
        if (!g_wl_virt_ready && vx == 0.0 && vy == 0.0 && !st.abs_moved) {
            vx = lw / 2.0;
            vy = lh / 2.0;
        }
        g_wl_virt_ready = true;
    } else if (st.raw_valid && (st.raw_dx != 0.0 || st.raw_dy != 0.0)) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            hlog("input: the pointer is locked by the game, the overlay's cursor moves by its relative motion");
        }
        vx = std::min(std::max(vx + st.raw_dx, 0.0), std::max(lw - 1.0, 0.0));
        vy = std::min(std::max(vy + st.raw_dy, 0.0), std::max(lh - 1.0, 0.0));
    }
    io.AddMousePosEvent((float)(vx * scale), (float)(vy * scale));
    buttons.feed(io, st.buttons);
}

void stop_wayland(ImGuiIO& io)
{
    at_input_wl_block_keys(false);
    keys_off(io);
    g_wl_virt_ready = false;
    at_input_wl_release(); // takes the cover down with the rest
    g_wl_active = false;
    mouse_away(io, g_wayland_buttons);
}

// ===============================================================
// X11 input
// ===============================================================

bool g_x11_active = false;      // the pointer is grabbed (or being asked for)
bool g_was_interacting = false; // the previous frame had the pointer

void feed_x11(ImGuiIO& io, uint32_t window, unsigned width, unsigned height)
{
    Buttons& buttons = g_x11_buttons;
    static bool prev_esc = false;
    static bool close_after_esc_release = false;
    if (!at_interact_wanted())
        close_after_esc_release = false;

    /* XI2 RawMotion is selected on the root window and therefore reports movement over the
     * whole desktop. Never feed those global deltas to the in-game cursor after focus leaves
     * the game; keep the edit request alive so focus regain can reacquire the pointer */
    const bool focused = at_input_x11_sync_focus(window);
    if (!focused) {
        if (g_x11_active)
            at_input_x11_release();

        g_x11_active = false;
        at_input_state discard{};
        (void)at_input_x11_poll(window, &discard);
        buttons.release(io);
        keys_off(io);
        io.MouseDrawCursor = false;
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        g_was_interacting = false;
        at_interact_report(0, AT_OVERLAY_INTERACT_REFUSED);
        return;
    }

    at_input_state st{};
    if (!at_input_x11_poll(window, &st)) {
        mouse_away(io, buttons);
        keys_off(io);
        g_was_interacting = false;
        at_interact_report(0, AT_OVERLAY_INTERACT_REFUSED);
        return;
    }

    if (!st.same_screen || st.x < 0 || st.y < 0 ||
        unsigned(st.x) >= width || unsigned(st.y) >= height) {
        if (g_x11_active)
            at_input_x11_release();

        g_x11_active = false;
        mouse_away(io, buttons);
        keys_off(io);
        g_was_interacting = false;
        return;
    }
    g_x11_active = true;

    // Esc ends it, like the Done button
    const bool esc = at_input_key_down(&st, AT_KEYCODE_ESCAPE);
    if (esc && !prev_esc && g_was_interacting && !io.WantTextInput && !io.WantCaptureKeyboard) {
        if (!at_zones_cancel())
            close_after_esc_release = true;
    }
    prev_esc = esc;
    // Keep the game input block active until the physical Esc press is over. Closing on KeyDown
    // restored input while that same key was still held, letting Carrion open its game menu
    if (close_after_esc_release && !esc) {
        close_after_esc_release = false;
        at_interact_close(AT_OVERLAY_INTERACT_CLOSED);
        return;
    }

    const bool got = at_input_x11_grab(window);
    at_interact_report(1, got ? AT_OVERLAY_INTERACT_NONE : AT_OVERLAY_INTERACT_REFUSED);
    io.MouseDrawCursor = false;
    if (st.wheel_x != 0.0f || st.wheel_y != 0.0f) {
        io.AddMouseWheelEvent(st.wheel_x, st.wheel_y);
        hlog("input: wheel forwarded to ImGui (%.1f, %.1f)", st.wheel_x, st.wheel_y);
    }
    feed_modifiers(io, io.WantTextInput ? st.modifiers : 0);
    feed_keys_x11(io);

    io.AddMousePosEvent((float)st.x, (float)st.y);
    buttons.feed(io, st.buttons);
    g_was_interacting = true;
}

void stop_x11(ImGuiIO& io)
{
    at_input_x11_release();
    g_x11_active = false;
    g_was_interacting = false;
    mouse_away(io, g_x11_buttons);
    keys_off(io);
}

} // namespace

extern "C" void at_input_set_edit_shortcut(uint8_t keycode, uint8_t modifiers)
{
    const unsigned shortcut = (unsigned)keycode | ((unsigned)modifiers << 8);
    if (g_edit_shortcut.exchange(shortcut) != shortcut)
        hlog("input: edit shortcut keycode %u modifiers 0x%x", keycode, modifiers);
}

// ===============================================================
// Backend selection and teardown
// ===============================================================

void at_input_feed(ImGuiIO& io, int native_kind, uint32_t native_window, void* wl_display, void* wl_surface, unsigned width, unsigned height)
{
    const bool x11 = native_kind == AT_NATIVE_XLIB || native_kind == AT_NATIVE_XCB;
    if (g_x11_active && !x11)
        stop_x11(io);

    if (g_wl_active && native_kind != AT_NATIVE_WAYLAND)
        stop_wayland(io);

    if (native_kind == AT_NATIVE_WAYLAND && !at_interact_wanted() &&
        at_interact_panel_visible()) {
        using HasFocus = int (*)(void*);
        static const auto has_focus = reinterpret_cast<HasFocus>(
            dlsym(RTLD_DEFAULT, "at_overlay_wl_keyboard_has_focus"));
        if (has_focus && g_wl_resume_display == wl_display &&
            has_focus(g_wl_resume_surface)) {
            g_wl_resume_surface = nullptr;
            g_wl_resume_display = nullptr;
            at_interact_resume_panel();
        }
    }

    if (!at_interact_wanted()) {
        if (g_x11_active)
            stop_x11(io);

        if ((native_kind == AT_NATIVE_XLIB || native_kind == AT_NATIVE_XCB) && native_window)
            at_input_x11_sync_focus(native_window);

        if (g_wl_active) {
            stop_wayland(io);
        }
        at_input_wl_idle();
        at_interact_report(0, AT_OVERLAY_INTERACT_NONE);
        return;
    }

    if (native_kind == AT_NATIVE_WAYLAND) {
        feed_wayland(io, wl_display, wl_surface, width, height);
        return;
    }

    if (native_kind == AT_NATIVE_NONE) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            hlog("input: no X11 window is known for this swapchain "
                 "(the game does not present through an Xlib/xcb surface)");
        }
        at_input_wl_idle();
        at_interact_report(0, AT_OVERLAY_INTERACT_NO_WINDOW);
        return;
    }

    feed_x11(io, native_window, width, height);
}

void at_input_update_cursor(int native_kind)
{
    if ((native_kind != AT_NATIVE_XLIB && native_kind != AT_NATIVE_XCB) ||
        !g_x11_active || !g_was_interacting)
        return;

    static constexpr struct { const char *name; uint16_t glyph; } cursors[] = {
        {"left_ptr", 68},
        {"xterm", 152},
        {"fleur", 52},
        {"ns-resize", 116},
        {"ew-resize", 108},
        {"nesw-resize", 136},
        {"nwse-resize", 134},
        {"hand2", 60},
        {"watch", 150},
        {"left_ptr_watch", 150},
        {"not-allowed", 0},
    };
    static_assert(sizeof(cursors) / sizeof(cursors[0]) == ImGuiMouseCursor_COUNT);
    const ImGuiMouseCursor shape = ImGui::GetMouseCursor();
    const auto &cursor = cursors[shape < 0 || shape >= ImGuiMouseCursor_COUNT ?
                                 ImGuiMouseCursor_Arrow : shape];
    at_input_x11_set_cursor(cursor.name, cursor.glyph);
}
