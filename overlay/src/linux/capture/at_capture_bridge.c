/******************************************************************************
    at-overlay - in-game overlay for AurexTranslator

    Copyright (C) 2026 by Daniil Nabiulin
    Copyright (C) 2021 by David Rosca <nowrep@gmail.com> (obs-vkcapture)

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
AT IPC bridge for the Linux capture backends. Its socket framing and DMA-BUF
metadata are based on third_party/obs-vkcapture/capture.c; it adapts that transport to
the AT host protocol. The Vulkan GPU image-copy path remains in the upstream
third_party/obs-vkcapture/vklayer.c included by obs_vk_adapter.c.

AT protocol adaptations:
  - AT retains upstream's DMA-BUF texture export message, but replaces OBS
    shared-memory texture consumption with AT's capture request semaphore.
  - socket name: /com/obsproject/vkcapture -> /com/at_overlay/capture
  - env var:     OBS_VKCAPTURE_NAME       -> AT_OVERLAY_NAME
  - wine-preloader override kept as-is.
  - capture_try_connect() zeroes capture_client_data before filling it;
    upstream leaves the padding uninitialised and sends stack contents.
  - inbound framing rewritten (rx_buf/consume_rx): upstream assumes one
    recv() returns exactly one 32-byte control message, which the
    variable-length text channel makes untenable.
  - text messages dispatched to at_text_set(); at_text_clear() on
    disconnect. No upstream equivalent.
  - control_data.capturing (text session) and control_data.allow_frame_capture
    (frame delivery) are independent bits; capture_should_init()/
    capture_should_stop() gate only on the latter, so enabling the text
    overlay no longer also opens frame delivery. No upstream equivalent -
    upstream has a single capturing flag.
*/

#include "host/overlay_protocol.h"
#include "utils.h"
#include "overlay_text.h"
#include "overlay_ui.h"
#include "overlay_interact.h"
#include "overlay_controls.h"
#include "overlay_icons.h"
#include "overlay_input.h"
#include "overlay_zones.h"

#include <stdio.h>
#include <stddef.h>
#include <string.h>

#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include <libgen.h>
#include <sys/un.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <semaphore.h>

static struct {
    int connfd;
    bool accepted;
    bool frame_capture_allowed;
    bool capturing;
    bool gpu_fallback_requested;
    uint32_t gpu_color_space;
    bool device_uuid_valid;
    uint8_t device_uuid[16];
} data;

static uint8_t capture_device_uuid[16];
static bool capture_device_uuid_valid;

void capture_set_device_uuid(const uint8_t uuid[16])
{
    memcpy(capture_device_uuid, uuid, sizeof(capture_device_uuid));
    capture_device_uuid_valid = true;
}

static bool get_wine_exe(char *buf, size_t bufsize)
{
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) {
        return false;
    }
    size_t n = fread(buf, sizeof(char), bufsize, f);
    fclose(f);
    if (n < 1) {
        return false;
    }
    buf[n - 1] = '\0';
    return true;
}

static bool get_exe(char *buf, size_t bufsize)
{
    if (bufsize == 0)
        return false;

    char *custom_name = getenv("AT_OVERLAY_NAME");
    if (custom_name) {
        strncpy(buf, custom_name, bufsize);
        buf[bufsize - 1] = '\0';
        return true;
    }

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) {
        return false;
    }

    exe[n] = '\0';
    strncpy(buf, basename(exe), bufsize);
    buf[bufsize - 1] = '\0';
    if (!strcmp(buf, "wine-preloader") || !strcmp(buf, "wine64-preloader")) {
        return get_wine_exe(buf, bufsize);
    }
    return true;
}

