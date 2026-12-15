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

// Whether the overlay has the mouse: the app asks for it (the user wants to move or resize
// the panel in the game), the input backend of the platform (overlay_input_*) takes the
// mouse from the game and reports back, and both ends see the state change as an event

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The app asked for the mouse (1) or to give it back (0) */
void at_interact_set_wanted(int on);
int  at_interact_wanted(void);
int  at_interact_panel_visible(void);
void at_interact_park_panel(void);
void at_interact_resume_panel(void);

/* The input backend: the overlay has the mouse now (1) or not (0). reason: why not
 * (AT_OVERLAY_INTERACT_*). Tells the app when it changes */
void at_interact_report(int interacting, int reason);
int  at_interact_is_active(void);

/* The user ended it in the game (the Done button, Esc): back to the game, and the app is told */
void at_interact_close(int reason);

/* The panel was moved or resized by the user; the app is told */
void at_interact_zone_edited(float zone_x, float zone_y, float zone_w, float zone_h);

#ifdef __cplusplus
}
#endif
