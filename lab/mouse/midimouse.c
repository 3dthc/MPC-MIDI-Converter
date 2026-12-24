/* midimouse: let a USB mouse drive MPC standalone editing, cleanly.
 *
 * MPC reads the panel as ALSA rawmidi on a "Private" port and already reads the USB mouse for the pointer and
 * left-click (as touch). The mouse's WHEEL and RIGHT/MIDDLE buttons are ignored by MPC. This addin reads the mouse
 * as a second reader (no grab, so pointer/left-click are untouched) and injects panel MIDI into MPC's Private input:
 *   wheel        -> + / - buttons (step the selected value; captured notes 0x36 / 0x37 on an MPC Live)
 *   middle       -> Shift     (latch by default: tap on, tap off; or shift_mode hold)       (Shift note 0x31)
 *   right click  -> Erase                                                                  (Erase note 0x09)
 *   side back    -> Shift     (5-button mice; same latch as middle, so it frees the middle) (BTN_SIDE)
 *   side forward -> Play                                                                   (BTN_EXTRA, note 0x53)
 * Every button's action is configurable (none|shift|erase|play|menu|main). The mouse device is auto-detected,
 * with a reader per mouse, so the regular and 5-button mice both work and swapping needs no config.
 * Latch exists because MPC maps all mouse buttons to one touch contact: holding a button blocks left-click, so a
 * held-Shift + left-click combo can't get through. Latching Shift leaves only the left button pressed at click time.
 * Buttons are note-on on channel 1 (0x90 note 0x7F press / 0x00 release). Overridable in /data/midimouse.conf.
 *
 * The rawmidi injection (hook snd_rawmidi_open/read + poll with a wake pipe, queue bytes for MPC to read) follows
 * hwremap by mmiroshnikov (MIT, open-mpc/mpc-vst-plugins tools/mpc_patch/hwremap). This file is MIT too. */
#define _GNU_SOURCE
/* Pin the merged-libc (2.34) symbols to their old versions so the 32-bit build also runs on MPC OS 2.x (glibc ~2.32).
 * Combined with -D_TIME_BITS=32 (see build.sh), this brings the armhf build down to glibc 2.17. Arm only; aarch64
 * runs OS 3 only, where 2.34 is fine. We never pass time_t across the MPC boundary, so the 32-bit time_t is safe. */
#if defined(__arm__) && !defined(__aarch64__)
__asm__(".symver pthread_create,pthread_create@GLIBC_2.4");
__asm__(".symver pthread_detach,pthread_detach@GLIBC_2.4");
__asm__(".symver dlsym,dlsym@GLIBC_2.4");
__asm__(".symver dlvsym,dlvsym@GLIBC_2.4");
#endif
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct _snd_rawmidi snd_rawmidi_t;
typedef struct _snd_rawmidi_info snd_rawmidi_info_t;

#define QSIZE 4096
static int (*real_open)(snd_rawmidi_t **, snd_rawmidi_t **, const char *, int);
static ssize_t (*real_read)(snd_rawmidi_t *, void *, size_t);
static snd_rawmidi_t *priv_in;
static int priv_fd = -1, wake_fd[2] = {-1, -1};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char q[QSIZE];
static int qhead, qtail;

/* config (overridable via the addin's midimouse.conf: key value per line) */
static char mouse_dev[128] = "auto";       /* "auto" = read every mouse found; or a specific /dev/input/eventN */
static int NOTE_PLUS = 0x36, NOTE_MINUS = 0x37, NOTE_SHIFT = 0x31, NOTE_ERASE = 0x09;
static int NOTE_PLAY = 0x53, NOTE_STOP = 0x51, NOTE_REC = 0x52, NOTE_MENU = 0x7B, NOTE_MAIN = 0x34;  /* captured, MPC Live II */
static int invert = 0, use_cc = 0;         /* use_cc 1: inject jog CC B0 64 01/7F instead of +/- buttons */
static int wheel_accel = 3;                /* max steps per notch on a fast spin (1 = off). Higher = jumpier */
static int shift_latch = 1;                /* 1 latch (tap on/off), 0 hold-while-pressed */
static int shift_timeout = 12;             /* latch auto-release after this many idle seconds (0 = never) */
static int shift_on = 0;                   /* current latched Shift state (shared across mice) */
static pthread_mutex_t shift_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile time_t last_activity = 0;
/* per-button actions, resolved in do_button(): none | shift | erase | play | menu | main */
static char act_middle[16]    = "shift";   /* 3-button mice reach Shift here */
static char act_right[16]     = "tool";
static char act_side_back[16] = "stop";    /* BTN_SIDE  - rear thumb button (5-button mice) */
static char act_side_fwd[16]  = "play";    /* BTN_EXTRA - front thumb button (5-button mice) */
/* "tool" action: cycle through on-screen Grid tool icons by injecting a tap at each (captured on an MPC Live II).
 * Coordinates are raw touchscreen units (0..2048, portrait: y falls as the icon moves right). MPC OS 3.11 added Mute
 * between the eraser and select, which moved the icons, so the layout follows the running MPC's version; toolN in the
 * conf overrides it. */
