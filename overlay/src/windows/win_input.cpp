/******************************************************************************
    at-overlay - in-game overlay for AurexTranslator

    Copyright (C) 2026 by Daniil Nabiulin
    Copyright (C) 2014 by Patrick Mours (ReShade)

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

// The mouse of the overlay on Windows
// 
// The way the game is kept from the mouse while the overlay has it follows ReShade
// (source/input_windows.cpp, BSD-3-Clause, see ../../NOTICE): the mouse messages are taken out of
// the queue in GetMessage / PeekMessage (they become WM_NULL), and what the game could ask the
// system instead is answered as if nothing happened: GetCursorPos gives the position the game
// left the cursor at, SetCursorPos and ClipCursor do not move or lock it, the button states and the
// raw input read nothing. The overlay itself reads the cursor and the buttons from the system
// (through the original functions), so it does not depend on which of the ways the game takes
// its mouse input
//
// The hooks can be installed before editing so the game can detect the overlay shortcut
// Mouse filtering is enabled while the overlay owns the pointer

#include "win_input.h"
#include "overlay_interact.h"
#include "overlay_zones.h"
#include "overlay_controls.h"
#include "host/overlay_protocol.h"
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

#include "detours.h"

#include "imgui.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cfloat>
#include <cstring>
#include <string>
#include <vector>
#include <array>
#include <unordered_map>

extern "C" {
#include "host/overlay_protocol.h"
}

namespace at {

static std::atomic<unsigned> g_edit_shortcut{0};
namespace {

// ===============================================================
// State
// ===============================================================

std::atomic<bool> g_block{false};      // the game does not get the mouse
std::atomic<HWND> g_target{nullptr};   // the window the game presents to
std::atomic<HCURSOR> g_overlay_cursor{nullptr};
std::atomic<HCURSOR> g_game_cursor_handle{nullptr};
std::atomic<bool> g_game_cursor_known{false};
std::atomic<int>  g_wheel{0};          // wheel movement of the blocked messages (WHEEL_DELTA units)
std::atomic<bool> g_esc{false};        // Esc was pressed (and kept from the game) while blocking
std::atomic<ULONGLONG> g_escape_until{0};
bool suppress_escape() { return GetTickCount64() < g_escape_until.load(std::memory_order_relaxed); }
std::atomic<bool> g_clip_restore_pending{false};
bool g_installed = false;

// The keyboard is the overlay's only while a text field of it is being typed in (ImGui says so,
// io.WantTextInput): the game then gets no keys at all, and they are queued for the overlay
std::atomic<bool> g_block_keys{false};
std::atomic<bool> g_typing{false};      // a text field is being typed in: the keys go to it
thread_local bool g_translating_overlay_key = false;

// Input can arrive before the first rendered frame after Alt+Tab
bool mouse_capture_requested()
{
    if (!at_interact_wanted()) return false;
    const HWND target = g_target.load(std::memory_order_relaxed);
    const HWND foreground = GetForegroundWindow();
    return target && foreground && GetAncestor(target, GA_ROOT) == GetAncestor(foreground, GA_ROOT);
}

HCURSOR imgui_cursor(ImGuiMouseCursor cursor)
{
    WORD id = 32512; // IDC_ARROW
    switch (cursor) {
    case ImGuiMouseCursor_None: return nullptr;
    case ImGuiMouseCursor_TextInput: id = 32513; break;
    case ImGuiMouseCursor_ResizeAll: id = 32646; break;
    case ImGuiMouseCursor_ResizeNS: id = 32645; break;
    case ImGuiMouseCursor_ResizeEW: id = 32644; break;
    case ImGuiMouseCursor_ResizeNESW: id = 32643; break;
    case ImGuiMouseCursor_ResizeNWSE: id = 32642; break;
    case ImGuiMouseCursor_Hand: id = 32649; break;
    case ImGuiMouseCursor_NotAllowed: id = 32648; break;
    case ImGuiMouseCursor_Wait: id = 32514; break;
    case ImGuiMouseCursor_Progress: id = 32650; break;
    default: break;
    }
    return LoadCursorW(nullptr, MAKEINTRESOURCEW(id));
}

// DirectInput 8 filtering follows ReShade source/windows/dinput8.cpp
// (Copyright (C) 2021 Patrick Mours, BSD-3-Clause; see overlay/NOTICE)
// Detouring the implementation discovered through a temporary device also covers
// devices that the game created before the overlay was injected
using DIState = HRESULT (STDMETHODCALLTYPE *)(IDirectInputDevice8A *, DWORD, LPVOID);
using DIData = HRESULT (STDMETHODCALLTYPE *)(IDirectInputDevice8A *, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
DIState real_DIState = nullptr;
DIData real_DIData = nullptr;
std::atomic<bool> g_diInstalled{false};
std::mutex g_di_keys_mutex;
std::unordered_map<IDirectInputDevice8A *, std::array<bool, 256>> g_di_keys;

bool is_di_keyboard(IDirectInputDevice8A *device)
{
    if (!device) return false;
    DIDEVICEINSTANCEA info{};
    info.dwSize = sizeof(info);
    if (SUCCEEDED(device->GetDeviceInfo(&info)))
        return GET_DIDEVICE_TYPE(info.dwDevType) == DI8DEVTYPE_KEYBOARD;
    DIDEVICEINSTANCEW wide{};
    wide.dwSize = sizeof(wide);
    return SUCCEEDED(reinterpret_cast<IDirectInputDevice8W *>(device)->GetDeviceInfo(&wide)) &&
           GET_DIDEVICE_TYPE(wide.dwDevType) == DI8DEVTYPE_KEYBOARD;
}

bool is_di_mouse(IDirectInputDevice8A *device)
{
    if (!device) return false;
    DIDEVICEINSTANCEA info{};
    info.dwSize = sizeof(info);
    if (SUCCEEDED(device->GetDeviceInfo(&info)))
        return GET_DIDEVICE_TYPE(info.dwDevType) == DI8DEVTYPE_MOUSE;
    DIDEVICEINSTANCEW wide{};
    wide.dwSize = sizeof(wide);
    return SUCCEEDED(reinterpret_cast<IDirectInputDevice8W *>(device)->GetDeviceInfo(&wide)) &&
           GET_DIDEVICE_TYPE(wide.dwDevType) == DI8DEVTYPE_MOUSE;
}

HRESULT STDMETHODCALLTYPE hook_DIState(IDirectInputDevice8A *device, DWORD size, LPVOID data)
{
    HookEntry guard;
    const HRESULT result = real_DIState(device, size, data);
    if (guard && SUCCEEDED(result) && data &&
        (g_block_keys.load(std::memory_order_relaxed) || mouse_capture_requested() || suppress_escape())) {
        if (is_di_keyboard(device)) {
            if (g_block_keys.load(std::memory_order_relaxed))
                std::memset(data, 0, size);
            else if (suppress_escape() && size > DIK_ESCAPE)
                static_cast<BYTE *>(data)[DIK_ESCAPE] = 0;
        } else if (mouse_capture_requested() && is_di_mouse(device)) {
            std::memset(data, 0, size);
        }
    }
    return result;
}

HRESULT STDMETHODCALLTYPE hook_DIData(IDirectInputDevice8A *device, DWORD objectSize,
                                       LPDIDEVICEOBJECTDATA data, LPDWORD count, DWORD flags)
{
    HookEntry guard;
    const DWORD capacity = count ? *count : 0;
    HRESULT result = real_DIData(device, objectSize, data, count, flags);
    if (guard && SUCCEEDED(result) && data && count && objectSize >= 16) {
        const bool keyboard = is_di_keyboard(device);
        if (keyboard) {
            std::lock_guard<std::mutex> lock(g_di_keys_mutex);
            auto &held = g_di_keys[device];
            auto *bytes = reinterpret_cast<unsigned char *>(data);
            if (g_block_keys.load(std::memory_order_relaxed)) {
                DWORD written = 0;
                for (DWORD key = 0; key < held.size() && written < capacity; ++key) {
                    if (!held[key]) continue;
                    auto *event = reinterpret_cast<DIDEVICEOBJECTDATA *>(bytes + size_t(written) * objectSize);
                    std::memset(event, 0, objectSize);
                    event->dwOfs = key;
                    event->dwTimeStamp = GetTickCount();
                    ++written;
                    if (!(flags & DIGDD_PEEK)) held[key] = false;
                }
                *count = written;
                result = DI_OK;
            } else {
                DWORD written = 0;
                for (DWORD i = 0; i < *count; ++i) {
                    auto *event = reinterpret_cast<DIDEVICEOBJECTDATA *>(bytes + size_t(i) * objectSize);
                    if (suppress_escape() && event->dwOfs == DIK_ESCAPE) continue;
                    if (event->dwOfs < held.size()) held[event->dwOfs] = (event->dwData & 0x80) != 0;
                    if (written != i) std::memmove(bytes + size_t(written) * objectSize, event, objectSize);
                    ++written;
                }
                *count = written;
            }
        } else if (mouse_capture_requested() && is_di_mouse(device)) {
            *count = 0;
            result = DI_OK;
        }
    }
    return result;
}

void install_di_hooks()
{
    static std::mutex di_install_mutex;
    std::lock_guard<std::mutex> lock(di_install_mutex);
    if (g_diInstalled.load()) return;
    HMODULE module = GetModuleHandleW(L"dinput8.dll");
    if (!module) { hlog("input: DirectInput 8 is not loaded"); return; }
    using Create = HRESULT (WINAPI *)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);
    auto create = reinterpret_cast<Create>(GetProcAddress(module, "DirectInput8Create"));
    IDirectInput8A *factory = nullptr;
    if (!create || FAILED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8A,
                                 reinterpret_cast<void **>(&factory), nullptr)) || !factory) {
        hlog("input: could not inspect DirectInput 8"); return;
    }
    IDirectInputDevice8A *keyboard = nullptr;
    IDirectInputDevice8A *mouse = nullptr;
    const HRESULT keyResult = factory->CreateDevice(GUID_SysKeyboard, &keyboard, nullptr);
    const HRESULT mouseResult = factory->CreateDevice(GUID_SysMouse, &mouse, nullptr);
    void **keyVtable = SUCCEEDED(keyResult) && keyboard ? *reinterpret_cast<void ***>(keyboard) : nullptr;
    void **mouseVtable = SUCCEEDED(mouseResult) && mouse ? *reinterpret_cast<void ***>(mouse) : nullptr;
    if (keyVtable) {
        real_DIState = reinterpret_cast<DIState>(keyVtable[9]);
        real_DIData = reinterpret_cast<DIData>(keyVtable[10]);
    }
    // DirectInput 8 normally shares these implementations across device types. Verify that before
    // relying on one detour to cover games polling a mouse device directly
    const bool mouseMethodsShared = keyVtable && mouseVtable &&
        keyVtable[9] == mouseVtable[9] && keyVtable[10] == mouseVtable[10];
    if (keyboard) keyboard->Release();
    if (mouse) mouse->Release();
    factory->Release();
    if (!real_DIState || !real_DIData) { hlog("input: could not inspect DirectInput keyboard"); return; }
    if (!mouseMethodsShared)
        hlog("input: DirectInput mouse methods differ; mouse polling cannot be filtered");
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID *>(&real_DIState), reinterpret_cast<PVOID>(hook_DIState));
    DetourAttach(reinterpret_cast<PVOID *>(&real_DIData), reinterpret_cast<PVOID>(hook_DIData));
    if (DetourTransactionCommit() == NO_ERROR) {
        g_diInstalled = true;
        hlog("input: DirectInput 8 input hooks installed%s",
             mouseMethodsShared ? " (keyboard and mouse)" : " (keyboard only)");
    } else {
        real_DIState = nullptr; real_DIData = nullptr;
        hlog("input: DirectInput 8 keyboard hooks failed");
    }
}

struct KeyEvent {
    int vk = 0;            // a key (down or up), or
    bool down = false;
    unsigned ch = 0;       // a character (UTF-16 unit) of what was typed
};
std::mutex g_keys_mtx;
std::vector<KeyEvent> g_keys;

struct GameKey {
    HWND window = nullptr;
    LPARAM down = 0;
    bool system = false;
    bool held = false;
    bool releaseQueued = false;
    bool releasedByOverlay = false;
};
std::mutex g_game_keys_mtx;
GameKey g_game_keys[256];
constexpr LPARAM kOverlayRelease = LPARAM(1) << 25; // reserved bit, removed before dispatch

POINT g_game_cursor = {};   // where the game left the cursor (what it gets back from GetCursorPos)
RECT  g_game_clip   = {};   // the clip rectangle the game asked for

// ===============================================================
// Original functions
// ===============================================================

BOOL (WINAPI* real_GetMessageA)(LPMSG, HWND, UINT, UINT) = ::GetMessageA;
BOOL (WINAPI* real_GetMessageW)(LPMSG, HWND, UINT, UINT) = ::GetMessageW;
BOOL (WINAPI* real_PeekMessageA)(LPMSG, HWND, UINT, UINT, UINT) = ::PeekMessageA;
BOOL (WINAPI* real_PeekMessageW)(LPMSG, HWND, UINT, UINT, UINT) = ::PeekMessageW;
BOOL (WINAPI* real_PostMessageA)(HWND, UINT, WPARAM, LPARAM) = ::PostMessageA;
BOOL (WINAPI* real_PostMessageW)(HWND, UINT, WPARAM, LPARAM) = ::PostMessageW;
BOOL (WINAPI* real_ClipCursor)(const RECT*) = ::ClipCursor;
HCURSOR (WINAPI* real_SetCursor)(HCURSOR) = ::SetCursor;
BOOL (WINAPI* real_SetCursorPos)(int, int) = ::SetCursorPos;
BOOL (WINAPI* real_GetCursorPos)(LPPOINT) = ::GetCursorPos;
SHORT (WINAPI* real_GetKeyState)(int) = ::GetKeyState;
SHORT (WINAPI* real_GetAsyncKeyState)(int) = ::GetAsyncKeyState;
BOOL (WINAPI* real_GetKeyboardState)(PBYTE) = ::GetKeyboardState;
UINT (WINAPI* real_GetRawInputBuffer)(PRAWINPUT, PUINT, UINT) = ::GetRawInputBuffer;

// ===============================================================
// What the game does not get
// ===============================================================

bool in_target(HWND hwnd)
{
    const HWND target = g_target.load(std::memory_order_relaxed);
    if (!target || !hwnd)
        return false;
    return hwnd == target || IsChild(target, hwnd) || GetAncestor(hwnd, GA_ROOT) == GetAncestor(target, GA_ROOT);
}

// True when the message is taken from the game
bool block_message(MSG* msg)
{
    if (!msg->hwnd || !in_target(msg->hwnd))
        return false;

    const UINT m = msg->message;
    const bool keyDown = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
    const bool keyUp = m == WM_KEYUP || m == WM_SYSKEYUP;
    if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST && mouse_capture_requested()) {
        if (m == WM_MOUSEWHEEL) g_wheel += GET_WHEEL_DELTA_WPARAM(msg->wParam);
        return true;
    }
    if (m == WM_INPUT && mouse_capture_requested()) {
        RAWINPUT raw{};
        UINT size = sizeof(raw);
        if (GET_RAWINPUT_CODE_WPARAM(msg->wParam) == RIM_INPUT &&
            ::GetRawInputData(reinterpret_cast<HRAWINPUT>(msg->lParam), RID_INPUT, &raw, &size,
                              sizeof(raw.header)) != static_cast<UINT>(-1) && raw.header.dwType == RIM_TYPEMOUSE)
            return true;
    }
    if ((keyDown || keyUp) && msg->wParam == VK_ESCAPE && suppress_escape())
        return true;
    if (m == WM_INPUT && suppress_escape()) {
        RAWINPUT raw{};
        UINT size = sizeof(raw);
        if (GET_RAWINPUT_CODE_WPARAM(msg->wParam) == RIM_INPUT &&
            ::GetRawInputData(reinterpret_cast<HRAWINPUT>(msg->lParam), RID_INPUT, &raw, &size,
                              sizeof(raw.header)) != static_cast<UINT>(-1) &&
            raw.header.dwType == RIM_TYPEKEYBOARD && raw.data.keyboard.VKey == VK_ESCAPE)
            return true;
    }
    if ((keyDown || keyUp) && msg->wParam < 256) {
        std::lock_guard<std::mutex> lk(g_game_keys_mtx);
        GameKey &key = g_game_keys[msg->wParam];
        if (keyUp && (msg->lParam & kOverlayRelease) && key.releaseQueued) {
            msg->lParam &= ~kOverlayRelease;
            key.releaseQueued = false;
            key.releasedByOverlay = true;
            return false;
        }
        if (!g_block.load(std::memory_order_relaxed)) {
            if (keyUp && key.releasedByOverlay) {
                key.releasedByOverlay = false;
                return true;
            }
            key.held = keyDown;
            if (keyDown) {
                key.window = msg->hwnd;
                key.down = msg->lParam;
                key.system = m == WM_SYSKEYDOWN;
                key.releasedByOverlay = false;
            }
            return false;
        }
        if (keyUp) key.releasedByOverlay = false;
    }
    if (!g_block.load(std::memory_order_relaxed)) return false;

    if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) {
        if (m == WM_MOUSEWHEEL)
            g_wheel += GET_WHEEL_DELTA_WPARAM(msg->wParam);
        return true;
    }

    // The keyboard is the overlay's for as long as it has the mouse: the game gets no key, no
    // character. They are kept for the text fields while one is typed in (g_typing); Esc then ends
    // the typing, and otherwise ends the overlay's hold (below)
    if (g_block_keys.load(std::memory_order_relaxed)) {
        const bool typing = g_typing.load(std::memory_order_relaxed);
        if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP) {
            const bool down = (m == WM_KEYDOWN || m == WM_SYSKEYDOWN);
            if (msg->wParam == VK_ESCAPE && !typing) {
                if (down)
                    g_esc.store(true);
                return true;
            }
            const bool repeat = down && (msg->lParam & 0x40000000);   // held: the field repeats it itself
            if (typing && !repeat) {
                std::lock_guard<std::mutex> lk(g_keys_mtx);
                g_keys.push_back({(int)msg->wParam, down, 0});
            }
            return true;
        }
        if (m == WM_CHAR || m == WM_SYSCHAR || m == WM_UNICHAR) {
            const unsigned ch = (unsigned)msg->wParam;
            if (typing && ch >= 32 && ch != 127 && ch != 0xFFFF) {   // not the control characters (Enter, Backspace... come as keys)
                std::lock_guard<std::mutex> lk(g_keys_mtx);
                g_keys.push_back({0, false, ch});
            }
            return true;
        }
        if (m == WM_DEADCHAR || m == WM_SYSDEADCHAR)
            return true;
    }

    // Esc ends it, the way the Done button does; the game does not see it either
    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP) && msg->wParam == VK_ESCAPE) {
        if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN)
            g_esc.store(true);
        return true;
    }

    if (m == WM_INPUT) {
        RAWINPUT raw;
        UINT size = sizeof(raw);
        if (GET_RAWINPUT_CODE_WPARAM(msg->wParam) == RIM_INPUT &&
            ::GetRawInputData(reinterpret_cast<HRAWINPUT>(msg->lParam), RID_INPUT, &raw, &size,
                              sizeof(raw.header)) != static_cast<UINT>(-1) &&
            (raw.header.dwType == RIM_TYPEMOUSE ||
             (raw.header.dwType == RIM_TYPEKEYBOARD && g_block_keys.load(std::memory_order_relaxed))))
            return true;
    }

    return false;
}

void take_message(MSG* msg)
{
    // a key typed into the overlay still makes its character (it is posted, and comes back as WM_CHAR)
    if (g_block_keys.load(std::memory_order_relaxed) && (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN)) {
        // TranslateMessage needs the real modifier state to produce WM_CHAR (Shift, Caps Lock,
        // keyboard layout). Keep that state visible only during this call; game polling remains
        // filtered by the hooks below
        g_translating_overlay_key = true;
        TranslateMessage(msg);
        g_translating_overlay_key = false;
    }

    // the message is kept from the window by making it one that does nothing
    msg->message = WM_NULL;
    msg->wParam = 0;
    msg->lParam = 0;
}

BOOL WINAPI hook_GetMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max)
{
    const BOOL result = real_GetMessageA(msg, hwnd, min, max);
    HookEntry guard;
    if (guard && result > 0 && msg && block_message(msg))
        take_message(msg);
    return result;
}

BOOL WINAPI hook_GetMessageW(LPMSG msg, HWND hwnd, UINT min, UINT max)
{
    const BOOL result = real_GetMessageW(msg, hwnd, min, max);
    HookEntry guard;
    if (guard && result > 0 && msg && block_message(msg))
        take_message(msg);
    return result;
}

BOOL WINAPI hook_PeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove)
{
    const BOOL result = real_PeekMessageA(msg, hwnd, min, max, remove);
    HookEntry guard;
    if (guard && result && msg && (remove & PM_REMOVE) && block_message(msg))
        take_message(msg);
    return result;
}

BOOL WINAPI hook_PeekMessageW(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove)
{
    const BOOL result = real_PeekMessageW(msg, hwnd, min, max, remove);
    HookEntry guard;
    if (guard && result && msg && (remove & PM_REMOVE) && block_message(msg))
        take_message(msg);
    return result;
}

// no mouse movement made up by the game while the overlay has the mouse
BOOL WINAPI hook_PostMessageA(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_MOUSEMOVE && g_block.load(std::memory_order_relaxed) && in_target(hwnd))
        return TRUE;
    return real_PostMessageA(hwnd, msg, wparam, lparam);
}

BOOL WINAPI hook_PostMessageW(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_MOUSEMOVE && g_block.load(std::memory_order_relaxed) && in_target(hwnd))
        return TRUE;
    return real_PostMessageW(hwnd, msg, wparam, lparam);
}

BOOL WINAPI hook_ClipCursor(const RECT* rect)
{
    g_game_clip = rect ? *rect : RECT{};
    // a game that locks the cursor into a small area keeps the overlay's cursor in it too
    if (at_interact_wanted()) {
        if (!mouse_capture_requested()) return TRUE;
        rect = nullptr;
    } else
        g_clip_restore_pending.store(false, std::memory_order_relaxed);
    return real_ClipCursor(rect);
}

HCURSOR WINAPI hook_SetCursor(HCURSOR cursor)
{
    if (!mouse_capture_requested()) return real_SetCursor(cursor);
    g_game_cursor_handle.store(cursor, std::memory_order_relaxed);
    g_game_cursor_known.store(true, std::memory_order_relaxed);
    return real_SetCursor(g_overlay_cursor.load(std::memory_order_relaxed));
}

BOOL WINAPI hook_SetCursorPos(int x, int y)
{
    g_game_cursor.x = x;
    g_game_cursor.y = y;
    if (mouse_capture_requested())
        return TRUE;
    return real_SetCursorPos(x, y);
}

BOOL WINAPI hook_GetCursorPos(LPPOINT point)
{
    if (point && g_block.load(std::memory_order_relaxed)) {
        *point = g_game_cursor;
        return TRUE;
    }
    const BOOL result = real_GetCursorPos(point);
    if (result && point)
        g_game_cursor = *point;
    return result;
}

SHORT WINAPI hook_GetKeyState(int key)
{
    if (g_translating_overlay_key)
        return real_GetKeyState(key);
    if (key == VK_ESCAPE && suppress_escape()) return 0;
    if (key >= VK_LBUTTON && key <= VK_XBUTTON2 && mouse_capture_requested())
        return 0;
    if (key > VK_XBUTTON2 && g_block_keys.load(std::memory_order_relaxed))
        return 0;
    return real_GetKeyState(key);
}

SHORT WINAPI hook_GetAsyncKeyState(int key)
{
    if (g_translating_overlay_key)
        return real_GetAsyncKeyState(key);
    if (key == VK_ESCAPE && suppress_escape()) return 0;
    if (key >= VK_LBUTTON && key <= VK_XBUTTON2 && mouse_capture_requested())
        return 0;
    if (key > VK_XBUTTON2 && g_block_keys.load(std::memory_order_relaxed))
        return 0;
    return real_GetAsyncKeyState(key);
}

BOOL WINAPI hook_GetKeyboardState(PBYTE state)
{
    const BOOL result = real_GetKeyboardState(state);
    if (g_translating_overlay_key)
        return result;
    if (result && state && suppress_escape()) state[VK_ESCAPE] = 0;
    if (result && state && mouse_capture_requested())
        memset(state, 0, 7);   // the mouse buttons are the first keys
    if (result && state && g_block_keys.load(std::memory_order_relaxed))
        memset(state + 7, 0, 256 - 7);
    return result;
}

// The variant of raw input without WM_INPUT messages
UINT WINAPI hook_GetRawInputBuffer(PRAWINPUT data, PUINT size, UINT header_size)
{
    const UINT result = real_GetRawInputBuffer(data, size, header_size);
    // a high throughput function (8 kHz mice): the common case leaves at once
    if (result == static_cast<UINT>(-1) || !data || !size || *size == 0 ||
        !mouse_capture_requested())
        return result;

    using QWORD = UINT64;   // NEXTRAWINPUTBLOCK wants it
    for (UINT i = 0; i < result; ++i, data = NEXTRAWINPUTBLOCK(data)) {
        if (data->header.dwType == RIM_TYPEMOUSE) {
            data->header.hDevice = nullptr;
            data->header.wParam = RIM_INPUTSINK;
            memset(&data->data.mouse, 0, data->header.dwSize - sizeof(RAWINPUTHEADER));
        }
    }
    return result;
}

// ===============================================================
// The overlay's side
// ===============================================================

struct Buttons {
    unsigned prev = 0;
    void feed(ImGuiIO& io, unsigned now)
    {
        for (int i = 0; i < 3; ++i) {
            const bool down = (now >> i) & 1u;
            if (down != (((prev >> i) & 1u) != 0))
                io.AddMouseButtonEvent(i, down);
        }
        prev = now;
    }
};

Buttons g_buttons;

void mouse_away(ImGuiIO& io)
{
    g_buttons.feed(io, 0);
    io.MouseDrawCursor = false;
    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}

void block(bool on, bool restore_clip = true)
{
    {
        std::lock_guard<std::mutex> lk(g_game_keys_mtx);
        if (g_block.exchange(on) == on) return;
        if (on) {
            for (unsigned vk = 0; vk < 256; ++vk) {
                GameKey &key = g_game_keys[vk];
                if (!key.held || !key.window || !IsWindow(key.window)) continue;
                const LPARAM up = (key.down & 0x21ff0000) | 1 | (LPARAM(3) << 30) | kOverlayRelease;
                key.releaseQueued = true;
                if (real_PostMessageW(key.window, key.system ? WM_SYSKEYUP : WM_KEYUP, vk, up))
                    key.held = false;
                else
                    key.releaseQueued = false;
            }
        }
    }

    if (on) {
        if (!g_game_cursor_known.load(std::memory_order_relaxed)) {
            CURSORINFO info = {sizeof(info)};
            if (GetCursorInfo(&info)) {
                g_game_cursor_handle.store(info.hCursor, std::memory_order_relaxed);
                g_game_cursor_known.store(true, std::memory_order_relaxed);
            }
        }
        real_GetCursorPos(&g_game_cursor);   // where the game finds the cursor again
        real_ClipCursor(nullptr);
    } else if (g_game_clip.right > g_game_clip.left && g_game_clip.bottom > g_game_clip.top) {
        if (restore_clip) {
            real_ClipCursor(&g_game_clip);
            g_clip_restore_pending.store(false, std::memory_order_relaxed);
        } else {
            real_ClipCursor(nullptr);
            g_clip_restore_pending.store(true, std::memory_order_relaxed);
        }
    }
    if (!on && g_game_cursor_known.exchange(false, std::memory_order_relaxed) && restore_clip)
        real_SetCursor(g_game_cursor_handle.load(std::memory_order_relaxed));
}


// ===============================================================
// Keyboard input
// ===============================================================

ImGuiKey imgui_key_of(int vk)
{
    switch (vk) {
    case VK_TAB: return ImGuiKey_Tab;
    case VK_LEFT: return ImGuiKey_LeftArrow;
    case VK_RIGHT: return ImGuiKey_RightArrow;
    case VK_UP: return ImGuiKey_UpArrow;
    case VK_DOWN: return ImGuiKey_DownArrow;
    case VK_PRIOR: return ImGuiKey_PageUp;
    case VK_NEXT: return ImGuiKey_PageDown;
    case VK_HOME: return ImGuiKey_Home;
    case VK_END: return ImGuiKey_End;
    case VK_INSERT: return ImGuiKey_Insert;
    case VK_DELETE: return ImGuiKey_Delete;
    case VK_BACK: return ImGuiKey_Backspace;
    case VK_SPACE: return ImGuiKey_Space;
    case VK_RETURN: return ImGuiKey_Enter;
    case VK_ESCAPE: return ImGuiKey_Escape;
    default: break;
    }
    if (vk >= '0' && vk <= '9') return (ImGuiKey)(ImGuiKey_0 + (vk - '0'));
    if (vk >= 'A' && vk <= 'Z') return (ImGuiKey)(ImGuiKey_A + (vk - 'A'));
    if (vk >= VK_F1 && vk <= VK_F12) return (ImGuiKey)(ImGuiKey_F1 + (vk - VK_F1));
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return (ImGuiKey)(ImGuiKey_Keypad0 + (vk - VK_NUMPAD0));
    return ImGuiKey_None;
}

// The clipboard of the system, for copying and pasting in the text fields
const char* clipboard_text(ImGuiContext*)
{
    static std::string text;
    text.clear();
    if (!OpenClipboard(g_target.load()))
        return text.c_str();
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* wide = static_cast<const wchar_t*>(GlobalLock(data))) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                text.resize((size_t)n - 1);
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, &text[0], n, nullptr, nullptr);
            }
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return text.c_str();
}

void set_clipboard_text(ImGuiContext*, const char* text)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (n <= 0 || !OpenClipboard(g_target.load()))
        return;
    EmptyClipboard();
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (size_t)n * sizeof(wchar_t))) {
        if (wchar_t* wide = static_cast<wchar_t*>(GlobalLock(mem))) {
            MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, n);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem))
                GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

std::vector<int> g_keys_held;   // the keys the overlay was told are down

// The keyboard is the game's again: no key is left down in the overlay
void keys_off(ImGuiIO& io)
{
    g_block_keys.store(false);
    g_typing.store(false);
    for (int vk : g_keys_held) {
        const ImGuiKey key = imgui_key_of(vk);
        if (key != ImGuiKey_None)
            io.AddKeyEvent(key, false);
    }
    g_keys_held.clear();
    {
        std::lock_guard<std::mutex> lk(g_keys_mtx);
        g_keys.clear();
    }
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
}

// What was typed since the last frame goes to the overlay; and whether the next keys are the
// overlay's is what the text fields said (WantTextInput) last frame
void feed_keys(ImGuiIO& io)
{
    ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
    platform.Platform_GetClipboardTextFn = clipboard_text;
    platform.Platform_SetClipboardTextFn = set_clipboard_text;

    // the game has no keyboard while the overlay has the mouse; what is typed reaches a text field
    // only while one is in use (it said so last frame)
    g_block_keys.store(true);
    const bool typing = io.WantTextInput;
    g_typing.store(typing);

    if (!typing) {
        for (int vk : g_keys_held) {
            const ImGuiKey key = imgui_key_of(vk);
            if (key != ImGuiKey_None)
                io.AddKeyEvent(key, false);
        }
        g_keys_held.clear();
        {
            std::lock_guard<std::mutex> lk(g_keys_mtx);
            g_keys.clear();
        }
        return;
    }

    std::vector<KeyEvent> events;
    {
        std::lock_guard<std::mutex> lk(g_keys_mtx);
        events.swap(g_keys);
    }
    for (const KeyEvent& e : events) {
        if (e.ch) {
            io.AddInputCharacterUTF16((ImWchar16)e.ch);
            continue;
        }
        const ImGuiKey key = imgui_key_of(e.vk);
        if (key == ImGuiKey_None)
            continue;
        io.AddKeyEvent(key, e.down);
        if (e.down) {
            if (std::find(g_keys_held.begin(), g_keys_held.end(), e.vk) == g_keys_held.end())
                g_keys_held.push_back(e.vk);
        } else {
            g_keys_held.erase(std::remove(g_keys_held.begin(), g_keys_held.end(), e.vk), g_keys_held.end());
        }
    }

    // the modifiers as the system has them (the game is not told them, the overlay needs them)
    io.AddKeyEvent(ImGuiMod_Ctrl, (real_GetKeyState(VK_CONTROL) & 0x8000) != 0);
    io.AddKeyEvent(ImGuiMod_Shift, (real_GetKeyState(VK_SHIFT) & 0x8000) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (real_GetKeyState(VK_MENU) & 0x8000) != 0);
}

} // namespace

// ===============================================================
// Public
// ===============================================================

bool win_input_install()
{
    /* called from the first connection to the app (the Vulkan layer gets there before the hook
     * thread does) and from the hook thread: once */
    static std::mutex install_mtx;
    std::lock_guard<std::mutex> lk(install_mtx);
    if (g_installed)
        return true;

    g_overlay_cursor.store(imgui_cursor(ImGuiMouseCursor_Arrow), std::memory_order_relaxed);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    DetourAttach(&(PVOID&)real_GetMessageA, (PVOID)hook_GetMessageA);
    DetourAttach(&(PVOID&)real_GetMessageW, (PVOID)hook_GetMessageW);
    DetourAttach(&(PVOID&)real_PeekMessageA, (PVOID)hook_PeekMessageA);
    DetourAttach(&(PVOID&)real_PeekMessageW, (PVOID)hook_PeekMessageW);
    DetourAttach(&(PVOID&)real_PostMessageA, (PVOID)hook_PostMessageA);
    DetourAttach(&(PVOID&)real_PostMessageW, (PVOID)hook_PostMessageW);
    DetourAttach(&(PVOID&)real_ClipCursor, (PVOID)hook_ClipCursor);
    DetourAttach(&(PVOID&)real_SetCursor, (PVOID)hook_SetCursor);
    DetourAttach(&(PVOID&)real_SetCursorPos, (PVOID)hook_SetCursorPos);
    DetourAttach(&(PVOID&)real_GetCursorPos, (PVOID)hook_GetCursorPos);
    DetourAttach(&(PVOID&)real_GetKeyState, (PVOID)hook_GetKeyState);
    DetourAttach(&(PVOID&)real_GetAsyncKeyState, (PVOID)hook_GetAsyncKeyState);
    DetourAttach(&(PVOID&)real_GetKeyboardState, (PVOID)hook_GetKeyboardState);
    DetourAttach(&(PVOID&)real_GetRawInputBuffer, (PVOID)hook_GetRawInputBuffer);

    if (DetourTransactionCommit() != NO_ERROR) {
        hlog("input: DetourTransactionCommit failed, the mouse is not available");
        return false;
    }

    g_installed = true;
    install_di_hooks();
    hlog("input: mouse hooks installed");
    return true;
}