static bool capture_try_connect(void)
{
    const char sockname[] = AT_OVERLAY_CAPTURE_SOCKET;

    struct sockaddr_un addr;
    addr.sun_family = PF_LOCAL;
    addr.sun_path[0] = '\0'; /* Abstract socket */
    memcpy(&addr.sun_path[1], sockname, sizeof(sockname) - 1);

    int sock = socket(PF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int ret = connect(sock, (const struct sockaddr *)&addr, sizeof(addr.sun_family) + sizeof(sockname));
    if (ret == -1) {
        close(sock);
        return false;
    }

    data.connfd = sock;
    data.gpu_fallback_requested = false;

    struct capture_client_data cd;
    memset(&cd, 0, sizeof(cd));
    cd.type = CAPTURE_CLIENT_DATA_TYPE;
    get_exe(cd.exe, sizeof(cd.exe));
    cd.pid = (uint32_t)getpid();
    cd.proto = AT_OVERLAY_PROTO_VERSION;
    cd.caps = AT_OVERLAY_CAP_INTERACT | AT_OVERLAY_CAP_UI;

    struct msghdr msg = {0};
    struct iovec io = {
        .iov_base = &cd,
        .iov_len = CAPTURE_CLIENT_DATA_SIZE,
    };

    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    const ssize_t sent = sendmsg(data.connfd, &msg, MSG_NOSIGNAL);
    if (sent < 0) {
        hlog("Socket sendmsg error %s", strerror(errno));
    }

    return true;
}

void capture_init(void)
{
    memset(&data, 0, sizeof(data));
    data.connfd = -1;
}

#define CAPTURE_RX_BUF (CAPTURE_TEXT_DATA_HEADER_SIZE + \
                        CAPTURE_TEXT_SRC_MAX + CAPTURE_TEXT_TEXT_MAX + \
                        CAPTURE_HISTORY_DATA_HEADER_SIZE + CAPTURE_HISTORY_TEXT_MAX + \
                        CAPTURE_FONTS_DATA_HEADER_SIZE + CAPTURE_FONTS_TEXT_MAX + \
                        CAPTURE_HOOKS_DATA_HEADER_SIZE + CAPTURE_HOOKS_TEXT_MAX + \
                        CAPTURE_ICONS_DATA_HEADER_SIZE + CAPTURE_ICONS_DATA_MAX + \
                        CAPTURE_PLUGIN_DATA_HEADER_SIZE + CAPTURE_PLUGIN_TEXT_MAX)

static uint8_t rx_buf[CAPTURE_RX_BUF];
static size_t rx_len;

static void handle_control(const struct capture_control_data *control)
{
    data.accepted = control->capturing == 1;
    data.frame_capture_allowed = control->allow_frame_capture == 1;
    data.device_uuid_valid = control->device_uuid_valid == 1;
    memcpy(data.device_uuid, control->device_uuid, sizeof(data.device_uuid));
    if (!data.frame_capture_allowed)
        data.gpu_fallback_requested = false;

    at_session_set_active(data.accepted ? 1 : 0);
}