#ifndef MPC_EXE
#define MPC_EXE "/proc/self/exe"
#endif
#ifndef CONF_PATH
#define CONF_PATH "/data/mpc-addins/midimouse/midimouse.conf"
#endif
#define TOOLS 8
struct layout { int n, x[TOOLS], y[TOOLS]; };
static const struct layout LAYOUT_4 = {4, {165, 81, 135, 83}, {1360, 1105, 963, 758}};               /* pencil eraser select zoom */
static const struct layout LAYOUT_5 = {5, {141, 141, 141, 141, 141}, {1392, 1232, 1074, 912, 754}};  /* pencil eraser mute select zoom */
static char touch_dev[128] = "/dev/input/event0";
static struct layout conf_tools;           /* toolN lines of the conf; x -1 = not set */
static struct layout tools = {4, {165, 81, 135, 83}, {1360, 1105, 963, 758}};   /* in use, under shift_lock */
static int tool_layout = 0;                /* conf: 0 auto, or 4 / 5 icons */
static volatile int has_mute = 0;          /* the running MPC is 3.11 or later */
static int tool_idx = 0, touch_fd = -1;

static void *next_sym(const char *name) {
    static void *(*libc_dlsym)(void *, const char *);
    if (!libc_dlsym) {
        static const char *const vers[] = {"2.34", "2.17", "2.4", "2.2.5", "2.0"};
        for (size_t i = 0; i < sizeof vers / sizeof *vers && !libc_dlsym; i++)
            libc_dlsym = (void *(*)(void *, const char *))dlvsym(RTLD_DEFAULT, "dlsym", vers[i]);
    }
    return (libc_dlsym ? libc_dlsym : dlsym)(RTLD_NEXT, name);
}
static void init_syms(void) {
    if (!real_open) real_open = next_sym("snd_rawmidi_open");
    if (!real_read) real_read = next_sym("snd_rawmidi_read");
}
static void push(unsigned char b) { int n = (qtail + 1) % QSIZE; if (n == qhead) return; q[qtail] = b; qtail = n; }
static void wake_reader(void) { if (wake_fd[1] >= 0) { char c = 1; if (write(wake_fd[1], &c, 1) < 0) {} } }
static void q3(unsigned char a, unsigned char b, unsigned char c) { pthread_mutex_lock(&lock); push(a); push(b); push(c); pthread_mutex_unlock(&lock); wake_reader(); }
static void tap(int note) { q3(0x90, note, 0x7F); q3(0x90, note, 0x00); }

static int parse_int(const char *s) {   /* 0x.. hex or plain decimal; no libc strtol (avoids a C23-only symbol) */
    int sign = 1, v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        for (s += 2; *s; s++) {
            int d = (*s >= '0' && *s <= '9') ? *s - '0'
                  : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10
                  : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
            if (d < 0) break;
            v = v * 16 + d;
        }
    } else {
        for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (*s - '0');
    }
    return v * sign;
}
/* 1 if buf holds an MPC version string of 3.11 or later: 3.<11..99>.<digits>.<digits>, not part of a longer number */
static int find_311(const unsigned char *b, size_t n) {
    for (size_t i = 0; i + 8 < n; i++) {
        if (b[i] != '3' || b[i + 1] != '.') continue;
        if (i && ((b[i - 1] >= '0' && b[i - 1] <= '9') || b[i - 1] == '.')) continue;
        if (b[i + 2] < '1' || b[i + 2] > '9' || b[i + 3] < '0' || b[i + 3] > '9' || b[i + 4] != '.') continue;
        if ((b[i + 2] - '0') * 10 + b[i + 3] - '0' < 11) continue;
        size_t j = i + 5; while (j < n && b[j] >= '0' && b[j] <= '9') j++;
        if (j == i + 5 || j + 1 >= n || b[j] != '.' || b[j + 1] < '0' || b[j + 1] > '9') continue;
        return 1;
    }
    return 0;
}
/* the MPC program names its version in an ELF note at its start: "MPC\0" "3.11.0.12 (<hash>)" (seen on 3.9.1.2 and
 * 3.11.0.12). 1 = 3.11 or later, 0 = older, -1 = no such note */
