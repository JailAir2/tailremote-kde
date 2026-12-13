#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* KDE Plasma input injection with /dev/uinput.
 *
 * Two virtual devices are created: an absolute pointer and a keyboard. KWin
 * picks both up through libinput, so no compositor-specific protocol is used.
 * The udev rule shipped with the installer grants access through uaccess, so
 * the host does not need root.
 */

#include "tr_input.h"
#include "tr_outputs.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <linux/uinput.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <systemd/sd-bus.h>

#define TR_ABS_MAX 65535

struct tr_input {
    pthread_mutex_t lock;

    int  ptr_fd;
    int  kbd_fd;
    bool tried_create;
    bool logged_failure;

    char display_id[64];
    tr_display_t disp;
    bool have_disp;
    int64_t geom_refresh_ms;
    int32_t bx0, by0, bx1, by1;

    uint32_t held_buttons;
    uint64_t pressed_keys[4];
    uint32_t syn_mods;

    double wheel_x;
    double wheel_y;

    sd_bus  *screensaver_bus;
    uint32_t inhibit_cookie;
    bool     inhibited;
};

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static void key_bit_set(uint64_t *bits, uint32_t code, bool down) {
    if (code >= 256u) {
        return;
    }
    if (down) {
        bits[code / 64u] |= (1ULL << (code % 64u));
    } else {
        bits[code / 64u] &= ~(1ULL << (code % 64u));
    }
}

static bool key_bit_get(const uint64_t *bits, uint32_t code) {
    if (code >= 256u) {
        return false;
    }
    return (bits[code / 64u] & (1ULL << (code % 64u))) != 0;
}

static void emit_event(int fd, uint16_t type, uint16_t code, int32_t value) {
    if (fd < 0) {
        return;
    }
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ssize_t n = write(fd, &ev, sizeof(ev));
        if (n == (ssize_t)sizeof(ev) || (n < 0 && errno != EINTR && errno != EAGAIN)) {
            return;
        }
        if (n < 0 && errno == EAGAIN) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 200000L };
            nanosleep(&ts, NULL);
        }
    }
}

static void emit_syn(int fd) {
    emit_event(fd, EV_SYN, SYN_REPORT, 0);
}