static bool consume_rx(void)
{
    size_t off = 0;

    for (;;) {
        if (rx_len - off < 1) {
            break;
        }
        const uint8_t type = rx_buf[off];

        if (type == CAPTURE_TEXT_DATA_TYPE) {
            if (rx_len - off < CAPTURE_TEXT_DATA_HEADER_SIZE) {
                break;
            }
            struct capture_text_data td;
            memcpy(&td, rx_buf + off, CAPTURE_TEXT_DATA_HEADER_SIZE);

            if (td.src_len > CAPTURE_TEXT_SRC_MAX ||
                td.text_len > CAPTURE_TEXT_TEXT_MAX) {
                hlog("Text message too large (src=%u text=%u), dropping peer", td.src_len, td.text_len);
                return false;
            }

            const size_t total = CAPTURE_TEXT_DATA_HEADER_SIZE +
                                 td.src_len + td.text_len;
            if (rx_len - off < total) {
                break;  /* payload not complete yet */
            }

            const char *src = (const char *)(rx_buf + off +
                                             CAPTURE_TEXT_DATA_HEADER_SIZE);
            at_text_set(td.visible, src, td.src_len,
                        src + td.src_len, td.text_len);
            off += total;
            continue;
        }

        if (type <= 1) {
            if (rx_len - off < CAPTURE_CONTROL_DATA_SIZE) {
                break;
            }
            struct capture_control_data control;
            memcpy(&control, rx_buf + off, CAPTURE_CONTROL_DATA_SIZE);
            handle_control(&control);
            off += CAPTURE_CONTROL_DATA_SIZE;
            continue;
        }

        if (type == CAPTURE_STYLE_DATA_TYPE) {
            if (rx_len - off < CAPTURE_STYLE_DATA_SIZE) {
                break;
            }
            struct capture_style_data style;
            memcpy(&style, rx_buf + off, CAPTURE_STYLE_DATA_SIZE);
            at_text_set_style(style.align, style.text_color, style.bg_color,
                              style.font_size, style.zone_x, style.zone_y,
                              style.zone_w, style.zone_h, style.font_size_auto,
                              style.corner_radius, style.margin_top, style.margin_bottom,
                              style.margin_left, style.margin_right);
            off += CAPTURE_STYLE_DATA_SIZE;
            continue;
        }

        if (type == CAPTURE_FONT_DATA_TYPE) {
            if (rx_len - off < CAPTURE_FONT_DATA_HEADER_SIZE) {
                break;
            }
            struct capture_font_data fd;
            memcpy(&fd, rx_buf + off, CAPTURE_FONT_DATA_HEADER_SIZE);

            if (fd.path_len > CAPTURE_FONT_PATH_MAX) {
                hlog("Font path too large (%u), dropping peer", fd.path_len);
                return false;
            }

            const size_t total = CAPTURE_FONT_DATA_HEADER_SIZE + fd.path_len;
            if (rx_len - off < total) {
                break;
            }

            const char *path = (const char *)(rx_buf + off + CAPTURE_FONT_DATA_HEADER_SIZE);
            at_text_set_font_path(path, fd.path_len);
            off += total;
            continue;
        }

        if (type == CAPTURE_SETTINGS_ACK_TYPE) {
            struct capture_settings_ack ack;
            if (rx_len - off < sizeof(ack))
                break;
            memcpy(&ack, rx_buf + off, sizeof(ack));
            at_ui_acknowledge_settings(ack.request_id);
            off += sizeof(ack);
            continue;
        }

        if (type == CAPTURE_INTERACT_DATA_TYPE) {
            if (rx_len - off < CAPTURE_INTERACT_DATA_SIZE)
                break;

            struct capture_interact_data interact;
            memcpy(&interact, rx_buf + off, sizeof(interact));
            at_interact_set_wanted(interact.on == 1);
            off += sizeof(interact);
            continue;
        }

        if (type == CAPTURE_GPU_FALLBACK_DATA_TYPE) {
            data.gpu_fallback_requested = true;
            hlog("AT could not import the DMA-BUF; switching capture to CPU readback");
            off += 1;
            continue;
        }

        if (type == CAPTURE_UI_DATA_TYPE) {
            if (rx_len - off < CAPTURE_UI_DATA_SIZE) {
                break;
            }
            struct capture_ui_data ui;
            memcpy(&ui, rx_buf + off, CAPTURE_UI_DATA_SIZE);
            at_ui_set_state(ui.flags, ui.speed_ms, ui.show_flags, ui.font_index, ui.history_limit,
                            ui.menu_scale_auto, ui.menu_scale_percent, ui.locale);
            at_input_set_edit_shortcut(ui.edit_keycode, ui.edit_modifiers);
            off += CAPTURE_UI_DATA_SIZE;
            continue;
        }

        if (type == CAPTURE_PLUGIN_DATA_TYPE) {
            if (rx_len - off < CAPTURE_PLUGIN_DATA_HEADER_SIZE) {
                break;
            }
            struct capture_plugin_data pd;
            memcpy(&pd, rx_buf + off, CAPTURE_PLUGIN_DATA_HEADER_SIZE);

            if (pd.text_len > CAPTURE_PLUGIN_TEXT_MAX) {
                hlog("Plugin settings too large (%u), dropping peer", pd.text_len);
                return false;
            }

            const size_t total = CAPTURE_PLUGIN_DATA_HEADER_SIZE + pd.text_len;
            if (rx_len - off < total) {
                break;
            }

            at_ui_plugin(pd.kind, (const char *)(rx_buf + off + CAPTURE_PLUGIN_DATA_HEADER_SIZE), pd.text_len);
            off += total;
            continue;
        }

        if (type == CAPTURE_ICONS_DATA_TYPE) {
            if (rx_len - off < CAPTURE_ICONS_DATA_HEADER_SIZE) {
                break;
            }
            struct capture_icons_data ic;
            memcpy(&ic, rx_buf + off, CAPTURE_ICONS_DATA_HEADER_SIZE);

            if (ic.data_len > CAPTURE_ICONS_DATA_MAX) {
                hlog("Pictures too large (%u), dropping peer", ic.data_len);
                return false;
            }

            const size_t total = CAPTURE_ICONS_DATA_HEADER_SIZE + ic.data_len;
            if (rx_len - off < total) {
                break;
            }

            at_icons_set(ic.count, ic.size, rx_buf + off + CAPTURE_ICONS_DATA_HEADER_SIZE, ic.data_len);
            off += total;
            continue;
        }

        if (type == CAPTURE_OCR_DATA_TYPE) {
            if (rx_len - off < CAPTURE_OCR_DATA_SIZE) {
                break;
            }
            struct capture_ocr_data ocr;
            memcpy(&ocr, rx_buf + off, CAPTURE_OCR_DATA_SIZE);
            float zone[4], ignore[4];
            memcpy(zone, ocr.zone, sizeof(zone));
            memcpy(ignore, ocr.ignore, sizeof(ignore));
            at_zones_set(ocr.flags, zone, ignore);
            off += CAPTURE_OCR_DATA_SIZE;
            continue;
        }

        if (type == CAPTURE_HOOKS_DATA_TYPE) {
            if (rx_len - off < CAPTURE_HOOKS_DATA_HEADER_SIZE) {
                break;
            }
            struct capture_hooks_data hk;
            memcpy(&hk, rx_buf + off, CAPTURE_HOOKS_DATA_HEADER_SIZE);

            if (hk.text_len > CAPTURE_HOOKS_TEXT_MAX) {
                hlog("Hook list too large (%u), dropping peer", hk.text_len);
                return false;
            }

            const size_t total = CAPTURE_HOOKS_DATA_HEADER_SIZE + hk.text_len;
            if (rx_len - off < total) {
                break;
            }

            at_ui_set_hooks(hk.mode, hk.burst_ms, hk.order_version,
                            (const char *)(rx_buf + off + CAPTURE_HOOKS_DATA_HEADER_SIZE), hk.text_len);
            off += total;
            continue;
        }

        if (type == CAPTURE_FONTS_DATA_TYPE) {
            if (rx_len - off < CAPTURE_FONTS_DATA_HEADER_SIZE) {
                break;
            }
            struct capture_fonts_data fd;
            memcpy(&fd, rx_buf + off, CAPTURE_FONTS_DATA_HEADER_SIZE);

            if (fd.text_len > CAPTURE_FONTS_TEXT_MAX) {
                hlog("Font list too large (%u), dropping peer", fd.text_len);
                return false;
            }

            const size_t total = CAPTURE_FONTS_DATA_HEADER_SIZE + fd.text_len;
            if (rx_len - off < total) {
                break;
            }

            at_ui_set_fonts((const char *)(rx_buf + off + CAPTURE_FONTS_DATA_HEADER_SIZE), fd.text_len);
            off += total;
            continue;
        }

        if (type == CAPTURE_HISTORY_DATA_TYPE) {
            if (rx_len - off < CAPTURE_HISTORY_DATA_HEADER_SIZE) {
                break;
            }
            struct capture_history_data hd;
            memcpy(&hd, rx_buf + off, CAPTURE_HISTORY_DATA_HEADER_SIZE);

            if (hd.text_len > CAPTURE_HISTORY_TEXT_MAX) {
                hlog("History too large (%u), dropping peer", hd.text_len);
                return false;
            }

            const size_t total = CAPTURE_HISTORY_DATA_HEADER_SIZE + hd.text_len;
            if (rx_len - off < total) {
                break;
            }

            at_ui_set_history((const char *)(rx_buf + off + CAPTURE_HISTORY_DATA_HEADER_SIZE), hd.text_len);
            off += total;
            continue;
        }

        hlog("Unknown message type %u from the app, dropping connection", type);
        return false;
    }

    if (off > 0) {
        rx_len -= off;
        if (rx_len > 0) {
            memmove(rx_buf, rx_buf + off, rx_len);
        }
    }
    return true;
}

