/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vdminipanel — Pure-C / FBInk ultra-fast native status bar & quick control
 * overlay panel for VeraDroid Mini (MINI_NATIVE_PANEL=1).
 *
 * Zero JVM RAM, 0ms open, zero external font dependencies.
 *
 * Usage:
 *   vdminipanel statusbar [--height <20..48>] [--invert] [--no-refresh]
 *   vdminipanel panel --touch <evdev> --cmd-fifo <fifo> [--timeout <sec>] [--no-restore]
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fbink.h"
#include "cover_sqlite.h"
#include "stb_impl.h"
#include "third_party/crypto/sha256.h"

#define DEFAULT_BAR_HEIGHT   28
#define DEFAULT_TIMEOUT_SEC  30
#define BORDER_PX            4
#define BTN_BORDER_PX        3

static volatile sig_atomic_t g_stop = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void install_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static bool read_small_file(const char *path, char *buf, size_t bufsz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n;
    do {
        n = read(fd, buf, bufsz - 1);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    return true;
}

static int read_battery(bool *charging_out) {
    if (charging_out) *charging_out = false;

    DIR *dir = opendir("/sys/class/power_supply");
    if (!dir) return -1;

    int fallback_cap = -1;
    bool fallback_chg = false;
    int best_cap = -1;
    bool best_chg = false;

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;

        char path[256];
        char val[64];

        int len = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/capacity", de->d_name);
        if (len <= 0 || (size_t)len >= sizeof(path)) continue;
        if (!read_small_file(path, val, sizeof(val))) continue;

        char *endp = NULL;
        long cap = strtol(val, &endp, 10);
        if (endp == val || cap < 0 || cap > 100) continue;

        bool is_chg = false;
        len = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/status", de->d_name);
        if (len > 0 && (size_t)len < sizeof(path) && read_small_file(path, val, sizeof(val))) {
            if (strncmp(val, "Charging", 8) == 0) {
                is_chg = true;
            }
        }

        bool is_bat_type = false;
        len = snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type", de->d_name);
        if (len > 0 && (size_t)len < sizeof(path) && read_small_file(path, val, sizeof(val))) {
            if (strcmp(val, "Battery") == 0) {
                is_bat_type = true;
            }
        }

        if (is_bat_type) {
            best_cap = (int)cap;
            best_chg = is_chg;
            break;
        }
        if (fallback_cap < 0) {
            fallback_cap = (int)cap;
            fallback_chg = is_chg;
        }
    }
    closedir(dir);

    if (best_cap >= 0) {
        if (charging_out) *charging_out = best_chg;
        return best_cap;
    }
    if (fallback_cap >= 0) {
        if (charging_out) *charging_out = fallback_chg;
        return fallback_cap;
    }
    return -1;
}

static void format_time_str(char *buf, size_t bufsz) {
    time_t now = time(NULL);
    struct tm tmv;
    if (localtime_r(&now, &tmv) != NULL) {
        snprintf(buf, bufsz, "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    } else {
        snprintf(buf, bufsz, "--:--");
    }
}

static void format_battery_str(char *buf, size_t bufsz) {
    bool chg = false;
    int cap = read_battery(&chg);
    if (cap >= 0) {
        snprintf(buf, bufsz, "BAT %d%%%s", cap, chg ? "+" : "");
    } else {
        snprintf(buf, bufsz, "BAT --%%");
    }
}

static void draw_rect_solid(int fbfd, const FBInkConfig *base_cfg,
                            uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                            uint8_t gray) {
    if (w == 0 || h == 0) return;
    FBInkConfig c = *base_cfg;
    c.no_refresh = true;
    c.is_inverted = false;
    FBInkRect r = { x, y, w, h };
    fbink_fill_rect_gray(fbfd, &c, &r, false, gray);
}

static void draw_rect_border(int fbfd, const FBInkConfig *base_cfg,
                             uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                             uint16_t thickness, uint8_t gray) {
    if (w == 0 || h == 0 || thickness == 0) return;
    if (thickness * 2U >= w || thickness * 2U >= h) {
        draw_rect_solid(fbfd, base_cfg, x, y, w, h, gray);
        return;
    }
    draw_rect_solid(fbfd, base_cfg, x, y, w, thickness, gray);
    draw_rect_solid(fbfd, base_cfg, x, (uint16_t)(y + h - thickness), w, thickness, gray);
    draw_rect_solid(fbfd, base_cfg, x, (uint16_t)(y + thickness), thickness,
                    (uint16_t)(h - 2U * thickness), gray);
    draw_rect_solid(fbfd, base_cfg, (uint16_t)(x + w - thickness), (uint16_t)(y + thickness),
                    thickness, (uint16_t)(h - 2U * thickness), gray);
}

static void draw_text_px(int fbfd, const FBInkConfig *base_cfg,
                         int x, int y, const char *text, bool white_on_black) {
    if (!text || !text[0]) return;
    FBInkConfig c = *base_cfg;
    c.row = 0;
    c.col = 0;
    c.hoffset = (short int)(x < 0 ? 0 : x);
    c.voffset = (short int)(y < 0 ? 0 : y);
    c.no_viewport = true;
    c.no_refresh = true;
    c.is_bgless = true;
    c.is_inverted = false;
    c.fg_color = white_on_black ? FG_WHITE : FG_BLACK;
    c.bg_color = white_on_black ? BG_BLACK : BG_WHITE;
    fbink_update_pen_colors(&c);
    fbink_print(fbfd, text, &c);
}

static int cmd_statusbar(int argc, char **argv) {
    int bar_h = DEFAULT_BAR_HEIGHT;
    bool invert = false;
    bool no_refresh = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            int v = (int)strtol(argv[++i], NULL, 10);
            if (v >= 20 && v <= 48) bar_h = v;
        } else if (strcmp(argv[i], "--invert") == 0) {
            invert = true;
        } else if (strcmp(argv[i], "--no-refresh") == 0) {
            no_refresh = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: vdminipanel statusbar [--height <20..48>] [--invert] [--no-refresh]\n");
            return 0;
        } else {
            fprintf(stderr, "vdminipanel statusbar: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    int fbfd = fbink_open();
    if (fbfd < 0) {
        fprintf(stderr, "vdminipanel: fbink_open failed\n");
        return 1;
    }

    FBInkConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.is_quiet = true;
    cfg.no_viewport = true;
    cfg.fontname = TERMINUSB;
    cfg.fontmult = 1;
    cfg.fg_color = invert ? FG_WHITE : FG_BLACK;
    cfg.bg_color = invert ? BG_BLACK : BG_WHITE;

    if (fbink_init(fbfd, &cfg) < 0) {
        fprintf(stderr, "vdminipanel: fbink_init failed\n");
        fbink_close(fbfd);
        return 1;
    }

    FBInkState st;
    fbink_get_state(&cfg, &st);
    uint16_t vw = (uint16_t)st.view_width;
    if (vw < 160) vw = 600;
    uint16_t bh = (uint16_t)bar_h;

    uint8_t bg_gray = invert ? 0x00 : 0xFF;
    uint8_t rule_gray = invert ? 0xFF : 0x00;

    draw_rect_solid(fbfd, &cfg, 0, 0, vw, bh, bg_gray);
    draw_rect_solid(fbfd, &cfg, 0, (uint16_t)(bh - 2), vw, 2, rule_gray);

    char time_buf[16];
    char bat_buf[32];
    format_time_str(time_buf, sizeof(time_buf));
    format_battery_str(bat_buf, sizeof(bat_buf));

    int text_y = ((int)(bh - 2) - (int)st.font_h) / 2;
    if (text_y < 1) text_y = 1;

    int pad_x = 16;
    draw_text_px(fbfd, &cfg, pad_x, text_y, time_buf, invert);

    int bat_w = (int)strlen(bat_buf) * (int)st.font_w;
    int bat_x = (int)vw - pad_x - bat_w;
    if (bat_x < pad_x + 80) bat_x = pad_x + 80;
    draw_text_px(fbfd, &cfg, bat_x, text_y, bat_buf, invert);

    if (!no_refresh) {
        FBInkConfig rcfg = cfg;
        rcfg.no_refresh = false;
        rcfg.wfm_mode = WFM_DU;
        FBInkRect r = { 0, 0, vw, bh };
        fbink_refresh_rect(fbfd, &r, &rcfg);
    }

    fbink_close(fbfd);
    return 0;
}

typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    const char *label;
    const char *ascii_label;
    const char *cmd; /* NULL means close panel without writing FIFO */
    uint8_t fill_gray;
} PanelButton;

static bool g_ot_cjk_ready = false;

static bool init_cjk_ot_font(void) {
    static const char *const font_paths[] = {
        "/usr/java/lib/fonts/STHeitiMedium.ttf",
        "/usr/java/lib/fonts/STSongMedium.ttf",
        "/usr/java/lib/fonts/MHeiM18030_E.ttf",
        "/usr/java/lib/fonts/MYingHei_18030_C-Medium.ttf",
        "/mnt/base-us/system/veradroid-mini/rootfs/system/fonts/DroidSansFallback.ttf",
        "/mnt/base-us/system/veradroid-mini/rootfs/system/fonts/NotoSansCJK-Regular.ttc",
    };
    for (size_t i = 0; i < sizeof(font_paths) / sizeof(font_paths[0]); i++) {
        if (access(font_paths[i], R_OK) != 0) continue;
        if (fbink_add_ot_font(font_paths[i], FNT_REGULAR) == EXIT_SUCCESS) {
            g_ot_cjk_ready = true;
            return true;
        }
    }
    g_ot_cjk_ready = false;
    return false;
}

static bool draw_ot_text_box(int fbfd, const FBInkConfig *base_cfg, uint16_t vw,
                             uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                             uint16_t px_size, const char *utf8,
                             bool white_on_black, bool centered) {
    FBInkConfig c = *base_cfg;
    c.no_refresh = true;
    c.is_bgless = true;
    c.is_inverted = false;
    c.fg_color = white_on_black ? FG_WHITE : FG_BLACK;
    c.bg_color = white_on_black ? BG_BLACK : BG_WHITE;
    /* CRITICAL: fbink_print_ot() reads global penFGColor/penBGColor updated by
     * fbink_update_pen_colors(). Without this call, a prior white-on-black header
     * draw leaves penFGColor=WHITE, rendering white text on white buttons! */
    fbink_update_pen_colors(&c);

    FBInkOTConfig ot;
    memset(&ot, 0, sizeof(ot));
    ot.size_px = px_size;
    int top_y = (int)y + ((int)h - (int)px_size) / 2;
    if (top_y < 0) top_y = 0;
    ot.margins.top = (short int)top_y;
    ot.margins.left = (short int)x;
    int right_m = (int)vw - ((int)x + (int)w);
    if (right_m < 0) right_m = 0;
    ot.margins.right = (short int)right_m;
    ot.margins.bottom = 0;

    /* 居中（2026-12-08）：FBInk 的 is_centered 在按钮框里不生效，字贴着左边框。先 compute_only 量出文字宽度，
     * 再把左边距设成 x + (w - 宽度) / 2 画（align: 0 左 / 1 居中 / 2 右）。量不出来时按原样左对齐。 */
    int align = centered ? 1 : 0;
    if (white_on_black && !centered && x > vw / 3U) align = 2;   /* 顶栏右半边的时间电量：右对齐 */
    if (align) {
        FBInkOTConfig m = ot;
        FBInkOTFit fit;
        memset(&fit, 0, sizeof(fit));
        m.compute_only = true;
        if (fbink_print_ot(fbfd, utf8, &m, &c, &fit) >= 0 && fit.bbox.width > 0 && fit.bbox.width < w) {
            int lx = align == 1 ? (int)x + ((int)w - (int)fit.bbox.width) / 2 : (int)x + (int)w - (int)fit.bbox.width;
            ot.margins.left = (short int)lx;
            right_m = (int)vw - (lx + (int)fit.bbox.width) - 2;
            ot.margins.right = (short int)(right_m < 0 ? 0 : right_m);
        }
    }

    int rc = fbink_print_ot(fbfd, utf8, &ot, &c, NULL);
    return (rc >= 0);
}

static void draw_button(int fbfd, const FBInkConfig *cfg, const FBInkState *st,
                        const PanelButton *btn, bool pressed) {
    uint8_t fill = pressed ? 0x00 : btn->fill_gray;
    draw_rect_solid(fbfd, cfg, btn->x, btn->y, btn->w, btn->h, fill);
    draw_rect_border(fbfd, cfg, btn->x, btn->y, btn->w, btn->h, BTN_BORDER_PX, 0x00);

    if (g_ot_cjk_ready) {
        uint16_t vw = (uint16_t)(st->view_width > 0 ? st->view_width : 600);
        uint16_t px = (uint16_t)((btn->h * 38U) / 100U);
        if (px < 20) px = 20;
        if (px > 34) px = 34;
        if (draw_ot_text_box(fbfd, cfg, vw, btn->x, btn->y, btn->w, btn->h, px,
                             btn->label, pressed, true)) {
            return;
        }
    }

    const char *fallback = (btn->ascii_label && btn->ascii_label[0]) ? btn->ascii_label : btn->label;
    int text_w = (int)strlen(fallback) * (int)st->font_w;
    int tx = (int)btn->x + ((int)btn->w - text_w) / 2;
    int ty = (int)btn->y + ((int)btn->h - (int)st->font_h) / 2;
    draw_text_px(fbfd, cfg, tx, ty, fallback, pressed);
}

static bool write_cmd_fifo(const char *fifo_path, const char *cmd) {
    if (!fifo_path || !fifo_path[0] || !cmd || !cmd[0]) return false;

    int fd = open(fifo_path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "vdminipanel: cannot open cmd fifo '%s': %s\n",
                fifo_path, strerror(errno));
        return false;
    }

    char line[128];
    int len = snprintf(line, sizeof(line), "%s\n", cmd);
    if (len <= 0 || (size_t)len >= sizeof(line)) {
        close(fd);
        return false;
    }

    size_t off = 0;
    while (off < (size_t)len) {
        ssize_t n = write(fd, line + off, (size_t)len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "vdminipanel: write to '%s' failed: %s\n",
                    fifo_path, strerror(errno));
            close(fd);
            return false;
        }
        off += (size_t)n;
    }

    close(fd);
    return true;
}

