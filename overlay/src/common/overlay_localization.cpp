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

#include "overlay_localization.h"

#include <atomic>
#include <cstddef>
#include <cstring>

namespace {
    struct Entry {
        const char *key;
        const char *value;
    };

    struct Catalog {
        const char *language;
        const Entry *entries;
        std::size_t count;
    };

    const Entry english[] = {
        {"overlay.a_file_of_your_own", "(a file of your own)"},
        {"overlay.add_an_ignore_area_inside_the_selection", "Add an ignore area inside the selection"},
        {"overlay.add_to_plugin_hooks", "Add to plugin hooks"},
        {"overlay.alignment", "Text alignment"},
        {"overlay.apply", "Apply"},
        {"overlay.auto_size", "Auto (fit panel)"},
        {"overlay.background", "Background color"},
        {"overlay.browse_font_file", "Browse…"},
        {"overlay.cancel", "Cancel"},
        {"overlay.center", "Center"},
        {"overlay.choose_which_hooks_the_plugin_installs_for_this_game_applying_the_choice_injects_the_plugin_again", "Choose which hooks the plugin installs for this game. Applying the choice injects the plugin again."},
        {"overlay.clear", "Clear"},
        {"overlay.clear_all_translated_texts", "Clear all translated texts"},
        {"overlay.combine_the_picked_blocks_into_one_their_texts_are_joined_and_translated_together_pick_at_least_two_first", "Combine the picked blocks into one: their texts are joined and translated together. Pick at least two first."},
        {"overlay.copy_to_clipboard", "Copy to clipboard"},
        {"overlay.corner_radius", "Corner rounding"},
        {"overlay.create_a_selection_region_ocr", "Create a selection region (OCR)"},
        {"overlay.create_a_selection_region_ocr_the_app_has_to_read_the_game_s_own_frames_output_mode_overlay", "Create a selection region (OCR): the app has to read the game's own frames (output mode: overlay)"},
        {"overlay.delete", "Delete"},
        {"overlay.done_esc", "Done (Esc)"},
        {"overlay.e_g_s", "e.g. %s"},
        {"overlay.esc_finish", "Esc - finish"},
        {"overlay.font", "Font"},
        {"overlay.font_size", "Font size"},
        {"overlay.forget_this_saved_address", "Forget this saved address."},
        {"overlay.forget_this_saved_group", "Forget this saved group."},
        {"overlay.group", "Group"},
        {"overlay.group_d", "Group (%d)"},
        {"overlay.hide_translation_window", "Hide translation window"},
        {"overlay.history_limit", "History limit"},
        {"overlay.hook_apply_hint", "Show the current text for the selected blocks now. Without this a block you just selected appears only on its next update."},
        {"overlay.hook_clear_hint", "Forget all hook text seen so far and empty the overlay. Saved addresses are kept. Useful after a per-character variant flooded the list."},
        {"overlay.hook_save_hint", "Remember the selected blocks so they re-apply next launch."},
        {"overlay.hook_selected_only_hint", "Show only the blocks you have ticked, instead of every block seen so far. Makes it easier to find and reorder them once there are hundreds."},
        {"overlay.hook_selection_hint", "Some games show several text blocks at once (for example a choice menu). Tick a block's checkbox to show it in the overlay, and turn on \"Selected only\" below to see just the ticked ones among many - reordering with ▲ ▼ is only a few clicks once the list is that short. Click a row to pick it for grouping (highlighted), then press Group to translate the picked blocks as one."},
        {"overlay.hook_text_selection", "Hook text selection###at-hooks"},
        {"overlay.hook_wait_hint", "When two blocks change at almost the same time, wait this long after the first one before deciding which to show, then show the higher-priority block (set the order with the ▲ ▼ arrows). Increase it if a lower block still flashes before your preferred one; 0 shows whatever changes first."},
        {"overlay.left", "Left"},
        {"overlay.manual_size", "Manual"},
        {"overlay.margin_bottom", "Margin bottom"},
        {"overlay.margin_left", "Margin left"},
        {"overlay.margin_right", "Margin right"},
        {"overlay.margin_top", "Margin top"},
        {"overlay.menu_scale", "Menu scale"},
        {"overlay.menu_scale_auto", "Auto"},
        {"overlay.menu_scale_manual", "Manual"},
        {"overlay.menu_scale_percent", "Scale"},
        {"overlay.milliseconds_format", "%d ms"},
        {"overlay.no_hook_text_yet", "(no hook text yet)"},
        {"overlay.nothing_saved", "(nothing saved)"},
        {"overlay.nothing_ticked_yet", "(nothing ticked yet)"},
        {"overlay.nothing_translated_yet", "Nothing translated yet"},
        {"overlay.ok", "OK"},
        {"overlay.open_settings", "Open settings"},
        {"overlay.original_text", "Show original text"},
        {"overlay.panel", "Panel"},
        {"overlay.plugin_settings", "Plugin settings..."},
        {"overlay.reset_to_default", "Restore defaults"},
        {"overlay.retranslate", "Retranslate"},
        {"overlay.right", "Right"},
        {"overlay.save", "Save"},
        {"overlay.save_this_address", "Save this address"},
        {"overlay.saved_addresses_auto_applied_when_they_reappear", "Saved addresses (auto-applied when they reappear):"},
        {"overlay.search_blocks_by_address_or_text", "Search blocks by address or text…"},
        {"overlay.search_fonts", "Search fonts..."},
        {"overlay.select_a_font_file", "Select a font file"},
        {"overlay.select_which_hook_text_to_show", "Select which hook text to show"},
        {"overlay.selected_only", "Selected only"},
        {"overlay.settings_at_settings", "In-game Overlay Style###at-settings"},
        {"overlay.show", "Show"},
        {"overlay.show_all_ticked_blocks_together", "Show all ticked blocks together"},
        {"overlay.show_only_the_block_that_changed_last", "Show only the block that changed last"},
        {"overlay.show_translation_history", "Show translation history"},
        {"overlay.source", "Show source label"},
        {"overlay.speak_the_last_text", "Speak the last text"},
        {"overlay.stop_speaking", "Stop speaking"},
        {"overlay.text", "Text"},
        {"overlay.text_color", "Text color"},
        {"overlay.text_output_speed", "Text output speed"},
        {"overlay.text_output_speed_at_speed", "Text output speed##at-speed"},
        {"overlay.translation_history_at_history", "Translation history##at-history"},
        {"overlay.translator_name", "Show translator name"},
        {"overlay.transparency", "Background opacity"},
        {"overlay.turn_speech_on_or_off", "Turn speech on or off"},
        {"overlay.ungroup_split_this_group_back_into_separate_blocks", "Ungroup: split this group back into separate blocks."},
        {"overlay.wait_for_other_blocks", "Wait for other blocks:"},
        {"overlay.wait_time_before_showing_accumulated_text", "Wait time before showing accumulated text"},
    };