static int note_311(const unsigned char *b, size_t n) {
    for (size_t i = 0; i + 10 < n; i++) {
        if (memcmp(b + i, "MPC", 4)) continue;
        size_t j = i + 4; int v[2] = {0, 0}, k = 0;
        for (; k < 2; k++, j++) {
            size_t from = j;
            while (j + 1 < n && j < from + 3 && b[j] >= '0' && b[j] <= '9') v[k] = v[k] * 10 + b[j++] - '0';
            if (j == from || b[j] != '.') break;
        }
        if (k == 2) return v[0] > 3 || (v[0] == 3 && v[1] >= 11);
    }
    return -1;
}
/* no note: read the MPC program once, in pieces that overlap so a version across a boundary is still found */
static int mpc_has_mute(const char *path) {
    enum { CHUNK = 256 * 1024, KEEP = 32 };
    int fd = open(path, O_RDONLY | O_CLOEXEC), hit = 0;
    unsigned char *b = fd >= 0 ? malloc(KEEP + CHUNK) : NULL;
    size_t have = 0; ssize_t r;
    if (b && (r = read(fd, b, 4096)) > 0) {
        int v = note_311(b, (size_t)r);
        if (v >= 0) { free(b); close(fd); return v; }
        lseek(fd, 0, SEEK_SET);
    }
    while (b && !hit && (r = read(fd, b + have, CHUNK)) > 0) {
        size_t n = have + (size_t)r;
        hit = find_311(b, n);
        have = n < KEEP ? n : KEEP;
        memmove(b, b + n - have, have);
    }
    free(b);
    if (fd >= 0) close(fd);
    return hit;
}
/* the icons to tap: this MPC's own layout, unless the conf moved them. Confs from before 1.0.2 carry the four-icon
 * defaults and an upgrade keeps them, so exactly those values mean "not changed". */
