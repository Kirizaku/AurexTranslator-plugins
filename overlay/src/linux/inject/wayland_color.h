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

#pragma once

#include <stdint.h>

union wl_argument_layout {
    int32_t i;
    uint32_t u;
    int32_t f;
    const char* s;
    void* o;
    uint32_t n;
    void* a;
    int32_t h;
};

namespace WaylandColor {
void request(void* proxy, const char* interface_name, const char* method,
             const wl_argument_layout* args, uint32_t count, void* result, void* display);
void remove(void* proxy);
void clear(void* display);
uint32_t colorSpace(void* surface);
}
