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

#include "overlay_text.h"
#include "overlay_icons.h"
#include "overlay_interact.h"
#include "overlay_controls.h"

#include "imgui.h"

#include <cfloat>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#if defined(_WIN32)
#include "win_common.h"
#else
extern "C" {
#include "utils.h"
}
#endif

extern "C" {
#include "host/overlay_protocol.h"
}

namespace {

struct TextState {
    std::mutex  mtx;
    std::string src;
    std::string text;
    bool        visible = false;
};

TextState& state()
{
    static TextState s;
    return s;
}

std::atomic<bool> g_session_active{false};

// ===============================================================
// Style (capture_style_data)
// ===============================================================

struct StyleState {
    std::mutex mtx;
    uint8_t  align      = 0;
    uint32_t text_color = 0xFFFFFFFFu;   /* opaque white, matches the old default */
    uint32_t bg_color   = 0x000000A8u;   /* black @ alpha 168/255 ~= the old 0.65f */
    float    font_size  = 0.0f;          /* 0 = "use the env-var/built-in default" */
    bool     font_size_auto = false;     /* ignore font_size, size to the panel's own box instead */
    float    corner_radius = 8.0f;       /* px; ImGuiStyleVar_WindowRounding */
    float    margin_top = 9.0f, margin_bottom = 9.0f, margin_left = 9.0f, margin_right = 9.0f;
    float    zone_x = 0.5f, zone_y = 0.88f, zone_w = 0.8f, zone_h = 0.5f;

    float loaded_font_size = 0.0f;
    bool  font_dirty       = false;
    std::string font_path;

