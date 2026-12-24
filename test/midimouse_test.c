/* MIDIMouse's Grid tool layouts, conf handling and version check. test/midimouse_test.sh builds and runs it. */
#define CONF_PATH "/tmp/midimouse_test.conf"
#include "../lab/mouse/midimouse.c"
static int bad;
static void conf(const char *t) { FILE *f = fopen(CONF_PATH, "w"); fputs(t, f); fclose(f); load_conf(); }
static void is(const char *what, const struct layout *w) {
    int ok = tools.n == w->n;
    for (int i = 0; ok && i < w->n; i++) ok = tools.x[i] == w->x[i] && tools.y[i] == w->y[i];
    printf("%s %s\n", ok ? "ok  " : "FAIL", what); bad += !ok;
}
static void yes(const char *what, int ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); bad += !ok; }
static int ver(const char *s) { return find_311((const unsigned char *)s, strlen(s) + 1); }
static int in_file(size_t at, const char *v) {
    FILE *f = fopen("/tmp/midimouse_test.bin", "w"); for (size_t i = 0; i < at; i++) fputc('x', f);
    fwrite(v, 1, strlen(v) + 1, f); for (int i = 0; i < 300000; i++) fputc(0, f); fclose(f);
    return mpc_has_mute("/tmp/midimouse_test.bin");
}
static int note(const char *v, const char *later) {   /* a program with the version note, then other text */
    FILE *f = fopen("/tmp/midimouse_test.bin", "w"); for (int i = 0; i < 480; i++) fputc(i & 15, f);
    fwrite("MPC", 1, 4, f); fwrite(v, 1, strlen(v) + 1, f); for (int i = 0; i < 300000; i++) fputc(0, f);
    fwrite(later, 1, strlen(later) + 1, f); fclose(f); return mpc_has_mute("/tmp/midimouse_test.bin");
}
#define OLD "tool1 165,1360\ntool2 81,1105\ntool3 135,963\ntool4 83,758\n"
int main(void) {
    yes("3.11.0.12", ver("3.11.0.12")); yes("MPC 3.12.1.4", ver("MPC 3.12.1.4"));
    yes("not 3.10.1.12", !ver("3.10.1.12")); yes("not 3.9.1.2", !ver("3.9.1.2")); yes("not 13.11.0.1", !ver("13.11.0.1"));
    yes("not 1.3.11.0.1", !ver("1.3.11.0.1")); yes("not 3.11.4 (a library)", !ver("lib 3.11.4 "));
    int all = 1; for (int d = -40; d <= 40; d++) all &= in_file(256 * 1024 + d, "3.11.0.12");
    yes("found across a chunk boundary", all); yes("3.10 file", !in_file(262140, "3.10.1.12")); yes("no file", !mpc_has_mute("/nonexistent"));
    yes("note 3.11.0.12", note("3.11.0.12 (0eac5a29ca0)", "")); yes("note 4.0.0.1", note("4.0.0.1 (abc)", ""));
    yes("note 3.9.1.2 wins over later text", !note("3.9.1.2 (f3af35cdc95)", "3.12.0.1")); yes("note 3.10.1.12", !note("3.10.1.12 (abc)", ""));
    has_mute = 0; conf("tool_layout auto\n"); is("3.10, new conf", &LAYOUT_4); conf(OLD); is("3.10, old conf", &LAYOUT_4);
    has_mute = 1; conf("tool_layout auto\n"); is("3.11, new conf", &LAYOUT_5); conf(OLD); is("3.11, old conf kept by an upgrade", &LAYOUT_5);
    conf("tool_layout 4\n"); is("forced 4", &LAYOUT_4); has_mute = 0; conf("tool_layout 5\n"); is("forced 5", &LAYOUT_5);
    has_mute = 1; struct layout own = {4, {165, 90, 135, 83}, {1360, 1111, 963, 758}};
    conf("tool1 165,1360\ntool2 90,1111\ntool3 135,963\ntool4 83,758\n"); is("own positions kept", &own);
    struct layout one = LAYOUT_5; one.x[1] = 100; one.y[1] = 1200; conf("tool2 100,1200\n"); is("one icon moved", &one);
    conf("tool_layout auto\n"); is("back to auto after an edit", &LAYOUT_5);
    snprintf(touch_dev, sizeof touch_dev, "/tmp/midimouse_test.touch"); fclose(fopen(touch_dev, "w"));
    tool_idx = 0; for (int i = 0; i < 6; i++) { do_button("tool", 1); do_button("tool", 0); }
    FILE *f = fopen(touch_dev, "r"); struct input_event e; int ys[16], n = 0;
    while (fread(&e, sizeof e, 1, f) == 1) if (e.type == EV_ABS && e.code == ABS_MT_POSITION_Y && n < 16) ys[n++] = e.value;
    fclose(f); int ok = n == 6; for (int i = 0; ok && i < 6; i++) ok = ys[i] == LAYOUT_5.y[i % 5];
    yes("six right-clicks tap pencil, eraser, mute, select, zoom, pencil", ok);
    printf(bad ? "%d FAILED\n" : "ALL PASSED\n", bad); return bad != 0;
}