    const Entry russian[] = {
        {"overlay.a_file_of_your_own", "(свой файл)"},
        {"overlay.add_an_ignore_area_inside_the_selection", "Добавить область исключения внутри выделения"},
        {"overlay.add_to_plugin_hooks", "Добавить в хуки плагина"},
        {"overlay.alignment", "Выравнивание текста"},
        {"overlay.apply", "Применить"},
        {"overlay.auto_size", "Авто (по размеру панели)"},
        {"overlay.background", "Цвет фона"},
        {"overlay.browse_font_file", "Обзор…"},
        {"overlay.cancel", "Отмена"},
        {"overlay.center", "По центру"},
        {"overlay.choose_which_hooks_the_plugin_installs_for_this_game_applying_the_choice_injects_the_plugin_again", "Выберите хуки для этой игры. При применении плагин внедрится заново."},
        {"overlay.clear", "Очистить"},
        {"overlay.clear_all_translated_texts", "Очистить все переводы"},
        {"overlay.combine_the_picked_blocks_into_one_their_texts_are_joined_and_translated_together_pick_at_least_two_first", "Объединить выбранные блоки для совместного перевода. Выберите не менее двух блоков."},
        {"overlay.copy_to_clipboard", "Копировать в буфер обмена"},
        {"overlay.corner_radius", "Скругление углов"},
        {"overlay.create_a_selection_region_ocr", "Создать область распознавания (OCR)"},
        {"overlay.create_a_selection_region_ocr_the_app_has_to_read_the_game_s_own_frames_output_mode_overlay", "Для выбора области включите источник изображения «Оверлей»."},
        {"overlay.delete", "Удалить"},
        {"overlay.done_esc", "Готово (Esc)"},
        {"overlay.e_g_s", "например, %s"},
        {"overlay.esc_finish", "Esc - завершить"},
        {"overlay.font", "Шрифт"},
        {"overlay.font_size", "Размер шрифта"},
        {"overlay.forget_this_saved_address", "Забыть сохраненный адрес."},
        {"overlay.forget_this_saved_group", "Забыть сохраненную группу."},
        {"overlay.group", "Группировать"},
        {"overlay.group_d", "Группировать (%d)"},
        {"overlay.hide_translation_window", "Скрыть окно перевода"},
        {"overlay.history_limit", "Лимит истории"},
        {"overlay.hook_apply_hint", "Показать текущий текст выбранных блоков сейчас. Без этого только что выбранный блок появится только при следующем обновлении."},
        {"overlay.hook_clear_hint", "Забыть весь показанный до сих пор текст хука и очистить оверлей. Сохраненные адреса сохраняются. Полезно, если список переполнил вариант, создаваемый для каждого символа."},
        {"overlay.hook_save_hint", "Запомнить выбранные блоки, чтобы применить их снова при следующем запуске."},
        {"overlay.hook_selected_only_hint", "Показывать только отмеченные блоки, а не все увиденные. Упрощает поиск и изменение порядка, когда их уже сотни."},
        {"overlay.hook_selection_hint", "Некоторые игры показывают сразу несколько текстовых блоков (например, меню выбора). Отметьте флажок блока, чтобы показать его в оверлее, и включите «Только выбранные» ниже, чтобы видеть среди многих только отмеченные — если список короткий, изменить порядок стрелками ▲ ▼ займет всего пару кликов. Щелкните по строке, чтобы выбрать ее для группировки (подсветится), затем нажмите «Группировать», чтобы перевести выбранные блоки как один."},
        {"overlay.hook_text_selection", "Выбор текста хука###at-hooks"},
        {"overlay.hook_wait_hint", "Если два блока меняются почти одновременно, подождать указанное время после первого, прежде чем решить, какой показать, а затем показать блок с более высоким приоритетом (порядок задается стрелками ▲ ▼). Увеличьте значение, если блок с более низким приоритетом все еще мелькает перед нужным; 0 - показывать тот, что изменился первым."},
        {"overlay.left", "По левому краю"},
        {"overlay.manual_size", "Ручной"},
        {"overlay.margin_bottom", "Нижний отступ"},
        {"overlay.margin_left", "Левый отступ"},
        {"overlay.margin_right", "Правый отступ"},
        {"overlay.margin_top", "Верхний отступ"},
        {"overlay.menu_scale", "Масштаб меню"},
        {"overlay.menu_scale_auto", "Авто"},
        {"overlay.menu_scale_manual", "Вручную"},
        {"overlay.menu_scale_percent", "Масштаб"},
        {"overlay.milliseconds_format", "%d мс"},
        {"overlay.no_hook_text_yet", "(текст хуков пока отсутствует)"},
        {"overlay.nothing_saved", "(ничего не сохранено)"},
        {"overlay.nothing_ticked_yet", "(ничего не отмечено)"},
        {"overlay.nothing_translated_yet", "Переводов пока нет"},
        {"overlay.ok", "ОК"},
        {"overlay.open_settings", "Открыть настройки"},
        {"overlay.original_text", "Показывать исходный текст"},
        {"overlay.panel", "Панель"},
        {"overlay.plugin_settings", "Настройки плагина..."},
        {"overlay.reset_to_default", "Сбросить"},
        {"overlay.retranslate", "Перевести заново"},
        {"overlay.right", "По правому краю"},
        {"overlay.save", "Сохранить"},
        {"overlay.save_this_address", "Сохранить адрес"},
        {"overlay.saved_addresses_auto_applied_when_they_reappear", "Сохраненные адреса (применяются автоматически при повторном появлении):"},
        {"overlay.search_blocks_by_address_or_text", "Поиск блоков по адресу или тексту…"},
        {"overlay.search_fonts", "Поиск шрифтов..."},
        {"overlay.select_a_font_file", "Выберите файл шрифта"},
        {"overlay.select_which_hook_text_to_show", "Выбрать текст хуков"},
        {"overlay.selected_only", "Только выбранные"},
        {"overlay.settings_at_settings", "Стиль оверлея в игре###at-settings"},
        {"overlay.show", "Показывать"},
        {"overlay.show_all_ticked_blocks_together", "Показывать все отмеченные блоки"},
        {"overlay.show_only_the_block_that_changed_last", "Показывать последний измененный блок"},
        {"overlay.show_translation_history", "Показать историю переводов"},
        {"overlay.source", "Показывать источник"},
        {"overlay.speak_the_last_text", "Озвучить последний текст"},
        {"overlay.stop_speaking", "Остановить озвучивание"},
        {"overlay.text", "Текст"},
        {"overlay.text_color", "Цвет текста"},
        {"overlay.text_output_speed", "Скорость вывода текста"},
        {"overlay.text_output_speed_at_speed", "Скорость вывода текста##at-speed"},
        {"overlay.translation_history_at_history", "История переводов##at-history"},
        {"overlay.translator_name", "Показывать название переводчика"},
        {"overlay.transparency", "Непрозрачность фона"},
        {"overlay.turn_speech_on_or_off", "Включить или выключить озвучивание"},
        {"overlay.ungroup_split_this_group_back_into_separate_blocks", "Разделить группу на отдельные блоки."},
        {"overlay.wait_for_other_blocks", "Ждать другие блоки:"},
        {"overlay.wait_time_before_showing_accumulated_text", "Время ожидания перед показом накопленного текста"},
    };