void capture_update_socket(void)
{
    static int64_t last_connect_attempt;
    static int64_t last_read;
    const int64_t now = os_time_get_nano();
    if (data.connfd < 0) {
        if (now - last_connect_attempt < 1000000000LL)
            return;
        last_connect_attempt = now;
        if (!capture_try_connect())
            return;
    }

    /* Read updates promptly on a live connection without polling at uncapped FPS */
    if (now - last_read < 8000000LL)
        return;
    last_read = now;

    bool closed = false;

    for (;;) {
        if (rx_len >= sizeof(rx_buf)) {
            hlog("Receive buffer full, dropping peer");
            closed = true;
            break;
        }

        ssize_t n = recv(data.connfd, rx_buf + rx_len,
                         sizeof(rx_buf) - rx_len, 0);
        if (n > 0) {
            rx_len += (size_t)n;
            if (!consume_rx()) {
                closed = true;
                break;
            }
            continue;
        }
        if (n == 0) {
            closed = true;
            break;
        }
        /* n == -1 */
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != ECONNRESET) {
            hlog("Socket recv error %s", strerror(errno));
        }
        closed = true;
        break;
    }

    if (closed) {
        close(data.connfd);
        data.connfd = -1;
        data.accepted = false;
        data.frame_capture_allowed = false;
        rx_len = 0;
        at_text_clear();
        at_session_set_active(0);
        at_interact_set_wanted(0);
        at_ui_clear();
    }
}