    uint32_t seen_scripts = 0;
    bool     warned_no_cjk_font = false;
};

StyleState& style_state()
{
    static StyleState s;
    return s;
}

/* 0xRRGGBBAA -> ImGui's ImVec4 (0..1 floats) */
ImVec4 color_from_u32(uint32_t c)
{
    return ImVec4(((c >> 24) & 0xFF) / 255.0f,
                  ((c >> 16) & 0xFF) / 255.0f,
                  ((c >> 8)  & 0xFF) / 255.0f,
                  (c & 0xFF) / 255.0f);
}

// ===============================================================
// Font selection
// ===============================================================

const char* const kFontCandidates[] = {
#if defined(_WIN32)
    "C:\\Windows\\Fonts\\segoeui.ttf",
    "C:\\Windows\\Fonts\\arial.ttf",
    "C:\\Windows\\Fonts\\tahoma.ttf",
#else
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/liberation-fonts/LiberationSans-Regular.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
#endif
    nullptr,
};

const char* const kCjkFontCandidates[] = {
#if defined(_WIN32)
    "C:\\Windows\\Fonts\\msgothic.ttc", /* Japanese, all supported releases */
    "C:\\Windows\\Fonts\\meiryo.ttc",   /* Japanese, Vista+ */
    "C:\\Windows\\Fonts\\malgun.ttf",   /* Korean, Vista+ */
    "C:\\Windows\\Fonts\\simsun.ttc",   /* Simplified Chinese, all supported releases */
#else
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
    "/usr/share/fonts/droid/DroidSansFallbackFull.ttf",
    "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
    "/usr/share/fonts/wqy-zenhei/wqy-zenhei.ttc",
#endif
    nullptr,
};

enum : uint32_t {
    kScriptJapanese = 1u << 0,
    kScriptKorean   = 1u << 1,
    kScriptChinese  = 1u << 2,
};

uint32_t utf8_next(const char** p, const char* end)
{
    const unsigned char* s = (const unsigned char*)*p;
    uint32_t c = *s;
    int extra;
    if      ((c & 0x80) == 0x00) { extra = 0; }
    else if ((c & 0xE0) == 0xC0) { extra = 1; c &= 0x1F; }
    else if ((c & 0xF0) == 0xE0) { extra = 2; c &= 0x0F; }
    else if ((c & 0xF8) == 0xF0) { extra = 3; c &= 0x07; }
    else { *p += 1; return 0xFFFD; }
    if ((const unsigned char*)end - s < 1 + extra) { *p += 1; return 0xFFFD; }
    for (int i = 1; i <= extra; ++i) {
        if ((s[i] & 0xC0) != 0x80) { *p += 1; return 0xFFFD; }
        c = (c << 6) | (s[i] & 0x3F);
    }
    *p += 1 + extra;
    return c;
}

uint32_t scripts_in_utf8(const char* text, uint32_t len)
{
    uint32_t scripts = 0;
    const char* p = text;
    const char* end = text + len;
    while (p < end) {
        uint32_t c = utf8_next(&p, end);
        if ((c >= 0x3040 && c <= 0x30FF) ||         /* Hiragana + Katakana */
            (c >= 0xFF66 && c <= 0xFF9D)) {         /* halfwidth Katakana */
            scripts |= kScriptJapanese;
        } else if (c >= 0xAC00 && c <= 0xD7A3) {    /* Hangul syllables */
            scripts |= kScriptKorean;
        } else if ((c >= 0x4E00 && c <= 0x9FFF) ||  /* CJK Unified Ideographs */
                   (c >= 0x3400 && c <= 0x4DBF)) {  /* CJK Ext-A */
            scripts |= kScriptChinese;
        }
    }
    return scripts;
}

bool file_readable(const char* p)
{
    FILE* f = std::fopen(p, "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

ImFont* add_font_without_fatal_assert(ImFontAtlas* atlas, const char* path, float size, const ImFontConfig* config = nullptr)
{
    // Let ImGui reject unsupported font files without aborting the game (for example only emoji fonts)
    ImGuiIO& io = ImGui::GetIO();
    struct AssertSettingGuard {
        ImGuiIO& io;
        bool previous;
        explicit AssertSettingGuard(ImGuiIO& value) : io(value), previous(value.ConfigErrorRecoveryEnableAssert)
        {
            io.ConfigErrorRecoveryEnableAssert = false;
        }
        ~AssertSettingGuard() { io.ConfigErrorRecoveryEnableAssert = previous; }
    } guard(io);
    return atlas->AddFontFromFileTTF(path, size, config, nullptr);
}

float pick_font_size()
{
    return 22.0f;
}

template <typename OnLine>
void for_each_wrapped_line(ImFont* font, float font_size,
                           const char* text, const char* text_end,
                           float avail_w, OnLine&& on_line)
{
    const char* p = text;
    while (p < text_end) {
        const char* para_end = p;
        while (para_end < text_end && *para_end != '\n') ++para_end;

        if (p == para_end) {
            on_line(static_cast<const char*>(nullptr), static_cast<const char*>(nullptr));
        } else {
            const char* line = p;
            while (line < para_end) {
                const char* wrap_end = font->CalcWordWrapPosition(font_size, line, para_end, avail_w);
                if (wrap_end == line) wrap_end = para_end;
                on_line(line, wrap_end);
                line = wrap_end;
                while (line < para_end && *line == ' ') ++line;
            }
        }

        p = (para_end < text_end) ? para_end + 1 : para_end;
    }
}

float measure_paragraph_height(ImFont* font, float font_size,
                               const char* text, const char* text_end,
                               float avail_w)
{
    const float item_spacing_y = ImGui::GetStyle().ItemSpacing.y;
    float total_h = 0.0f;
    for_each_wrapped_line(font, font_size, text, text_end, avail_w,
        [&](const char* line, const char* line_end) {
            const float h = line ? font->CalcTextSizeA(font_size, FLT_MAX, -1.0f, line, line_end).y
                                  : font_size;
            total_h += h + item_spacing_y;
        });
    return total_h;
}

float fit_font_size(ImFont* font, const std::string& src, const std::string& text, float wrap_w, float avail_h)
{
    if (!font || wrap_w <= 0.0f || avail_h <= 0.0f) return 8.0f;

    auto fits = [&](float size) {
        float total_h = 0.0f;
        if (!src.empty())
            total_h += measure_paragraph_height(font, size, src.c_str(), src.c_str() + src.size(), wrap_w)
                     + ImGui::GetStyle().ItemSpacing.y;
        total_h += measure_paragraph_height(font, size, text.c_str(), text.c_str() + text.size(), wrap_w);
        return total_h <= avail_h;
    };

    const float kMin = 8.0f, kMax = 96.0f;
    if (fits(kMax)) return kMax;
    if (!fits(kMin)) return kMin;

    float lo = kMin, hi = kMax;
    for (int i = 0; i < 12; ++i) {
        const float mid = 0.5f * (lo + hi);
        if (fits(mid)) lo = mid; else hi = mid;
    }
    return lo;
}

void draw_aligned_paragraph(ImFont* font, float font_size, const char* text, const char* text_end,
                            float left_x, float avail_w, uint8_t align)
{
    for_each_wrapped_line(font, font_size, text, text_end, avail_w,
        [&](const char* line, const char* line_end) {
            if (!line) {
                ImGui::NewLine();
                return;
            }

            const ImVec2 line_size = font->CalcTextSizeA(font_size, FLT_MAX, -1.0f, line, line_end);
            float x = left_x;
            if (align == 1) x += (avail_w - line_size.x) * 0.5f;      /* center */
            else if (align == 2) x += (avail_w - line_size.x);        /* right */
            if (x < left_x) x = left_x;

            ImGui::SetCursorPosX(x);
            ImGui::TextUnformatted(line, line_end);
        });
}

} // namespace

// ===============================================================
// C API — called from at_capture_bridge.c / win_capture.cpp
// ===============================================================

extern "C" void at_text_set(int visible, const char* src,  uint32_t src_len, const char* text, uint32_t text_len)
{
    if (src_len  > CAPTURE_TEXT_SRC_MAX)  src_len  = CAPTURE_TEXT_SRC_MAX;
    if (text_len > CAPTURE_TEXT_TEXT_MAX) text_len = CAPTURE_TEXT_TEXT_MAX;

    {
        TextState& s = state();
        std::lock_guard<std::mutex> lk(s.mtx);
        s.src.assign(src  ? src  : "", src  ? src_len  : 0);
        s.text.assign(text ? text : "", text ? text_len : 0);
        s.visible = (visible != 0);
    }

    const uint32_t scripts = (src  ? scripts_in_utf8(src,  src_len)  : 0) | (text ? scripts_in_utf8(text, text_len) : 0);
    if (scripts) {
        StyleState& st = style_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        if ((scripts & ~st.seen_scripts) != 0) {
            st.seen_scripts |= scripts;
            st.font_dirty = true;
        }
    }
}

extern "C" void at_text_clear(void)
{
    TextState& s = state();
    std::lock_guard<std::mutex> lk(s.mtx);
    s.src.clear();
    s.text.clear();
    s.visible = false;
}

extern "C" void at_session_set_active(int active)
{
    g_session_active.store(active != 0, std::memory_order_relaxed);
}

bool at_session_is_active()
{
    return g_session_active.load(std::memory_order_relaxed);
}

extern "C" void at_text_set_style(uint8_t align,
                                  uint32_t text_color, uint32_t bg_color, float font_size,
                                  float zone_x, float zone_y, float zone_w, float zone_h,
                                  uint8_t font_size_auto, uint8_t corner_radius,
                                  uint8_t margin_top, uint8_t margin_bottom,
                                  uint8_t margin_left, uint8_t margin_right)
{
    StyleState& st = style_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    st.align      = align;
    st.text_color = text_color;
    st.bg_color   = bg_color;
    st.font_size  = (font_size >= 8.0f && font_size <= 96.0f) ? font_size : 0.0f;
    st.font_size_auto = (font_size_auto != 0);
    st.corner_radius = (float)(corner_radius > 64 ? 64 : corner_radius);
    st.margin_top    = (float)(margin_top    > 64 ? 64 : margin_top);
    st.margin_bottom = (float)(margin_bottom > 64 ? 64 : margin_bottom);
    st.margin_left   = (float)(margin_left   > 64 ? 64 : margin_left);
    st.margin_right  = (float)(margin_right  > 64 ? 64 : margin_right);
    st.zone_x = zone_x; st.zone_y = zone_y; st.zone_w = zone_w; st.zone_h = zone_h;

    if (!st.font_size_auto) {
        const float effective = st.font_size > 0.0f ? st.font_size : pick_font_size();
        if (st.loaded_font_size > 0.0f && std::fabs(effective - st.loaded_font_size) > 0.01f)
            st.font_dirty = true;
    }
}

void at_text_get_style(at_style_view *out)
{
    StyleState& st = style_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    out->align = st.align;
    out->text_color = st.text_color;
    out->bg_color = st.bg_color;
    out->font_size = st.font_size > 0.0f ? st.font_size : pick_font_size();
    out->font_size_auto = st.font_size_auto;
    out->corner_radius = st.corner_radius;
    out->margin_top = st.margin_top;
    out->margin_bottom = st.margin_bottom;
    out->margin_left = st.margin_left;
    out->margin_right = st.margin_right;
}

extern "C" void at_text_set_font_path(const char* path, uint32_t path_len)
{
    StyleState& st = style_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    std::string new_path(path ? path : "", path ? path_len : 0);
    if (new_path != st.font_path) {
#ifndef _WIN32
        hlog("font: selected path '%s' (%zu bytes)", new_path.c_str(), new_path.size());
#endif
        st.font_path = new_path;
        st.font_dirty = true;
    }
}

// ===============================================================
// ImGui side
// ===============================================================

void at_text_setup_font()
{
    ImGuiIO& io = ImGui::GetIO();

    StyleState& st = style_state();
    float size;
    std::string user_path;
    uint32_t seen_scripts;
    bool warned_no_cjk_font;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        size = st.font_size > 0.0f ? st.font_size : pick_font_size();
        st.loaded_font_size = size;
        st.font_dirty = false;
        user_path = st.font_path;
        seen_scripts = st.seen_scripts;
        warned_no_cjk_font = st.warned_no_cjk_font;
    }

    const char* path = nullptr;
    if (!user_path.empty() && file_readable(user_path.c_str())) {
        path = user_path.c_str();
    } else if (!user_path.empty()) {
#ifndef _WIN32
        hlog("font: selected file is not readable: '%s'; trying system fallback", user_path.c_str());
#endif
    }
    if (!path) {
        for (const char* const* c = kFontCandidates; *c; ++c) {
            if (file_readable(*c)) { path = *c; break; }
        }
    }
    if (!path) {
#ifndef _WIN32
        hlog("font: no usable system TTF found; using ImGui built-in font");
#endif
        std::fprintf(stderr, "[at-overlay] no usable TTF found — falling back to the built-in "
                             "ASCII-only font. Non-Latin text will not render. "
                             "Set a font file in the overlay style settings.\n");
        io.Fonts->AddFontDefault();
        return;
    }
    ImFont* loaded_font = nullptr;
    const char* loaded_path = nullptr;
    if (path) {
        loaded_font = add_font_without_fatal_assert(io.Fonts, path, size);
        if (loaded_font)
            loaded_path = path;
        else
            std::fprintf(stderr, "[at-overlay] font '%s' is unsupported by the built-in font loader; trying a fallback\n", path);
    }
    if (!loaded_font) {
        for (const char* const* c = kFontCandidates; *c; ++c) {
            if (!file_readable(*c) || (path && std::strcmp(path, *c) == 0)) {
                continue;
            }
            loaded_font = add_font_without_fatal_assert(io.Fonts, *c, size);
            if (loaded_font) {
                loaded_path = *c;
                break;
            }
        }
    }
    if (!loaded_font) {
        std::fprintf(stderr, "[at-overlay] no usable TTF found; using the built-in ASCII font\n");
        io.Fonts->AddFontDefault();
    } else {
        std::fprintf(stderr, "[at-overlay] loaded font '%s' with dynamic glyphs\n", loaded_path);
    }

    if (seen_scripts) {
        const char* cjk_path = nullptr;
        for (const char* const* c = kCjkFontCandidates; *c; ++c) {
            if (file_readable(*c)) { cjk_path = *c; break; }
        }
        if (cjk_path) {
            ImFontConfig cfg;
            cfg.MergeMode  = true;
            cfg.PixelSnapH = true;
            if (!add_font_without_fatal_assert(io.Fonts, cjk_path, size, &cfg))
                std::fprintf(stderr, "[at-overlay] failed to load CJK font %s\n", cjk_path);
        } else if (!warned_no_cjk_font) {
            std::lock_guard<std::mutex> lk(st.mtx);
            st.warned_no_cjk_font = true;
            std::fprintf(stderr, "[at-overlay] Japanese/Chinese/Korean text detected but no CJK-capable "
                                 "font was found on this system - it will show as boxes. Install one "
                                 "(e.g. `fonts-noto-cjk` on Debian/Ubuntu) or set one in the overlay "
                                 "style settings.\n");
        }
    }
}

bool at_text_font_dirty()
{
    StyleState& st = style_state();
    std::lock_guard<std::mutex> lk(st.mtx);
    return st.font_dirty;
}

void at_text_font_rebuilt()
{
#ifndef _WIN32
    hlog("font: rebuilding ImGui font atlas");
#endif
    ImGui::GetIO().Fonts->Clear();
    at_icons_invalidate();   // the pictures of the buttons were in the atlas that was cleared
    at_text_setup_font();
}

namespace {

/* While the user edits the panel in the game (the mouse is the overlay's): where the window was
 * put by the zone last time, and whether it is being moved or resized right now */
struct EditState {
    bool   placed = false;               // the window has been placed from the zone at least once
    float  zone[4] = {0, 0, 0, 0};       // the zone it was placed from
    float  display[2] = {0, 0};          // and the display size then
    ImVec2 last_pos{0, 0}, last_size{0, 0};
    bool   changing = false;             // pos / size changed while the mouse button was down
};

EditState& edit_state()
{
    static EditState e;
    return e;
}

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* The window's pos and size back to the zone the style is in terms of: x and y of the bottom
 * centre, width and height, all as fractions of the display */
void zone_from_window(const ImVec2& pos, const ImVec2& size, const ImVec2& display, float out[4])
{
    out[0] = clampf((pos.x + size.x * 0.5f) / display.x, 0.0f, 1.0f);
    out[1] = clampf((pos.y + size.y) / display.y, 0.0f, 1.0f);
    out[2] = clampf(size.x / display.x, 0.05f, 1.0f);
    out[3] = clampf(size.y / display.y, 0.03f, 1.0f);
}

void commit_user_zone(const float z[4])
{
    {
        StyleState& st = style_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        st.zone_x = z[0]; st.zone_y = z[1]; st.zone_w = z[2]; st.zone_h = z[3];
    }
    EditState& e = edit_state();
    for (int i = 0; i < 4; ++i) {
        e.zone[i] = z[i];   // the window already is there
    }
    at_interact_zone_edited(z[0], z[1], z[2], z[3]);
}

// Resize targets stay inside the visible part of the panel, even near the screen edge
void draw_resize_handles(const ImVec2& display)
{
    const ImVec2 pos = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    const float radius = 10.0f;
    if (size.x < radius * 2 || size.y < radius * 2 || display.x < radius * 2 || display.y < radius * 2)
        return;

    const float left = clampf(pos.x + radius, radius, display.x - radius);
    const float right = clampf(pos.x + size.x - radius, radius, display.x - radius);
    const float top = clampf(pos.y + radius, radius, display.y - radius);
    const float bottom = clampf(pos.y + size.y - radius, radius, display.y - radius);
    struct Handle { int x, y; };
    static const Handle handles[] = {{-1,-1}, {0,-1}, {1,-1}, {-1,0}, {1,0}, {-1,1}, {0,1}, {1,1}};
    for (int i = 0; i < 8; ++i) {
        const Handle h = handles[i];
        const ImVec2 center(h.x < 0 ? left : h.x > 0 ? right : (left + right) * 0.5f,
                            h.y < 0 ? top : h.y > 0 ? bottom : (top + bottom) * 0.5f);
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(ImVec2(center.x - radius, center.y - radius));
        ImGui::InvisibleButton("##resize-handle", ImVec2(radius * 2, radius * 2));
        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();
        if (hovered || active)
            ImGui::SetMouseCursor(h.x == 0 ? ImGuiMouseCursor_ResizeNS : h.y == 0 ? ImGuiMouseCursor_ResizeEW :
                                  h.x == h.y ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeNESW);

        if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
            const ImVec2 delta = ImGui::GetIO().MouseDelta;
            float l = pos.x, r = pos.x + size.x, t = pos.y, b = pos.y + size.y;
            if (h.x < 0) l = clampf(l + delta.x, r - display.x, r - display.x * 0.05f);
            if (h.x > 0) r = clampf(r + delta.x, l + display.x * 0.05f, l + display.x);
            if (h.y < 0) t = clampf(t + delta.y, b - display.y, b - display.y * 0.03f);
            if (h.y > 0) b = clampf(b + delta.y, t + display.y * 0.03f, t + display.y);
            ImGui::SetWindowPos(ImVec2(l, t));
            ImGui::SetWindowSize(ImVec2(r - l, b - t));
        }
        ImGui::PopID();
    }
}

} // namespace