static int create_device(const char *name, bool pointer) {
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    (void)ioctl(fd, UI_SET_EVBIT, EV_KEY);
    (void)ioctl(fd, UI_SET_EVBIT, EV_SYN);

    if (pointer) {
        for (int b = BTN_LEFT; b <= BTN_TASK; ++b) {
            (void)ioctl(fd, UI_SET_KEYBIT, b);
        }
        (void)ioctl(fd, UI_SET_EVBIT, EV_ABS);
        (void)ioctl(fd, UI_SET_ABSBIT, ABS_X);
        (void)ioctl(fd, UI_SET_ABSBIT, ABS_Y);
        (void)ioctl(fd, UI_SET_EVBIT, EV_REL);
        (void)ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
        (void)ioctl(fd, UI_SET_RELBIT, REL_HWHEEL);
    } else {
        for (int k = 1; k < KEY_MAX; ++k) {
            (void)ioctl(fd, UI_SET_KEYBIT, k);
        }
    }

    struct uinput_user_dev udev;
    memset(&udev, 0, sizeof(udev));
    snprintf(udev.name, sizeof(udev.name), "%s", name);
    udev.id.bustype = BUS_USB;
    udev.id.vendor = 0x1209;
    udev.id.product = pointer ? 0x0001 : 0x0002;
    udev.id.version = 1;
    if (pointer) {
        udev.absmin[ABS_X] = 0;
        udev.absmax[ABS_X] = TR_ABS_MAX;
        udev.absmin[ABS_Y] = 0;
        udev.absmax[ABS_Y] = TR_ABS_MAX;
    }

    if (write(fd, &udev, sizeof(udev)) != (ssize_t)sizeof(udev)) {
        close(fd);
        return -1;
    }
    if (ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void ensure_devices(tr_input_t *in) {
    if (in->tried_create) {
        return;
    }
    in->tried_create = true;
    in->ptr_fd = create_device("TailRemote Virtual Pointer", true);
    in->kbd_fd = create_device("TailRemote Virtual Keyboard", false);
    if (in->ptr_fd < 0 || in->kbd_fd < 0) {
        fprintf(stderr,
                "[input] cannot create /dev/uinput devices (%s). "
                "Install the udev rule and run: sudo modprobe uinput\n",
                strerror(errno));
    }
}

/* Absolute pointer range covers the whole desktop, so the target output is
 * mapped into its own rectangle of the layout. */
static void refresh_geometry(tr_input_t *in) {
    int64_t now = now_ms();
    if (in->have_disp && now - in->geom_refresh_ms < 3000) {
        return;
    }
    tr_display_t d;
    if (tr_outputs_find(in->display_id, &d)) {
        in->disp = d;
        in->have_disp = true;
    }
    tr_outputs_bounds(&in->bx0, &in->by0, &in->bx1, &in->by1);
    in->geom_refresh_ms = now;
}

static int32_t clamp_abs(double v) {
    if (!isfinite(v)) {
        return 0;
    }
    if (v < 0.0) return 0;
    if (v > (double)TR_ABS_MAX) return TR_ABS_MAX;
    return (int32_t)llround(v);
}

static void release_all_locked(tr_input_t *in) {
    if (in->ptr_fd >= 0 && in->held_buttons != 0) {
        for (uint32_t idx = 0; idx <= 4u; ++idx) {
            if (in->held_buttons & (1u << idx)) {
                static const uint16_t k_buttons[5] = {
                    BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA,
                };
                emit_event(in->ptr_fd, EV_KEY, k_buttons[idx], 0);
            }
        }
        in->held_buttons = 0;
        emit_syn(in->ptr_fd);
    }
    if (in->kbd_fd >= 0) {
        bool any = false;
        for (uint32_t code = 0; code < 256u; ++code) {
            if (key_bit_get(in->pressed_keys, code)) {
                emit_event(in->kbd_fd, EV_KEY, (uint16_t)code, 0);
                key_bit_set(in->pressed_keys, code, false);
                any = true;
            }
        }
        if (in->syn_mods != 0) {
            if (in->syn_mods & TR_MOD_SHIFT) emit_event(in->kbd_fd, EV_KEY, KEY_LEFTSHIFT, 0);
            if (in->syn_mods & TR_MOD_CTRL)  emit_event(in->kbd_fd, EV_KEY, KEY_LEFTCTRL, 0);
            if (in->syn_mods & TR_MOD_ALT)   emit_event(in->kbd_fd, EV_KEY, KEY_LEFTALT, 0);
            if (in->syn_mods & TR_MOD_META)  emit_event(in->kbd_fd, EV_KEY, KEY_LEFTMETA, 0);
            in->syn_mods = 0;
            any = true;
        }
        if (any) {
            emit_syn(in->kbd_fd);
        }
    }
}

static uint32_t dom_code_to_evdev(const char *code) {
    if (!code || !code[0]) {
        return 0;
    }

    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        static const uint16_t k_letters[26] = {
            30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
            49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
        };
        return k_letters[code[3] - 'A'];
    }
    if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        return code[5] == '0' ? 11u : (uint32_t)(2 + (code[5] - '1'));
    }
    if (strncmp(code, "Numpad", 6) == 0 && code[6] >= '0' && code[6] <= '9' && code[7] == '\0') {
        static const uint16_t k_numpad[10] = { 82, 79, 80, 81, 75, 76, 77, 71, 72, 73 };
        return k_numpad[code[6] - '0'];
    }
    if (code[0] == 'F' && code[1] >= '1' && code[1] <= '9') {
        int n = 0;
        if (code[2] == '\0') {
            n = code[1] - '0';
        } else if (code[2] >= '0' && code[2] <= '9' && code[3] == '\0') {
            n = (code[1] - '0') * 10 + (code[2] - '0');
        }
        if (n >= 1 && n <= 24) {
            static const uint16_t k_fkeys[24] = {
                59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
                183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194,
            };
            return k_fkeys[n - 1];
        }
    }

    static const struct {
        const char *name;
        uint16_t keycode;
    } k_table[] = {
        {"Escape",            1},
        {"Minus",             12},
        {"Equal",             13},
        {"Backspace",         14},
        {"Tab",               15},
        {"BracketLeft",       26},
        {"BracketRight",      27},
        {"Enter",             28},
        {"ControlLeft",       29},
        {"Semicolon",         39},
        {"Quote",             40},
        {"Backquote",         41},
        {"ShiftLeft",         42},
        {"Backslash",         43},
        {"IntlHash",          43},
        {"Comma",             51},
        {"Period",            52},
        {"Slash",             53},
        {"ShiftRight",        54},
        {"NumpadMultiply",    55},
        {"AltLeft",           56},
        {"Space",             57},
        {"CapsLock",          58},
        {"NumLock",           69},
        {"ScrollLock",        70},
        {"NumpadSubtract",    74},
        {"NumpadAdd",         78},
        {"NumpadDecimal",     83},
        {"IntlBackslash",     86},
        {"IntlRo",            89},
        {"NumpadEnter",       96},
        {"ControlRight",      97},
        {"NumpadDivide",      98},
        {"PrintScreen",       99},
        {"AltRight",          100},
        {"Home",              102},
        {"ArrowUp",           103},
        {"PageUp",            104},
        {"ArrowLeft",         105},
        {"ArrowRight",        106},
        {"End",               107},
        {"ArrowDown",         108},
        {"PageDown",          109},
        {"Insert",            110},
        {"Delete",            111},
        {"AudioVolumeMute",   113},
        {"AudioVolumeDown",   114},
        {"AudioVolumeUp",     115},
        {"NumpadEqual",       117},
        {"Pause",             119},
        {"NumpadComma",       121},
        {"IntlYen",           124},
        {"MetaLeft",          125},
        {"MetaRight",         126},
        {"ContextMenu",       127},
        {"MediaTrackNext",    163},
        {"MediaPlayPause",    164},
        {"MediaTrackPrevious",165},
        {"MediaStop",         166},
    };

    for (size_t i = 0; i < sizeof(k_table) / sizeof(k_table[0]); ++i) {
        if (strcmp(code, k_table[i].name) == 0) {
            return k_table[i].keycode;
        }
    }
    return 0;
}