typedef struct {
    int min_x, max_x;
    int min_y, max_y;
    bool valid;
} AxisRange;

static void query_abs_range(int fd, unsigned int code_x, unsigned int code_y, AxisRange *out) {
    struct input_absinfo ax, ay;
    memset(out, 0, sizeof(*out));
    if (ioctl(fd, EVIOCGABS(code_x), &ax) == 0 &&
        ioctl(fd, EVIOCGABS(code_y), &ay) == 0 &&
        ax.maximum > ax.minimum && ay.maximum > ay.minimum) {
        out->min_x = ax.minimum;
        out->max_x = ax.maximum;
        out->min_y = ay.minimum;
        out->max_y = ay.maximum;
        out->valid = true;
    }
}

static int scale_coord(int val, int min_v, int max_v, int screen_max) {
    if (max_v <= min_v) {
        if (val < 0) return 0;
        if (val >= screen_max) return screen_max - 1;
        return val;
    }
    int64_t num = (int64_t)(val - min_v) * (int64_t)(screen_max - 1);
    int64_t den = (int64_t)(max_v - min_v);
    int res = (int)(num / den);
    if (res < 0) res = 0;
    if (res >= screen_max) res = screen_max - 1;
    return res;
}

/*
 * Wait for a single touch tap (press + release) on touch_path, up to timeout_sec.
 * Supports MT Protocol B, MT Protocol A, and Single-Touch (ABS_X/Y + BTN_TOUCH).
 * Returns true if a tap was captured and writes screen-space (x, y) to *out_x / *out_y.
 */
