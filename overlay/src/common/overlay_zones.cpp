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

// The region selector of the app (src/UI/regionselectorwindow.cpp of AurexTranslator), over the game's
// frame. What it draws and how the mouse works are those of the original, step by step: a dimmed
// frame with the zone cut out of the dimming, a red outline with round handles for the zone, a gray
// one and a yellow black-filled rectangle for the area left out; press next to an edge to resize, inside to
// move, elsewhere to draw a new one; the rectangles are QRect-like (the right and bottom edges are
// inclusive) and are kept to where the original keeps them

#include "overlay_zones.h"
#include "overlay_controls.h"
#include "overlay_localization.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <mutex>

extern "C" {
#include "host/overlay_protocol.h"
}

namespace {

// QRect: width and height count the pixels, so the right and bottom edges are x + w - 1, y + h - 1
struct IRect {
    int x = 0, y = 0, w = 0, h = 0;

    int left() const { return x; }
    int top() const { return y; }
    int right() const { return x + w - 1; }
    int bottom() const { return y + h - 1; }
    bool isEmpty() const { return w <= 0 || h <= 0; }
    bool contains(int px, int py) const { return px >= x && px <= right() && py >= y && py <= bottom(); }

    void setLeft(int l) { const int r = right(); x = l; w = r - l + 1; }
    void setRight(int r) { w = r - x + 1; }
    void setTop(int t) { const int b = bottom(); y = t; h = b - t + 1; }
    void setBottom(int b) { h = b - y + 1; }

    // the corners swapped when the rectangle was dragged inside out
    IRect normalized() const
    {
        IRect r = *this;
        if (r.w < 0) { r.x += r.w; r.w = -r.w; }
        if (r.h < 0) { r.y += r.h; r.h = -r.h; }
        return r;
    }

    // QRect(QPoint, QPoint): both corners belong to it
    static IRect fromCorners(int x0, int y0, int x1, int y1)
    {
        IRect r;
        r.x = x0; r.y = y0; r.w = x1 - x0 + 1; r.h = y1 - y0 + 1;
        return r;
    }

    IRect intersected(const IRect& o) const
    {
        const int l = std::max(left(), o.left()), t = std::max(top(), o.top());
        const int r = std::min(right(), o.right()), b = std::min(bottom(), o.bottom());
        if (l > r || t > b)
            return IRect();
        return fromCorners(l, t, r, b);
    }

    bool operator==(const IRect& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
    bool operator!=(const IRect& o) const { return !(*this == o); }
};

int bound(int lo, int v, int hi) { return std::max(lo, std::min(v, hi)); }

struct AppZones {
    std::mutex mtx;
    bool has_zone = false, has_ignore = false;
    float zone[4] = {0, 0, 0, 0}; // x, y, width, height as fractions of the frame
    float ignore[4] = {0, 0, 0, 0};
};

AppZones& app_zones()
{
    static AppZones z;
    return z;
}

constexpr int kMargin = 10;       // how close to an edge counts as holding it
constexpr int kHandle = 5;        // the radius of the round handles

struct Selector {
    bool active = false;          // the zones are being chosen
    bool inner_active = false;    // the area left out is (otherwise the zone itself)

    IRect roi, inner;             // what is shown, in pixels of the frame
    double settled = -10.0;       // when the mouse was last let go: the app is given time to say it back

