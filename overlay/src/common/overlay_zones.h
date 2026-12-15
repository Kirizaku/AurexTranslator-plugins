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

// Choosing the zones the text is read from (OCR), in the game: the zone and the area inside it
// that is left out. This is the region selector of the app (RegionSelectorWindow) over the game's
// frame: the same drawing and the same way of drawing, moving and resizing the rectangles with the
// mouse. The app holds the zones (as fractions of the frame); what is drawn here is what it last
// said, and what the user makes is told to it when the button is let go

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AT_OVERLAY_OCR_* flags and the two rectangles (x, y, width, height as fractions of the frame) */
void at_zones_set(uint8_t flags, const float zone[4], const float ignore[4]);

/* Forgets what the app said (it went away) */
void at_zones_clear(void);

/* Whether the zones are being chosen now: everything else of the overlay is hidden meanwhile */
int at_zones_selecting(void);

/* Esc: ends the choosing. False when it was not going on (the Esc is the overlay's then) */
int at_zones_cancel(void);

#ifdef __cplusplus
}

/* Whether the app has a zone (the area left out can only be inside one) */
bool at_zones_have_zone();

/* Starts the choosing (inner: the area left out inside the zone, otherwise the zone itself) */
void at_zones_begin(bool inner);

/* Draws the selector over the frame and handles the mouse on it; called while it is going on */
void at_zones_draw();
#endif
