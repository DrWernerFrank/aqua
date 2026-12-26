/* Tests for the platform-independent parts of aqua: fades and custom keybinds.
 *
 * The player is one C file for both platforms, so the test translation unit
 * includes aqua.c directly and renames its main(). The tests use POSIX APIs
 * and are therefore built on Linux (see the Makefile). */
#define main aqua_main
#include "../aqua.c"
#undef main

#include <stdio.h>

static int failures = 0;
static int checks = 0;

static void check(int ok, const char *what, const char *file, int line) {
    checks++;
    if (!ok) {
        failures++;
        fprintf(stderr, "FAIL %s:%d: %s\n", file, line, what);
    }
}

#define CHECK(cond) check((cond) != 0, #cond, __FILE__, __LINE__)
#define CHECK_STR(got, want) do {                                        \
        const char *g_ = (got), *w_ = (want);                            \
        checks++;                                                        \
        if (strcmp(g_, w_) != 0) {                                       \
            failures++;                                                  \
            fprintf(stderr, "FAIL %s:%d: got \"%s\", want \"%s\"\n",     \
                    __FILE__, __LINE__, g_, w_);                         \
        }                                                                \
    } while (0)

/* ---- fades ---- */

static void test_fade_filter(void) {
    char buf[128];

    xfade = 0; crossing = 0;
    fade_filter(buf, sizeof buf, 0, 300);
    CHECK_STR(buf, "");

    fade_filter(buf, sizeof buf, 0, 200);
    repeat = REP_ONE;                            /* something follows */
    xfade = 5;                                   /* a picked song only fades out */
    fade_filter(buf, sizeof buf, 0, 200);
    CHECK_STR(buf, "afade=t=out:st=195.00:d=5.00");
    fade_filter(buf, sizeof buf, 10, 200);       /* still at the end after a seek */
    CHECK_STR(buf, "afade=t=out:st=185.00:d=5.00");
    fade_filter(buf, sizeof buf, 0, 8);          /* too short to crossfade */
    CHECK_STR(buf, "");

    crossing = 1;                                /* one crossfaded in also fades in */
    fade_filter(buf, sizeof buf, 0, 300);
    CHECK_STR(buf, "afade=t=in:st=0:d=5.00,afade=t=out:st=295.00:d=5.00");
    fade_filter(buf, sizeof buf, 0, -1);
    CHECK_STR(buf, "afade=t=in:st=0:d=5.00");
    fade_filter(buf, 10, 0, 300);                /* a short buffer stays terminated */
    CHECK(strlen(buf) < 10);

    xfade = 0; crossing = 0; repeat = REP_OFF;
}

/* ---- keybinds ---- */

static void test_keybinds(void) {
    char buf[16];

    kb_defaults();
    for (int i = 0; i < KB_COUNT; i++) CHECK(kb_key[i] == kb_def[i]);
    CHECK(kb_translate('n') == 'n');          /* defaults pass through */
    CHECK(kb_translate(KEY_UP) == KEY_UP);

    CHECK_STR(key_name(' ', buf, sizeof buf), "Space");
    CHECK_STR(key_name(27, buf, sizeof buf), "Esc");
    CHECK_STR(key_name(KEY_UP, buf, sizeof buf), "Up");
    CHECK_STR(key_name(KEY_BTAB, buf, sizeof buf), "Shift-Tab");
    CHECK_STR(key_name('x', buf, sizeof buf), "x");
    CHECK_STR(key_name(8, buf, sizeof buf), "Backspace");

    /* a custom key stands in for the action's built-in key */
    kbsel = KB_NEXT;
    kb_assign('x');
    CHECK(kb_key[KB_NEXT] == 'x');
    CHECK(kb_translate('x') == 'n');
    CHECK(kb_translate('n') == 'n');          /* the default alias still works */
    CHECK(kb_translate('b') == 'b');

    /* assigning a key another action owns swaps the two */
    kbsel = KB_PREV;                          /* 'b' -> 's' (shuffle's key) */
    kb_assign('s');
    CHECK(kb_key[KB_PREV] == 's');
    CHECK(kb_key[KB_SHUFFLE] == 'b');
    CHECK(kb_translate('s') == 'b');
    CHECK(kb_translate('b') == 's');

    /* arrow keys can be bound too */
    kbsel = KB_VOLUP;
    kb_assign('[');
    CHECK(kb_translate('[') == '+');

    kb_defaults();
}

/* ---- settings persistence ---- */

static void test_settings_roundtrip(void) {
    char path[] = "/tmp/aqua-test-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    if (fd < 0) return;
    close(fd);

    snprintf(settings_file, sizeof settings_file, "%s", path);
    kb_defaults();

    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fprintf(f, "crossfade=5\nbind_1=120\nbind_12=91\n");
        fclose(f);
    }
    xfade = 0;
    load_settings();
    CHECK(xfade == 5);
    CHECK(kb_key[KB_NEXT] == 'x');
    CHECK(kb_key[KB_VOLDN] == '[');
    CHECK(kb_key[KB_PLAY] == ' ');            /* unset rows keep the default */

    /* out-of-range and hostile values are ignored or clamped */
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "crossfade=999\nbind_1=-3\nbind_99=65\n");
        fclose(f);
    }
    load_settings();
    CHECK(xfade == 0);
    CHECK(kb_key[KB_NEXT] == 'x');            /* n <= 0 ignored */

    /* saves everything it loaded */
    save_settings();
    kb_defaults();
    load_settings();
    CHECK(kb_key[KB_NEXT] == 'x');

    /* reset restores defaults without touching the music folder */
    xfade = 5; kbsel = KB_NEXT; kb_assign('z'); kb_open = 1;
    settings_reset();
    CHECK(xfade == 0);
    CHECK(kb_open == 0);
    CHECK(kb_key[KB_NEXT] == 'n');

    remove(path);
}

static void test_settings_rows(void) {
    scope_on = 0;
    settings_rows();
    CHECK(nset > 0);
    CHECK(set_vis[0] == SET_MUSIC);

    int have_xfade = 0, have_binds = 0, have_scope_row = 0;
    for (int i = 0; i < nset; i++) {
        if (set_vis[i] == SET_CROSSFADE) have_xfade = i;
        if (set_vis[i] == SET_KEYBINDS) have_binds = i;
        if (set_vis[i] >= SET_SC_MODE && set_vis[i] <= SET_SC_COLY) have_scope_row = 1;
        if (set_vis[i] == SET_RESET) CHECK(i == nset - 1);
    }
    CHECK(have_xfade > 0);
    CHECK(have_binds == have_xfade + 1);
    CHECK(!have_scope_row);

    scope_on = 1;
    settings_rows();
    have_scope_row = 0;
    for (int i = 0; i < nset; i++)
        if (set_vis[i] >= SET_SC_MODE && set_vis[i] <= SET_SC_COLY) have_scope_row = 1;
    CHECK(have_scope_row);
    scope_on = 0;
    settings_rows();
}

int main(void) {
    test_fade_filter();
    test_keybinds();
    test_settings_roundtrip();
    test_settings_rows();

    if (failures) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("ok: %d checks\n", checks);
    return 0;
}