/* Press or release the modifiers the browser reports, without touching keys
 * the user holds on the Deck itself. */
static void apply_mod_hint(tr_input_t *in, uint8_t mods) {
    struct {
        uint8_t  bit;
        uint16_t key;
        uint16_t alt_key;
    } map[4] = {
        { TR_MOD_SHIFT, KEY_LEFTSHIFT, KEY_RIGHTSHIFT },
        { TR_MOD_CTRL,  KEY_LEFTCTRL,  KEY_RIGHTCTRL  },
        { TR_MOD_ALT,   KEY_LEFTALT,   KEY_RIGHTALT   },
        { TR_MOD_META,  KEY_LEFTMETA,  KEY_RIGHTMETA  },
    };

    for (size_t i = 0; i < 4; ++i) {
        bool want = (mods & map[i].bit) != 0;
        bool physical = key_bit_get(in->pressed_keys, map[i].key) ||
                        key_bit_get(in->pressed_keys, map[i].alt_key);
        bool synthetic = (in->syn_mods & map[i].bit) != 0;

        if (want && !physical && !synthetic) {
            emit_event(in->kbd_fd, EV_KEY, map[i].key, 1);
            in->syn_mods |= map[i].bit;
        } else if (!want && synthetic) {
            emit_event(in->kbd_fd, EV_KEY, map[i].key, 0);
            in->syn_mods &= ~map[i].bit;
        }
    }
}

static void screensaver_release(tr_input_t *in) {
    if (in->screensaver_bus && in->inhibited) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        (void)sd_bus_call_method(in->screensaver_bus,
                                 "org.freedesktop.ScreenSaver",
                                 "/org/freedesktop/ScreenSaver",
                                 "org.freedesktop.ScreenSaver",
                                 "UnInhibit", &err, &reply, "u",
                                 in->inhibit_cookie);
        if (reply) sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        in->inhibited = false;
        in->inhibit_cookie = 0;
    }
}