static bool wait_single_tap_fd(int tfd, int timeout_sec,
                               int view_w, int view_h, int *out_x, int *out_y) {
    int64_t deadline = monotonic_ms() + (int64_t)timeout_sec * 1000LL;

    if (tfd < 0) {
        /* No touch device specified: simply idle until timeout or signal */
        while (!g_stop) {
            int64_t rem = deadline - monotonic_ms();
            if (rem <= 0) break;
            struct timespec ts;
            ts.tv_sec = (time_t)(rem / 1000LL);
            ts.tv_nsec = (long)((rem % 1000LL) * 1000000L);
            if (ts.tv_sec > 1) {
                ts.tv_sec = 1;
                ts.tv_nsec = 0;
            }
            nanosleep(&ts, NULL);
        }
        return false;
    }

    AxisRange mt_range, st_range;
    query_abs_range(tfd, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, &mt_range);
    query_abs_range(tfd, ABS_X, ABS_Y, &st_range);

    /* Drain any stale buffered events before waiting */
    struct input_event evs[32];
    while (read(tfd, evs, sizeof(evs)) > 0) {
        /* discard */
    }

    int cur_x = 0, cur_y = 0;
    int cur_slot = 0;
    bool has_x = false, has_y = false;
    bool is_mt = false;
    bool down = false;
    bool was_down = false;
    bool mt_a_seen = false;
    bool mt_a_frame_contact = false;
    bool got_tap = false;

    while (!g_stop && !got_tap) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) break;

        struct pollfd pfd;
        pfd.fd = tfd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int wait_ms = (rem > 250) ? 250 : (int)rem;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            continue;
        }

        ssize_t n = read(tfd, evs, sizeof(evs));
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            break;
        }
        if (n == 0) {
            break;
        }
        size_t count = (size_t)n / sizeof(struct input_event);
        for (size_t i = 0; i < count; i++) {
            const struct input_event *e = &evs[i];
            if (e->type == EV_ABS) {
                switch (e->code) {
                case ABS_MT_SLOT:
                    is_mt = true;
                    cur_slot = e->value;
                    break;
                case ABS_MT_POSITION_X:
                    is_mt = true;
                    if (cur_slot == 0) {
                        cur_x = e->value;
                        has_x = true;
                        mt_a_frame_contact = true;
                    }
                    break;
                case ABS_MT_POSITION_Y:
                    is_mt = true;
                    if (cur_slot == 0) {
                        cur_y = e->value;
                        has_y = true;
                        mt_a_frame_contact = true;
                    }
                    break;
                case ABS_MT_TRACKING_ID:
                    is_mt = true;
                    if (cur_slot == 0) {
                        if (e->value >= 0) {
                            down = true;
                            was_down = true;
                            deadline = monotonic_ms() + (int64_t)timeout_sec * 1000LL;
                        } else {
                            down = false;
                        }
                    }
                    break;
                case ABS_X:
                    if (!is_mt) {
                        cur_x = e->value;
                        has_x = true;
                    }
                    break;
                case ABS_Y:
                    if (!is_mt) {
                        cur_y = e->value;
                        has_y = true;
                    }
                    break;
                default:
                    break;
                }
            } else if (e->type == EV_KEY && e->code == BTN_TOUCH) {
                if (e->value != 0) {
                    down = true;
                    was_down = true;
                    deadline = monotonic_ms() + (int64_t)timeout_sec * 1000LL;
                } else {
                    down = false;
                }
            } else if (e->type == EV_SYN) {
                if (e->code == SYN_MT_REPORT) {
                    mt_a_seen = true;
                    if (mt_a_frame_contact) {
                        down = true;
                        was_down = true;
                    }
                } else if (e->code == SYN_REPORT) {
                    if (mt_a_seen && !mt_a_frame_contact) {
                        down = false;
                    }
                    mt_a_frame_contact = false;

                    if (was_down && !down && has_x && has_y) {
                        const AxisRange *rng = (is_mt && mt_range.valid)
                                                   ? &mt_range
                                                   : (st_range.valid ? &st_range : NULL);
                        if (rng) {
                            *out_x = scale_coord(cur_x, rng->min_x, rng->max_x, view_w);
                            *out_y = scale_coord(cur_y, rng->min_y, rng->max_y, view_h);
                        } else {
                            *out_x = scale_coord(cur_x, 0, 0, view_w);
                            *out_y = scale_coord(cur_y, 0, 0, view_h);
                        }
                        got_tap = true;
                        break;
                    }
                }
            }
        }
    }

    return got_tap;
}

static bool detect_wifi_on(void) {
    /* Primary: host-maintained status file (wifi=1 / wifi=0) */
    static const char *const st_paths[] = {
        "/dev/shm/veradroid-mini/kfb/status",
        "/dev/kfb/status",
    };
    for (size_t i = 0; i < sizeof(st_paths) / sizeof(st_paths[0]); i++) {
        FILE *fp = fopen(st_paths[i], "r");
        if (!fp) continue;
        char line[128];
        while (fgets(line, sizeof(line), fp) != NULL) {
            if (strncmp(line, "wifi=", 5) == 0) {
                bool on = (line[5] == '1');
                fclose(fp);
                return on;
            }
        }
        fclose(fp);
    }
    /* Fallback: sysfs wireless interface operstate */
    static const char *const ifaces[] = { "wlan0", "mlan0" };
    for (size_t i = 0; i < sizeof(ifaces) / sizeof(ifaces[0]); i++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/class/net/%s/operstate", ifaces[i]);
        FILE *fp = fopen(p, "r");
        if (!fp) continue;
        char buf[32];
        bool up = (fgets(buf, sizeof(buf), fp) != NULL && strncmp(buf, "up", 2) == 0);
        fclose(fp);
        if (up) return true;
    }
    return false;
}

