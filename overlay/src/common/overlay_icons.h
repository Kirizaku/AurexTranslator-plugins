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

// The pictures of the buttons: the ones the translator window of the app has, which it sends as
// alpha masks (AT_OVERLAY_ICON_*). They live in the texture of the font atlas, packed next to the
// glyphs, so they are drawn by whichever graphics API the game uses without one of their own

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* count masks of size x size bytes, one after the other */
void at_icons_set(uint8_t count, uint8_t size, const uint8_t *masks, uint32_t len);
int at_icons_available(void);

/* Forgets them (the app went away) */
void at_icons_clear(void);

/* The atlas was cleared: the place the pictures had in it is gone */
void at_icons_invalidate(void);

#ifdef __cplusplus
}

/* A button with the picture, true when it was pressed. With no pictures (an older app) it is a
 * plain button with the label. `active` shows it pressed in (a window it opens is open) */
bool at_icon_button(int icon, const char *id, const char *tooltip, bool active = false);
#endif