void win_input_uninstall()
{
    if (!g_installed)
        return;
    block(false);
    g_installed = false;

    if (g_diInstalled) {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourDetach(reinterpret_cast<PVOID *>(&real_DIState), reinterpret_cast<PVOID>(hook_DIState));
        DetourDetach(reinterpret_cast<PVOID *>(&real_DIData), reinterpret_cast<PVOID>(hook_DIData));
        if (DetourTransactionCommit() == NO_ERROR) g_diInstalled = false;
    }

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourDetach(&(PVOID&)real_GetMessageA, (PVOID)hook_GetMessageA);
    DetourDetach(&(PVOID&)real_GetMessageW, (PVOID)hook_GetMessageW);
    DetourDetach(&(PVOID&)real_PeekMessageA, (PVOID)hook_PeekMessageA);
    DetourDetach(&(PVOID&)real_PeekMessageW, (PVOID)hook_PeekMessageW);
    DetourDetach(&(PVOID&)real_PostMessageA, (PVOID)hook_PostMessageA);
    DetourDetach(&(PVOID&)real_PostMessageW, (PVOID)hook_PostMessageW);
    DetourDetach(&(PVOID&)real_ClipCursor, (PVOID)hook_ClipCursor);
    DetourDetach(&(PVOID&)real_SetCursor, (PVOID)hook_SetCursor);
    DetourDetach(&(PVOID&)real_SetCursorPos, (PVOID)hook_SetCursorPos);
    DetourDetach(&(PVOID&)real_GetCursorPos, (PVOID)hook_GetCursorPos);
    DetourDetach(&(PVOID&)real_GetKeyState, (PVOID)hook_GetKeyState);
    DetourDetach(&(PVOID&)real_GetAsyncKeyState, (PVOID)hook_GetAsyncKeyState);
    DetourDetach(&(PVOID&)real_GetKeyboardState, (PVOID)hook_GetKeyboardState);
    DetourDetach(&(PVOID&)real_GetRawInputBuffer, (PVOID)hook_GetRawInputBuffer);
    DetourTransactionCommit();
}