static int cmd_panel(int argc, char **argv) {
    const char *touch_path = NULL;
    const char *cmd_fifo = NULL;
    int timeout_sec = DEFAULT_TIMEOUT_SEC;
    bool no_restore = false;
    bool require_grab = false;
    bool has_warm = false;   /* --warm: the Kindle has an adjustable warm light, add a 暖光 -/+ row */

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--touch") == 0 && i + 1 < argc) {
            touch_path = argv[++i];
        } else if (strcmp(argv[i], "--cmd-fifo") == 0 && i + 1 < argc) {
            cmd_fifo = argv[++i];
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            int v = (int)strtol(argv[++i], NULL, 10);
            if (v >= 1 && v <= 300) timeout_sec = (v == 15) ? DEFAULT_TIMEOUT_SEC : v;
        } else if (strcmp(argv[i], "--no-restore") == 0) {
            no_restore = true;
        } else if (strcmp(argv[i], "--require-grab") == 0) {
            require_grab = true;
        } else if (strcmp(argv[i], "--warm") == 0) {
            has_warm = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: vdminipanel panel --touch <evdev> --cmd-fifo <fifo> "
                   "[--timeout <sec>] [--no-restore] [--require-grab] [--warm]\n");
            return 0;
        } else {
            fprintf(stderr, "vdminipanel panel: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    /* Acquire touch device + EVIOCGRAB BEFORE drawing to fb0 so taps never pass through */
    int tfd = -1;
    bool grabbed = false;
    if (touch_path && touch_path[0]) {
        tfd = open(touch_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (tfd < 0) {
            fprintf(stderr, "vdminipanel: cannot open touch '%s': %s\n",
                    touch_path, strerror(errno));
            if (require_grab) return 3;
        } else {
            grabbed = (ioctl(tfd, EVIOCGRAB, (void *)1) == 0);
            if (!grabbed) {
                fprintf(stderr, "vdminipanel: EVIOCGRAB failed on '%s': %s\n",
                        touch_path, strerror(errno));
                if (require_grab) {
                    close(tfd);
                    return 3;
                }
            }
        }
    } else if (require_grab) {
        fprintf(stderr, "vdminipanel: --require-grab set but no --touch device\n");
        return 3;
    }

    int fbfd = fbink_open();
    if (fbfd < 0) {
        fprintf(stderr, "vdminipanel: fbink_open failed\n");
        if (tfd >= 0) {
            if (grabbed) ioctl(tfd, EVIOCGRAB, (void *)0);
            close(tfd);
        }
        return 1;
    }

    FBInkConfig probe_cfg;
    memset(&probe_cfg, 0, sizeof(probe_cfg));
    probe_cfg.is_quiet = true;
    probe_cfg.no_viewport = true;
    probe_cfg.fontname = TERMINUSB;
    probe_cfg.fontmult = 1;

    if (fbink_init(fbfd, &probe_cfg) < 0) {
        fprintf(stderr, "vdminipanel: fbink_init failed\n");
        fbink_close(fbfd);
        if (tfd >= 0) {
            if (grabbed) ioctl(tfd, EVIOCGRAB, (void *)0);
            close(tfd);
        }
        return 1;
    }

    FBInkState st;
    fbink_get_state(&probe_cfg, &st);
    uint16_t vw = (uint16_t)st.view_width;
    uint16_t vh = (uint16_t)st.view_height;
    if (vw < 300) vw = 600;
    if (vh < 400) vh = 800;

    /* Pick crisp native bitmap font based on screen width */
    FBInkConfig cfg = probe_cfg;
    if (vw >= 900) {
        cfg.fontname = SPLEEN; /* 16x32 native */
        cfg.fontmult = 1;
    } else {
        cfg.fontname = TERMINUSB; /* 8x16 native */
        cfg.fontmult = 1;
    }
    if (fbink_init(fbfd, &cfg) < 0) {
        fprintf(stderr, "vdminipanel: fbink_init (panel font) failed\n");
        fbink_close(fbfd);
        if (tfd >= 0) {
            if (grabbed) ioctl(tfd, EVIOCGRAB, (void *)0);
            close(tfd);
        }
        return 1;
    }
    fbink_get_state(&cfg, &st);

    /* Compute responsive centered panel geometry (landscape-safe btn_h/panel_h clamp) */
    uint16_t panel_w = (uint16_t)((vw * 82U) / 100U);
    if (panel_w > 760) panel_w = 760;
    if (panel_w > vw - 20) panel_w = (uint16_t)(vw - 20);

    uint16_t btn_h = (uint16_t)(vh / 14U);
    if (btn_h < 68) btn_h = 68;
    if (btn_h > 112) btn_h = 112;

    uint16_t hdr_h = (uint16_t)((btn_h * 68U) / 100U);
    if (hdr_h < st.font_h + 18U) hdr_h = (uint16_t)(st.font_h + 18U);

    uint16_t pad = (uint16_t)(panel_w / 28U);
    if (pad < 14) pad = 14;
    uint16_t gap = (uint16_t)((pad * 2U) / 3U);
    if (gap < 10) gap = 10;

    const unsigned rows = has_warm ? 6U : 5U;   /* + 反色 / 关闭（#184） */
    uint16_t max_panel_h = (vh > 20U) ? (uint16_t)(vh - 20U) : vh;
    uint32_t needed_h = (uint32_t)hdr_h + 2U * pad + rows * btn_h + (rows - 1U) * gap;
    if (needed_h > max_panel_h) {
        if (pad > 10) pad = 10;
        if (gap > 6) gap = 6;
        uint32_t overhead = (uint32_t)hdr_h + 2U * pad + (rows - 1U) * gap;
        if (max_panel_h > overhead + rows * 32U) {
            btn_h = (uint16_t)((max_panel_h - overhead) / rows);
        } else {
            hdr_h = (uint16_t)(st.font_h + 10U);
            overhead = (uint32_t)hdr_h + 2U * pad + (rows - 1U) * gap;
            btn_h = (max_panel_h > overhead) ? (uint16_t)((max_panel_h - overhead) / rows) : 32U;
        }
    }
    uint16_t panel_h = (uint16_t)(hdr_h + 2U * pad + rows * btn_h + (rows - 1U) * gap);
    if (panel_h > max_panel_h) panel_h = max_panel_h;

    uint16_t panel_x = (uint16_t)((vw - panel_w) / 2U);
    uint16_t panel_y = (uint16_t)((vh - panel_h) / 2U);
    FBInkRect panel_rect = { panel_x, panel_y, panel_w, panel_h };

    /* Save underlying framebuffer region for clean restore on close */
    FBInkDump saved_bg;
    memset(&saved_bg, 0, sizeof(saved_bg));
    bool has_dump = false;
    if (!no_restore) {
        if (fbink_rect_dump(fbfd, &panel_rect, &saved_bg) == EXIT_SUCCESS) {
            has_dump = true;
        }
    }

    /* Draw panel background, thick outer border, and inverted header bar */
    draw_rect_solid(fbfd, &cfg, panel_x, panel_y, panel_w, panel_h, 0xFF);
    draw_rect_solid(fbfd, &cfg, panel_x, panel_y, panel_w, hdr_h, 0x00);
    draw_rect_border(fbfd, &cfg, panel_x, panel_y, panel_w, panel_h, BORDER_PX, 0x00);

    char time_buf[16];
    char bat_buf[32];
    char hdr_right[64];
    format_time_str(time_buf, sizeof(time_buf));
    format_battery_str(bat_buf, sizeof(bat_buf));
    snprintf(hdr_right, sizeof(hdr_right), "%s  %s", time_buf, bat_buf);

    bool has_cjk = init_cjk_ot_font();

    int hdr_ty = (int)panel_y + ((int)hdr_h - (int)st.font_h) / 2;
    if (has_cjk) {
        uint16_t hdr_px = (uint16_t)((hdr_h * 46U) / 100U);
        if (hdr_px < 18) hdr_px = 18;
        if (hdr_px > 30) hdr_px = 30;
        if (!draw_ot_text_box(fbfd, &cfg, vw, (uint16_t)(panel_x + pad), panel_y,
                              (uint16_t)(panel_w / 2U), hdr_h, hdr_px,
                              "极速控制面板", true, false)) {
            draw_text_px(fbfd, &cfg, (int)panel_x + (int)pad, hdr_ty, "VeraDroid Panel", true);
        }
    } else {
        draw_text_px(fbfd, &cfg, (int)panel_x + (int)pad, hdr_ty, "VeraDroid Panel", true);
    }
    int hr_w = (int)strlen(hdr_right) * (int)st.font_w;
    int hr_x = (int)panel_x + (int)panel_w - (int)pad - hr_w;
    bool hr_done = false;
    if (has_cjk) {
        /* 顶栏右边用中文：“18:30  电量 85%”（充电中加“充电中”）。以前是点阵字体的 “BAT 85%”（用户：面板怎么是英文） */
        char hdr_cn[64];
        bool chg = false;
        int cap = read_battery(&chg);
        if (cap >= 0) snprintf(hdr_cn, sizeof(hdr_cn), "%s  电量 %d%%%s", time_buf, cap, chg ? " 充电中" : "");
        else snprintf(hdr_cn, sizeof(hdr_cn), "%s", time_buf);
        uint16_t hr_px = (uint16_t)((hdr_h * 40U) / 100U);
        if (hr_px < 16) hr_px = 16;
        if (hr_px > 26) hr_px = 26;
        uint16_t half = (uint16_t)(panel_w / 2U);
        hr_done = draw_ot_text_box(fbfd, &cfg, vw, (uint16_t)(panel_x + half), panel_y,
                                   (uint16_t)(half - pad), hdr_h, hr_px, hdr_cn, true, false);
    }
    if (!hr_done && hr_x > (int)panel_x + (int)pad + 12 * (int)st.font_w) {
        draw_text_px(fbfd, &cfg, hr_x, hdr_ty, hdr_right, true);
    }

    /* Build 2-column button grid (5 rows x 2 cols = 10 buttons, 12 with warmth; tap outside closes) */
    bool wifi_on = detect_wifi_on();
    uint16_t col_w = (uint16_t)((panel_w - 2U * pad - gap) / 2U);
    uint16_t x0 = (uint16_t)(panel_x + pad);
    uint16_t x1 = (uint16_t)(x0 + col_w + gap);
    uint16_t y0 = (uint16_t)(panel_y + hdr_h + pad);
    uint16_t y1 = (uint16_t)(y0 + btn_h + gap);
    uint16_t y2 = (uint16_t)(y1 + btn_h + gap);
    uint16_t y3 = (uint16_t)(y2 + btn_h + gap);
    uint16_t y4 = (uint16_t)(y3 + btn_h + gap);
    uint16_t y5 = (uint16_t)(y4 + btn_h + gap);
    /* with a warm light the 暖光 row sits right under 前光, the other rows move down one */
    uint16_t r1 = has_warm ? y2 : y1, r2 = has_warm ? y3 : y2, r3 = has_warm ? y4 : y3, r4 = has_warm ? y5 : y4;

    PanelButton buttons[12] = {
        { x0, y0, col_w, btn_h, "前光 -",      "Frontlight -",  "fl_down",       0xFF },
        { x1, y0, col_w, btn_h, "前光 +",      "Frontlight +",  "fl_up",         0xFF },
        { x0, r1, col_w, btn_h, "全屏刷新",    "Full Refresh",  "full",          0xFF },
        { x1, r1, col_w, btn_h, "模式：极速",  "Mode: Fast",    "mode_fast",     0xFF },
        { x0, r2, col_w, btn_h, "模式：清晰",  "Mode: Clear",   "mode_clear",    0xFF },
        /* #191 #193：卡顿时容易误触“返回 Kindle”，误触后要等很久重新开机；换成一键开关背光。
         * 返回 Kindle 仍在完整面板里，长按左下角也能回去 */
        { x1, r2, col_w, btn_h, "背光 开/关",  "Light On/Off",  "fl_toggle",     0xFF },
        { x0, r3, col_w, btn_h, "完整面板",    "Full Panel",    "panel_android", 0xFF },
        { x1, r3, col_w, btn_h,
          wifi_on ? "Wi-Fi：开" : "Wi-Fi：关",
          wifi_on ? "Wi-Fi: ON" : "Wi-Fi: OFF",
          wifi_on ? "wifi 0" : "wifi 1", 0xFF },
        /* 反色（#184：极速面板里加反色），宿主的 invert 命令（cmd.sh，切换 KFB_INVERT）；关闭：只收起面板 */
        { x0, r4, col_w, btn_h, "反色",        "Invert",        "invert",        0xFF },
        { x1, r4, col_w, btn_h, "息屏",        "Sleep",         "sleepnow",      0xFF },   /* 群反馈：面板加熄屏；点空白处照样关面板 */
        { x0, y1, col_w, btn_h, "暖光 -",      "Warmth -",      "wm_down",       0xFF },
        { x1, y1, col_w, btn_h, "暖光 +",      "Warmth +",      "wm_up",         0xFF },
    };
    const int nbtn = has_warm ? 12 : 10;

    for (int i = 0; i < nbtn; i++) {
        draw_button(fbfd, &cfg, &st, &buttons[i], false);
    }

    /* Single atomic e-ink refresh for the whole panel */
    FBInkConfig rcfg = cfg;
    rcfg.no_refresh = false;
    rcfg.wfm_mode = WFM_AUTO;
    fbink_refresh_rect(fbfd, &panel_rect, &rcfg);

    /*
     * Interactive touch loop:
     * - Frontlight -/+ (fl_down / fl_up) dispatch immediately and keep the panel open
     *   so the user can adjust brightness multiple steps in one pull-down!
     * - All other buttons, outside taps, or idle timeout close the panel cleanly.
     */
    int tap_x = -1, tap_y = -1;
    const char *selected_cmd = NULL;
    int hit_idx = -1;

    while (!g_stop) {
        tap_x = -1;
        tap_y = -1;
        selected_cmd = NULL;
        hit_idx = -1;

        if (!wait_single_tap_fd(tfd, timeout_sec, (int)vw, (int)vh, &tap_x, &tap_y)) {
            break; /* idle timeout or signal */
        }

        for (int i = 0; i < nbtn; i++) {
            if (tap_x >= (int)buttons[i].x &&
                tap_x < (int)(buttons[i].x + buttons[i].w) &&
                tap_y >= (int)buttons[i].y &&
                tap_y < (int)(buttons[i].y + buttons[i].h)) {
                hit_idx = i;
                selected_cmd = buttons[i].cmd;
                break;
            }
        }

        /* Keep panel open for repeatable frontlight adjustments */
        if (hit_idx >= 0 && selected_cmd != NULL &&
            (strcmp(selected_cmd, "fl_up") == 0 || strcmp(selected_cmd, "fl_down") == 0 ||
             strcmp(selected_cmd, "wm_up") == 0 || strcmp(selected_cmd, "wm_down") == 0)) {
            if (cmd_fifo != NULL) {
                write_cmd_fifo(cmd_fifo, selected_cmd);
            }
            FBInkRect br = { buttons[hit_idx].x, buttons[hit_idx].y,
                             buttons[hit_idx].w, buttons[hit_idx].h };
            draw_button(fbfd, &cfg, &st, &buttons[hit_idx], true);
            fbink_refresh_rect(fbfd, &br, &rcfg);
            struct timespec ts = { 0, 60000000L }; /* 60ms tactile flash */
            nanosleep(&ts, NULL);
            draw_button(fbfd, &cfg, &st, &buttons[hit_idx], false);
            fbink_refresh_rect(fbfd, &br, &rcfg);
            selected_cmd = NULL; /* already dispatched */
            hit_idx = -1;
            continue;
        }

        break;
    }

    if (tfd >= 0) {
        if (grabbed) ioctl(tfd, EVIOCGRAB, (void *)0);
        close(tfd);
    }

    fprintf(stderr, "vdminipanel: panel touch=%s grabbed=%d view=%ux%u tap=(%d,%d) hit=%d cmd=%s\n",
            touch_path ? touch_path : "none", grabbed ? 1 : 0, (unsigned)vw, (unsigned)vh,
            tap_x, tap_y, hit_idx, selected_cmd ? selected_cmd : "none");

    /* Brief tactile invert feedback on the closing tapped button */
    if (hit_idx >= 0) {
        draw_button(fbfd, &cfg, &st, &buttons[hit_idx], true);
        FBInkRect br = { buttons[hit_idx].x, buttons[hit_idx].y,
                         buttons[hit_idx].w, buttons[hit_idx].h };
        fbink_refresh_rect(fbfd, &br, &rcfg);
        struct timespec ts = { 0, 80000000L }; /* 80ms */
        nanosleep(&ts, NULL);
    }

    /* Restore underlying screen with a clean flashing GC16 pass over the panel box
     * so closing the panel never leaves menu ghosting over book text (e.g. K7/PW2/PW3). */
    if (has_dump) {
        FBInkConfig rest_cfg = cfg;
        rest_cfg.no_refresh = false;
        rest_cfg.wfm_mode = WFM_GC16;
        rest_cfg.is_flashing = true;
        fbink_restore(fbfd, &rest_cfg, &saved_bg);
        fbink_free_dump_data(&saved_bg);
    }

    if (has_cjk) {
        fbink_free_ot_fonts();
        g_ot_cjk_ready = false;
    }

    fbink_close(fbfd);

    if (selected_cmd != NULL && cmd_fifo != NULL) {
        write_cmd_fifo(cmd_fifo, selected_cmd);
    }

    return 0;
}

static bool probe_image_dims(const char *path, int *w_out, int *h_out) {
    return vd_img_info(path, w_out, h_out);
}

static bool find_standby_in_root(const char *root, char *out_path, size_t out_sz) {
    if (!root || !root[0]) return false;
    static const char *const rels[] = {
        "data/misc/standby.png",
        "data/misc/standby-1.png",
        "data/media/0/Android/data/com.tencent.weread.eink/files/standby.png",
        "data/media/0/Android/data/com.tencent.weread.eink/files/standby-1.png",
    };
    for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
        char p[512];
        int len = snprintf(p, sizeof(p), "%s/%s", root, rels[i]);
        if (len <= 0 || (size_t)len >= sizeof(p)) continue;
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_size < 4096 || st.st_size > 16 * 1024 * 1024) continue;
        int w = 0, h = 0;
        if (probe_image_dims(p, &w, &h) && w >= 120 && h >= 120) {
            snprintf(out_path, out_sz, "%s", p);
            return true;
        }
    }
    return false;
}