static void apply_tools(void) {
    struct layout t = tool_layout == 4 ? LAYOUT_4 : tool_layout == 5 ? LAYOUT_5 : has_mute ? LAYOUT_5 : LAYOUT_4;
    int stock = conf_tools.n == LAYOUT_4.n;
    for (int i = 0; i < LAYOUT_4.n; i++) if (conf_tools.x[i] != LAYOUT_4.x[i] || conf_tools.y[i] != LAYOUT_4.y[i]) stock = 0;
    if (conf_tools.n && !stock) {
        for (int i = 0; i < conf_tools.n; i++) if (conf_tools.x[i] >= 0) { t.x[i] = conf_tools.x[i]; t.y[i] = conf_tools.y[i]; }
        t.n = conf_tools.n > t.n || conf_tools.n >= LAYOUT_4.n ? conf_tools.n : t.n;
    }
    pthread_mutex_lock(&shift_lock);
    tools = t;
    if (tool_idx >= tools.n) tool_idx = 0;
    pthread_mutex_unlock(&shift_lock);
}
static void *version_thread(void *arg) {   /* off MPC's own threads: the program is over 100 MB */
    (void)arg;
    struct sched_param sp = {0};            /* idle priority: a thread started by a realtime one would inherit that */
    sched_setscheduler(0, SCHED_IDLE, &sp);
    has_mute = mpc_has_mute(MPC_EXE);
    apply_tools();
    return NULL;
}
static void load_conf(void) {
    /* the packaged addin keeps its conf in its own folder; /data/midimouse.conf is the lab-loader fallback */
    FILE *f = fopen(CONF_PATH, "r");
    if (!f) f = fopen("/data/midimouse.conf", "r");
    if (!f) return;
    conf_tools.n = 0; tool_layout = 0;
    for (int i = 0; i < TOOLS; i++) conf_tools.x[i] = conf_tools.y[i] = -1;
    char line[160];
    while (fgets(line, sizeof line, f)) {
        char k[64] = "", v[64] = "";
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        int n = 0; while (p[n] && p[n] != ' ' && p[n] != '\t' && p[n] != '\n' && n < 63) { k[n] = p[n]; n++; }
        k[n] = 0; p += n;
        while (*p == ' ' || *p == '\t') p++;
        n = 0; while (p[n] && p[n] != ' ' && p[n] != '\t' && p[n] != '\n' && n < 63) { v[n] = p[n]; n++; }
        v[n] = 0;
        if (!k[0] || !v[0] || k[0] == '#') continue;
        if (!strcmp(k, "mouse")) snprintf(mouse_dev, sizeof mouse_dev, "%s", v);
        else if (!strcmp(k, "plus")) NOTE_PLUS = parse_int(v);
        else if (!strcmp(k, "minus")) NOTE_MINUS = parse_int(v);
        else if (!strcmp(k, "note_shift")) NOTE_SHIFT = parse_int(v);
        else if (!strcmp(k, "note_erase")) NOTE_ERASE = parse_int(v);
        else if (!strcmp(k, "note_play")) NOTE_PLAY = parse_int(v);
        else if (!strcmp(k, "note_stop")) NOTE_STOP = parse_int(v);
        else if (!strcmp(k, "note_rec")) NOTE_REC = parse_int(v);
        else if (!strcmp(k, "note_menu")) NOTE_MENU = parse_int(v);
        else if (!strcmp(k, "note_main")) NOTE_MAIN = parse_int(v);
        else if (!strcmp(k, "invert")) invert = parse_int(v);
        else if (!strcmp(k, "cc")) use_cc = parse_int(v);
        else if (!strcmp(k, "wheel_accel")) wheel_accel = parse_int(v);
        else if (!strcmp(k, "shift_mode")) shift_latch = !strcmp(v, "hold") ? 0 : 1;
        else if (!strcmp(k, "shift_timeout")) shift_timeout = parse_int(v);
        else if (!strcmp(k, "btn_middle")) snprintf(act_middle, sizeof act_middle, "%s", v);
        else if (!strcmp(k, "btn_right")) snprintf(act_right, sizeof act_right, "%s", v);
        else if (!strcmp(k, "btn_side_back")) snprintf(act_side_back, sizeof act_side_back, "%s", v);
        else if (!strcmp(k, "btn_side_fwd")) snprintf(act_side_fwd, sizeof act_side_fwd, "%s", v);
        else if (!strcmp(k, "touch")) snprintf(touch_dev, sizeof touch_dev, "%s", v);
        else if (!strcmp(k, "tool_layout")) tool_layout = parse_int(v);   /* "auto" parses as 0 */
        else if (k[0]=='t' && k[1]=='o' && k[2]=='o' && k[3]=='l' && k[4]>='1' && k[4]<='8' && k[5]==0) {
            int n = k[4] - '1'; char *comma = strchr(v, ',');
            if (comma) { *comma = 0; conf_tools.x[n] = parse_int(v); conf_tools.y[n] = parse_int(comma + 1);
                         if (n + 1 > conf_tools.n) conf_tools.n = n + 1; }
        }
    }
    fclose(f);
    apply_tools();
}

static void step(int dir) {   /* dir +1 up / -1 down (after invert) */
    if (invert) dir = -dir;
    if (use_cc) q3(0xB0, 0x64, dir > 0 ? 0x01 : 0x7F);   /* jog CC */
    else tap(dir > 0 ? NOTE_PLUS : NOTE_MINUS);
}

static void shift_set(int on) {   /* latch: assert/release Shift once, shared across every mouse thread */
    pthread_mutex_lock(&shift_lock);
    int change = (on != shift_on);
    if (change) shift_on = on;
    pthread_mutex_unlock(&shift_lock);
    if (change) q3(0x90, NOTE_SHIFT, on ? 0x7F : 0x00);
}