    bool painting = false, resizing = false, moving = false;
    bool resize_left = false, resize_right = false, resize_top = false, resize_bottom = false;
    int drag_x = 0, drag_y = 0;   // m_dragStartPosition
    int select_x = 0, select_y = 0;
    IRect original;
};

Selector& sel()
{
    static Selector s;
    return s;
}

IRect from_fractions(const float f[4], const ImVec2& frame)
{
    IRect r;
    r.x = (int)std::lround(f[0] * frame.x);
    r.y = (int)std::lround(f[1] * frame.y);
    r.w = (int)std::lround(f[2] * frame.x);
    r.h = (int)std::lround(f[3] * frame.y);
    return r;
}

void send_rect(int command, const IRect& r, const ImVec2& frame)
{
    at_ui_command(command, (float)r.x / frame.x, (float)r.y / frame.y, (float)r.w / frame.x, (float)r.h / frame.y);
}

// ===============================================================
// Press handling and hit testing
// ===============================================================

struct Hold {
    bool left, right, top, bottom;
};

Hold edges_near(const IRect& r, int px, int py)
{
    Hold h;
    h.left = px >= r.left() - kMargin && px <= r.left() + kMargin &&
             py >= r.top() - kMargin && py <= r.bottom() + kMargin;
    h.right = px >= r.right() - kMargin && px <= r.right() + kMargin &&
              py >= r.top() - kMargin && py <= r.bottom() + kMargin;
    h.top = py >= r.top() - kMargin && py <= r.top() + kMargin &&
            px >= r.left() - kMargin && px <= r.right() + kMargin;
    h.bottom = py >= r.bottom() - kMargin && py <= r.bottom() + kMargin &&
               px >= r.left() - kMargin && px <= r.right() + kMargin;
    return h;
}

void press(Selector& s, int px, int py, const IRect& image)
{
    (void)image;
    const bool inner_mode = s.inner_active && !s.roi.isEmpty();
    IRect& target = inner_mode ? s.inner : s.roi;

    Hold hold = edges_near(target, px, py);
    s.resize_left = hold.left;
    s.resize_right = hold.right;
    s.resize_top = hold.top;
    s.resize_bottom = hold.bottom;

    if (s.resize_left && s.resize_right) {
        if (std::abs(px - target.left()) <= std::abs(px - target.right()))
            s.resize_right = false;
        else
            s.resize_left = false;
    }
    if (s.resize_top && s.resize_bottom) {
        if (std::abs(py - target.top()) <= std::abs(py - target.bottom()))
            s.resize_bottom = false;
        else
            s.resize_top = false;
    }

    if (s.resize_left || s.resize_right || s.resize_top || s.resize_bottom) {
        s.resizing = true;
        s.drag_x = px;
        s.drag_y = py;
        s.original = target;
        return;
    }

    if (target.contains(px, py)) {
        s.moving = true;
        s.drag_x = px - target.x;
        s.drag_y = py - target.y;
        s.original = target;
    } else {
        s.select_x = px;
        s.select_y = py;
        s.painting = true;
    }
}

// ===============================================================
// Mouse movement
// ===============================================================

void move(Selector& s, int px, int py, const IRect& image)
{
    if (s.inner_active && !s.roi.isEmpty()) {
        const IRect parent = s.roi;

        if (s.painting) {
            IRect r = IRect::fromCorners(s.select_x, s.select_y, px, py).normalized();
            const int left = bound(parent.left(), r.left(), parent.right());
            const int top = bound(parent.top(), r.top(), parent.bottom());
            const int right = bound(parent.left(), r.right(), parent.right());
            const int bottom = bound(parent.top(), r.bottom(), parent.bottom());

            r = IRect::fromCorners(left, top, right, bottom).normalized();
            if (r.w < 1) r.w = 1;
            if (r.h < 1) r.h = 1;
            s.inner = r;
        }

        if (s.resizing) {
            const int dx = px - s.drag_x, dy = py - s.drag_y;
            IRect r = s.original;

            if (s.resize_left) {
                r.setLeft(std::max(parent.left(), std::min(parent.right(), s.original.left() + dx)));
                r = r.normalized();
            }
            if (s.resize_right) {
                r.setRight(std::min(parent.right(), std::max(parent.left(), s.original.right() + dx)));
                r = r.normalized();
            }
            if (s.resize_top) {
                r.setTop(std::max(parent.top(), std::min(parent.bottom(), s.original.top() + dy)));
                r = r.normalized();
            }
            if (s.resize_bottom) {
                r.setBottom(std::min(parent.bottom(), std::max(parent.top(), s.original.bottom() + dy)));
                r = r.normalized();
            }
            s.inner = r;
        }

        if (s.moving) {
            int nx = px - s.drag_x, ny = py - s.drag_y;
            nx = std::max(parent.left(), std::min(parent.right() - s.inner.w + 1, nx));
            ny = std::max(parent.top(), std::min(parent.bottom() - s.inner.h + 1, ny));
            s.inner.x = nx;
            s.inner.y = ny;
        }
        return;
    }

    if (s.painting) {
        IRect r = IRect::fromCorners(s.select_x, s.select_y, px, py).normalized();
        r = r.intersected(image);
        if (r.w < 1) r.w = 1;
        if (r.h < 1) r.h = 1;
        s.roi = r;
    }

    if (s.resizing) {
        const int dx = px - s.drag_x, dy = py - s.drag_y;
        IRect r = s.original;
        const int imageX = image.x, imageY = image.y;

        if (s.resize_left) {
            r.setLeft(std::max(imageX, std::min(image.w, s.original.left() + dx)));
            r = r.normalized();
        }
        if (s.resize_right) {
            r.setRight(std::min(imageX + image.w, std::max(imageX, s.original.right() + dx)));
            r = r.normalized();
        }
        if (s.resize_top) {
            r.setTop(std::max(imageY, std::min(imageY + image.h, s.original.top() + dy)));
            r = r.normalized();
        }
        if (s.resize_bottom) {
            r.setBottom(std::min(imageY + image.h, std::max(imageY, s.original.bottom() + dy)));
            r = r.normalized();
        }
        s.roi = r;
    }

    if (s.moving) {
        int nx = px - s.drag_x, ny = py - s.drag_y;
        nx = std::max(image.x, std::min(image.x + image.w - s.roi.w, nx));
        ny = std::max(image.y, std::min(image.y + image.h - s.roi.h, ny));
        s.roi.x = nx;
        s.roi.y = ny;
    }
}

// ===============================================================
// Cursor shape
// ===============================================================

void set_cursor(const Selector& s, int px, int py)
{
    const IRect* target = nullptr;
    if (s.inner_active && !s.inner.isEmpty())
        target = &s.inner;
    else if (!s.inner_active && !s.roi.isEmpty())
        target = &s.roi;

    if (!target) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
        return;
    }

