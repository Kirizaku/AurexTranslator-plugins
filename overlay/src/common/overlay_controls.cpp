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

#include "overlay_controls.h"
#include "overlay_localization.h"
#include "overlay_interact.h"
#include "overlay_text.h"
#include "overlay_zones.h"
#include "overlay_icons.h"

#include <cfloat>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cmath>

#include "imgui.h"
#include "imfilebrowser.h"

#include <mutex>
#include <new>
#include <string>
#include <vector>

#if !defined(_WIN32)
extern "C" {
#include "utils.h"
}
#endif

extern "C" {
#include "host/overlay_protocol.h"
}

#include <atomic>

namespace {


struct UiState {
    std::mutex mtx;
    uint8_t flags = 0;
    uint16_t speed_ms = 0;
    uint8_t show_flags = 0;
    uint16_t font_index = AT_OVERLAY_FONT_NONE;
    uint8_t history_limit = 10;
    uint8_t menu_scale_auto = 1;
    uint8_t menu_scale_percent = 100;

    std::vector<std::string> fonts;

    struct HookBlock {
        std::string label;
        int flags = 0;           // AT_OVERLAY_HOOK_*
        std::string preview;
    };
    struct SavedItem {
        bool group = false;
        std::string label;
        std::string text;
    };
    std::vector<HookBlock> hooks;
    std::vector<SavedItem> saved;
    uint8_t hook_mode = AT_OVERLAY_HOOK_MODE_FOLLOW_LAST;
    uint16_t hook_burst_ms = 0;
    uint32_t hook_version = 0;
    std::vector<std::string> history;
    unsigned history_version = 0;   // changes with the history, so the window can stay at the end
};

UiState& state()
{
#ifdef _WIN32
    static UiState s;
    return s;
#else
    // The host can still call the overlay while its exit handlers are running
    // Keep the state alive until process exit; IPC disconnect clears the session data
    alignas(UiState) static unsigned char storage[sizeof(UiState)];
    static UiState* const s = new (storage) UiState;
    return *s;
#endif
}

bool command(int cmd, float a0 = 0.0f, float a1 = 0.0f, float a2 = 0.0f, float a3 = 0.0f, uint32_t request_id = 0, bool persist = false)
{
    capture_event_data ev{};
    ev.type = CAPTURE_EVENT_DATA_TYPE;
    ev.kind = AT_OVERLAY_EVENT_COMMAND;
    ev.reason = (uint8_t)cmd;
    ev.request_id = request_id;
    ev.persist_settings = persist;
    ev.zone_x = a0; ev.zone_y = a1; ev.zone_w = a2; ev.zone_h = a3;
    return capture_send_event(&ev);
}

// ===============================================================
// Control styling
// ===============================================================

struct ControlsStyle {
    int colors = 0;
    int vars = 0;

    void color(ImGuiCol idx, float r, float g, float b, float a = 1.0f)
    {
        ImGui::PushStyleColor(idx, ImVec4(r, g, b, a));
        ++colors;
    }
    void var(ImGuiStyleVar idx, float v) { ImGui::PushStyleVar(idx, v); ++vars; }
    void var(ImGuiStyleVar idx, ImVec2 v) { ImGui::PushStyleVar(idx, v); ++vars; }

    ControlsStyle()
    {
        color(ImGuiCol_WindowBg, 0.09f, 0.09f, 0.10f, 1.00f);
        color(ImGuiCol_ChildBg, 0.11f, 0.11f, 0.11f, 1.00f);
        color(ImGuiCol_PopupBg, 0.07f, 0.07f, 0.08f, 0.95f);
        color(ImGuiCol_Border, 0.27f, 0.27f, 0.29f, 0.40f);
        color(ImGuiCol_Text, 0.90f, 0.93f, 0.95f, 1.00f);
        color(ImGuiCol_TextDisabled, 0.60f, 0.65f, 0.70f, 1.00f);
        color(ImGuiCol_Header, 0.33f, 0.34f, 0.37f, 0.60f);
        color(ImGuiCol_HeaderHovered, 0.40f, 0.41f, 0.44f, 0.80f);
        color(ImGuiCol_HeaderActive, 0.43f, 0.45f, 0.49f, 1.00f);
        color(ImGuiCol_Button, 0.27f, 0.28f, 0.30f, 0.70f);
        color(ImGuiCol_ButtonHovered, 0.35f, 0.37f, 0.40f, 0.85f);
        color(ImGuiCol_ButtonActive, 0.39f, 0.41f, 0.44f, 1.00f);
        color(ImGuiCol_FrameBg, 0.18f, 0.18f, 0.19f, 1.00f);
        color(ImGuiCol_FrameBgHovered, 0.25f, 0.26f, 0.28f, 1.00f);
        color(ImGuiCol_FrameBgActive, 0.30f, 0.31f, 0.33f, 1.00f);
        color(ImGuiCol_Tab, 0.24f, 0.25f, 0.27f, 0.80f);
        color(ImGuiCol_TabHovered, 0.33f, 0.34f, 0.37f, 1.00f);
        color(ImGuiCol_TabSelected, 0.39f, 0.41f, 0.44f, 1.00f);
        color(ImGuiCol_TabDimmed, 0.19f, 0.20f, 0.21f, 0.80f);
        color(ImGuiCol_TabDimmedSelected, 0.28f, 0.29f, 0.32f, 1.00f);
        color(ImGuiCol_TitleBg, 0.19f, 0.20f, 0.21f, 1.00f);
        color(ImGuiCol_TitleBgActive, 0.23f, 0.24f, 0.26f, 1.00f);
        color(ImGuiCol_TitleBgCollapsed, 0.09f, 0.10f, 0.10f, 0.75f);
        color(ImGuiCol_ScrollbarBg, 0.10f, 0.10f, 0.11f, 1.00f);
        color(ImGuiCol_ScrollbarGrab, 0.23f, 0.24f, 0.26f, 0.60f);
        color(ImGuiCol_ScrollbarGrabHovered, 0.32f, 0.33f, 0.34f, 0.80f);
        color(ImGuiCol_ScrollbarGrabActive, 0.40f, 0.41f, 0.44f, 1.00f);
        color(ImGuiCol_CheckMark, 0.69f, 0.70f, 0.73f, 1.00f);
        color(ImGuiCol_SliderGrab, 0.50f, 0.52f, 0.57f, 1.00f);
        color(ImGuiCol_SliderGrabActive, 0.58f, 0.61f, 0.65f, 1.00f);
        color(ImGuiCol_ResizeGrip, 0.30f, 0.32f, 0.34f, 0.60f);
        color(ImGuiCol_ResizeGripHovered, 0.38f, 0.40f, 0.42f, 0.80f);
        color(ImGuiCol_ResizeGripActive, 0.47f, 0.49f, 0.53f, 1.00f);
        color(ImGuiCol_Separator, 0.32f, 0.32f, 0.34f, 0.70f);
        color(ImGuiCol_SeparatorHovered, 0.47f, 0.48f, 0.51f, 0.90f);
        color(ImGuiCol_SeparatorActive, 0.56f, 0.57f, 0.60f, 1.00f);
        color(ImGuiCol_MenuBarBg, 0.11f, 0.11f, 0.11f, 1.00f);
        color(ImGuiCol_DragDropTarget, 0.59f, 0.66f, 0.69f, 0.90f);
        color(ImGuiCol_TableHeaderBg, 0.19f, 0.20f, 0.21f, 1.00f);
        color(ImGuiCol_TableBorderStrong, 0.27f, 0.27f, 0.29f, 0.75f);
        color(ImGuiCol_TableBorderLight, 0.27f, 0.27f, 0.29f, 0.40f);
        color(ImGuiCol_TextSelectedBg, 0.35f, 0.37f, 0.40f, 0.55f);

        var(ImGuiStyleVar_WindowRounding, 8.0f);
        var(ImGuiStyleVar_ChildRounding, 6.0f);
        var(ImGuiStyleVar_FrameRounding, 5.0f);
        var(ImGuiStyleVar_PopupRounding, 6.0f);
        var(ImGuiStyleVar_ScrollbarRounding, 5.0f);
        var(ImGuiStyleVar_GrabRounding, 4.0f);
        var(ImGuiStyleVar_TabRounding, 5.0f);
        var(ImGuiStyleVar_WindowBorderSize, 0.0f);
        var(ImGuiStyleVar_FrameBorderSize, 0.0f);
        var(ImGuiStyleVar_PopupBorderSize, 1.0f);
        var(ImGuiStyleVar_IndentSpacing, 20.0f);
        var(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 16.0f));
        var(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
        var(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 10.0f));
        var(ImGuiStyleVar_ItemInnerSpacing, ImVec2(6.0f, 4.0f));
    }

    ~ControlsStyle()
    {
        ImGui::PopStyleVar(vars);
        ImGui::PopStyleColor(colors);
    }

    ControlsStyle(const ControlsStyle&) = delete;
    ControlsStyle& operator=(const ControlsStyle&) = delete;
};

