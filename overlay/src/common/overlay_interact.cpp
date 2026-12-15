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

#include "overlay_interact.h"

#include <atomic>

extern "C" {
#include "host/overlay_protocol.h"
}

#if defined(_WIN32)
#include "win_common.h"
#else
extern "C" {
#include "utils.h"
}
#endif

namespace {

std::atomic<bool> g_wanted{false};
std::atomic<bool> g_active{false};
std::atomic<bool> g_panel_parked{false};

void send_event(const capture_event_data& ev)
{
    if (!capture_send_event(&ev))
        hlog("interact: the event could not be sent to the app");
}

} // namespace

extern "C" void at_interact_set_wanted(int on)
{
    if (!on)
        g_panel_parked.store(false);
    const bool was = g_wanted.exchange(on != 0);
    if (was != (on != 0))
        hlog("interact: the app %s the mouse", on ? "asks for" : "gives back");
}

extern "C" int at_interact_wanted(void)
{
    return g_wanted.load() && !g_panel_parked.load();
}

extern "C" int at_interact_panel_visible(void)
{
    return g_wanted.load() || g_panel_parked.load();
}

extern "C" void at_interact_report(int interacting, int reason)
{
    const bool now = interacting != 0;
    if (!now && reason == AT_OVERLAY_INTERACT_NO_WINDOW)
        g_wanted.store(false);

    const bool was = g_active.exchange(now);
    if (was == now)
        return;

    hlog("interact: the mouse is %s%s", now ? "the overlay's" : "the game's",
         (!now && reason == AT_OVERLAY_INTERACT_REFUSED) ? " (the game does not let it go)" : "");

    capture_event_data ev{};
    ev.type = CAPTURE_EVENT_DATA_TYPE;
    ev.kind = AT_OVERLAY_EVENT_INTERACT;
    ev.interacting = now ? 1 : 0;
    ev.reason = (uint8_t)reason;
    send_event(ev);
}

extern "C" int at_interact_is_active(void)
{
    return g_active.load() ? 1 : 0;
}

extern "C" void at_interact_close(int reason)
{
    g_panel_parked.store(false);
    g_wanted.store(false);
    capture_event_data ev{};
    ev.type = CAPTURE_EVENT_DATA_TYPE;
    ev.kind = AT_OVERLAY_EVENT_INTERACT;
    ev.interacting = 0;
    ev.reason = (uint8_t)reason;
    g_active.store(false);
    send_event(ev);
    hlog("interact: closed in the game");
}

extern "C" void at_interact_park_panel(void)
{
    g_panel_parked.store(true);
    at_interact_report(0, AT_OVERLAY_INTERACT_NONE);
}

extern "C" void at_interact_resume_panel(void)
{
    g_panel_parked.store(false);
}

extern "C" void at_interact_zone_edited(float zone_x, float zone_y, float zone_w, float zone_h)
{
    capture_event_data ev{};
    ev.type = CAPTURE_EVENT_DATA_TYPE;
    ev.kind = AT_OVERLAY_EVENT_ZONE;
    ev.zone_x = zone_x;
    ev.zone_y = zone_y;
    ev.zone_w = zone_w;
    ev.zone_h = zone_h;
    send_event(ev);
}