    const Hold h = edges_near(*target, px, py);
    if ((h.left && h.top) || (h.right && h.bottom))
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
    else if ((h.right && h.top) || (h.left && h.bottom))
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNESW);
    else if (h.left || h.right)
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    else if (h.top || h.bottom)
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    else if (s.moving)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    else
        ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
}

// ===============================================================
// Drawing
// ===============================================================

ImVec2 pt(int x, int y) { return ImVec2((float)x, (float)y); }

void rect_outline(ImDrawList* list, const IRect& r, ImU32 col)
{
    list->AddRect(pt(r.left(), r.top()), pt(r.right(), r.bottom()), col, 0.0f, 0, 2.0f);
}

void handles(ImDrawList* list, const IRect& r, ImU32 col)
{
    const int l = r.left(), t = r.top(), rr = r.right(), b = r.bottom();
    const int mx = (l + rr) / 2, my = (t + b) / 2;
    const ImVec2 points[8] = {
        pt(l, t), pt(rr, t), pt(l, b), pt(rr, b),
        pt(mx, t), pt(mx, b), pt(l, my), pt(rr, my),
    };
    for (const ImVec2& p : points) {
        list->AddCircleFilled(p, (float)kHandle, col, 16);
    }
}

void paint(const Selector& s, const ImVec2& frame)
{
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    const ImU32 dim = IM_COL32(0, 0, 0, 100);
    const ImU32 red = IM_COL32(255, 0, 0, 255);
    const ImU32 yellow = IM_COL32(255, 255, 0, 255);
    const ImU32 gray = IM_COL32(160, 160, 164, 255);
    const int W = (int)frame.x, H = (int)frame.y;

    if (s.roi.isEmpty()) {
        list->AddRectFilled(pt(0, 0), pt(W, H), dim);
        return;
    }

    // dimmed everywhere but in the zone
    const IRect& z = s.roi;
    const int zl = z.left(), zt = z.top(), zr = z.right() + 1, zb = z.bottom() + 1;
    list->AddRectFilled(pt(0, 0), pt(W, zt), dim);
    list->AddRectFilled(pt(0, zt), pt(zl, zb), dim);
    list->AddRectFilled(pt(zr, zt), pt(W, zb), dim);
    list->AddRectFilled(pt(0, zb), pt(W, H), dim);

    rect_outline(list, z, s.inner_active ? gray : red);
    if (!s.inner_active)
        handles(list, z, red);

    if (!s.inner.isEmpty()) {
        list->AddRectFilled(pt(s.inner.left(), s.inner.top()), pt(s.inner.right() + 1, s.inner.bottom() + 1), IM_COL32(0, 0, 0, 255));
        rect_outline(list, s.inner, yellow);
        handles(list, s.inner, yellow);
    }
}

} // namespace