static bool is_webp_header(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    uint8_t h[12];
    ssize_t n = read(fd, h, sizeof(h));
    close(fd);
    return (n == 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WEBP", 4) == 0);
}

/* SHA-256 (FIPS 180-4) via vendored B-Con/crypto-algorithms (Public Domain). */
static void sha256_hex(const uint8_t *msg, size_t len, char out_hex[65]) {
    SHA256_CTX ctx;
    BYTE digest[SHA256_BLOCK_SIZE];
    sha256_init(&ctx);
    sha256_update(&ctx, msg, len);
    sha256_final(&ctx, digest);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < SHA256_BLOCK_SIZE; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0xFU];
        out_hex[i * 2 + 1] = hex[digest[i] & 0xFU];
    }
    out_hex[64] = '\0';
}

static bool is_bookid_char(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_' || c == '-';
}

static bool is_url_char(unsigned char c) {
    return c >= 0x21 && c <= 0x7E && c != '"' && c != '\'' && c != '<' && c != '>' && c != '\\';
}

static bool extract_bookid_from_file(const char *path, char *out_id, size_t out_sz) {
    static const char *const keys[] = {
        "Reading_book_id",
        "Last_Read_Book",
        "currentReadingBookId",
        "lastReadBookId",
        "readingBookId",
        "last_read_book_id",
        "curReadingBookId"
    };
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    uint8_t buf[65536];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof(buf) - 1);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';

    for (size_t ki = 0; ki < sizeof(keys) / sizeof(keys[0]); ki++) {
        const char *key = keys[ki];
        size_t klen = strlen(key);
        for (size_t i = 0; i + klen + 6 < (size_t)n; i++) {
            if (memcmp(buf + i, key, klen) != 0) continue;
            size_t j = i + klen;
            size_t limit = j + 24;
            if (limit > (size_t)n) limit = (size_t)n;
            while (j < limit && !is_bookid_char(buf[j])) j++;
            size_t start = j;
            while (j < (size_t)n && is_bookid_char(buf[j])) j++;
            size_t idlen = j - start;
            if (vd_is_plausible_bookid((const char *)(buf + start), idlen) && idlen < out_sz) {
                memcpy(out_id, buf + start, idlen);
                out_id[idlen] = '\0';
                return true;
            }
        }
    }
    return false;
}

static bool find_current_bookid_in_root(const char *root, char *out_id, size_t out_sz) {
    if (!root || !root[0]) return false;

    /* Primary: WeRead per-account SQLite DB databases/<userVid>/WRReader (+ WRReader-wal) */
    static const char *const db_roots[] = {
        "data/data/com.tencent.weread.eink/databases",
        "data/user/0/com.tencent.weread.eink/databases",
        "data/data/com.tencent.weread/databases",
        "data/user/0/com.tencent.weread/databases",
    };
    char best_db[512];
    best_db[0] = '\0';
    time_t best_db_mt = 0;

    for (size_t i = 0; i < sizeof(db_roots) / sizeof(db_roots[0]); i++) {
        char dpath[512];
        int len = snprintf(dpath, sizeof(dpath), "%s/%s", root, db_roots[i]);
        if (len <= 0 || (size_t)len >= sizeof(dpath)) continue;
        DIR *dir = opendir(dpath);
        if (!dir) continue;
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char cand_db[512];
            int clen = snprintf(cand_db, sizeof(cand_db), "%s/%s/WRReader", dpath, de->d_name);
            if (clen <= 0 || (size_t)clen >= sizeof(cand_db)) continue;
            struct stat st;
            if (stat(cand_db, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            time_t eff_mt = st.st_mtime;
            char cand_wal[528];
            int wlen = snprintf(cand_wal, sizeof(cand_wal), "%s-wal", cand_db);
            struct stat wst;
            if (wlen > 0 && (size_t)wlen < sizeof(cand_wal) &&
                stat(cand_wal, &wst) == 0 && S_ISREG(wst.st_mode) && wst.st_mtime > eff_mt) {
                eff_mt = wst.st_mtime;
            }
            if (!best_db[0] || eff_mt >= best_db_mt) {
                snprintf(best_db, sizeof(best_db), "%s", cand_db);
                best_db_mt = eff_mt;
            }
        }
        closedir(dir);
    }
    if (best_db[0] && vd_cover_sqlite_read_bookid(best_db, out_id, out_sz)) {
        return true;
    }

    /* Secondary fallback: shared_prefs / mmkv */
    static const char *const subdirs[] = {
        "data/data/com.tencent.weread.eink/shared_prefs",
        "data/data/com.tencent.weread.eink/files/mmkv",
        "data/user/0/com.tencent.weread.eink/shared_prefs",
        "data/user/0/com.tencent.weread.eink/files/mmkv",
        "data/data/com.tencent.weread/shared_prefs",
        "data/data/com.tencent.weread/files/mmkv",
        "data/user/0/com.tencent.weread/shared_prefs",
        "data/user/0/com.tencent.weread/files/mmkv",
    };
    time_t best_mt = 0;
    bool found = false;

    for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        char dpath[512];
        int len = snprintf(dpath, sizeof(dpath), "%s/%s", root, subdirs[i]);
        if (len <= 0 || (size_t)len >= sizeof(dpath)) continue;
        DIR *dir = opendir(dpath);
        if (!dir) continue;
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.') continue;
            if (strstr(de->d_name, ".crc") != NULL) continue;
            char fpath[512];
            int flen = snprintf(fpath, sizeof(fpath), "%s/%s", dpath, de->d_name);
            if (flen <= 0 || (size_t)flen >= sizeof(fpath)) continue;
            struct stat st;
            if (stat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (st.st_size < 16 || st.st_size > 2 * 1024 * 1024) continue;
            if (found && st.st_mtime < best_mt) continue;
            char cand[64];
            if (extract_bookid_from_file(fpath, cand, sizeof(cand))) {
                snprintf(out_id, out_sz, "%s", cand);
                best_mt = st.st_mtime;
                found = true;
            }
        }
        closedir(dir);
    }
    return found;
}