void capture_stop(void)
{
    data.capturing = false;
    capture_set_method("Waiting");
}

bool capture_should_stop(void)
{
    return data.capturing && (data.connfd < 0 || !data.frame_capture_allowed);
}

bool capture_should_init(void)
{
    return !data.capturing && data.connfd >= 0 && data.frame_capture_allowed;
}

bool capture_ready(void)
{
    return data.capturing;
}

bool capture_gpu_fallback_requested(void)
{
    return data.gpu_fallback_requested;
}

static struct {
    int   fd;
    void *view;
    sem_t *req_sem;
    sem_t *ready_sem;
} frame;

static void ensure_frame_sems(void);

static bool ensure_frame_mapping(void)
{
    if (frame.view) {
        return true;
    }

    frame.fd = shm_open(AT_OVERLAY_FRAME_MAPPING_POSIX, O_CREAT | O_RDWR, 0600);
    if (frame.fd < 0) {
        hlog("shm_open(frame) failed: %s", strerror(errno));
        return false;
    }

    if (ftruncate(frame.fd, (off_t)AT_OVERLAY_FRAME_MAPPING_SIZE) != 0) {
        hlog("ftruncate(frame) failed: %s", strerror(errno));
        close(frame.fd);
        frame.fd = -1;
        return false;
    }

    frame.view = mmap(NULL, (size_t)AT_OVERLAY_FRAME_MAPPING_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, frame.fd, 0);
    if (frame.view == MAP_FAILED) {
        hlog("mmap(frame) failed: %s", strerror(errno));
        close(frame.fd);
        frame.fd = -1;
        frame.view = NULL;
        return false;
    }
    return true;
}

bool capture_write_frame_color(int width, int height, const void *bgra_top_down, int src_pitch, uint32_t color_space)
{
    int64_t abs_pitch = src_pitch;
    if (abs_pitch < 0) abs_pitch = -abs_pitch;

    if (width <= 0 || height <= 0 ||
        width > AT_OVERLAY_FRAME_MAX_WIDTH || height > AT_OVERLAY_FRAME_MAX_HEIGHT ||
        !bgra_top_down || abs_pitch < (int64_t)width * 4) {
        return false;
    }

    if (!ensure_frame_mapping()) {
        return false;
    }

    struct at_overlay_frame_header *hdr = (struct at_overlay_frame_header *)frame.view;
    uint8_t *dst = (uint8_t *)frame.view + AT_OVERLAY_FRAME_HEADER_SIZE;
    const uint8_t *src = (const uint8_t *)bgra_top_down;
    const int dst_pitch = width * 4;
    uint32_t *sequence = (uint32_t *)((uint8_t *)frame.view + offsetof(struct at_overlay_frame_header, reserved));
    uint32_t seq = __atomic_load_n(sequence, __ATOMIC_RELAXED);
    if (seq & 1u) ++seq;
    __atomic_store_n(sequence, seq + 1u, __ATOMIC_SEQ_CST);

    for (int y = 0; y < height; ++y) {
        memcpy(dst + (size_t)y * dst_pitch,
               src + (ptrdiff_t)y * src_pitch, (size_t)dst_pitch);
    }

    hdr->width  = (uint32_t)width;
    hdr->height = (uint32_t)height;
    hdr->stride = (uint32_t)dst_pitch;
    hdr->format = AT_OVERLAY_FRAME_FORMAT_BGRA8;
    hdr->reserved[1] = color_space;
    hdr->frame_counter++;
    __atomic_store_n(sequence, seq + 2u, __ATOMIC_RELEASE);
    return true;
}

bool capture_write_frame(int width, int height, const void *pixels, int pitch)
{
    return capture_write_frame_color(width, height, pixels, pitch, 0);
}