static void ev_emit(int fd, int type, int code, int val) {
    struct input_event e; memset(&e, 0, sizeof e);
    e.type = (unsigned short)type; e.code = (unsigned short)code; e.value = val;
    if (write(fd, &e, sizeof e) < 0) {}
}
/* inject a single touch tap at a raw screen coordinate (how hwremap taps menu items) */
static void inject_tap(int x, int y) {
    static int id = 22000;
    if (touch_fd < 0) touch_fd = open(touch_dev, O_WRONLY);
    if (touch_fd < 0) return;
    int tid = id++ & 0xffff;
    ev_emit(touch_fd, EV_ABS, ABS_MT_TRACKING_ID, tid);
    ev_emit(touch_fd, EV_ABS, ABS_MT_POSITION_X, x);
    ev_emit(touch_fd, EV_ABS, ABS_MT_POSITION_Y, y);
    ev_emit(touch_fd, EV_KEY, BTN_TOUCH, 1);
    ev_emit(touch_fd, EV_ABS, ABS_X, x);
    ev_emit(touch_fd, EV_ABS, ABS_Y, y);
    ev_emit(touch_fd, EV_SYN, SYN_REPORT, 0);
    struct timespec ts = {0, 30 * 1000000}; nanosleep(&ts, NULL);   /* ~30ms contact */
    ev_emit(touch_fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    ev_emit(touch_fd, EV_KEY, BTN_TOUCH, 0);
    ev_emit(touch_fd, EV_SYN, SYN_REPORT, 0);
}

/* run a button's configured action. pressed = 1 on press, 0 on release. */
static void do_button(const char *act, int pressed) {
    if (!strcmp(act, "none")) return;
    if (!strcmp(act, "shift")) {
        if (shift_latch) { if (pressed) shift_set(!shift_on); }   /* tap toggles */
        else q3(0x90, NOTE_SHIFT, pressed ? 0x7F : 0x00);         /* hold while pressed */
        return;
    }
    if (!pressed) return;                                          /* tap actions fire on press only */
    if (!strcmp(act, "tool")) {                                    /* cycle Grid tools: tap the next icon */
        pthread_mutex_lock(&shift_lock);
        int x = tools.x[tool_idx], y = tools.y[tool_idx];
        tool_idx = (tool_idx + 1) % tools.n;
        pthread_mutex_unlock(&shift_lock);
        if (x >= 0 && y >= 0) inject_tap(x, y);
        return;
    }
    int note = !strcmp(act, "erase") ? NOTE_ERASE
             : !strcmp(act, "play")  ? NOTE_PLAY
             : !strcmp(act, "stop")  ? NOTE_STOP
             : !strcmp(act, "rec")   ? NOTE_REC
             : !strcmp(act, "menu")  ? NOTE_MENU
             : !strcmp(act, "main")  ? NOTE_MAIN : -1;
    if (note >= 0) tap(note);
}

/* a device is a mouse if it reports pointer motion (EV_REL/REL_X) and a left button */
static int is_mouse(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned long rel = 0, key[(KEY_MAX / (8 * sizeof(long))) + 1];
    memset(key, 0, sizeof key);
    int ok = ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), &rel) >= 0 && (rel & (1UL << REL_X))
          && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key) >= 0
          && (key[BTN_LEFT / (8 * sizeof(long))] & (1UL << (BTN_LEFT % (8 * sizeof(long)))));
    close(fd);
    return ok;
}