static int g_glide_webp_hits = 0;

static bool try_glide_hash_in_root(const char *root, const char *hash_hex,
                                   char *out_path, size_t out_sz) {
    if (!root || !root[0]) return false;
    static const char *const cdirs[] = {
        "data/data/com.tencent.weread.eink/cache/dataImage",
        "data/data/com.tencent.weread.eink/cache/resourceImage",
        "data/data/com.tencent.weread.eink/cache/image_manager_disk_cache",
        "data/data/com.tencent.weread.eink/cache/WR_DISK_CACHE",
        "data/user/0/com.tencent.weread.eink/cache/dataImage",
        "data/user/0/com.tencent.weread.eink/cache/resourceImage",
        "data/user/0/com.tencent.weread.eink/cache/image_manager_disk_cache",
        "data/user/0/com.tencent.weread.eink/cache/WR_DISK_CACHE",
        "data/media/0/Android/data/com.tencent.weread.eink/cache/dataImage",
        "data/media/0/Android/data/com.tencent.weread.eink/cache/resourceImage",
        "data/media/0/Android/data/com.tencent.weread.eink/cache/image_manager_disk_cache",
        "data/media/0/Android/data/com.tencent.weread.eink/cache/WR_DISK_CACHE",
        "data/data/com.tencent.weread/cache/dataImage",
        "data/data/com.tencent.weread/cache/resourceImage",
        "data/data/com.tencent.weread/cache/image_manager_disk_cache",
        "data/data/com.tencent.weread/cache/WR_DISK_CACHE",
        "data/user/0/com.tencent.weread/cache/dataImage",
        "data/user/0/com.tencent.weread/cache/resourceImage",
        "data/user/0/com.tencent.weread/cache/image_manager_disk_cache",
        "data/user/0/com.tencent.weread/cache/WR_DISK_CACHE",
    };
    for (size_t i = 0; i < sizeof(cdirs) / sizeof(cdirs[0]); i++) {
        char p[512];
        int len = snprintf(p, sizeof(p), "%s/%s/%s.0", root, cdirs[i], hash_hex);
        if (len <= 0 || (size_t)len >= sizeof(p)) continue;
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_size < 3072 || st.st_size > 16 * 1024 * 1024) continue;
        int w = 0, h = 0;
        if (probe_image_dims(p, &w, &h) && w >= 100 && h >= 120) {
            snprintf(out_path, out_sz, "%s", p);
            return true;
        }
        if (is_webp_header(p)) {
            g_glide_webp_hits++;
        }
    }
    return false;
}

static bool try_cover_url_with_prefixes(const char *url, const char *root, const char *fallback_root,
                                        char *out_path, size_t out_sz) {
    char hash[65];
    /* Try higher-res WeRead cover prefixes first (Covers.getCoverLevel: t9/t8/t7/t6/s), then exact URL */
    const char *slash = strrchr(url, '/');
    if (slash && (strncmp(slash + 1, "s_", 2) == 0 || strncmp(slash + 1, "t6_", 3) == 0 ||
                  strncmp(slash + 1, "t7_", 3) == 0 || strncmp(slash + 1, "t8_", 3) == 0 ||
                  strncmp(slash + 1, "t9_", 3) == 0)) {
        const char *tail = strchr(slash + 1, '_');
        if (tail) {
            static const char *const pfxs[] = { "t9", "t8", "t7", "t6", "s" };
            size_t head_len = (size_t)((slash + 1) - url);
            for (size_t pi = 0; pi < sizeof(pfxs) / sizeof(pfxs[0]); pi++) {
                char var_url[512];
                int vl = snprintf(var_url, sizeof(var_url), "%.*s%s%s",
                                  (int)head_len, url, pfxs[pi], tail);
                if (vl <= 0 || (size_t)vl >= sizeof(var_url)) continue;
                sha256_hex((const uint8_t *)var_url, (size_t)vl, hash);
                if (try_glide_hash_in_root(root, hash, out_path, out_sz) ||
                    try_glide_hash_in_root(fallback_root, hash, out_path, out_sz)) {
                    return true;
                }
            }
        }
    }

    sha256_hex((const uint8_t *)url, strlen(url), hash);
    return try_glide_hash_in_root(root, hash, out_path, out_sz) ||
           try_glide_hash_in_root(fallback_root, hash, out_path, out_sz);
}

static bool try_cover_url_variants(const char *url, const char *root, const char *fallback_root,
                                   char *out_path, size_t out_sz) {
    if (try_cover_url_with_prefixes(url, root, fallback_root, out_path, out_sz)) {
        return true;
    }
    /* Also try http:// <-> https:// scheme swap (Book DB may store http:// while Glide fetches https://) */
    char alt[512];
    int al = 0;
    if (strncmp(url, "http://", 7) == 0) {
        al = snprintf(alt, sizeof(alt), "https://%s", url + 7);
    } else if (strncmp(url, "https://", 8) == 0) {
        al = snprintf(alt, sizeof(alt), "http://%s", url + 8);
    }
    if (al > 0 && (size_t)al < sizeof(alt)) {
        return try_cover_url_with_prefixes(alt, root, fallback_root, out_path, out_sz);
    }
    return false;
}

/* Pull the URL that starts at buf[j] (http:// or https://) into url[]; returns its length, 0 when there is none. */
static size_t extract_url_at(const uint8_t *buf, size_t j, size_t limit, char *url, size_t url_sz) {
    if (j + 16 >= limit || buf[j] != 'h') return 0;
    if (memcmp(buf + j, "https://", 8) != 0 && memcmp(buf + j, "http://", 7) != 0) return 0;
    size_t uend = j;
    while (uend < limit && is_url_char(buf[uend])) uend++;
    size_t ulen = uend - j;
    if (ulen < 20) return 0;
    if (ulen >= url_sz) ulen = url_sz - 1;
    memcpy(url, buf + j, ulen);
    url[ulen] = '\0';
    return ulen;
}

static bool try_url_str(const char *url, size_t ulen, const char *root, const char *fallback_root,
                        char *out_path, size_t out_sz) {
    static const char *const exts[] = { ".jpg", ".jpeg", ".png", ".webp", ".JPG", ".JPEG", ".PNG" };
    for (size_t ei = 0; ei < sizeof(exts) / sizeof(exts[0]); ei++) {
        const char *ep = strstr(url, exts[ei]);
        if (ep != NULL) {
            size_t elen = (size_t)(ep - url) + strlen(exts[ei]);
            if (elen < ulen && elen < 512) {
                char trimmed[512];
                memcpy(trimmed, url, elen);
                trimmed[elen] = '\0';
                if (try_cover_url_variants(trimmed, root, fallback_root, out_path, out_sz)) {
                    return true;
                }
            }
        }
    }
    return try_cover_url_variants(url, root, fallback_root, out_path, out_sz);
}

typedef struct {
    const char *root;
    const char *fallback_root;
} CoverUrlCtx;

static bool try_url_cb(const char *url, size_t ulen, void *ctx, char *out_path, size_t out_sz) {
    const CoverUrlCtx *c = (const CoverUrlCtx *)ctx;
    return try_url_str(url, ulen, c->root, c->fallback_root, out_path, out_sz);
}

static int g_cover_score = 0;