static void screensaver_inhibit(tr_input_t *in) {
    if (in->inhibited) {
        return;
    }
    if (!in->screensaver_bus) {
        if (sd_bus_open_user(&in->screensaver_bus) < 0) {
            in->screensaver_bus = NULL;
            return;
        }
    }
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    uint32_t cookie = 0;
    int r = sd_bus_call_method(in->screensaver_bus,
                               "org.freedesktop.ScreenSaver",
                               "/org/freedesktop/ScreenSaver",
                               "org.freedesktop.ScreenSaver",
                               "Inhibit", &err, &reply, "ss",
                               "tailremote", "Remote desktop session active");
    if (r >= 0 && reply && sd_bus_message_read(reply, "u", &cookie) >= 0) {
        in->inhibited = true;
        in->inhibit_cookie = cookie;
    }
    if (reply) sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

tr_input_t *tr_input_create(void) {
    return tr_input_create_for_display(NULL);
}

tr_input_t *tr_input_create_for_display(const char *display_id) {
    tr_input_t *in = (tr_input_t *)calloc(1, sizeof(*in));
    if (!in) {
        return NULL;
    }
    pthread_mutex_init(&in->lock, NULL);
    in->ptr_fd = -1;
    in->kbd_fd = -1;
    if (display_id && display_id[0]) {
        snprintf(in->display_id, sizeof(in->display_id), "%s", display_id);
    }
    return in;
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    snprintf(in->display_id, sizeof(in->display_id), "%s",
             (display_id && display_id[0]) ? display_id : "");
    in->geom_refresh_ms = 0;
    pthread_mutex_unlock(&in->lock);
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    release_all_locked(in);
    screensaver_release(in);
    if (in->ptr_fd >= 0) {
        (void)ioctl(in->ptr_fd, UI_DEV_DESTROY);
        close(in->ptr_fd);
        in->ptr_fd = -1;
    }
    if (in->kbd_fd >= 0) {
        (void)ioctl(in->kbd_fd, UI_DEV_DESTROY);
        close(in->kbd_fd);
        in->kbd_fd = -1;
    }
    pthread_mutex_unlock(&in->lock);

    if (in->screensaver_bus) {
        sd_bus_flush_close_unref(in->screensaver_bus);
        in->screensaver_bus = NULL;
    }
    pthread_mutex_destroy(&in->lock);
    free(in);
}

void tr_input_mouse_move(tr_input_t *in, double norm_x, double norm_y) {
    if (!in) {
        return;
    }
    if (!isfinite(norm_x)) norm_x = 0.0;
    if (!isfinite(norm_y)) norm_y = 0.0;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;

    pthread_mutex_lock(&in->lock);
    ensure_devices(in);
    if (in->ptr_fd >= 0) {
        refresh_geometry(in);
        double total_w = (double)(in->bx1 - in->bx0);
        double total_h = (double)(in->by1 - in->by0);
        double disp_w = in->have_disp ? (double)in->disp.width : total_w;
        double disp_h = in->have_disp ? (double)in->disp.height : total_h;
        double disp_x = in->have_disp ? (double)in->disp.x : 0.0;
        double disp_y = in->have_disp ? (double)in->disp.y : 0.0;
        if (total_w <= 0.0) total_w = disp_w > 0.0 ? disp_w : 1.0;
        if (total_h <= 0.0) total_h = disp_h > 0.0 ? disp_h : 1.0;
        if (disp_w <= 0.0) disp_w = total_w;
        if (disp_h <= 0.0) disp_h = total_h;

        double x = (disp_x - (double)in->bx0) + norm_x * disp_w;
        double y = (disp_y - (double)in->by0) + norm_y * disp_h;

        emit_event(in->ptr_fd, EV_ABS, ABS_X, clamp_abs(x / total_w * (double)TR_ABS_MAX));
        emit_event(in->ptr_fd, EV_ABS, ABS_Y, clamp_abs(y / total_h * (double)TR_ABS_MAX));
        emit_syn(in->ptr_fd);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    if (!in || button_index > 4u) {
        return;
    }
    static const uint16_t k_buttons[5] = {
        BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA,
    };

    pthread_mutex_lock(&in->lock);
    ensure_devices(in);
    if (in->ptr_fd >= 0) {
        const uint32_t bit = 1u << button_index;
        if (down) {
            in->held_buttons |= bit;
        } else {
            in->held_buttons &= ~bit;
        }
        emit_event(in->ptr_fd, EV_KEY, k_buttons[button_index], down ? 1 : 0);
        emit_syn(in->ptr_fd);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in) {
        return;
    }
    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) {
        return;
    }
    if (dx < -10000.0) dx = -10000.0;
    if (dx >  10000.0) dx =  10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy >  10000.0) dy =  10000.0;

    pthread_mutex_lock(&in->lock);
    ensure_devices(in);
    if (in->ptr_fd >= 0) {
        in->wheel_y += dy;
        in->wheel_x += dx;
        int steps_y = (int)in->wheel_y;
        int steps_x = (int)in->wheel_x;
        if (steps_y != 0) {
            in->wheel_y -= (double)steps_y;
            emit_event(in->ptr_fd, EV_REL, REL_WHEEL, steps_y);
        }
        if (steps_x != 0) {
            in->wheel_x -= (double)steps_x;
            emit_event(in->ptr_fd, EV_REL, REL_HWHEEL, steps_x);
        }
        emit_syn(in->ptr_fd);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in || !dom_code) {
        return;
    }
    uint32_t code = dom_code_to_evdev(dom_code);
    if (code == 0) {
        return;
    }

    pthread_mutex_lock(&in->lock);
    ensure_devices(in);
    if (in->kbd_fd >= 0) {
        if (down && !key_bit_get(in->pressed_keys, code)) {
            apply_mod_hint(in, mods);
        }
        key_bit_set(in->pressed_keys, code, down);
        emit_event(in->kbd_fd, EV_KEY, (uint16_t)code, down ? 1 : 0);
        emit_syn(in->kbd_fd);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_release_all(tr_input_t *in) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    ensure_devices(in);
    release_all_locked(in);
    pthread_mutex_unlock(&in->lock);
}

void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    if (active) {
        screensaver_inhibit(in);
    } else {
        screensaver_release(in);
    }
    pthread_mutex_unlock(&in->lock);
}