    const Catalog catalogs[] = {
        {"en", english, sizeof(english) / sizeof(english[0])},
        {"ru", russian, sizeof(russian) / sizeof(russian[0])},
    };
    std::atomic<const Catalog *> currentCatalog{nullptr};

    const Catalog *findCatalog(const char *locale)
    {
        if (!locale)
            return nullptr;

        for (const Catalog &catalog : catalogs) {
            const size_t languageLength = std::strlen(catalog.language);
            if (std::strncmp(locale, catalog.language, languageLength) == 0 &&
                (locale[languageLength] == '\0' || locale[languageLength] == '_' || locale[languageLength] == '-'))
                return &catalog;
        }
        return nullptr;
    }
}

const char *at_overlay_translate(const char *id)
{
    if (!id)
        return "";

    const Catalog *catalog = currentCatalog.load(std::memory_order_relaxed);
    if (!catalog)
        catalog = &catalogs[0];

    std::size_t first = 0;
    std::size_t last = catalog->count;
    while (first < last) {
        const std::size_t middle = first + (last - first) / 2;
        const int order = std::strcmp(id, catalog->entries[middle].key);
        if (order == 0)
            return catalog->entries[middle].value;

        if (order < 0)
            last = middle;
        else
            first = middle + 1;
    }
    if (catalog != &catalogs[0]) {
        const Catalog *fallback = &catalogs[0];
        first = 0;
        last = fallback->count;
        while (first < last) {
            const std::size_t middle = first + (last - first) / 2;
            const int order = std::strcmp(id, fallback->entries[middle].key);
            if (order == 0)
                return fallback->entries[middle].value;

            if (order < 0)
                last = middle;
            else
                first = middle + 1;
        }
    }
    return id;
}

void at_overlay_set_locale(const char *locale)
{
    currentCatalog.store(findCatalog(locale), std::memory_order_relaxed);
}