float g_toolbar_available_width = FLT_MAX;
float g_toolbar_row_start_x = 0.0f;

/* Wrap actions only when the panel cannot fit them. Keep the exit group reserved on the right */
void toolbar_next(bool& first, bool icons_available, const char* fallback_label, float gap = -1.0f)
{
    if (first) {
        first = false;
        g_toolbar_row_start_x = ImGui::GetCursorScreenPos().x;
        return;
    }

    const ImGuiStyle& style = ImGui::GetStyle();
    const float spacing = gap >= 0.0f ? gap : style.ItemSpacing.x;
    const float button_width = icons_available
        ? std::max(10.0f, std::round(ImGui::GetFontSize() * 1.3f)) + style.FramePadding.x * 2.0f
        : ImGui::CalcTextSize(fallback_label).x + style.FramePadding.x * 2.0f;
    if (ImGui::GetItemRectMax().x + spacing + button_width > g_toolbar_row_start_x + g_toolbar_available_width) {
        ImGui::NewLine();
        g_toolbar_row_start_x = ImGui::GetCursorScreenPos().x;
    } else {
        ImGui::SameLine(0.0f, spacing);
    }
}

// Lower case for searching, for what the names and texts here are in: ASCII and Cyrillic
std::string fold(const std::string& text)
{
    std::string out = text;
    for (size_t i = 0; i < out.size(); ++i) {
        unsigned char c = (unsigned char)out[i];
        if (c >= 'A' && c <= 'Z') {
            out[i] = (char)(c + 32);
        } else if (c == 0xD0 && i + 1 < out.size()) {
            unsigned char d = (unsigned char)out[i + 1];
            if (d >= 0x90 && d <= 0x9F) { out[i + 1] = (char)(d + 0x20); }
            else if (d >= 0xA0 && d <= 0xAF) { out[i] = (char)0xD1; out[i + 1] = (char)(d - 0x20); }
            else if (d == 0x81) { out[i] = (char)0xD1; out[i + 1] = (char)0x91; }
            ++i;
        } else if (c >= 0xC0) {
            ++i;
        }
    }
    return out;
}

bool contains_fold(const std::string& hay, const std::string& folded_needle)
{
    return folded_needle.empty() || fold(hay).find(folded_needle) != std::string::npos;
}

// ===============================================================
// Translation history
// ===============================================================

bool g_history_open = false;