static void ensure_frame_sems(void)
{
    if (!frame.req_sem) {
        frame.req_sem = sem_open(AT_OVERLAY_CAPTURE_REQUEST_SEM, O_CREAT, 0600, 0);
        if (frame.req_sem == SEM_FAILED) {
            frame.req_sem = NULL;
        } else {
            while (sem_trywait(frame.req_sem) == 0) { /* drain */ }
        }
    }
    if (!frame.ready_sem) {
        frame.ready_sem = sem_open(AT_OVERLAY_CAPTURE_READY_SEM, O_CREAT, 0600, 0);
        if (frame.ready_sem == SEM_FAILED) frame.ready_sem = NULL;
    }

}

uint32_t capture_gpu_color_space(void)
{
    return data.gpu_color_space;
}

void capture_init_shtex(int width, int height, int format, int strides[4],
        int offsets[4], uint64_t modifier, uint32_t winid, bool flip,
        uint32_t color_space, int nfd, int fds[4])
{
    if (data.connfd < 0 || nfd < 1 || nfd > 4) return;

    struct capture_gpu_texture_data td = {0};
    td.type = CAPTURE_GPU_TEXTURE_DATA_TYPE;
    td.nfd = (uint8_t)nfd;
    td.width = width;
    td.height = height;
    td.format = format;
    memcpy(td.strides, strides, sizeof(td.strides));
    memcpy(td.offsets, offsets, sizeof(td.offsets));
    td.modifier = modifier;
    td.winid = winid;
    td.flip = flip ? 1 : 0;
    td.color_space = color_space;
    if (capture_device_uuid_valid)
        memcpy(td.device_uuid, capture_device_uuid, sizeof(td.device_uuid));

    struct iovec io = { .iov_base = &td, .iov_len = sizeof(td) };
    char control[CMSG_SPACE(sizeof(int) * 4)] = {0};
    struct msghdr msg = {0};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfd);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * nfd);
    memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * nfd);

    if (sendmsg(data.connfd, &msg, MSG_NOSIGNAL) != (ssize_t)sizeof(td)) {
        hlog("DMA-BUF metadata send failed: %s", strerror(errno));
        return;
    }

    data.gpu_color_space = color_space;
    ensure_frame_sems();
    data.capturing = true;
    capture_set_method("GPU");
}

bool capture_frame_requested(void)
{
    ensure_frame_sems();
    if (!frame.req_sem) {
        return true;
    }
    return sem_trywait(frame.req_sem) == 0;
}

void capture_frame_delivered(void)
{
    ensure_frame_sems();
    if (frame.ready_sem) sem_post(frame.ready_sem);
}

static bool send_overlay_message(const void *message, size_t size)
{
    const int fd = data.connfd;
    if (fd < 0)
        return false;

    ssize_t sent;
    do {
        sent = send(fd, message, size, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);

    if (sent > 0 && (size_t)sent != size)
        shutdown(fd, SHUT_RDWR);

    return sent == (ssize_t)size;
}

bool capture_send_event(const struct capture_event_data *event)
{
    return send_overlay_message(event, sizeof(*event));
}

bool capture_send_text(uint8_t kind, const char *text, uint32_t length)
{
    if (length > CAPTURE_TEXT_EVENT_MAX || (length && !text))
        return false;

    const struct capture_text_event header = {
        .type = CAPTURE_TEXT_EVENT_TYPE,
        .kind = kind,
        .text_len = length,
    };
    uint8_t message[CAPTURE_TEXT_EVENT_HEADER_SIZE + CAPTURE_TEXT_EVENT_MAX];
    memcpy(message, &header, sizeof(header));
    if (length)
        memcpy(message + sizeof(header), text, length);

    return send_overlay_message(message, sizeof(header) + length);
}

void capture_gpu_frame_delivered(void)
{
    if (data.connfd < 0)
        return;
    
    const uint8_t type = CAPTURE_GPU_READY_DATA_TYPE;
    ssize_t sent;
    do {
        sent = send(data.connfd, &type, sizeof(type), MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
}

void capture_frame_capture_started(void)
{
    data.capturing = true;
}

void capture_set_method(const char *method)
{
    at_overlay_set_capture_method(method);
}

/* Keep the upstream default allocation policy */
bool capture_allocate_no_modifiers(void) { return false; }
bool capture_allocate_linear(void) { return false; }
bool capture_allocate_map_host(void) { return false; }
bool capture_compare_device_uuid(uint8_t uuid[16])
{
    const bool matches = data.device_uuid_valid && memcmp(data.device_uuid, uuid, 16) == 0;
    hlog("GPU device UUID comparison: %s", data.device_uuid_valid ?
         (matches ? "same device" : "different devices") : "AT UUID unavailable");
    return matches;
}