extern "C" void at_zones_set(uint8_t flags, const float zone[4], const float ignore[4])
{
    AppZones& z = app_zones();
    std::lock_guard<std::mutex> lk(z.mtx);
    z.has_zone = (flags & AT_OVERLAY_OCR_HAS_ZONE) != 0;
    z.has_ignore = (flags & AT_OVERLAY_OCR_HAS_IGNORE) != 0;
    for (int i = 0; i < 4; ++i) {
        z.zone[i] = zone[i];
        z.ignore[i] = ignore[i];
    }
}

extern "C" void at_zones_clear(void)
{
    {
        AppZones& z = app_zones();
        std::lock_guard<std::mutex> lk(z.mtx);
        z.has_zone = z.has_ignore = false;
    }
    sel().active = false;
}

extern "C" int at_zones_selecting(void)
{
    return sel().active ? 1 : 0;
}

extern "C" int at_zones_cancel(void)
{
    Selector& s = sel();
    if (!s.active)
        return 0;
    s = Selector();
    return 1;
}

bool at_zones_have_zone()
{
    AppZones& z = app_zones();
    std::lock_guard<std::mutex> lk(z.mtx);
    return z.has_zone;
}

void at_zones_begin(bool inner)
{
    Selector& s = sel();
    s = Selector();
    s.active = true;
    s.inner_active = inner;
    at_ui_command(AT_OVERLAY_CMD_OCR_BEGIN, inner ? 1.0f : 0.0f);
    s.settled = -10.0;
}

void at_zones_draw()
{
    Selector& s = sel();
    if (!s.active)
        return;

    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 frame = io.DisplaySize;
    const IRect image{0, 0, (int)frame.x, (int)frame.y};
    const double now = ImGui::GetTime();
    const bool dragging = s.painting || s.resizing || s.moving;

    // what the app says is taken in when the mouse is not at it: the zone drawn on the desktop
    // moves here too; while this is dragged, and a moment after, it is not
    if (!dragging && now - s.settled > 0.6) {
        AppZones& z = app_zones();
        std::lock_guard<std::mutex> lk(z.mtx);
        const IRect roi = z.has_zone ? from_fractions(z.zone, frame) : IRect();
        auto differs = [](const IRect& a, const IRect& b) {
            return std::abs(a.x - b.x) > 2 || std::abs(a.y - b.y) > 2 || std::abs(a.w - b.w) > 2 || std::abs(a.h - b.h) > 2;
        };
        if (differs(roi, s.roi))
            s.roi = roi;

        // choosing the zone leaves the area left out out of it (the app drops it as the selector
        // opens): it is there to be seen when that is what is chosen
        const IRect ig = (s.inner_active && z.has_ignore) ? from_fractions(z.ignore, frame) : IRect();
        if (differs(ig, s.inner))
            s.inner = ig;
    }

    const int px = (int)std::lround(io.MousePos.x), py = (int)std::lround(io.MousePos.y);

    if (ImGui::IsMouseClicked(0)) {
        press(s, px, py, image);
    } else if (dragging && ImGui::IsMouseDown(0)) {
        move(s, px, py, image);
    } else if (dragging) {
        const bool inner_mode = s.inner_active && !s.roi.isEmpty();
        if (inner_mode) {
            if (!s.inner.isEmpty())
                send_rect(AT_OVERLAY_CMD_OCR_SET_IGNORE, s.inner, frame);
        } else if (!s.roi.isEmpty()) {
            send_rect(AT_OVERLAY_CMD_OCR_SET_ZONE, s.roi, frame);
        }
        s.painting = s.resizing = s.moving = false;
        s.settled = now;
    }

    set_cursor(s, px, py);
    paint(s, frame);

    // no window is shown meanwhile, so the way out is said where it is not in the way
    const char *hint = at_overlay_translate("overlay.esc_finish");
    ImGui::GetBackgroundDrawList()->AddText(ImVec2(frame.x * 0.5f - ImGui::CalcTextSize(hint).x * 0.5f, 6.0f),
                                            IM_COL32(255, 255, 255, 170), hint);
}
