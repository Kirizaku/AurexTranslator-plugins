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

// The mouse of the overlay on Windows: while the app asks for it, the game stops seeing the
// mouse and the overlay reads it itself (see win_input.cpp)

#pragma once

#include "win_common.h"

struct ImGuiIO;

namespace at {

bool win_input_install();
void win_input_uninstall();
bool win_input_available();
void win_input_set_edit_shortcut(unsigned key, unsigned modifiers);
void win_input_feed(ImGuiIO& io, HWND hwnd, unsigned width, unsigned height);

} // namespace at