/* Non-SQLite fallback scanner for MMKV / XML shared_prefs only (all WRReader DBs use SQLite 3.55.0). */
static int find_cover_in_text_file(const char *path, const char *book_id,
                                   const char *root, const char *fallback_root,
                                   char *out_path, size_t out_sz) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;

    uint8_t *buf = (uint8_t *)malloc(65536 + 1536);
    if (!buf) {
        close(fd);
        return 0;
    }

    size_t blen = strlen(book_id);
    bool numeric_id = true;
    for (size_t k = 0; k < blen; k++) {
        if (book_id[k] < '0' || book_id[k] > '9') { numeric_id = false; break; }
    }

    int best = 0;
    size_t carry = 0;
    size_t total = 0;
    bool first_chunk = true;
    const size_t max_scan = 2 * 1024 * 1024;

    while (best < 3 && total < max_scan) {
        ssize_t n;
        do {
            n = read(fd, buf + carry, 65536);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) break;
        size_t avail = carry + (size_t)n;
        total += (size_t)n;
        if (first_chunk) {
            first_chunk = false;
            /* Never raw-scan SQLite DB or WAL files; those go through SQLite 3.55.0. */
            if ((avail >= 16 && memcmp(buf, "SQLite format 3", 15) == 0) ||
                (avail >= 4 && buf[0] == 0x37 && buf[1] == 0x7f && buf[2] == 0x06 &&
                 (buf[3] == 0x82 || buf[3] == 0x83))) {
                break;
            }
        }
        size_t scan_end = (n == 65536 && avail > 1536) ? avail - 1536 : avail;
        for (size_t i = 0; i + blen <= scan_end && best < 3; i++) {
            if (buf[i] != (uint8_t)book_id[0] || memcmp(buf + i, book_id, blen) != 0) continue;
            char url[512];
            char hit[512];
            size_t fwd_hi = (i + blen + 512 < avail) ? (i + blen + 512) : avail;
            for (size_t j = i + blen; j + 16 < fwd_hi; j++) {
                size_t ul = extract_url_at(buf, j, fwd_hi, url, sizeof(url));
                if (ul == 0) continue;
                if (vd_is_cover_url(url) && vd_url_has_bookid(url, book_id, numeric_id)) {
                    if (try_url_str(url, ul, root, fallback_root, hit, sizeof(hit))) {
                        best = 3;
                        snprintf(out_path, out_sz, "%s", hit);
                    }
                }
                break;
            }
        }
        carry = (avail > 1536) ? 1536 : avail;
        if (n < 65536) break;
        memmove(buf, buf + avail - carry, carry);
    }

    free(buf);
    close(fd);
    return best;
}

static bool cover_consider(int sc, const char *cand, char *out_path, size_t out_sz) {
    if (sc > g_cover_score) {
        g_cover_score = sc;
        snprintf(out_path, out_sz, "%s", cand);
    }
    return g_cover_score >= 3;
}