void at_text_draw()
{
    if (at_ui_translation_hidden())
        return;

    const bool editing = at_interact_panel_visible() != 0;
    const bool has_input = at_interact_is_active() != 0;
    EditState& edit = edit_state();
    if (!editing)
        edit.placed = false;

    std::string src, text;
    {
        TextState& s = state();
        std::lock_guard<std::mutex> lk(s.mtx);
        if (!editing && (!s.visible || s.text.empty())) return;
        src  = s.src;
        text = s.text;
    }

    if (editing && text.empty()) {
        src.clear();
        text = "Translated text will appear here";
    }

    uint32_t text_color, bg_color;
    float zone_x, zone_y, zone_w, zone_h, font_size, corner_radius;
    float margin_top, margin_bottom, margin_left, margin_right;
    uint8_t align;

    bool font_size_auto;
    {
        StyleState& st = style_state();
        std::lock_guard<std::mutex> lk(st.mtx);
        text_color = st.text_color;
        bg_color   = st.bg_color;
        zone_x = st.zone_x; zone_y = st.zone_y; zone_w = st.zone_w; zone_h = st.zone_h;
        font_size_auto = st.font_size_auto;
        font_size = st.font_size > 0.0f ? st.font_size : pick_font_size();
        corner_radius = st.corner_radius;
        margin_top = st.margin_top; margin_bottom = st.margin_bottom;
        margin_left = st.margin_left; margin_right = st.margin_right;
        align = st.align;
    }

    at_style_view preview{align, text_color, bg_color, font_size, font_size_auto, corner_radius, margin_top, margin_bottom, margin_left, margin_right};
    at_ui_preview_style(preview);
    align = preview.align;
    text_color = preview.text_color;
    bg_color = preview.bg_color;
    font_size = preview.font_size;
    font_size_auto = preview.font_size_auto;
    corner_radius = preview.corner_radius;
    margin_top = preview.margin_top;
    margin_bottom = preview.margin_bottom;
    margin_left = preview.margin_left;
    margin_right = preview.margin_right;

    ImGuiIO& io = ImGui::GetIO();
    const float sw = io.DisplaySize.x;
    const float sh = io.DisplaySize.y;
    if (sw <= 0.0f || sh <= 0.0f) return;

    const float win_w = sw * zone_w;
    const float win_h = sh * zone_h;
    const float avail_w = win_w - margin_left - margin_right;
    const float avail_h = win_h - margin_top - margin_bottom;

    ImFont* font = io.Fonts->Fonts.empty() ? nullptr : io.Fonts->Fonts[0];
    if (font_size_auto) {
        font_size = fit_font_size(font, src, text, avail_w, avail_h);
    }

    // Outside the editing the panel is where the zone says, every frame. While editing it is
    // placed from the zone when the zone (or the display) changes, and otherwise left to the
    // user: ImGui moves and resizes the window by itself
    bool place = true;
    if (editing) {
        auto nearly_equal = [](float a, float b) { return std::fabs(a - b) < 0.002f; };
        const bool same = edit.placed && edit.display[0] == sw && edit.display[1] == sh &&
                          nearly_equal(edit.zone[0], zone_x) && nearly_equal(edit.zone[1], zone_y) &&
                          nearly_equal(edit.zone[2], zone_w) && nearly_equal(edit.zone[3], zone_h);
        place = !same;
    }
    if (place) {
        ImGui::SetNextWindowPos(ImVec2(sw * zone_x, sh * zone_y),
                                ImGuiCond_Always, ImVec2(0.5f, 1.0f));
        ImGui::SetNextWindowSize(ImVec2(win_w, win_h), ImGuiCond_Always);
        if (editing) {
            edit.placed = true;
            edit.display[0] = sw; edit.display[1] = sh;
            edit.zone[0] = zone_x; edit.zone[1] = zone_y; edit.zone[2] = zone_w; edit.zone[3] = zone_h;
            edit.last_pos = ImVec2(sw * zone_x - win_w * 0.5f, sh * zone_y - win_h);
            edit.last_size = ImVec2(win_w, win_h);
        }
    }
    if (editing)
        ImGui::SetNextWindowSizeConstraints(ImVec2(sw * 0.05f, sh * 0.03f), ImVec2(sw, sh));

    ImGui::PushFont(font, font_size);
    ImFont* activeFont = ImGui::GetFont();

    ImGui::PushStyleColor(ImGuiCol_WindowBg, color_from_u32(bg_color));
    ImGui::PushStyleColor(ImGuiCol_Text, color_from_u32(text_color));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, editing ? 2.0f : 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, corner_radius);
    if (editing) {
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.30f, 0.65f, 1.0f, 1.0f));
        const ImVec4 transparent(0, 0, 0, 0);
        ImGui::PushStyleColor(ImGuiCol_ResizeGrip, transparent);
        ImGui::PushStyleColor(ImGuiCol_ResizeGripHovered, transparent);
        ImGui::PushStyleColor(ImGuiCol_ResizeGripActive, transparent);
    }
    ImGui::Begin("##at-text", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                 ImGuiWindowFlags_NoScrollbar |
                 (editing ? (has_input ? 0 : ImGuiWindowFlags_NoInputs) : (ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs)));

    ImGui::SetCursorPos(ImVec2(margin_left, margin_top));
    if (!src.empty()) {
        draw_aligned_paragraph(activeFont, font_size, src.c_str(), src.c_str() + src.size(), margin_left, avail_w, align);
        ImGui::Spacing();
    }

    draw_aligned_paragraph(activeFont, font_size, text.c_str(), text.c_str() + text.size(), margin_left, avail_w, align);

    if (editing && has_input)
        draw_resize_handles(ImVec2(sw, sh));

    const ImVec2 win_pos = ImGui::GetWindowPos();
    const ImVec2 win_size = ImGui::GetWindowSize();

    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(editing ? 6 : 2);
    ImGui::PopFont();

    if (!editing)
        return;

    // Moving and resizing: the user is at it while the button is down, and what it ended in is
    // taken when the button goes up (the app is told once, not on every pixel)
    if (win_pos.x != edit.last_pos.x || win_pos.y != edit.last_pos.y ||
        win_size.x != edit.last_size.x || win_size.y != edit.last_size.y) {
        if (ImGui::IsMouseDown(0))
            edit.changing = true;

        edit.last_pos = win_pos;
        edit.last_size = win_size;
    }
    if (edit.changing && !ImGui::IsMouseDown(0)) {
        edit.changing = false;
        float z[4];
        zone_from_window(win_pos, win_size, ImVec2(sw, sh), z);
        commit_user_zone(z);
    }
}

void at_text_edit_finish()
{
    EditState& edit = edit_state();
    if (!edit.changing)
        return;

    float z[4];
    zone_from_window(edit.last_pos, edit.last_size, ImGui::GetIO().DisplaySize, z);
    commit_user_zone(z);
    edit.changing = false;
}
