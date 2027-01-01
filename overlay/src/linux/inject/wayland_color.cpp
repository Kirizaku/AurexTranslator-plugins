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

#include "wayland_color.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <vulkan/vulkan_core.h>

namespace WaylandColor {
namespace {

// Wire values from wp_color_manager_v1
enum class Primaries : uint32_t { Unknown = 0, Srgb = 1, Bt2020 = 6 };
enum class Transfer : uint32_t { Unknown = 0, Linear = 5, Pq = 11, Hlg = 13 };
constexpr auto unspecified = VK_COLOR_SPACE_PASS_THROUGH_EXT;

struct Description {
    void* proxy;
    void* display;
    Primaries primaries;
    Transfer transfer;
    bool luminances;
    VkColorSpaceKHR space;

    VkColorSpaceKHR resolve() const
    {
        if (primaries == Primaries::Bt2020) {
            if (transfer == Transfer::Pq) return VK_COLOR_SPACE_HDR10_ST2084_EXT;
            if (transfer == Transfer::Hlg) return VK_COLOR_SPACE_HDR10_HLG_EXT;
        }
        if (primaries == Primaries::Srgb && transfer == Transfer::Linear && !luminances)
            return VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
        return unspecified;
    }
};

struct Surface {
    void* proxy;
    void* display;
    void* surface;
    VkColorSpaceKHR space;
};

// Avoid calling the application's allocator from the preload shim
Description descriptions[64]{};
Surface surfaces[32]{};
std::mutex lock;
std::atomic<uint32_t> generation{1};

template<class T, size_t N>
T* find(T (&entries)[N], void* proxy)
{
    for (auto& entry : entries)
        if (entry.proxy == proxy) return &entry;
    return nullptr;
}

void reset(Surface& entry)
{
    if (entry.space != unspecified) ++generation;
    entry = {};
}

} // namespace

void request(void* proxy, const char* interface_name, const char* method,
             const wl_argument_layout* args, uint32_t count, void* result, void* display)
{
    std::lock_guard<std::mutex> guard(lock);
    if (!std::strcmp(interface_name, "wp_color_manager_v1") && result) {
        if (!std::strcmp(method, "get_surface") && count == 2) {
            if (auto* entry = find(surfaces, nullptr))
                *entry = {result, display, args[1].o, unspecified};
            return;
        }
        auto space = unspecified;
        if (!std::strcmp(method, "create_windows_scrgb"))
            space = VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
        else if (!std::strcmp(method, "create_windows_bt2100"))
            space = VK_COLOR_SPACE_HDR10_ST2084_EXT;
        else if (std::strcmp(method, "create_parametric_creator"))
            return;
        if (auto* entry = find(descriptions, nullptr))
            *entry = {result, display, Primaries::Unknown, Transfer::Unknown, false, space};
    } else if (!std::strcmp(interface_name, "wp_image_description_creator_params_v1")) {
        auto* entry = find(descriptions, proxy);
        if (!entry) return;
        if (result && !std::strcmp(method, "create")) {
            // create consumes the creator and returns an immutable description
            entry->proxy = result;
            entry->space = entry->resolve();
        } else if (count && !std::strcmp(method, "set_tf_named")) {
            entry->transfer = static_cast<Transfer>(args[0].u);
        } else if (!std::strcmp(method, "set_tf_power")) {
            entry->transfer = Transfer::Unknown;
        } else if (count && !std::strcmp(method, "set_primaries_named")) {
            entry->primaries = static_cast<Primaries>(args[0].u);
        } else if (!std::strcmp(method, "set_primaries")) {
            entry->primaries = Primaries::Unknown;
        } else if (!std::strcmp(method, "set_luminances")) {
            entry->luminances = true;
        }
    } else if (!std::strcmp(interface_name, "wp_color_management_surface_v1")) {
        auto* entry = find(surfaces, proxy);
        if (!entry) return;
        auto space = unspecified;
        if (count && !std::strcmp(method, "set_image_description")) {
            if (const auto* desc = find(descriptions, args[0].o))
                space = desc->space;
        } else if (std::strcmp(method, "unset_image_description")) {
            return;
        }
        if (entry->space != space) {
            entry->space = space;
            ++generation;
        }
    }
}

void remove(void* proxy)
{
    if (!proxy) return;
    std::lock_guard<std::mutex> guard(lock);
    if (auto* entry = find(descriptions, proxy)) *entry = {};
    for (auto& entry : surfaces)
        if (entry.proxy == proxy || entry.surface == proxy) reset(entry);
}

void clear(void* display)
{
    std::lock_guard<std::mutex> guard(lock);
    for (auto& entry : descriptions)
        if (entry.display == display) entry = {};
    for (auto& entry : surfaces)
        if (entry.display == display) reset(entry);
}

uint32_t colorSpace(void* surface)
{
    static thread_local void* cached_surface;
    static thread_local uint32_t cached_generation;
    static thread_local VkColorSpaceKHR cached_space = unspecified;
    if (!surface) return unspecified;
    const auto current = generation.load(std::memory_order_acquire);
    if (cached_surface == surface && cached_generation == current)
        return cached_space;

    std::lock_guard<std::mutex> guard(lock);
    cached_surface = surface;
    cached_generation = current;
    cached_space = unspecified;
    for (const auto& entry : surfaces) {
        if (entry.surface == surface) {
            cached_space = entry.space;
            break;
        }
    }
    return cached_space;
}

} // namespace WaylandColor
