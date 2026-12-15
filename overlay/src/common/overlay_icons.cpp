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

#include "overlay_icons.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

extern "C" {
#include "host/overlay_protocol.h"
}

namespace {

struct Icons {
    std::mutex mtx;
    int size = 0;                     // the side of the masks the app sent
    std::vector<uint8_t> masks;       // AT_OVERLAY_ICON_COUNT of size x size
    unsigned version = 0;             // changes when the pictures do

    // where they are in the atlas that is current, and how big they were made for it
    ImFontAtlas* atlas = nullptr;
    unsigned placed_version = 0;
    int placed_side = 0;
    ImFontAtlasRectId ids[AT_OVERLAY_ICON_COUNT];
    bool placed = false;
};

Icons& icons()
{
    static Icons i;
    return i;
}

int icon_count(const Icons& i)
{
    return i.size > 0 ? (int)(i.masks.size() / ((size_t)i.size * i.size)) : 0;
}

// The picture at a side of its own: every pixel is the mean of what it covers of the large one
// (a mask of 64 pixels shown at 31 would, taken by nearest or by two neighbours, lose lines and
// make the strokes uneven)
void shrink(const uint8_t* src, int from, int to, uint8_t* dst)
{
    const double scale = (double)from / to;
    for (int y = 0; y < to; ++y) {
        const double y0 = y * scale, y1 = (y + 1) * scale;
        for (int x = 0; x < to; ++x) {
            const double x0 = x * scale, x1 = (x + 1) * scale;
            double sum = 0.0, area = 0.0;
            for (int sy = (int)y0; sy < (int)std::ceil(y1) && sy < from; ++sy) {
                const double wy = std::min<double>(sy + 1, y1) - std::max<double>(sy, y0);
                for (int sx = (int)x0; sx < (int)std::ceil(x1) && sx < from; ++sx) {
                    const double wx = std::min<double>(sx + 1, x1) - std::max<double>(sx, x0);
                    sum += src[sy * from + sx] * wx * wy;
                    area += wx * wy;
                }
            }
            dst[y * to + x] = area > 0.0 ? (uint8_t)std::lround(sum / area) : 0;
        }
    }
}

// Puts the pictures in the atlas at the side they are shown at, if they are not there for it already
bool place(Icons& i, ImFontAtlas* atlas, int side)
{
    const int count = std::min(icon_count(i), (int)AT_OVERLAY_ICON_COUNT);
    if (count <= 0 || side <= 0)
        return false;

    if (i.placed && i.atlas == atlas && i.placed_version == i.version && i.placed_side == side) {
        ImFontAtlasRect r;
        if (atlas->GetCustomRect(i.ids[0], &r))
            return true;
    }

    atlas->TexPixelsUseColors = true; // the pictures are white with an alpha: the colour is given at drawing

    // all the places first: adding one may move the others (the texture grows)
    for (int n = 0; n < count; ++n) {
        i.ids[n] = atlas->AddCustomRect(side, side);
        if (i.ids[n] == ImFontAtlasRectId_Invalid) {
            i.placed = false;
            return false;
        }
    }

    ImTextureData* tex = atlas->TexData;
    if (!tex || !tex->Pixels) {
        i.placed = false;
        return false;
    }

    std::vector<uint8_t> small((size_t)side * side);
    for (int n = 0; n < count; ++n) {
        ImFontAtlasRect r;
        if (!atlas->GetCustomRect(i.ids[n], &r)) {
            i.placed = false;
            return false;
        }
        const uint8_t* mask = i.masks.data() + (size_t)n * i.size * i.size;
        if (side == i.size)
            std::copy(mask, mask + (size_t)side * side, small.begin());
        else
            shrink(mask, i.size, side, small.data());

        for (int y = 0; y < side; ++y) {
            uint8_t* row = static_cast<uint8_t*>(tex->GetPixelsAt(r.x, r.y + y));
            for (int x = 0; x < side; ++x) {
                const uint8_t a = small[(size_t)y * side + x];
                if (tex->BytesPerPixel == 4) {
                    row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = 255;
                    row[x * 4 + 3] = a;
                } else {
                    row[x] = a;
                }
            }
        }
        ImFontAtlasTextureBlockQueueUpload(atlas, tex, r.x, r.y, r.w, r.h);
    }

    i.atlas = atlas;
    i.placed_version = i.version;
    i.placed_side = side;
    i.placed = true;

    return true;
}

} // namespace

extern "C" void at_icons_set(uint8_t count, uint8_t size, const uint8_t *masks, uint32_t len)
{
    Icons& i = icons();
    std::lock_guard<std::mutex> lk(i.mtx);
    if (size == 0 || len < (uint32_t)count * size * size)
        return;

    i.size = size;
    i.masks.assign(masks, masks + (size_t)count * size * size);
    ++i.version;
}

extern "C" int at_icons_available(void)
{
    Icons& i = icons();
    std::lock_guard<std::mutex> lk(i.mtx);
    return icon_count(i) >= (int)AT_OVERLAY_ICON_COUNT;
}

extern "C" void at_icons_clear(void)
{
    Icons& i = icons();
    std::lock_guard<std::mutex> lk(i.mtx);
    i.size = 0;
    i.masks.clear();
    i.placed = false;
    ++i.version;
}

extern "C" void at_icons_invalidate(void)
{
    Icons& i = icons();
    std::lock_guard<std::mutex> lk(i.mtx);
    i.placed = false;
}

bool at_icon_button(int icon, const char *id, const char *tooltip, bool active)
{
    if (active)
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));

    Icons& i = icons();
    bool pressed = false;
    bool drawn = false;
    {
        std::lock_guard<std::mutex> lk(i.mtx);
        ImFontAtlas* atlas = ImGui::GetIO().Fonts;
        // a whole number of pixels, so that nothing is between them: as big as the text around it is
        const int side = std::max(10, (int)std::lround(ImGui::GetFontSize() * 1.3f));
        ImFontAtlasRect r;
        if (icon >= 0 && icon < icon_count(i) && place(i, atlas, side) && atlas->GetCustomRect(i.ids[icon], &r)) {
            pressed = ImGui::ImageButton(id, atlas->TexRef, ImVec2((float)side, (float)side), r.uv0, r.uv1, ImVec4(0, 0, 0, 0),
                                         ImGui::GetStyleColorVec4(ImGuiCol_Text));
            drawn = true;
        }
    }

    if (!drawn)
        pressed = ImGui::Button(tooltip);

    if (active)
        ImGui::PopStyleColor();

    if (!drawn)
        return pressed;

    // also on a button that is off: the tooltip is where it says why
    if (tooltip && *tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", tooltip);
    
    return pressed;
}