static bool find_cover_for_bookid(const char *book_id, const char *root, const char *fallback_root,
                                  char *out_path, size_t out_sz) {
    if (!book_id || !book_id[0]) return false;
    const char *roots[2] = { root, (fallback_root && root && strcmp(fallback_root, root) != 0) ? fallback_root : NULL };
    g_cover_score = 0;
    char cand[512];
    CoverUrlCtx uctx = { root, fallback_root };

    /* Primary: per-account WRReader DB via SQLite 3.55.0 (replays -wal cleanly on private copy) */
    static const char *const db_roots[] = {
        "data/data/com.tencent.weread.eink/databases",
        "data/user/0/com.tencent.weread.eink/databases",
        "data/data/com.tencent.weread/databases",
        "data/user/0/com.tencent.weread/databases",
    };
    for (int ri = 0; ri < 2; ri++) {
        if (!roots[ri]) continue;
        for (size_t di = 0; di < sizeof(db_roots) / sizeof(db_roots[0]); di++) {
            char dpath[512];
            int len = snprintf(dpath, sizeof(dpath), "%s/%s", roots[ri], db_roots[di]);
            if (len <= 0 || (size_t)len >= sizeof(dpath)) continue;
            DIR *dir = opendir(dpath);
            if (!dir) continue;
            struct dirent *de;
            while ((de = readdir(dir)) != NULL) {
                if (de->d_name[0] == '.') continue;
                char fpath[512];
                int flen = snprintf(fpath, sizeof(fpath), "%s/%s/WRReader", dpath, de->d_name);
                if (flen <= 0 || (size_t)flen >= sizeof(fpath)) continue;
                struct stat st;
                if (stat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                int sc = vd_cover_sqlite_find_cover(fpath, book_id, try_url_cb, &uctx, cand, sizeof(cand));
                if (cover_consider(sc, cand, out_path, out_sz)) {
                    closedir(dir);
                    return true;
                }
            }
            closedir(dir);
        }
    }

    /* Secondary fallback: non-SQLite mmkv / shared_prefs */
    static const char *const text_dirs[] = {
        "data/data/com.tencent.weread.eink/files/mmkv",
        "data/data/com.tencent.weread.eink/shared_prefs",
        "data/user/0/com.tencent.weread.eink/files/mmkv",
        "data/user/0/com.tencent.weread.eink/shared_prefs",
        "data/data/com.tencent.weread/files/mmkv",
        "data/user/0/com.tencent.weread/files/mmkv",
    };
    for (int ri = 0; ri < 2; ri++) {
        if (!roots[ri]) continue;
        for (size_t di = 0; di < sizeof(text_dirs) / sizeof(text_dirs[0]); di++) {
            char dpath[512];
            int len = snprintf(dpath, sizeof(dpath), "%s/%s", roots[ri], text_dirs[di]);
            if (len <= 0 || (size_t)len >= sizeof(dpath)) continue;
            DIR *dir = opendir(dpath);
            if (!dir) continue;
            struct dirent *de;
            while ((de = readdir(dir)) != NULL) {
                if (de->d_name[0] == '.') continue;
                if (strstr(de->d_name, ".crc") != NULL) continue;
                char fpath[512];
                int flen = snprintf(fpath, sizeof(fpath), "%s/%s", dpath, de->d_name);
                if (flen <= 0 || (size_t)flen >= sizeof(fpath)) continue;
                struct stat st;
                if (lstat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                if (st.st_size < 32 || st.st_size > 2 * 1024 * 1024) continue;
                int sc = find_cover_in_text_file(fpath, book_id, root, fallback_root, cand, sizeof(cand));
                if (cover_consider(sc, cand, out_path, out_sz)) {
                    closedir(dir);
                    return true;
                }
            }
            closedir(dir);
        }
    }
    return g_cover_score > 0;
}

static int cmd_cover(int argc, char **argv) {
    const char *root = NULL;
    const char *fallback_root = NULL;
    bool draw_fb = true;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--fallback-root") == 0 && i + 1 < argc) {
            fallback_root = argv[++i];
        } else if (strcmp(argv[i], "--fb") == 0) {
            draw_fb = true;
        } else if (strcmp(argv[i], "--print-only") == 0) {
            draw_fb = false;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: vdminipanel cover [--root <dir>] [--fallback-root <dir>] [--fb | --print-only]\n");
            return 0;
        } else {
            fprintf(stderr, "vdminipanel cover: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    if (!root || !root[0]) root = "/mnt/base-us/system/veradroid-mini";

    char chosen[512];
    chosen[0] = '\0';
    char cur_book_id[64];
    cur_book_id[0] = '\0';
    const char *tier = "none";
    g_glide_webp_hits = 0;

    /* Tier 1: native WeRead standby.png */
    if (find_standby_in_root(root, chosen, sizeof(chosen)) ||
        find_standby_in_root(fallback_root, chosen, sizeof(chosen))) {
        tier = "standby";
    } else {
        /* Tier 2: exact currently-reading bookId -> cover URL -> Glide SHA-256 cache.
         * Never blindly scan dataImage/resourceImage without a matched bookId, because
         * WeRead caches bookstore recommendation/ad covers there for books not in the user's library. */
        if (find_current_bookid_in_root(root, cur_book_id, sizeof(cur_book_id)) ||
            find_current_bookid_in_root(fallback_root, cur_book_id, sizeof(cur_book_id))) {
            if (find_cover_for_bookid(cur_book_id, root, fallback_root, chosen, sizeof(chosen))) {
                tier = "bookid";
            }
        }
    }

    if (!chosen[0]) {
        if (cur_book_id[0]) {
            fprintf(stderr, "no cover for current bookid=%s (root=%s webp_hit=%d)\n",
                    cur_book_id, root, g_glide_webp_hits);
        } else {
            fprintf(stderr, "no current bookid (root=%s); skipping random cache scan\n", root);
        }
        return 1; /* No exact cover found; caller falls back to screensaver/ */
    }

    if (!draw_fb) {
        printf("%s (tier=%s bookid=%s match=%d)\n", chosen, tier, cur_book_id[0] ? cur_book_id : "none", g_cover_score);
        return 0;
    }

    int fbfd = fbink_open();
    if (fbfd < 0) {
        fprintf(stderr, "fbink_open failed\n");
        return 1;
    }

    FBInkConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.is_quiet = true;
    cfg.no_viewport = true;
    cfg.fg_color = FG_BLACK;
    cfg.bg_color = BG_WHITE;

    if (fbink_init(fbfd, &cfg) < 0) {
        fprintf(stderr, "fbink_init failed\n");
        fbink_close(fbfd);
        return 1;
    }

    /* Clear screen white first (no refresh), then draw centered dithered cover.
     * For normal portrait book covers within 20% of screen aspect ratio (e.g. 1:1.33..1:1.55
     * on 3:4 Kindles), stretch cleanly to exact screen dimensions (-1, -1) so there are zero
     * wide white sidebars and zero cropped edges; otherwise use strict aspect-fit (-2, -2). */
    FBInkState cst;
    fbink_get_state(&cfg, &cst);
    int cw = 0, ch = 0;
    bool fill_full = false;
    if (cst.view_width > 0 && cst.view_height > 0 && probe_image_dims(chosen, &cw, &ch) && cw > 0 && ch > 0) {
        int64_t lhs = (int64_t)cw * (int64_t)cst.view_height;
        int64_t rhs = (int64_t)ch * (int64_t)cst.view_width;
        /* 0.80 <= (cw/ch)/(vw/vh) <= 1.20  <=>  4*rhs <= 5*lhs  &&  5*lhs <= 6*rhs */
        if (lhs * 5LL >= rhs * 4LL && lhs * 5LL <= rhs * 6LL) {
            fill_full = true;
        }
    }

    FBInkConfig cls_cfg = cfg;
    cls_cfg.no_refresh = true;
    fbink_cls(fbfd, &cls_cfg, NULL, false);

    FBInkConfig icfg = cfg;
    icfg.scaled_width = fill_full ? -1 : -2;
    icfg.scaled_height = fill_full ? -1 : -2;
    icfg.halign = CENTER;
    icfg.valign = CENTER;
    icfg.sw_dithering = true;
    icfg.wfm_mode = WFM_AUTO; /* safe across i.MX & MTK (KT6/PW5/PW6) */
    icfg.is_flashing = true;
    icfg.no_refresh = false;

    int rc = fbink_print_image(fbfd, chosen, 0, 0, &icfg);
    fbink_close(fbfd);
    if (rc != EXIT_SUCCESS) {
        fprintf(stderr, "fbink_print_image failed rc=%d (%s)\n", rc, chosen);
        return 1;
    }
    printf("%s (tier=%s bookid=%s match=%d)\n", chosen, tier, cur_book_id[0] ? cur_book_id : "none", g_cover_score);
    return 0;
}

/* Find the cover the same way `cover` does (standby.png first, then the currently-reading bookId). */
static const char *find_cover_any(const char *root, const char *fallback_root, char *chosen, size_t csz,
                                  char *book_id, size_t bsz) {
    chosen[0] = '\0';
    book_id[0] = '\0';
    if (find_standby_in_root(root, chosen, csz) || find_standby_in_root(fallback_root, chosen, csz)) return "standby";
    if ((find_current_bookid_in_root(root, book_id, bsz) || find_current_bookid_in_root(fallback_root, book_id, bsz)) &&
        find_cover_for_bookid(book_id, root, fallback_root, chosen, csz))
        return "bookid";
    chosen[0] = '\0';
    return "none";
}

/*
 * vdminipanel icon: the Kindle library "live cover" (the VeraDroid entry shows the book being read).
 * Writes a W x H 8-bit grayscale PNG: the cover scaled to fill (centre crop), a thin black frame and, in the
 * lower right corner, a small black tag with a white "continue" triangle, so the entry still reads as VeraDroid.
 * Prints "key=<bookid or picture>:<size>:<mtime> tier=... src=..." on success (the host writes the entry only
 * when the key changed). rc 1 = no cover / cannot decode (the caller keeps the normal icon).
 */
static int cmd_icon(int argc, char **argv) {
    const char *root = NULL, *fallback_root = NULL, *out = NULL;
    int W = 360, H = 480;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) root = argv[++i];
        else if (strcmp(argv[i], "--fallback-root") == 0 && i + 1 < argc) fallback_root = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &W, &H) != 2) W = 0;
        } else {
            fprintf(stderr, "Usage: vdminipanel icon --out <png> [--root <dir>] [--fallback-root <dir>] [--size WxH]\n");
            return 2;
        }
    }
    if (!out || W < 64 || H < 64 || W > 1200 || H > 1600) {
        fprintf(stderr, "vdminipanel icon: need --out and a size between 64x64 and 1200x1600\n");
        return 2;
    }
    if (!root || !root[0]) root = "/mnt/base-us/system/veradroid-mini";

    char chosen[512], book_id[64];
    const char *tier = find_cover_any(root, fallback_root, chosen, sizeof(chosen), book_id, sizeof(book_id));
    if (!chosen[0]) {
        fprintf(stderr, "no cover (bookid=%s)\n", book_id[0] ? book_id : "none");
        return 1;
    }
    struct stat st;
    if (lstat(chosen, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 16 * 1024 * 1024) {
        fprintf(stderr, "cover unreadable: %s\n", chosen);
        return 1;
    }
    int sw = 0, sh = 0;
    unsigned char *src = vd_img_load_gray(chosen, &sw, &sh);
    if (!src || sw < 16 || sh < 16) {
        vd_img_free(src);
        fprintf(stderr, "cannot decode %s (only JPEG / PNG / GIF / BMP)\n", chosen);
        return 1;
    }
    unsigned char *dst = malloc((size_t)W * (size_t)H);
    if (!dst) { vd_img_free(src); return 1; }

    vd_img_resize_gray_fill(src, sw, sh, dst, W, H);
    vd_img_free(src);

    /* Thin black frame: covers with a white background still have an edge in the library grid. */
    int fr = W / 120 + 1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (x < fr || y < fr || x >= W - fr || y >= H - fr) dst[(size_t)y * W + x] = 0;

    /* Tag: black square, white ring, white right-pointing triangle ("continue"). */
    int t = W / 6, m = W / 24, tx = W - m - t, ty = H - m - t, ring = t / 14 + 1;
    for (int y = ty - ring; y < ty + t + ring; y++)
        for (int x = tx - ring; x < tx + t + ring; x++) {
            if (x < 0 || y < 0 || x >= W || y >= H) continue;
            bool inside = x >= tx && x < tx + t && y >= ty && y < ty + t;
            dst[(size_t)y * W + x] = inside ? 0 : 255;
        }
    int ax = tx + t * 36 / 100, bx = tx + t * 72 / 100, top = ty + t * 27 / 100, bot = ty + t * 73 / 100, mid = (top + bot) / 2;
    for (int y = top; y <= bot; y++) {
        int half = mid - top;
        int dy = y < mid ? y - top : bot - y;              /* 0 at the tips, half at the middle */
        int xe = ax + (int)((int64_t)(bx - ax) * dy / (half ? half : 1));
        for (int x = ax; x <= xe && x < W; x++) dst[(size_t)y * W + x] = 255;
    }

    char tmp[600];
    int tl = snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", out, (long)getpid());
    if (tl <= 0 || (size_t)tl >= sizeof(tmp)) { free(dst); return 1; }
    bool ok = vd_img_write_png_gray(tmp, W, H, dst);
    free(dst);
    if (!ok || rename(tmp, out) != 0) {
        unlink(tmp);
        fprintf(stderr, "cannot write %s\n", out);
        return 1;
    }
    printf("key=%s:%lld:%lld tier=%s src=%s\n", book_id[0] ? book_id : "standby", (long long)st.st_size,
           (long long)st.st_mtime, tier, chosen);
    return 0;
}

static void print_usage(void) {
    printf("vdminipanel — Native FBInk status bar, quick panel & WeRead cover screensaver\n"
           "Usage:\n"
           "  vdminipanel statusbar [--height <20..48>] [--invert] [--no-refresh]\n"
           "  vdminipanel panel --touch <evdev> --cmd-fifo <fifo> [--timeout <sec>] [--no-restore]\n"
           "  vdminipanel cover [--root <dir>] [--fallback-root <dir>] [--fb | --print-only]\n"
           "  vdminipanel icon --out <png> [--root <dir>] [--fallback-root <dir>] [--size WxH]\n");
}

int main(int argc, char **argv) {
    /* Only the interactive panel polls g_stop (it must release EVIOCGRAB and restore the screen before
     * exiting). statusbar / cover never check it, so swallowing SIGTERM there made the host's
     * `vd_timeout 4 vdminipanel cover` unkillable on slow devices (2026-12-07 audit): keep default
     * SIGTERM/SIGINT for them and only ignore SIGPIPE. */
    if (argc >= 2 && strcmp(argv[1], "panel") == 0) {
        install_signals();
    } else {
        signal(SIGPIPE, SIG_IGN);
    }

    if (argc < 2) {
        print_usage();
        return 2;
    }

    if (strcmp(argv[1], "statusbar") == 0) {
        return cmd_statusbar(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "panel") == 0) {
        return cmd_panel(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "cover") == 0) {
        return cmd_cover(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "icon") == 0) {
        return cmd_icon(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        print_usage();
        return 0;
    }

    fprintf(stderr, "vdminipanel: unknown subcommand '%s'\n", argv[1]);
    print_usage();
    return 2;
}