static void *mouse_thread(void *arg) {
    char *path = arg;
    int fd = -1;
    for (;;) {
        if (fd < 0) { fd = open(path, O_RDONLY); if (fd < 0) { sleep(2); continue; } }
        fd_set r; FD_ZERO(&r); FD_SET(fd, &r);
        struct timeval tv = {1, 0};   /* tick once a second only while a latch could time out */
        int sel = select(fd + 1, &r, NULL, NULL,
                         (shift_latch && shift_on && shift_timeout > 0) ? &tv : NULL);
        if (sel == 0) {   /* idle tick: release a latched Shift that has timed out */
            if (last_activity && time(NULL) - last_activity >= shift_timeout) shift_set(0);
            continue;
        }
        if (sel < 0) continue;
        struct input_event e;
        ssize_t n = read(fd, &e, sizeof e);
        if (n != (ssize_t)sizeof e) { close(fd); fd = -1; sleep(1); continue; }
        last_activity = time(NULL);
        if (e.type == EV_REL && e.code == REL_WHEEL) {
            int c = e.value < 0 ? -e.value : e.value, d = e.value > 0 ? 1 : -1;
            int mul = 1;
            if (wheel_accel > 1) {                                 /* fast spin -> bigger jumps, scaled to wheel_accel */
                static long last_ms = 0;
                struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
                long ms = t.tv_sec * 1000 + t.tv_nsec / 1000000, dt = ms - last_ms; last_ms = ms;
                int tier = dt < 35 ? 3 : dt < 70 ? 2 : dt < 140 ? 1 : 0;   /* 0 slow .. 3 fast */
                mul = 1 + tier * (wheel_accel - 1) / 3;            /* 1 .. wheel_accel */
            }
            int reps = c * mul; if (reps > 16) reps = 16;
            for (int i = 0; i < reps; i++) step(d);                /* value step; inert if nothing selected */
        } else if (e.type == EV_KEY && e.value != 2) {             /* ignore key autorepeat (value 2) */
            int pressed = e.value ? 1 : 0;
            switch (e.code) {
                case BTN_MIDDLE: do_button(act_middle, pressed); break;
                case BTN_RIGHT:  do_button(act_right, pressed); break;
                case BTN_SIDE:   do_button(act_side_back, pressed); break;
                case BTN_EXTRA:  do_button(act_side_fwd, pressed); break;
                default: break;
            }
        }
    }
    return NULL;
}

/* one reader per mouse, tracked so we never double-attach and so hot-plugged mice are picked up */
static char attached[32][32];
static int n_attached;
static pthread_mutex_t att_lock = PTHREAD_MUTEX_INITIALIZER;
static void attach(const char *path) {
    pthread_mutex_lock(&att_lock);
    int have = 0;
    for (int i = 0; i < n_attached; i++) if (!strcmp(attached[i], path)) { have = 1; break; }
    if (!have && n_attached < 32) {
        snprintf(attached[n_attached++], 32, "%s", path);
        char *p = strdup(path);
        if (p) { pthread_t t; pthread_create(&t, NULL, mouse_thread, p); pthread_detach(t); }
    }
    pthread_mutex_unlock(&att_lock);
}
static void scan_mice(void) {
    for (int i = 0; i < 32; i++) {
        char path[32]; snprintf(path, sizeof path, "/dev/input/event%d", i);
        if (is_mouse(path)) attach(path);
    }
}
/* Catch a hot-plugged mouse + apply live config edits WITHOUT polling. We block on inotify and only act when a
 * device node is actually added or the config file is actually written - no background re-opening of the
 * touchscreen or other input devices on a timer. */
static void *monitor_thread(void *arg) {
    (void)arg;
    int ino = inotify_init1(IN_CLOEXEC);
    int wd_dev = ino >= 0 ? inotify_add_watch(ino, "/dev/input", IN_CREATE) : -1;
    int wd_conf = ino >= 0 ? inotify_add_watch(ino, "/data/mpc-addins/midimouse", IN_CLOSE_WRITE | IN_MOVED_TO) : -1;
    if (ino < 0 || (wd_dev < 0 && wd_conf < 0)) {        /* inotify unavailable: gentle slow fallback */
        if (ino >= 0) close(ino);
        for (;;) { sleep(30); load_conf(); scan_mice(); }
    }
    char buf[4096];
    for (;;) {
        ssize_t len = read(ino, buf, sizeof buf);        /* blocks until a device appears or the config is written */
        if (len <= 0) { sleep(5); continue; }
        int dev_changed = 0, conf_changed = 0;
        for (char *p = buf; p + (ssize_t)sizeof(struct inotify_event) <= buf + len; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if (ev->wd == wd_dev) dev_changed = 1; else if (ev->wd == wd_conf) conf_changed = 1;
            p += sizeof(struct inotify_event) + ev->len;
        }
        if (conf_changed) load_conf();
        if (dev_changed) { struct timespec ts = {0, 200 * 1000000}; nanosleep(&ts, NULL); scan_mice(); }  /* let udev settle */
    }
    return NULL;
}
static void start_mouse_threads(void) {
    if (strcmp(mouse_dev, "auto")) { attach(mouse_dev); return; }   /* explicit device path, no monitor */
    scan_mice();
    pthread_t t; pthread_create(&t, NULL, monitor_thread, NULL); pthread_detach(t);
}

