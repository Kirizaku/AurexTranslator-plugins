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

/*
 * AT adapter around the obs-vkcapture Vulkan layer
 * Capture creation, image export, barriers, and QueueSubmit remain upstream
 * This file supplies the AT protocol bridge and overlay renderer hooks
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <dlfcn.h>
#include "../../../../third_party/obs-vkcapture/vklayer.c"
extern bool capture_write_frame_color(int, int, const void *, int, uint32_t);
extern void capture_frame_delivered(void);
extern bool capture_frame_requested(void);
static VkColorSpaceKHR at_vk_color_space(const struct vk_swap_data *swap);
#include "vulkan_cpu_fallback.inc"

#include "overlay_bridge.h"

extern void at_overlay_vk_draw(struct vk_data *, VkQueue, VkPresentInfoKHR *);
extern void at_overlay_vk_device_destroyed(VkDevice);
extern void at_overlay_vk_swapchain_destroyed(VkDevice, VkSwapchainKHR);
extern void capture_stop(void);
extern void capture_gpu_frame_delivered(void);
extern bool capture_gpu_fallback_requested(void);
extern void capture_frame_capture_started(void);
extern void capture_set_method(const char *method);
extern void capture_set_device_uuid(const uint8_t uuid[16]);

extern uint32_t capture_gpu_color_space(void);

static VkColorSpaceKHR at_vk_color_space(const struct vk_swap_data *swap)
{
    if (swap->color_space != VK_COLOR_SPACE_PASS_THROUGH_EXT)
        return swap->color_space;

    typedef uint32_t (*color_space_fn)(void *);
    static _Thread_local color_space_fn get_space;
    static _Thread_local bool resolved;
    if (!resolved) {
        get_space = (color_space_fn)dlsym(RTLD_DEFAULT, "at_overlay_wl_surface_color_space");
        resolved = true;
    }
    return get_space ? (VkColorSpaceKHR)get_space((void *)(uintptr_t)swap->winid) : VK_COLOR_SPACE_PASS_THROUGH_EXT;
}

static bool at_vk_wait_for_frame(struct vk_data *data)
{
    struct vk_queue_data *queue = get_queue_data(data, data->graphics_queue);
    if (!queue || !queue->frame_count)
        return false;

    const uint32_t index = (queue->frame_index + queue->frame_count - 1) % queue->frame_count;
    struct vk_frame_data *frame = &queue->frames[index];
    return frame->cmd_buffer_busy && data->funcs.WaitForFences(data->device, 1,
          &frame->fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
}

static bool at_vk_capture_gpu(struct vk_data *data, struct vk_swap_data *swap,
                              VkPresentInfoKHR *present)
{
    const VkColorSpaceKHR space = at_vk_color_space(swap);
    if (capture_should_init()) {
        // AT reads BGRA8, so convert 16-bit UNORM on the GPU before export
        const VkFormat format = swap->format == VK_FORMAT_R16G16B16A16_UNORM
            ? VK_FORMAT_B8G8R8A8_UNORM : swap->format;

        if (!vk_shtex_init(data, swap, format, space))
            return false;
    } else if (space != capture_gpu_color_space()) {
        hlog("Vulkan surface color_space=%d", space);
        vk_shtex_send(swap, space);
    }

    return capture_ready() && vk_shtex_capture(data, &data->funcs, swap, 0,
                                               data->graphics_queue, present);
}

static bool at_vk_capture(struct vk_data *data, struct vk_swap_data *swap,
                          VkPresentInfoKHR *present)
{
    struct at_vk_cpu_state *cpu = at_vk_cpu_find(data->device);
    const bool stopping = capture_should_stop();
    const bool force_cpu = !data->funcs.GetMemoryFdKHR || capture_gpu_fallback_requested();

    if (cpu && cpu->swap && (stopping || cpu->swap != swap || !capture_ready())) {
        at_vk_cpu_release_swap(cpu);
        capture_stop();
    }
    
    if (data->cur_swap && (stopping || data->cur_swap != swap || force_cpu))
        vk_shtex_free(data);

    if (stopping || !valid_rect(swap) || (!capture_ready() && !capture_should_init()))
        return false;

    bool requested = false;
    if (!force_cpu && !(cpu && cpu->swap)) {
        if (present->waitSemaphoreCount > MAX_PRESENT_SWAP_SEMAPHORE_COUNT)
            return false;

        requested = capture_ready() && capture_frame_requested();

        if (!requested && !capture_should_init())
            return false;

        for (uint32_t i = 0; i < present->waitSemaphoreCount; ++i)
            semaphore_dst_stage_masks[i] = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

        if (at_vk_capture_gpu(data, swap, present))
            return requested && at_vk_wait_for_frame(data);

        vk_shtex_free(data);
        hlog("Vulkan GPU capture failed, switching to CPU readback");
    }

    // Keep CPU readback for this swapchain until capture stops or the swapchain changes
    if (!cpu || !cpu->swap) {
        if (!capture_should_init() || !at_vk_cpu_init(data, swap))
            return false;

        capture_frame_capture_started();
        capture_set_method("CPU");
        cpu = at_vk_cpu_find(data->device);
    }

    at_vk_cpu_collect(data, cpu, 0);
    if (cpu && !cpu->capture_pending && capture_ready() && (requested || capture_frame_requested()))
        at_vk_cpu_capture(data, swap, present->pImageIndices[0], data->graphics_queue, present);

    return false;
}

static VkResult VKAPI_CALL at_vk_queue_present(VkQueue queue, const VkPresentInfoKHR *info)
{
    struct vk_data *data = get_device_data_by_queue(queue);
    if (!data)
        return VK_ERROR_DEVICE_LOST;

    static _Thread_local VkDevice logged_device;
    const bool first_present = logged_device != data->device;
    if (first_present) {
        logged_device = data->device;
        hlog("Vulkan present: device=%p valid=%d queue=%p graphics=%p swapchains=%u",
             (void *)data->device, data->valid, (void *)queue,
             (void *)data->graphics_queue, info->swapchainCount);
    }

    if (!data->valid || !info->swapchainCount || !info->pSwapchains || !info->pImageIndices)
        return data->funcs.QueuePresentKHR(queue, info);

    VkPresentInfoKHR present = *info;
    capture_update_socket();
    capture_set_device_uuid(data->device_uuid);
    struct vk_swap_data *presented_swap = get_swap_data(data, info->pSwapchains[0]);

    if (first_present)
        hlog("Vulkan present: tracked=%d index=%u images=%u capture_ready=%d init=%d",
             presented_swap != NULL, info->pImageIndices[0],
             presented_swap ? presented_swap->image_count : 0, capture_ready(), capture_should_init());

    if (!data->graphics_queue || !presented_swap || info->pImageIndices[0] >= presented_swap->image_count)
        return data->funcs.QueuePresentKHR(queue, info);

    const bool gpu_frame_published = at_vk_capture(data, presented_swap, &present);

    at_overlay_vk_draw(data, queue, &present);
    const VkResult result = data->funcs.QueuePresentKHR(queue, &present);
    if (gpu_frame_published)
        capture_gpu_frame_delivered();
    return result;
}

static VkResult VKAPI_CALL at_vk_create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                                                  const VkAllocationCallbacks *allocator, VkSwapchainKHR *swapchain)
{
    struct vk_data *data = get_device_data(device);
    if (data->valid && !(info->imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        VkSwapchainCreateInfoKHR overlay = *info;
        overlay.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (data->funcs.CreateSwapchainKHR(device, &overlay, allocator, swapchain) == VK_SUCCESS) {
            vk_track_swapchain(data, &overlay, allocator, *swapchain);
            return VK_SUCCESS;
        }
    }

    return OBS_CreateSwapchainKHR(device, info, allocator, swapchain);
}

static void VKAPI_CALL at_vk_destroy_swapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator)
{
    struct vk_data *data = get_device_data(device);
    struct at_vk_cpu_state *cpu = at_vk_cpu_find(device);
    struct vk_swap_data *swap = data && data->valid ? get_swap_data(data, swapchain) : NULL;
    if (swap && cpu && cpu->swap == swap) {
        at_vk_cpu_release_swap(cpu);
        capture_stop();
    }
    if (swap && data->cur_swap == swap)
        vk_shtex_free(data);

    at_overlay_vk_swapchain_destroyed(device, swapchain);
    OBS_DestroySwapchainKHR(device, swapchain, allocator);
}

static void VKAPI_CALL at_vk_destroy_device(VkDevice device, const VkAllocationCallbacks *allocator)
{
    at_vk_cpu_destroy_device(device);
    at_overlay_vk_device_destroyed(device);
    OBS_DestroyDevice(device, allocator);
}

static PFN_vkVoidFunction at_vk_device_hook(const char *name, PFN_vkVoidFunction original)
{
    if (!original) return NULL;
    if (!strcmp(name, "vkQueuePresentKHR"))
        return (PFN_vkVoidFunction)at_vk_queue_present;
    if (!strcmp(name, "vkCreateSwapchainKHR"))
        return (PFN_vkVoidFunction)at_vk_create_swapchain;
    if (!strcmp(name, "vkDestroySwapchainKHR"))
        return (PFN_vkVoidFunction)at_vk_destroy_swapchain;
    if (!strcmp(name, "vkDestroyDevice"))
        return (PFN_vkVoidFunction)at_vk_destroy_device;
    return original;
}

static PFN_vkVoidFunction VKAPI_CALL at_vk_get_device_proc_addr(VkDevice device, const char *name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)at_vk_get_device_proc_addr;

    return at_vk_device_hook(name, OBS_GetDeviceProcAddr(device, name));
}

#include "overlay_input.h"

#if HAVE_WAYLAND
static pthread_mutex_t at_wayland_lock = PTHREAD_MUTEX_INITIALIZER;
struct at_wayland_surface {
    VkInstance instance;
    VkSurfaceKHR handle;
    struct wl_display *display;
    struct wl_surface *surface;
    struct at_wayland_surface *next;
};
static struct at_wayland_surface *at_wayland_surfaces;

static VkResult VKAPI_CALL at_vk_create_wayland_surface(
    VkInstance instance, const VkWaylandSurfaceCreateInfoKHR *info,
    const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
{
    VkResult result = OBS_CreateWaylandSurfaceKHR(instance, info, allocator, surface);
    if (result != VK_SUCCESS)
        return result;
    struct at_wayland_surface *entry = malloc(sizeof(*entry));
    if (entry) {
        *entry = (struct at_wayland_surface){instance, *surface, info->display, info->surface, NULL};
        pthread_mutex_lock(&at_wayland_lock);
        entry->next = at_wayland_surfaces;
        at_wayland_surfaces = entry;
        pthread_mutex_unlock(&at_wayland_lock);
    }
    return result;
}

static void VKAPI_CALL at_vk_destroy_surface(
    VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator)
{
    pthread_mutex_lock(&at_wayland_lock);
    struct at_wayland_surface **entry = &at_wayland_surfaces;
    while (*entry) {
        if ((*entry)->instance == instance && (*entry)->handle == surface) {
            struct at_wayland_surface *removed = *entry;
            *entry = removed->next;
            free(removed);
            break;
        }
        entry = &(*entry)->next;
    }
    pthread_mutex_unlock(&at_wayland_lock);
    OBS_DestroySurfaceKHR(instance, surface, allocator);
}
#endif

static PFN_vkVoidFunction VKAPI_CALL at_vk_get_instance_proc_addr(VkInstance instance, const char *name)
{
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)at_vk_get_instance_proc_addr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)at_vk_get_device_proc_addr;

    PFN_vkVoidFunction original = OBS_GetInstanceProcAddr(instance, name);
#if HAVE_WAYLAND
    if (original && !strcmp(name, "vkCreateWaylandSurfaceKHR"))
        return (PFN_vkVoidFunction)at_vk_create_wayland_surface;
    if (original && !strcmp(name, "vkDestroySurfaceKHR"))
        return (PFN_vkVoidFunction)at_vk_destroy_surface;
#endif
    return instance ? at_vk_device_hook(name, original) : original;
}

VKAPI_ATTR VkResult VKAPI_CALL AT_Negotiate(VkNegotiateLayerInterface *nli)
{
    const VkResult result = OBS_Negotiate(nli);
    if (result == VK_SUCCESS && nli->loaderLayerInterfaceVersion >= 2) {
        nli->pfnGetInstanceProcAddr = at_vk_get_instance_proc_addr;
        nli->pfnGetDeviceProcAddr = at_vk_get_device_proc_addr;
    }
    return result;
}

#include "vulkan_overlay_bridge.inc"
