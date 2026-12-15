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

// The controls of the app drawn in the game while the overlay has the mouse: the buttons of the
// app's translator window. The app stays the one that knows and decides: what the controls show
// comes from it (at_ui_set_*), and a button only tells it which button was pressed
// (AT_OVERLAY_CMD_*)

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AT_OVERLAY_UI_* flags, the text output speed and AT_OVERLAY_SHOW_* flags, as the app last said */
void at_ui_set_state(uint8_t flags, uint16_t speed_ms, uint8_t show_flags, uint16_t font_index, uint8_t history_limit,
                     uint8_t menu_scale_auto, uint8_t menu_scale_percent, const char *locale);

/* The text blocks of the hook (capture_hooks_data) */
void at_ui_set_hooks(uint8_t mode, uint16_t burst_ms, uint32_t order_version, const char *records, uint32_t len);

/* The fonts the panel can be set in: names separated by AT_OVERLAY_HISTORY_SEPARATOR */
void at_ui_set_fonts(const char *text, uint32_t len);

/* The history: entries separated by AT_OVERLAY_HISTORY_SEPARATOR */
void at_ui_set_history(const char *text, uint32_t len);

/* The settings of the plugin (capture_plugin_data): kind AT_OVERLAY_PLUGIN_OPEN or _CLOSE and the records */
void at_ui_plugin(uint8_t kind, const char *records, uint32_t len);

void at_ui_acknowledge_settings(uint32_t request_id);

/* Forgets what the app said (it went away) */
void at_ui_clear(void);

#ifdef __cplusplus
}

struct at_style_view;
/* A button was pressed: the app is told (AT_OVERLAY_CMD_*, arguments of the command) */
void at_ui_command(int cmd, float a0 = 0.0f, float a1 = 0.0f, float a2 = 0.0f, float a3 = 0.0f);

void at_ui_preview_style(at_style_view &style);

/* Draws the controls; called while the overlay has the mouse */
void at_controls_draw();
bool at_ui_translation_hidden();
#endif