bool win_input_available()
{
    return g_installed;
}

void win_input_set_edit_shortcut(unsigned key, unsigned modifiers)
{
    g_edit_shortcut.store((key & 0xffu) | ((modifiers & 0xffu) << 8));
}

void win_input_feed(ImGuiIO& io, HWND hwnd, unsigned width, unsigned height)
{
    if (!g_installed)
        return;

    // A game can load DirectInput after the overlay connects
    static std::atomic<bool> late_di_attempted{false};
    if (!g_diInstalled.load() && GetModuleHandleW(L"dinput8.dll") && !late_di_attempted.exchange(true))
        install_di_hooks();

    const unsigned shortcut = g_edit_shortcut.load();
    const unsigned key = shortcut & 0xffu;
    const unsigned modifiers = shortcut >> 8;
    const bool foreground = hwnd && GetAncestor(GetForegroundWindow(), GA_ROOT) == GetAncestor(hwnd, GA_ROOT);
    const auto pressed = [](int vk) { return (real_GetAsyncKeyState(vk) & 0x8000) != 0; };
    const unsigned actual = (pressed(VK_CONTROL) ? 1u : 0u) | (pressed(VK_MENU) ? 2u : 0u)
                          | (pressed(VK_SHIFT) ? 4u : 0u) | ((pressed(VK_LWIN) || pressed(VK_RWIN)) ? 8u : 0u);
    const bool editKeyDown = foreground && !io.WantTextInput && key && modifiers == actual && pressed(int(key));
    const bool escapeDown = pressed(VK_ESCAPE);
    if (escapeDown && suppress_escape())
        g_escape_until.store(GetTickCount64() + 300, std::memory_order_relaxed);
    static bool escapeWasDown = false;
    const bool escapePressed = escapeDown && !escapeWasDown;
    escapeWasDown = escapeDown;
    static std::atomic<bool> shortcutDown{false};
    if (editKeyDown && !shortcutDown.exchange(true)) at_ui_command(AT_OVERLAY_CMD_EDIT_SHORTCUT);
    else if (!editKeyDown) shortcutDown.store(false);

    if (g_target.exchange(hwnd) != hwnd)
        hlog("input: the overlay draws into window %p (%ux%u)", (void*)hwnd, width, height);

    if (!at_interact_wanted()) {
        // not asked for: what a previous request left is taken down
        if (g_block.load()) {
            const bool foreground = hwnd && GetAncestor(GetForegroundWindow(), GA_ROOT) == GetAncestor(hwnd, GA_ROOT);
            block(false, foreground);
            mouse_away(io);
            g_wheel.store(0);
        }
        if (hwnd && GetAncestor(GetForegroundWindow(), GA_ROOT) == GetAncestor(hwnd, GA_ROOT) &&
            g_clip_restore_pending.exchange(false, std::memory_order_relaxed) &&
            g_game_clip.right > g_game_clip.left && g_game_clip.bottom > g_game_clip.top)
            real_ClipCursor(&g_game_clip);
        keys_off(io);
        at_interact_report(0, AT_OVERLAY_INTERACT_NONE);
        return;
    }

    if (!hwnd || !IsWindow(hwnd)) {
        at_interact_report(0, AT_OVERLAY_INTERACT_NO_WINDOW);
        return;
    }

    // another window is in front (alt-tab): the mouse is not the game's to give or the overlay's to take
    if (GetAncestor(GetForegroundWindow(), GA_ROOT) != GetAncestor(hwnd, GA_ROOT)) {
        static HWND reported = nullptr;
        if (reported != hwnd) {
            reported = hwnd;
            hlog("input: the game's window %p is not in front, waiting", (void*)hwnd);
        }
        if (g_block.load()) {
            block(false, false);
            mouse_away(io);
        }
        keys_off(io);
        return;
    }

    if (!g_block.load()) {
        g_esc.store(false);
        g_wheel.store(0);
        block(true);
        hlog("input: the overlay has the mouse (window %p, %ux%u)", (void*)hwnd, width, height);
    }

    // Games that poll keys may not deliver WM_KEYDOWN to the message hook
    if (escapePressed && !io.WantTextInput)
        g_esc.store(true, std::memory_order_relaxed);

    if (g_esc.exchange(false)) {
        // Keep the closing key from reaching the game until after it has been released
        g_escape_until.store(GetTickCount64() + 300, std::memory_order_relaxed);
        // while the zones are being chosen, Esc ends that (as it does in the region selector of the
        // app) and the mouse stays the overlay's
        if (!at_zones_cancel()) {
            at_interact_close(AT_OVERLAY_INTERACT_CLOSED);
            block(false);
            mouse_away(io);
            keys_off(io);
            return;
        }
    }
    at_interact_report(1, AT_OVERLAY_INTERACT_NONE);
    feed_keys(io);

    // where the cursor is, inside the window and in the pixels the overlay draws in
    POINT pt = {};
    RECT client = {};
    real_GetCursorPos(&pt);
    ScreenToClient(hwnd, &pt);
    GetClientRect(hwnd, &client);
    const int cw = client.right - client.left, ch = client.bottom - client.top;
    if (cw <= 0 || ch <= 0 || pt.x < 0 || pt.y < 0 || pt.x >= cw || pt.y >= ch) {
        mouse_away(io);
        io.MouseDrawCursor = false;
        return;
    }

    const HCURSOR cursor = imgui_cursor(ImGui::GetMouseCursor());
    g_overlay_cursor.store(cursor, std::memory_order_relaxed);
    CURSORINFO info = {sizeof(info)};
    GetCursorInfo(&info);
    io.MouseDrawCursor = !(info.flags & CURSOR_SHOWING);   // the game hides its cursor: draw one
    if (!io.MouseDrawCursor)
        real_SetCursor(cursor);

    io.AddMousePosEvent((float)pt.x * (float)width / (float)cw, (float)pt.y * (float)height / (float)ch);

    const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;   // the async state is of the physical buttons
    unsigned down = 0;
    if (real_GetAsyncKeyState(swapped ? VK_RBUTTON : VK_LBUTTON) & 0x8000) down |= 1u;
    if (real_GetAsyncKeyState(swapped ? VK_LBUTTON : VK_RBUTTON) & 0x8000) down |= 2u;
    if (real_GetAsyncKeyState(VK_MBUTTON) & 0x8000) down |= 4u;
    if (down != g_buttons.prev)
        hlog("input: buttons 0x%x at %ld,%ld of %dx%d", down, pt.x, pt.y, cw, ch);
    g_buttons.feed(io, down);

    if (const int wheel = g_wheel.exchange(0))
        io.AddMouseWheelEvent(0.0f, (float)wheel / (float)WHEEL_DELTA);
}

} // namespace at