void draw_history(unsigned version, const std::vector<std::string>& entries, uint8_t history_limit)
{
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(display.x * 0.4f, display.y * 0.5f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.05f, display.y * 0.15f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(1.0f);
    const ImVec4 transparent(0, 0, 0, 0);
    ImGui::PushStyleColor(ImGuiCol_ResizeGrip, transparent);
    ImGui::PushStyleColor(ImGuiCol_ResizeGripHovered, transparent);
    ImGui::PushStyleColor(ImGuiCol_ResizeGripActive, transparent);
    const bool visible = ImGui::Begin(at_overlay_translate("overlay.translation_history_at_history"),
                                      &g_history_open, ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor(3);
    if (!visible) {
        ImGui::End();
        return;
    }

    static int limit = 10;
    static double limit_touched = -10.0;
    static bool limit_active = false;
    const double now = ImGui::GetTime();
    if (!limit_active && now - limit_touched > 0.4)
        limit = history_limit;

    ImGui::TextUnformatted(at_overlay_translate("overlay.history_limit"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.0f);
    const bool changed = ImGui::InputInt("##history-limit", &limit, 1, 10);
    limit_active = ImGui::IsItemActive();
    if (changed || limit_active) limit_touched = now;
    if (changed) {
        limit = std::max(1, std::min(limit, 100));
        command(AT_OVERLAY_CMD_SET_HISTORY_LIMIT, (float)limit);
    }

    const ImVec2 window_pos = ImGui::GetWindowPos();
    const ImVec2 window_size = ImGui::GetWindowSize();
    const ImVec2 corner(window_pos.x + window_size.x, window_pos.y + window_size.y);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float rounding = style.WindowRounding;
    const float grip_size = std::floor(std::max(ImGui::GetFontSize() * 1.1f,
                                                rounding + 1.0f + ImGui::GetFontSize() * 0.2f));

    ImGui::BeginChild("##history-entries", ImVec2(0, 0), ImGuiChildFlags_Borders);
    static unsigned shown_version = ~0u;
    const bool follow = shown_version != version;
    shown_version = version;
    if (entries.empty()) {
        ImGui::TextDisabled("%s", at_overlay_translate("overlay.nothing_translated_yet"));
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        ImGui::PushID((int)i);
        ImGui::TextWrapped("%s", entries[i].c_str());
        ImGui::Separator();
        ImGui::PopID();
    }
    if (follow)
        ImGui::SetScrollHereY(1.0f);

    // Draw the grip after the list so its frame cannot cover the corner
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const bool resizing = ImGui::GetMouseCursor() == ImGuiMouseCursor_ResizeNWSE;
    const ImGuiCol grip_color = resizing
        ? (ImGui::IsMouseDown(ImGuiMouseButton_Left) ? ImGuiCol_ResizeGripActive : ImGuiCol_ResizeGripHovered)
        : ImGuiCol_ResizeGrip;
    draw_list->PushClipRect(window_pos, corner);
    draw_list->PathLineTo(ImVec2(corner.x - grip_size, corner.y));
    draw_list->PathLineTo(ImVec2(corner.x, corner.y - grip_size));
    draw_list->PathArcToFast(ImVec2(corner.x - rounding, corner.y - rounding), rounding, 0, 3);
    draw_list->PathFillConvex(ImGui::GetColorU32(grip_color));
    draw_list->PopClipRect();

    ImGui::EndChild();
    ImGui::End();
}

// ===============================================================
// Appearance settings
// ===============================================================

bool g_settings_open = false;
std::atomic<unsigned> g_settings_generation{0};
std::atomic<uint32_t> g_settings_ack{0};
struct SettingsPreview {
    uint32_t request;
    float values[4];
};
std::mutex g_preview_mutex;
SettingsPreview g_preview[AT_OVERLAY_CMD_SET_TRANSLATION_HIDDEN + 1]{};

bool settings_acknowledged(uint32_t request, uint32_t acknowledged)
{
    return acknowledged && uint32_t(acknowledged - request) < 0x80000000u;
}

ImVec4 color_of(uint32_t c) // 0xRRGGBBAA
{
    return ImVec4(((c >> 24) & 0xFF) / 255.0f, ((c >> 16) & 0xFF) / 255.0f,
                  ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f);
}

constexpr int menu_scale_min = 60;
constexpr int menu_scale_max = 150;

struct MenuScale {
    bool automatic = true;
    int percent = 100;
};

MenuScale menu_scale()
{
    UiState& s = state();
    std::lock_guard<std::mutex> lock(s.mtx);
    return {s.menu_scale_auto != 0,
            std::clamp<int>(s.menu_scale_percent, menu_scale_min, menu_scale_max)};
}

void set_menu_scale(const MenuScale& settings, bool persist)
{
    {
        UiState& s = state();
        std::lock_guard<std::mutex> lock(s.mtx);
        s.menu_scale_auto = settings.automatic ? 1 : 0;
        s.menu_scale_percent = static_cast<uint8_t>(settings.percent);
    }

    if (persist)
        command(AT_OVERLAY_CMD_SET_MENU_SCALE, settings.automatic ? 1.0f : 0.0f,
                static_cast<float>(settings.percent), 0.0f, 0.0f, 0, true);
}

void draw_menu_scale()
{
    MenuScale settings = menu_scale();
    int mode = settings.automatic ? 0 : 1;
    const char* modes[] = {
        at_overlay_translate("overlay.menu_scale_auto"),
        at_overlay_translate("overlay.menu_scale_manual"),
    };
    const bool mode_changed = ImGui::Combo(at_overlay_translate("overlay.menu_scale"), &mode, modes, 2);
    if (mode_changed)
        settings.automatic = mode == 0;

    if (!settings.automatic) {
        const bool changed = ImGui::SliderInt(at_overlay_translate("overlay.menu_scale_percent"), &settings.percent,
                                              menu_scale_min, menu_scale_max, "%d%%");
        const bool finished = ImGui::IsItemDeactivatedAfterEdit();
        if (changed)
            set_menu_scale(settings, false);
        if (mode_changed || finished)
            set_menu_scale(settings, true);
        return;
    }
    if (mode_changed)
        set_menu_scale(settings, true);
}

class ControlsStyleScale {
public:
    explicit ControlsStyleScale(float scale)
        : m_style(ImGui::GetStyle()), m_original(m_style)
    {
        m_style.ScaleAllSizes(scale);
        // ImGui truncates the scale when drawing one-pixel strokes
        m_style._MainScale = std::max(1.0f, m_style._MainScale);
        m_style.WindowPadding = ImVec2(m_original.WindowPadding.x * scale,
                                       m_original.WindowPadding.y * scale);
        m_style.FramePadding = ImVec2(m_original.FramePadding.x * scale,
                                      m_original.FramePadding.y * scale);
        m_style.ItemSpacing = ImVec2(m_original.ItemSpacing.x * scale,
                                     m_original.ItemSpacing.y * scale);
        m_style.FontScaleMain = m_original.FontScaleMain * scale;

        m_style.WindowBorderSize = m_original.WindowBorderSize;
        m_style.ChildBorderSize = m_original.ChildBorderSize;
        m_style.PopupBorderSize = m_original.PopupBorderSize;
        m_style.FrameBorderSize = m_original.FrameBorderSize;
        m_style.ImageBorderSize = m_original.ImageBorderSize;
        m_style.TabBorderSize = m_original.TabBorderSize;
        m_style.TabBarBorderSize = m_original.TabBarBorderSize;
        m_style.DragDropTargetBorderSize = m_original.DragDropTargetBorderSize;
        m_style.SeparatorTextBorderSize = m_original.SeparatorTextBorderSize;

        m_style.WindowRounding = m_original.WindowRounding;
        m_style.ChildRounding = m_original.ChildRounding;
        m_style.PopupRounding = m_original.PopupRounding;
        m_style.FrameRounding = m_original.FrameRounding;
        m_style.ScrollbarRounding = m_original.ScrollbarRounding;
        m_style.GrabRounding = m_original.GrabRounding;
        m_style.ImageRounding = m_original.ImageRounding;
        m_style.TabRounding = m_original.TabRounding;
        m_style.TreeLinesRounding = m_original.TreeLinesRounding;
        m_style.MenuItemRounding = m_original.MenuItemRounding;
        m_style.SelectableRounding = m_original.SelectableRounding;
        m_style.DragDropTargetRounding = m_original.DragDropTargetRounding;
        // Refresh the cached font size before measuring the toolbar outside Begin()
        ImGui::PushFont(nullptr, 0.0f);
    }

    ~ControlsStyleScale()
    {
        m_style = m_original;
        ImGui::PopFont();
    }

private:
    ImGuiStyle& m_style;
    ImGuiStyle m_original;
};

// Keep local edits until AT acknowledges the request and sends the resulting settings
void draw_settings(uint8_t show_flags, uint16_t font_index)
{
    struct Edit {
        int transparency = 100;
        bool font_auto = false;
        int font_size = 22;
        float text_color[4] = {1, 1, 1, 1};
        float bg_color[3] = {0, 0, 0};
        int corner_radius = 8;
        int align = 1;
        int margin[4] = {9, 9, 9, 9}; // top, bottom, left, right
        int show = 0;
        int font = -1; // the index in the list of fonts, -1: a font that is not in it
    };

    static Edit e;
    static uint32_t next_request = 0;
    static uint32_t pending[AT_OVERLAY_CMD_SET_TRANSLATION_HIDDEN + 1]{};
    static bool color_edited[2]{};
    static unsigned generation = 0;
    const unsigned current_generation = g_settings_generation.load();

    if (generation != current_generation) {
        generation = current_generation;
        for (auto &request : pending) {
            request = 0;
        }
        color_edited[0] = color_edited[1] = false;
    }

    const uint32_t acknowledged = g_settings_ack.load();
    auto ready = [&](int setting) {
        auto &request = pending[setting];
        if (request && settings_acknowledged(request, acknowledged))
            request = 0;
        return request == 0;
    };
    auto submit = [&](int setting, bool persist, float a0, float a1 = 0, float a2 = 0, float a3 = 0) {
        if (++next_request == 0)
            ++next_request;

        if (!command(setting, a0, a1, a2, a3, next_request, persist))
            return uint32_t{0};

        pending[setting] = next_request;
        std::lock_guard<std::mutex> lock(g_preview_mutex);
        g_preview[setting] = {next_request, {a0, a1, a2, a3}};
        return next_request;
    };

    at_style_view style{};
    at_text_get_style(&style);
    if (ready(AT_OVERLAY_CMD_SET_TRANSPARENCY))
        e.transparency = (int)std::lround((style.bg_color & 0xFF) * 100.0 / 255.0);

    if (ready(AT_OVERLAY_CMD_SET_FONT_SIZE)) {
        e.font_auto = style.font_size_auto;
        e.font_size = (int)std::lround(style.font_size);
    }

    if (ready(AT_OVERLAY_CMD_SET_TEXT_COLOR)) {
        const ImVec4 color = color_of(style.text_color);
        e.text_color[0] = color.x; e.text_color[1] = color.y;
        e.text_color[2] = color.z; e.text_color[3] = color.w;
    }

    if (ready(AT_OVERLAY_CMD_SET_BG_COLOR)) {
        const ImVec4 color = color_of(style.bg_color);
        e.bg_color[0] = color.x; e.bg_color[1] = color.y; e.bg_color[2] = color.z;
    }

    if (ready(AT_OVERLAY_CMD_SET_CORNER_RADIUS))
        e.corner_radius = (int)std::lround(style.corner_radius);

    if (ready(AT_OVERLAY_CMD_SET_ALIGN))
        e.align = style.align;

    if (ready(AT_OVERLAY_CMD_SET_MARGINS)) {
        e.margin[0] = (int)std::lround(style.margin_top);
        e.margin[1] = (int)std::lround(style.margin_bottom);
        e.margin[2] = (int)std::lround(style.margin_left);
        e.margin[3] = (int)std::lround(style.margin_right);
    }

    if (ready(AT_OVERLAY_CMD_SET_SHOW))
        e.show = show_flags;

    if (ready(AT_OVERLAY_CMD_SET_FONT))
        e.font = font_index == AT_OVERLAY_FONT_NONE ? -1 : (int)font_index;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(display.x * 0.28f, display.y * 0.8f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.70f, display.y * 0.12f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(1.0f);
    if (!ImGui::Begin(at_overlay_translate("overlay.settings_at_settings"), &g_settings_open, ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::End();
        return;
    }

    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);

    draw_menu_scale();
    ImGui::Spacing();

    const bool transparency_changed = ImGui::SliderInt(at_overlay_translate("overlay.transparency"), &e.transparency, 0, 100, "%d%%");
    const bool transparency_finished = ImGui::IsItemDeactivatedAfterEdit();
    if (transparency_changed || transparency_finished)
        submit(AT_OVERLAY_CMD_SET_TRANSPARENCY, transparency_finished, (float)e.transparency);

    ImGui::SeparatorText(at_overlay_translate("overlay.text"));
    bool font_mode_changed = false;
    if (ImGui::RadioButton(at_overlay_translate("overlay.auto_size"), e.font_auto)) { e.font_auto = true; font_mode_changed = true; }
    ImGui::SameLine();
    if (ImGui::RadioButton(at_overlay_translate("overlay.manual_size"), !e.font_auto)) { e.font_auto = false; font_mode_changed = true; }
    ImGui::BeginDisabled(e.font_auto);
    const bool font_size_changed = ImGui::SliderInt(at_overlay_translate("overlay.font_size"), &e.font_size, 8, 96);
    const bool font_size_finished = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::EndDisabled();
    if (font_mode_changed || font_size_changed || font_size_finished)
        submit(AT_OVERLAY_CMD_SET_FONT_SIZE, font_mode_changed || font_size_finished, (float)e.font_size, e.font_auto ? 1.0f : 0.0f);

    auto edit_color = [&](const char *label, float *color, int setting, bool alpha) {
        bool &changed_in_edit = color_edited[alpha ? 0 : 1];
        const bool changed = alpha ? ImGui::ColorEdit4(label, color) : ImGui::ColorEdit3(label, color);
        const bool active = ImGui::IsItemActive();
        ImGui::PushID(label);
        const bool picker_open = ImGui::IsPopupOpen("picker");
        ImGui::PopID();
        changed_in_edit |= changed;
        const bool finished = changed_in_edit && !active && !picker_open;
        if (changed || finished)
            submit(setting, finished, color[0] * 255.0f, color[1] * 255.0f, color[2] * 255.0f, alpha ? color[3] * 255.0f : 0.0f);

        if (finished)
            changed_in_edit = false;
    };

    edit_color(at_overlay_translate("overlay.text_color"), e.text_color, AT_OVERLAY_CMD_SET_TEXT_COLOR, true);
    // Font picker row: font list combo with the "Browse..." button at its right end (like in AT)
    {
        static ImGui::FileBrowser font_file_dialog(ImGuiFileBrowserFlags_CloseOnEsc | ImGuiFileBrowserFlags_ConfirmOnEnter);
        static bool font_file_dialog_ready = false;
        if (!font_file_dialog_ready) {
            font_file_dialog_ready = true;
            font_file_dialog.SetTypeFilters({".ttf", ".otf", ".ttc"});
#ifdef _WIN32
            font_file_dialog.SetPwd("C:/Windows/Fonts");
#else
            font_file_dialog.SetPwd("/usr/share/fonts");
#endif
        }
        font_file_dialog.SetTitle(at_overlay_translate("overlay.select_a_font_file"));
        font_file_dialog.SetOkLabel(at_overlay_translate("overlay.ok"));
        font_file_dialog.SetCancelLabel(at_overlay_translate("overlay.cancel"));
        font_file_dialog.SetNewDirOkLabel(at_overlay_translate("overlay.ok"));

        const char* browse_label = at_overlay_translate("overlay.browse_font_file");
        const float browse_width = ImGui::CalcTextSize(browse_label).x + ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetStyle().ItemInnerSpacing.x;
        {
            UiState& s = state();
            std::lock_guard<std::mutex> lk(s.mtx);
            if (!s.fonts.empty()) {
                const char* preview = (e.font >= 0 && e.font < (int)s.fonts.size()) ? s.fonts[(size_t)e.font].c_str() : at_overlay_translate("overlay.a_file_of_your_own");
                bool picked = false;
                ImGui::PushItemWidth(std::max(40.0f, ImGui::GetContentRegionAvail().x * 0.55f - browse_width));
                if (ImGui::BeginCombo(at_overlay_translate("overlay.font"), preview)) {
                    static char font_search[96] = "";
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    ImGui::InputTextWithHint("##font-search", at_overlay_translate("overlay.search_fonts"), font_search, sizeof(font_search));
                    const std::string needle = fold(font_search);
                    std::vector<int> shown;
                    for (int i = 0; i < (int)s.fonts.size(); ++i) {
                        if (contains_fold(s.fonts[(size_t)i], needle))
                            shown.push_back(i);
                    }

                    ImGuiListClipper clipper;
                    clipper.Begin((int)shown.size());
                    while (clipper.Step()) {
                        for (int n = clipper.DisplayStart; n < clipper.DisplayEnd; ++n) {
                            const int i = shown[(size_t)n];
                            ImGui::PushID(i);
                            const bool selected = (i == e.font);
                            if (ImGui::Selectable(s.fonts[(size_t)i].c_str(), selected)) {
                                e.font = i;
                                picked = true;
                            }
                            if (selected)
                                ImGui::SetItemDefaultFocus();

                            ImGui::PopID();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::PopItemWidth();
                ImGui::SameLine();
                if (ImGui::Button(browse_label))
                    font_file_dialog.Open();
                if (picked)
                    submit(AT_OVERLAY_CMD_SET_FONT, true, (float)e.font);
            } else if (ImGui::Button(browse_label)) {
                font_file_dialog.Open();
            }
        }
        font_file_dialog.Display();
        if (font_file_dialog.HasSelected()) {
            const std::string path = font_file_dialog.GetSelected().string();
            at_text_set_font_path(path.data(), static_cast<uint32_t>(path.size()));
            // Tell AT about the pick, the way the combobox tells it via AT_OVERLAY_CMD_SET_FONT, so
            // that the settings of the app and of the overlay stay in sync; AT sends the resulting
            // font_index back, which is what the combobox above shows
            capture_send_text(AT_OVERLAY_TEXT_FONT_PATH, path.data(), static_cast<uint32_t>(path.size()));
            font_file_dialog.ClearSelected();
        }
    }

    const char* aligns[] = {at_overlay_translate("overlay.left"), at_overlay_translate("overlay.center"), at_overlay_translate("overlay.right")};
    if (ImGui::Combo(at_overlay_translate("overlay.alignment"), &e.align, aligns, 3))
        submit(AT_OVERLAY_CMD_SET_ALIGN, true, (float)e.align);

    ImGui::SeparatorText(at_overlay_translate("overlay.panel"));
    edit_color(at_overlay_translate("overlay.background"), e.bg_color, AT_OVERLAY_CMD_SET_BG_COLOR, false);

    const bool radius_changed = ImGui::SliderInt(at_overlay_translate("overlay.corner_radius"), &e.corner_radius, 0, 64);
    const bool radius_finished = ImGui::IsItemDeactivatedAfterEdit();
    if (radius_changed || radius_finished)
        submit(AT_OVERLAY_CMD_SET_CORNER_RADIUS, radius_finished, (float)e.corner_radius);

    const char* margin_names[] = {at_overlay_translate("overlay.margin_top"), at_overlay_translate("overlay.margin_bottom"),
                                  at_overlay_translate("overlay.margin_left"), at_overlay_translate("overlay.margin_right")};
    bool margins_changed = false;
    bool margins_finished = false;
    for (int i = 0; i < 4; ++i) {
        margins_changed |= ImGui::SliderInt(margin_names[i], &e.margin[i], 0, 64);
        margins_finished |= ImGui::IsItemDeactivatedAfterEdit();
    }
    if (margins_changed || margins_finished)
        submit(AT_OVERLAY_CMD_SET_MARGINS, margins_finished, (float)e.margin[0], (float)e.margin[1], (float)e.margin[2], (float)e.margin[3]);

    ImGui::SeparatorText(at_overlay_translate("overlay.show"));
    bool translation_hidden = at_ui_translation_hidden();
    if (ImGui::Checkbox(at_overlay_translate("overlay.hide_translation_window"), &translation_hidden))
        submit(AT_OVERLAY_CMD_SET_TRANSLATION_HIDDEN, false, translation_hidden ? 1.0f : 0.0f);

    bool show_changed = false;
    bool v;
    v = (e.show & AT_OVERLAY_SHOW_ORIGINAL) != 0;
    if (ImGui::Checkbox(at_overlay_translate("overlay.original_text"), &v)) { e.show = v ? (e.show | AT_OVERLAY_SHOW_ORIGINAL) : (e.show & ~AT_OVERLAY_SHOW_ORIGINAL); show_changed = true; }
    v = (e.show & AT_OVERLAY_SHOW_SOURCE) != 0;
    if (ImGui::Checkbox(at_overlay_translate("overlay.source"), &v)) { e.show = v ? (e.show | AT_OVERLAY_SHOW_SOURCE) : (e.show & ~AT_OVERLAY_SHOW_SOURCE); show_changed = true; }
    v = (e.show & AT_OVERLAY_SHOW_TRANSLATOR_NAME) != 0;
    if (ImGui::Checkbox(at_overlay_translate("overlay.translator_name"), &v)) { e.show = v ? (e.show | AT_OVERLAY_SHOW_TRANSLATOR_NAME) : (e.show & ~AT_OVERLAY_SHOW_TRANSLATOR_NAME); show_changed = true; }
    if (show_changed)
        submit(AT_OVERLAY_CMD_SET_SHOW, true, (float)e.show);

    ImGui::PopItemWidth();
    ImGui::End();
}

bool g_hooks_open = false;
bool g_speed_open = false;

// How long the text is collected for before it is shown (a text hook that sends it by the letter)
void draw_speed(uint16_t speed_ms)
{
    static int shown = 350;
    static double touched = -10.0;
    const double now = ImGui::GetTime();
    if (now - touched > 0.4 && speed_ms > 0)
        shown = speed_ms;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(display.x * 0.3f, 0.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.62f, display.y * 0.15f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(1.0f);
    if (!ImGui::Begin(at_overlay_translate("overlay.text_output_speed_at_speed"), &g_speed_open,
                      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    ImGui::TextUnformatted(at_overlay_translate("overlay.wait_time_before_showing_accumulated_text"));
    ImGui::SetNextItemWidth(display.x * 0.28f);

    if (ImGui::SliderInt("##speed", &shown, 50, 2000, "%d ms"))
        touched = now;

    if (ImGui::IsItemActive())
        touched = now;

    if (ImGui::IsItemDeactivatedAfterEdit())
        command(AT_OVERLAY_CMD_SET_SPEED, (float)shown);

    ImGui::End();
}

// ===============================================================
// Hook selection
// ===============================================================

void draw_hooks()
{
    static bool only_selected = false;
    static double touched_wait = -10.0;
    static int wait_shown = 0;

    UiState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);

    const double now = ImGui::GetTime();
    if (now - touched_wait > 0.4)
        wait_shown = s.hook_burst_ms;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(display.x * 0.5f, display.y * 0.7f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.05f, display.y * 0.12f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(1.0f);
    if (!ImGui::Begin(at_overlay_translate("overlay.hook_text_selection"), &g_hooks_open, ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::End();
        return;
    }

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", at_overlay_translate("overlay.hook_selection_hint"));
    ImGui::PopStyleColor();

    static char search[128] = "";
    const bool plugin_settings = (s.flags & AT_OVERLAY_UI_PLUGIN_SETTINGS) != 0;
    const bool plugin_hooks = (s.flags & AT_OVERLAY_UI_PLUGIN_HOOKS) != 0;
    const ImGuiStyle& row_style = ImGui::GetStyle();
    const char* selected_label = at_overlay_translate("overlay.selected_only");
    const char* plugin_label = at_overlay_translate("overlay.plugin_settings");
    const float selected_width = ImGui::GetFrameHeight() + row_style.ItemInnerSpacing.x
        + ImGui::CalcTextSize(selected_label).x + row_style.ItemSpacing.x;
    const float plugin_width = plugin_settings
        ? ImGui::CalcTextSize(plugin_label).x + row_style.FramePadding.x * 2.0f + row_style.ItemSpacing.x
        : 0.0f;
    const float search_width = ImGui::GetContentRegionAvail().x - selected_width - plugin_width;
    const bool single_row = search_width >= ImGui::GetFontSize() * 8.0f;
    ImGui::SetNextItemWidth(single_row ? search_width : -FLT_MIN);
    ImGui::InputTextWithHint("##search", at_overlay_translate("overlay.search_blocks_by_address_or_text"), search, sizeof(search));
    const std::string needle = fold(search);
    if (single_row)
        ImGui::SameLine();
    ImGui::Checkbox(selected_label, &only_selected);
    ImGui::SetItemTooltip("%s", at_overlay_translate("overlay.hook_selected_only_hint"));

    if (plugin_settings) {
        ImGui::SameLine();
        if (ImGui::Button(plugin_label))
            command(AT_OVERLAY_CMD_PLUGIN_OPEN);
        ImGui::SetItemTooltip("%s", at_overlay_translate("overlay.choose_which_hooks_the_plugin_installs_for_this_game_applying_the_choice_injects_the_plugin_again"));
    }

    int mode = s.hook_mode;
    const char* modes[] = {at_overlay_translate("overlay.show_only_the_block_that_changed_last"), at_overlay_translate("overlay.show_all_ticked_blocks_together")};
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##mode", &mode, modes, 2)) {
        s.hook_mode = (uint8_t)mode;
        command(AT_OVERLAY_CMD_HOOK_SET_MODE, (float)mode);
    }

    if (s.hook_mode == AT_OVERLAY_HOOK_MODE_FOLLOW_LAST) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(at_overlay_translate("overlay.wait_for_other_blocks"));
        ImGui::SetItemTooltip("%s", at_overlay_translate("overlay.hook_wait_hint"));
        const float input_width = ImGui::GetFontSize() * 8.0f;
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                            std::max(0.0f, ImGui::GetContentRegionAvail().x - input_width));
        ImGui::SetNextItemWidth(input_width);
        const int step = 50;
        const bool changed = ImGui::InputScalar("##hook-wait", ImGuiDataType_S32, &wait_shown,
                                                &step, &step, at_overlay_translate("overlay.milliseconds_format"));
        if (changed || ImGui::IsItemActive())
            touched_wait = now;
        ImGui::SetItemTooltip("%s", at_overlay_translate("overlay.hook_wait_hint"));
        if (changed) {
            wait_shown = std::clamp(wait_shown, 0, 2000);
            command(AT_OVERLAY_CMD_HOOK_SET_WAIT, (float)wait_shown);
        }
    }

    const float line = ImGui::GetFrameHeightWithSpacing();
    const float footer = line + ImGui::GetStyle().ItemSpacing.y;
    const float saved_room = std::max(line * 3.0f, ImGui::GetContentRegionAvail().y * 0.25f);

    int picked_count = 0;
    for (const UiState::HookBlock& b : s.hooks) {
        if (b.flags & AT_OVERLAY_HOOK_PICKED)
            ++picked_count;
    }

    if (ImGui::BeginTable("##blocks", 6,
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                          ImGuiTableFlags_BordersOuter | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Resizable,
                          ImVec2(0.0f, -(footer + saved_room + line)))) {
        ImGui::TableSetupColumn("##on", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize);
        ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, display.x * 0.19f);
        ImGui::TableSetupColumn("##text", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoResize);
        ImGui::TableSetupColumn("##ungroup", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize);
        ImGui::TableSetupColumn("##up", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize);
        ImGui::TableSetupColumn("##down", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize);

        // the blocks as they are listed now (the ticked ones only, when asked; those that match what
        // is searched), by their place in the whole list: that is what the app knows them by
        std::vector<int> shown;
        for (int i = 0; i < (int)s.hooks.size(); ++i) {
            const UiState::HookBlock& b = s.hooks[(size_t)i];
            if ((!only_selected || (b.flags & AT_OVERLAY_HOOK_SELECTED)) &&
                (contains_fold(b.label, needle) || contains_fold(b.preview, needle)))
                shown.push_back(i);
        }
        if (shown.empty()) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(2);
            ImGui::TextDisabled("%s", only_selected ? at_overlay_translate("overlay.nothing_ticked_yet") : at_overlay_translate("overlay.no_hook_text_yet"));
        }

        for (size_t row = 0; row < shown.size(); ++row) {
            const int i = shown[row];
            UiState::HookBlock& block = s.hooks[(size_t)i];
            const bool is_group = (block.flags & AT_OVERLAY_HOOK_GROUP) != 0;
            const bool picked = (block.flags & AT_OVERLAY_HOOK_PICKED) != 0;
            ImGui::PushID(i);
            ImGui::TableNextRow();
            if (picked)
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImVec4(0.30f, 0.38f, 0.55f, 0.55f)));

            ImGui::TableSetColumnIndex(0);
            bool on = (block.flags & AT_OVERLAY_HOOK_SELECTED) != 0;
            if (ImGui::Checkbox("##on", &on)) {
                block.flags = on ? (block.flags | AT_OVERLAY_HOOK_SELECTED) : (block.flags & ~AT_OVERLAY_HOOK_SELECTED);
                command(AT_OVERLAY_CMD_HOOK_TOGGLE, (float)i, (float)s.hook_version, on ? 1.0f : 0.0f);
            }

            // clicking the name or the text picks the block for a group
            bool pick_click = false;
            ImGui::TableSetColumnIndex(1);
            if (is_group) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.80f, 0.35f, 1.0f));
            }
            const float name_width = ImGui::GetContentRegionAvail().x;
            pick_click |= ImGui::Selectable(block.label.c_str(), picked, 0, ImVec2(name_width, 0));
            const bool show_full_name = ImGui::IsItemHovered() &&
                ImGui::CalcTextSize(block.label.c_str(), nullptr, true).x > name_width;
            if (is_group)
                ImGui::PopStyleColor();

            // the menu of a block (right click on its name or its text), as the card's in the app
            bool menu = ImGui::BeginPopupContextItem("##block-menu");
            if (menu) {
                if (plugin_hooks && ImGui::MenuItem(at_overlay_translate("overlay.add_to_plugin_hooks")))
                    command(AT_OVERLAY_CMD_HOOK_ADD_PLUGIN, (float)i, (float)s.hook_version);
                if (ImGui::MenuItem(at_overlay_translate("overlay.save_this_address")))
                    command(AT_OVERLAY_CMD_HOOK_SAVE_ONE, (float)i, (float)s.hook_version);
                ImGui::EndPopup();
            }

            if (show_full_name && !menu && ImGui::BeginTooltip()) {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40.0f);
                ImGui::TextUnformatted(block.label.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }

            ImGui::TableSetColumnIndex(2);
            pick_click |= ImGui::Selectable(block.preview.empty() ? " " : block.preview.c_str(), picked);
            if (ImGui::BeginPopupContextItem("##block-menu2")) {
                if (plugin_hooks && ImGui::MenuItem(at_overlay_translate("overlay.add_to_plugin_hooks")))
                    command(AT_OVERLAY_CMD_HOOK_ADD_PLUGIN, (float)i, (float)s.hook_version);
                if (ImGui::MenuItem(at_overlay_translate("overlay.save_this_address")))
                    command(AT_OVERLAY_CMD_HOOK_SAVE_ONE, (float)i, (float)s.hook_version);
                ImGui::EndPopup();
            }
            if (!block.preview.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", block.preview.c_str());
            if (pick_click) {
                block.flags = picked ? (block.flags & ~AT_OVERLAY_HOOK_PICKED) : (block.flags | AT_OVERLAY_HOOK_PICKED);
                command(AT_OVERLAY_CMD_HOOK_PICK, (float)i, (float)s.hook_version, picked ? 0.0f : 1.0f);
            }

            ImGui::TableSetColumnIndex(3);
            if (is_group) {
                if (ImGui::SmallButton("X"))
                    command(AT_OVERLAY_CMD_HOOK_UNGROUP, (float)i, (float)s.hook_version);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", at_overlay_translate("overlay.ungroup_split_this_group_back_into_separate_blocks"));
            }

            ImGui::TableSetColumnIndex(4);
            ImGui::BeginDisabled(row == 0);
            if (ImGui::ArrowButton("##up", ImGuiDir_Up))
                command(AT_OVERLAY_CMD_HOOK_MOVE, (float)i, (float)s.hook_version, (float)shown[row - 1]);

            ImGui::EndDisabled();

            ImGui::TableSetColumnIndex(5);
            ImGui::BeginDisabled(row + 1 >= shown.size());
            if (ImGui::ArrowButton("##down", ImGuiDir_Down))
                command(AT_OVERLAY_CMD_HOOK_MOVE, (float)i, (float)s.hook_version, (float)shown[row + 1]);

            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    // the saved ones: kept for the next launch, applied when they show up again
    ImGui::TextDisabled("%s", at_overlay_translate("overlay.saved_addresses_auto_applied_when_they_reappear"));
    if (ImGui::BeginChild("##saved", ImVec2(0.0f, -footer), ImGuiChildFlags_Borders)) {
        if (s.saved.empty())
            ImGui::TextDisabled("%s", at_overlay_translate("overlay.nothing_saved"));
        for (int i = 0; i < (int)s.saved.size(); ++i) {
            const UiState::SavedItem& item = s.saved[(size_t)i];
            ImGui::PushID(1000000 + i);
            if (ImGui::SmallButton(at_overlay_translate("overlay.delete")))
                command(AT_OVERLAY_CMD_HOOK_DELETE_SAVED, (float)i, (float)s.hook_version);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", item.group ? at_overlay_translate("overlay.forget_this_saved_group") : at_overlay_translate("overlay.forget_this_saved_address"));
            ImGui::SameLine();
            if (item.group)
                ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.35f, 1.0f), "%s", item.label.c_str());
            else
                ImGui::TextUnformatted(item.label.c_str());
            if (!item.text.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", item.text.c_str());
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    const float footer_offset = std::max(0.0f, (ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeight()) * 0.5f);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + footer_offset);

    char group_label[32];
    snprintf(group_label, sizeof(group_label), picked_count > 0 ? at_overlay_translate("overlay.group_d") : at_overlay_translate("overlay.group"), picked_count);
    ImGui::BeginDisabled(picked_count < 2);
    if (ImGui::Button(group_label))
        command(AT_OVERLAY_CMD_HOOK_GROUP);

    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", at_overlay_translate("overlay.combine_the_picked_blocks_into_one_their_texts_are_joined_and_translated_together_pick_at_least_two_first"));

    const char* apply_label = at_overlay_translate("overlay.apply");
    const char* save_label = at_overlay_translate("overlay.save");
    const char* clear_label = at_overlay_translate("overlay.clear");
    const ImGuiStyle& style = ImGui::GetStyle();
    const float actions_width = ImGui::CalcTextSize(apply_label).x + ImGui::CalcTextSize(save_label).x
        + ImGui::CalcTextSize(clear_label).x + style.FramePadding.x * 6.0f + style.ItemSpacing.x * 2.0f;

    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                        std::max(0.0f, ImGui::GetContentRegionAvail().x - actions_width));
    if (ImGui::Button(apply_label))
        command(AT_OVERLAY_CMD_HOOK_APPLY);
    ImGui::SetItemTooltip("%s", at_overlay_translate("overlay.hook_apply_hint"));

    ImGui::SameLine();
    if (ImGui::Button(save_label))
        command(AT_OVERLAY_CMD_HOOK_SAVE);
    ImGui::SetItemTooltip("%s", at_overlay_translate("overlay.hook_save_hint"));

    ImGui::SameLine();
    if (ImGui::Button(clear_label))
        command(AT_OVERLAY_CMD_HOOK_CLEAR);
    ImGui::SetItemTooltip("%s", at_overlay_translate("overlay.hook_clear_hint"));

    ImGui::End();
}


// The settings of the plugin that reads the game's text (the PluginSettingsDialog of the app): what
// the app sent, edited here, and sent back when applied; the app saves them and injects again
struct PluginItem {
    std::string key, type, label, hint, example, def;
    bool flag = false;
    std::vector<char> text;
};

struct PluginState {
    std::mutex mtx;
    bool open = false;
    std::string title;
    std::vector<PluginItem> items;
};

PluginState& plugin_state()
{
    static PluginState p;
    return p;
}

void set_text(PluginItem& item, const std::string& value)
{
    item.text.assign(std::max<size_t>(16384, value.size() * 2 + 1024), '\0');
    memcpy(item.text.data(), value.data(), value.size());
}

// ===============================================================
// Plugin settings
// ===============================================================

void draw_plugin()
{
    PluginState& p = plugin_state();
    std::lock_guard<std::mutex> lk(p.mtx);
    if (!p.open)
        return;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(display.x * 0.45f, display.y * 0.7f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.2f, display.y * 0.15f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(1.0f);
    const std::string name = p.title + "##at-plugin";
    bool open = true;
    if (!ImGui::Begin(name.c_str(), &open, ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::End();
        if (!open)
            p.open = false;
        return;
    }

    const float line = ImGui::GetFrameHeightWithSpacing();
    if (ImGui::BeginChild("##plugin-items", ImVec2(0.0f, -line - ImGui::GetStyle().ItemSpacing.y))) {
        for (size_t i = 0; i < p.items.size(); ++i) {
            PluginItem& item = p.items[i];
            ImGui::PushID((int)i);
            if (item.type == "bool") {
                ImGui::Checkbox(item.label.c_str(), &item.flag);
                if (!item.hint.empty()) {
                    ImGui::Indent();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                    ImGui::TextWrapped("%s", item.hint.c_str());
                    ImGui::PopStyleColor();
                    ImGui::Unindent();
                }
            } else {
                ImGui::TextUnformatted(item.label.c_str());
                if (!item.hint.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                    ImGui::TextWrapped("%s", item.hint.c_str());
                    ImGui::PopStyleColor();
                }
                ImGui::InputTextMultiline("##list", item.text.data(), item.text.size(),
                                          ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 8.0f));
                if (!item.example.empty())
                    ImGui::TextDisabled(at_overlay_translate("overlay.e_g_s"), item.example.c_str());
            }
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    if (ImGui::Button(at_overlay_translate("overlay.reset_to_default"))) {
        for (PluginItem& item : p.items) {
            if (item.type == "bool")
                item.flag = item.def == "1";
            else
                set_text(item, item.def);
        }
    }

    const char* apply_label = at_overlay_translate("overlay.apply");
    const char* cancel_label = at_overlay_translate("overlay.cancel");
    const ImGuiStyle& style = ImGui::GetStyle();
    const float actions_width = ImGui::CalcTextSize(apply_label).x + ImGui::CalcTextSize(cancel_label).x
        + style.FramePadding.x * 4.0f + style.ItemSpacing.x;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                        std::max(0.0f, ImGui::GetContentRegionAvail().x - actions_width));
    if (ImGui::Button(apply_label)) {
        std::string records;
        for (const PluginItem& item : p.items) {
            if (!records.empty())
                records.push_back(AT_OVERLAY_HISTORY_SEPARATOR);

            records += item.key;
            records.push_back(AT_OVERLAY_HOOK_FIELD_SEPARATOR);
            records += item.type == "bool" ? (item.flag ? "1" : "0") : std::string(item.text.data());
        }
        capture_send_text(AT_OVERLAY_TEXT_PLUGIN_APPLY, records.data(), (uint32_t)records.size());
    }
    ImGui::SameLine();
    if (ImGui::Button(cancel_label))
        open = false;

    ImGui::End();
    if (!open)
        p.open = false;
}

} // namespace

// ===============================================================
// State received from AT
// ===============================================================

bool at_ui_translation_hidden()
{
    {
        std::lock_guard<std::mutex> lock(g_preview_mutex);
        const auto &preview = g_preview[AT_OVERLAY_CMD_SET_TRANSLATION_HIDDEN];
        if (preview.request && !settings_acknowledged(preview.request, g_settings_ack.load()))
            return preview.values[0] != 0.0f;
    }

    UiState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);
    return (s.flags & AT_OVERLAY_UI_TRANSLATION_HIDDEN) != 0;
}

extern "C" void at_ui_set_state(uint8_t flags, uint16_t speed_ms, uint8_t show_flags, uint16_t font_index,
                                 uint8_t history_limit, uint8_t menu_scale_auto,
                                 uint8_t menu_scale_percent, const char *locale)
{
    UiState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.flags = flags;
    at_overlay_set_locale(locale);
    s.speed_ms = speed_ms;
    s.show_flags = show_flags;
    s.font_index = font_index;
    s.history_limit = history_limit;
    if (menu_scale_auto <= 1 && menu_scale_percent >= menu_scale_min && menu_scale_percent <= menu_scale_max) {
        s.menu_scale_auto = menu_scale_auto;
        s.menu_scale_percent = menu_scale_percent;
    }
}

extern "C" void at_ui_set_hooks(uint8_t mode, uint16_t burst_ms, uint32_t order_version, const char *records, uint32_t len)
{
    // the blocks, then (after the mark) the saved ones
    uint32_t split = len;
    for (uint32_t i = 0; i < len; ++i) {
        if (records[i] == AT_OVERLAY_HOOK_SECTION_SEPARATOR) {
            split = i;
            break;
        }
    }

    // calls f(record) for each record of [from, to)
    auto each = [&](uint32_t from, uint32_t to, auto&& f) {
        uint32_t begin = from;
        for (uint32_t i = from; i <= to; ++i) {
            if (i != to && records[i] != AT_OVERLAY_HISTORY_SEPARATOR)
                continue;
            if (i > begin)
                f(std::string(records + begin, i - begin));
            begin = i + 1;
        }
    };

    std::vector<UiState::HookBlock> blocks;
    each(0, split, [&](const std::string& record) {
        // label, flags, text
        const size_t first = record.find(AT_OVERLAY_HOOK_FIELD_SEPARATOR);
        const size_t second = first == std::string::npos ? first : record.find(AT_OVERLAY_HOOK_FIELD_SEPARATOR, first + 1);
        UiState::HookBlock block;
        block.label = record.substr(0, first);
        if (second != std::string::npos) {
            block.flags = record[first + 1] - '0';
            block.preview = record.substr(second + 1);
        }
        blocks.push_back(std::move(block));
    });

    std::vector<UiState::SavedItem> saved;
    if (split < len) {
        each(split + 1, len, [&](const std::string& record) {
            // kind, label, text
            const size_t first = record.find(AT_OVERLAY_HOOK_FIELD_SEPARATOR);
            const size_t second = first == std::string::npos ? first : record.find(AT_OVERLAY_HOOK_FIELD_SEPARATOR, first + 1);
            if (second == std::string::npos)
                return;
            UiState::SavedItem item;
            item.group = record[0] == '1';
            item.label = record.substr(first + 1, second - first - 1);
            item.text = record.substr(second + 1);
            saved.push_back(std::move(item));
        });
    }

    UiState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.hooks = std::move(blocks);
    s.saved = std::move(saved);
    s.hook_mode = mode;
    s.hook_burst_ms = burst_ms;
    s.hook_version = order_version;
}
extern "C" void at_ui_set_fonts(const char *text, uint32_t len)
{
    std::vector<std::string> names;
    std::string current;
    for (uint32_t i = 0; i < len; ++i) {
        if (text[i] == AT_OVERLAY_HISTORY_SEPARATOR) {
            names.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(text[i]);
        }
    }
    if (len > 0)
        names.push_back(std::move(current));

    UiState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.fonts = std::move(names);
}

extern "C" void at_ui_set_history(const char *text, uint32_t len)
{
    std::vector<std::string> entries;
    std::string current;
    for (uint32_t i = 0; i < len; ++i) {
        if (text[i] == AT_OVERLAY_HISTORY_SEPARATOR) {
            entries.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(text[i]);
        }
    }
    if (len > 0)
        entries.push_back(std::move(current));

    UiState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.history = std::move(entries);
    ++s.history_version;
}

extern "C" void at_ui_plugin(uint8_t kind, const char *records, uint32_t len)
{
    PluginState& p = plugin_state();
    std::lock_guard<std::mutex> lk(p.mtx);
    if (kind != AT_OVERLAY_PLUGIN_OPEN) {
        p.open = false;
        return;
    }

    std::vector<std::string> parts(1);
    for (uint32_t i = 0; i < len; ++i) {
        if (records[i] == AT_OVERLAY_HISTORY_SEPARATOR)
            parts.emplace_back();
        else
            parts.back().push_back(records[i]);
    }

    p.title = parts[0].empty() ? "Plugin settings" : parts[0];
    p.items.clear();
    for (size_t r = 1; r < parts.size(); ++r) {
        std::vector<std::string> f(1);
        for (char c : parts[r]) {
            if (c == AT_OVERLAY_HOOK_FIELD_SEPARATOR)
                f.emplace_back();
            else
                f.back().push_back(c);
        }
        if (f.size() < 7)
            continue;

        PluginItem item;
        item.key = f[0]; item.type = f[1]; item.label = f[2]; item.hint = f[3];
        item.example = f[4]; item.def = f[6];
        if (item.type == "bool")
            item.flag = f[5] == "1";
        else
            set_text(item, f[5]);

        p.items.push_back(std::move(item));
    }
    p.open = true;
}

extern "C" void at_ui_acknowledge_settings(uint32_t request_id)
{
    g_settings_ack.store(request_id);
}

extern "C" void at_ui_clear(void)
{
    UiState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.flags = 0;
    at_overlay_set_locale("en_US");
    s.speed_ms = 0;
    s.show_flags = 0;
    s.font_index = AT_OVERLAY_FONT_NONE;
    s.fonts.clear();
    s.hooks.clear();
    s.saved.clear();
    s.history.clear();
    ++s.history_version;
    g_history_open = false;
    {
        std::lock_guard<std::mutex> lock(g_preview_mutex);
        for (auto &preview : g_preview) {
            preview = {};
        }
    }
    g_settings_ack.store(0);
    g_settings_generation.fetch_add(1);
    g_settings_open = false;
    g_hooks_open = false;
    g_speed_open = false;
    { PluginState& p = plugin_state(); std::lock_guard<std::mutex> pl(p.mtx); p.open = false; p.items.clear(); }
    at_zones_clear();
    at_icons_clear();
}

void at_ui_command(int cmd, float a0, float a1, float a2, float a3)
{
    command(cmd, a0, a1, a2, a3);
}

void at_ui_preview_style(at_style_view &style)
{
    const uint32_t acknowledged = g_settings_ack.load();
    std::lock_guard<std::mutex> lock(g_preview_mutex);
    auto pending_values = [acknowledged](int setting) -> const float * {
        const auto &preview = g_preview[setting];
        return preview.request && !settings_acknowledged(preview.request, acknowledged)
            ? preview.values : nullptr;
    };
    auto byte = [](float value) { return uint32_t(std::lround(std::clamp(value, 0.0f, 255.0f))); };
    auto rgb = [&](const float *value) {
        return (byte(value[0]) << 24) | (byte(value[1]) << 16) | (byte(value[2]) << 8);
    };

    if (const auto *value = pending_values(AT_OVERLAY_CMD_SET_TRANSPARENCY))
        style.bg_color = (style.bg_color & 0xFFFFFF00u) | byte(value[0] * 255.0f / 100.0f);

    if (const auto *value = pending_values(AT_OVERLAY_CMD_SET_BG_COLOR))
        style.bg_color = rgb(value) | (style.bg_color & 0xFFu);

    if (const auto *value = pending_values(AT_OVERLAY_CMD_SET_TEXT_COLOR))
        style.text_color = rgb(value) | byte(value[3]);

    if (const auto *value = pending_values(AT_OVERLAY_CMD_SET_FONT_SIZE)) {
        style.font_size = value[0];
        style.font_size_auto = value[1] > 0.5f;
    }
    if (const auto *value = pending_values(AT_OVERLAY_CMD_SET_ALIGN))
        style.align = uint8_t(value[0]);

    if (const auto *value = pending_values(AT_OVERLAY_CMD_SET_CORNER_RADIUS))
        style.corner_radius = value[0];

    if (const auto *value = pending_values(AT_OVERLAY_CMD_SET_MARGINS)) {
        style.margin_top = value[0];
        style.margin_bottom = value[1];
        style.margin_left = value[2];
        style.margin_right = value[3];
    }
}

// ===============================================================
// Toolbar layout
// ===============================================================

void at_controls_draw()
{
    ControlsStyle style;
    uint8_t flags, show_flags;
    uint16_t font_index, speed_ms;
    uint8_t history_limit;
    unsigned version;

    // Copy text only when AT changes it, not on every rendered game frame
    static std::vector<std::string> history;
    static unsigned cached_history_version = ~0u;
    {
        UiState& s = state();
        std::lock_guard<std::mutex> lk(s.mtx);
        flags = s.flags;
        show_flags = s.show_flags;
        font_index = s.font_index;
        history_limit = s.history_limit;
        speed_ms = s.speed_ms;
        version = s.history_version;
        if (g_history_open && cached_history_version != version) {
            history = s.history;
            cached_history_version = version;
        }
    }

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    // Use the current render extent, not a one-time scale. Keep the range broad enough that
    // common 800x600/640x480 mode changes produce a visible size change too
    // Keep toolbar dimensions steady during horizontal window resizes. The height still
    // adapts the controls to the available screen space
    const MenuScale settings = menu_scale();
    const float manual_scale = settings.percent / 100.0f;
    const float scale = settings.automatic
        ? std::clamp(display.y / 1080.0f, 0.60f, 1.35f)
        : manual_scale;
    ControlsStyleScale scale_style(scale);
#if !defined(_WIN32)
    static int last_viewport_w = -1;
    static int last_viewport_h = -1;
    const int viewport_w = (int)display.x;
    const int viewport_h = (int)display.y;
    const bool viewport_changed = viewport_w != last_viewport_w || viewport_h != last_viewport_h;
#endif
    const float edge = 8.0f * scale;
    const float font_size = ImGui::GetFontSize();
    const ImGuiStyle& base_style = ImGui::GetStyle();
    const float base_window_padding_x = base_style.WindowPadding.x;
    const float base_frame_padding_x = base_style.FramePadding.x;
    const float base_item_spacing_x = base_style.ItemSpacing.x;

    const float max_width = std::max(1.0f, display.x - edge * 2.0f);
    const float max_height = std::max(1.0f, display.y - edge * 2.0f);
    const bool icons_available = at_icons_available() != 0;
    const float icon_button_width = std::max(10.0f, std::round(font_size * 1.3f)) +
                                    base_frame_padding_x * 2.0f;
    const char* done_label = at_overlay_translate("overlay.done_esc");
    const char* settings_label = at_overlay_translate("overlay.open_settings");
    const char* speech_label = at_overlay_translate("overlay.turn_speech_on_or_off");
    const bool ocr = (flags & AT_OVERLAY_UI_OCR_AVAILABLE) != 0;
    const bool speech = (flags & AT_OVERLAY_UI_SPEECH_ENABLED) != 0;
    const bool speech_busy = (flags & AT_OVERLAY_UI_SPEECH_BUSY) != 0;
    const char* speak_label = at_overlay_translate(speech_busy
        ? "overlay.stop_speaking" : "overlay.speak_the_last_text");
    const auto button_width = [&](const char* label) {
        return icons_available
            ? icon_button_width
            : ImGui::CalcTextSize(label).x + base_frame_padding_x * 2.0f;
    };
    const float right_group_gap = base_item_spacing_x;
    const float right_group_width = button_width(settings_label) +
        right_group_gap + button_width(done_label);
    float left_group_width = 0.0f;
    int left_button_count = 0;
    auto reserve_left_button = [&](const char* label) {
        if (left_button_count++)
            left_group_width += base_item_spacing_x;
        left_group_width += button_width(label);
    };

    reserve_left_button(ocr
        ? at_overlay_translate("overlay.create_a_selection_region_ocr")
        : at_overlay_translate("overlay.create_a_selection_region_ocr_the_app_has_to_read_the_game_s_own_frames_output_mode_overlay"));
    reserve_left_button(at_overlay_translate("overlay.add_an_ignore_area_inside_the_selection"));
    reserve_left_button(at_overlay_translate("overlay.copy_to_clipboard"));
    reserve_left_button(at_overlay_translate("overlay.show_translation_history"));
    reserve_left_button(at_overlay_translate("overlay.clear_all_translated_texts"));
    reserve_left_button(at_overlay_translate("overlay.retranslate"));
    if (flags & AT_OVERLAY_UI_HOOK_ACTIVE) {
        if (flags & AT_OVERLAY_UI_SPEED_AVAILABLE)
            reserve_left_button(at_overlay_translate("overlay.text_output_speed"));
        reserve_left_button(at_overlay_translate("overlay.select_which_hook_text_to_show"));
    }
    reserve_left_button(speech_label);
    if (speech)
        reserve_left_button(speak_label);

    const float desired_width = std::ceil(base_window_padding_x * 2.0f +
        left_group_width + base_item_spacing_x + right_group_width);
    const bool fits_one_row = desired_width <= max_width;
    const float toolbar_width = std::min(max_width, desired_width);
    g_toolbar_available_width = fits_one_row ? FLT_MAX : std::max(1.0f,
        toolbar_width - base_window_padding_x * 2.0f - right_group_width - base_item_spacing_x);
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, edge), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(1.0f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(toolbar_width, 1.0f),
                                        ImVec2(toolbar_width, max_height));
    ImGui::Begin("##at-controls", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                 ImGuiWindowFlags_NoScrollbar);
    const ImVec2 toolbar_origin = ImGui::GetCursorScreenPos();
#if !defined(_WIN32)
    const ImVec2 controls_size = ImGui::GetWindowSize();
    if (viewport_changed) {
        hlog("controls viewport %dx%d, scale %.2f, window %.0fx%.0f",
             viewport_w, viewport_h, scale, controls_size.x, controls_size.y);
        last_viewport_w = viewport_w;
        last_viewport_h = viewport_h;
    }
#endif

    bool first_button = true;
    auto draw_done = [&]() {
        if (at_icon_button(AT_OVERLAY_ICON_DONE, "##done", done_label)) {
            at_text_edit_finish();
            at_interact_close(AT_OVERLAY_INTERACT_CLOSED);
        }
    };
    auto draw_toolbar_settings = [&]() {
        if (at_icon_button(AT_OVERLAY_ICON_SETTINGS, "##settings", settings_label, g_settings_open))
            g_settings_open = !g_settings_open;
    };

    // the buttons of the translator window, with its pictures, in its order
    ImGui::BeginDisabled(!ocr);
    toolbar_next(first_button, icons_available,
                 ocr ? at_overlay_translate("overlay.create_a_selection_region_ocr")
                     : at_overlay_translate("overlay.create_a_selection_region_ocr_the_app_has_to_read_the_game_s_own_frames_output_mode_overlay"));
    if (at_icon_button(AT_OVERLAY_ICON_OCR_ZONE, "##ocr-zone",
                       ocr ? at_overlay_translate("overlay.create_a_selection_region_ocr")
                           : at_overlay_translate("overlay.create_a_selection_region_ocr_the_app_has_to_read_the_game_s_own_frames_output_mode_overlay")))
        at_zones_begin(false);
    toolbar_next(first_button, icons_available, at_overlay_translate("overlay.add_an_ignore_area_inside_the_selection"));
    ImGui::BeginDisabled(!at_zones_have_zone());   // the area left out is inside a zone
    if (at_icon_button(AT_OVERLAY_ICON_IGNORE_ZONE, "##ignore-zone", at_overlay_translate("overlay.add_an_ignore_area_inside_the_selection")))
        at_zones_begin(true);
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    toolbar_next(first_button, icons_available, at_overlay_translate("overlay.copy_to_clipboard"));
    if (at_icon_button(AT_OVERLAY_ICON_COPY, "##copy", at_overlay_translate("overlay.copy_to_clipboard")))
        command(AT_OVERLAY_CMD_COPY);
    toolbar_next(first_button, icons_available, at_overlay_translate("overlay.show_translation_history"));
    if (at_icon_button(AT_OVERLAY_ICON_HISTORY, "##history", at_overlay_translate("overlay.show_translation_history"), g_history_open))
        g_history_open = !g_history_open;
    toolbar_next(first_button, icons_available, at_overlay_translate("overlay.clear_all_translated_texts"));
    if (at_icon_button(AT_OVERLAY_ICON_CLEAR, "##clear", at_overlay_translate("overlay.clear_all_translated_texts")))
        command(AT_OVERLAY_CMD_CLEAR);
    toolbar_next(first_button, icons_available, at_overlay_translate("overlay.retranslate"));
    if (at_icon_button(AT_OVERLAY_ICON_RETRANSLATE, "##retranslate", at_overlay_translate("overlay.retranslate")))
        command(AT_OVERLAY_CMD_RETRANSLATE);

    // only a text hook has these
    if (flags & AT_OVERLAY_UI_HOOK_ACTIVE) {
        if (flags & AT_OVERLAY_UI_SPEED_AVAILABLE) {
            toolbar_next(first_button, icons_available, at_overlay_translate("overlay.text_output_speed"));
            if (at_icon_button(AT_OVERLAY_ICON_SPEED, "##speed", at_overlay_translate("overlay.text_output_speed"), g_speed_open))
                g_speed_open = !g_speed_open;
        }
        toolbar_next(first_button, icons_available,
                     at_overlay_translate("overlay.select_which_hook_text_to_show"));
        if (at_icon_button(AT_OVERLAY_ICON_HOOK_SELECT, "##hook-select", at_overlay_translate("overlay.select_which_hook_text_to_show"), g_hooks_open)) {
            g_hooks_open = !g_hooks_open;
            if (g_hooks_open)
                command(AT_OVERLAY_CMD_HOOK_OPEN);   // the list starts from what is shown
        }
    }

    toolbar_next(first_button, icons_available, speech_label);
    if (at_icon_button(speech ? AT_OVERLAY_ICON_SPEECH_ON : AT_OVERLAY_ICON_SPEECH_OFF,
                       "##speech", speech_label))
        command(AT_OVERLAY_CMD_SPEECH_TOGGLE);
    if (speech) {
        toolbar_next(first_button, icons_available, speak_label);
        if (speech_busy) {
            if (at_icon_button(AT_OVERLAY_ICON_STOP, "##speak-last", speak_label))
                command(AT_OVERLAY_CMD_SPEECH_STOP);
        } else if (at_icon_button(AT_OVERLAY_ICON_SPEAK, "##speak-last", speak_label)) {
            command(AT_OVERLAY_CMD_SPEAK_LAST);
        }
    }
    const float right_edge = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() -
        base_window_padding_x;
    ImGui::SetCursorScreenPos(ImVec2(right_edge - right_group_width, toolbar_origin.y));
    draw_toolbar_settings();
    ImGui::SameLine(0.0f, right_group_gap);
    draw_done();
    ImGui::End();

    if (g_history_open)
        draw_history(version, history, history_limit);

    if (g_settings_open)
        draw_settings(show_flags, font_index);

    if (g_hooks_open && (flags & AT_OVERLAY_UI_HOOK_ACTIVE))
        draw_hooks();

    if (g_speed_open && (flags & AT_OVERLAY_UI_SPEED_AVAILABLE))
        draw_speed(speed_ms);

    draw_plugin();

}