static int is_private(snd_rawmidi_t *h) {
    size_t (*info_sizeof)(void) = dlsym(RTLD_DEFAULT, "snd_rawmidi_info_sizeof");
    int (*info)(snd_rawmidi_t *, snd_rawmidi_info_t *) = dlsym(RTLD_DEFAULT, "snd_rawmidi_info");
    const char *(*subname)(const snd_rawmidi_info_t *) = dlsym(RTLD_DEFAULT, "snd_rawmidi_info_get_subdevice_name");
    int priv = 0;
    if (info_sizeof && info) {
        snd_rawmidi_info_t *ri = calloc(1, info_sizeof());
        if (ri && info(h, ri) == 0) { const char *sn = subname ? subname(ri) : NULL; if (sn && strstr(sn, "Private")) priv = 1; }
        free(ri);
    }
    return priv;
}

__attribute__((visibility("default")))
int snd_rawmidi_open(snd_rawmidi_t **in, snd_rawmidi_t **out, const char *name, int mode) {
    init_syms();
    int r = real_open(in, out, name, mode);
    if (r == 0 && in && *in && !priv_in && is_private(*in)) {
        priv_in = *in;
        int (*pdesc)(snd_rawmidi_t *, struct pollfd *, unsigned int) = dlsym(RTLD_DEFAULT, "snd_rawmidi_poll_descriptors");
        struct pollfd pfd;
        priv_fd = (pdesc && pdesc(*in, &pfd, 1) == 1) ? pfd.fd : -1;
        if (wake_fd[0] < 0 && pipe2(wake_fd, O_NONBLOCK | O_CLOEXEC) != 0) wake_fd[0] = wake_fd[1] = -1;
        load_conf();
        pthread_t vt; if (pthread_create(&vt, NULL, version_thread, NULL) == 0) pthread_detach(vt);
        start_mouse_threads();
    }
    return r;
}

__attribute__((visibility("default")))
ssize_t snd_rawmidi_read(snd_rawmidi_t *h, void *buffer, size_t size) {
    init_syms();
    if (h != priv_in || size == 0) return real_read(h, buffer, size);
    unsigned char *out = buffer;
    size_t n = 0;
    pthread_mutex_lock(&lock);
    while (n < size && qhead != qtail) { out[n++] = q[qhead]; qhead = (qhead + 1) % QSIZE; }
    pthread_mutex_unlock(&lock);
    if (n > 0) return (ssize_t)n;      /* hand MPC our injected bytes first */
    return real_read(h, buffer, size); /* otherwise the real panel input */
}

__attribute__((visibility("default")))
int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    static int (*real_poll)(struct pollfd *, nfds_t, int);
    if (!real_poll) real_poll = next_sym("poll");
    int idx = -1;
    if (priv_fd >= 0 && wake_fd[0] >= 0 && nfds < 16)
        for (nfds_t i = 0; i < nfds; i++) if (fds[i].fd == priv_fd && (fds[i].events & POLLIN)) idx = (int)i;
    if (idx < 0) return real_poll(fds, nfds, timeout);
    pthread_mutex_lock(&lock);
    int queued = qhead != qtail;
    pthread_mutex_unlock(&lock);
    if (queued) { for (nfds_t i = 0; i < nfds; i++) fds[i].revents = 0; fds[idx].revents = POLLIN; return 1; }
    struct pollfd all[16];
    memcpy(all, fds, nfds * sizeof *fds);
    all[nfds].fd = wake_fd[0]; all[nfds].events = POLLIN; all[nfds].revents = 0;
    int r = real_poll(all, nfds + 1, timeout);
    if (r < 0) return r;
    for (nfds_t i = 0; i < nfds; i++) fds[i].revents = all[i].revents;
    if (all[nfds].revents) { char d[64]; while (read(wake_fd[0], d, sizeof d) > 0) {} r--; if (!fds[idx].revents) { fds[idx].revents = POLLIN; r++; } }
    return r;
}
__attribute__((visibility("default")))
int __poll_chk(struct pollfd *fds, nfds_t nfds, int timeout, size_t len) { (void)len; return poll(fds, nfds, timeout); }
