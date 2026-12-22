/* Tests for the library: music folders, playlists, dropped files and the play
 * queue. Built on Linux and on Windows; everything happens in a temporary
 * folder, and no audio or ffprobe is involved: silent stand-ins take their
 * place where a test plays something. */
#define main aqua_main
#include "../aqua.c"
#undef main

static int failures = 0, checks = 0;
static void check(int ok, const char *what, int line) {
    checks++;
    if (!ok) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, what); }
}
#define CHECK(cond) check((cond) != 0, #cond, __LINE__)
#define CHECK_STR(got, want) do { const char *g_ = (got), *w_ = (want); checks++; \
        if (strcmp(g_, w_)) { failures++; fprintf(stderr, "FAIL %s:%d: got \"%s\", want \"%s\"\n", __FILE__, __LINE__, g_, w_); } } while (0)

#define PERSIAN "\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85"      /* "salaam" */
static char root[PATH_MAX - 512];

static const char *in_root(const char *rel) {
    static char buf[4][PATH_MAX];
    static int at = 0;
    char *b = buf[at++ & 3];
    snprintf(b, PATH_MAX, "%s" SEP "%s", root, rel);
#ifdef _WIN32
    for (char *p = b; *p; p++) if (*p == '/') *p = '\\';
#endif
    return b;
}

static void put(const char *rel, const char *text) {
    FILE *f = u8_fopen(in_root(rel), "wb");
    CHECK(f != NULL);
    if (f) { fputs(text, f); fclose(f); }
}

static int track(const char *rel) { return path_find(in_root(rel)); }

static void setup(void) {
#ifdef _WIN32
    WCHAR tmp[MAX_PATH], name[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    GetTempFileNameW(tmp, L"aql", 0, name);
    DeleteFileW(name);
    CreateDirectoryW(name, NULL);
    wide_to_utf8(name, root, sizeof root);
    char full[PATH_MAX];
    if (abs_path(root, full)) snprintf(root, sizeof root, "%.3000s", full);
#else
    char tmp[] = "/tmp/aqua-library-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char full[PATH_MAX];
    CHECK(realpath(tmp, full) != NULL);
    snprintf(root, sizeof root, "%.3000s", full);
#endif
    make_dir(in_root("main")); make_dir(in_root("main/sub")); make_dir(in_root("other")); make_dir(in_root("loose"));
    put("main/a.mp3", "x"); put("main/b.mp3", "x"); put("main/sub/c.flac", "x"); put("main/cover.jpg", "x");
    put("other/d.ogg", "x"); put("other/" PERSIAN ".mp3", "x");
    put("loose/one song.mp3", "x"); put("loose/two.mp3", "x"); put("loose/notes.txt", "x");
    snprintf(cache_file, sizeof cache_file, "%s", in_root("library.tsv"));
    snprintf(settings_file, sizeof settings_file, "%s", in_root("settings"));
    snprintf(added_file, sizeof added_file, "%s", in_root("added.m3u8"));
    snprintf(playlist_dir, sizeof playlist_dir, "%s", in_root("playlists"));
}

/* what a restart does, without the terminal */
static void restart(const char *arg) {
    while (npls) pl_free(0);
    while (nfolders) free(folders[--nfolders].path);
    ntracks = nview = nqueue = nupnext = 0;
    cur = q_last = -1; sel = 0; tab = TAB_TRACKS; in_album = 0;
    searching = q_loose = 0; clear_query();
    folders_override = 0; music_from[0] = launch_arg[0] = '\0';
    path_index(0);
    memset(&queue_src, 0, sizeof queue_src);
    kb_defaults();
    load_settings();
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", arg ? arg : "");
    char *dirs[] = { dir };
    startup_folders(dirs, arg != NULL, 0);
    added_load();
    pl_load_all();
    library_meta();
    for (int i = 0; i < ntracks; i++) tracks[i].probed = 1;      /* leave ffprobe out of it */
    rebuild_view();
}

static void test_folders(void) {
    restart(in_root("main"));
    CHECK(nview == 3);                                /* subfolders yes, cover.jpg no */
    CHECK(folder_add(in_root("nowhere")) < 0);
    CHECK(folder_add(in_root("main/sub")) < 0);       /* already covered */
    CHECK(folder_add(in_root("main")) < 0);
    CHECK(folder_add(in_root("other/")) == 1);        /* trailing separator */
    CHECK(library_count() == 5);
    CHECK(track("other/" PERSIAN ".mp3") >= 0);

    restart(in_root("main"));                         /* same launch folder: the saved list */
    CHECK(nfolders == 2 && library_count() == 5);
    restart(NULL);                                    /* no folder: the saved list too */
    CHECK(library_count() == 5);
    restart(in_root("other"));                        /* another folder wins for this run ... */
    CHECK(library_count() == 2 && folders_override);
    save_settings();
    restart(NULL);                                    /* ... without touching the list */
    CHECK(library_count() == 5);

    folder_remove(1);
    CHECK(library_count() == 3);
    folder_remove(0);                                 /* never the last one */
    CHECK(nfolders == 1 && library_count() == 3);
    restart(NULL);
    CHECK(library_count() == 3);
    CHECK(path_under(in_root("main/a.mp3"), in_root("main")));
    CHECK(!path_under(in_root("mainly/a.mp3"), in_root("main")));
}

static void drop1(const char *fmt, const char *a, const char *b) {
    char text[PATH_MAX * 2 + 64];
    snprintf(text, sizeof text, fmt, a, b);
    handle_drop(text);
}

static void test_drops(void) {
    char out[PATH_MAX];
    const char *p;
#ifdef _WIN32
    p = "\"C:\\My Music\\a b.mp3\" C:\\It's.mp3 'D:\\c d.mp3'";
    CHECK(drop_next(&p, out, sizeof out)); CHECK_STR(out, "C:\\My Music\\a b.mp3");
    CHECK(drop_next(&p, out, sizeof out)); CHECK_STR(out, "C:\\It's.mp3");
    CHECK(drop_next(&p, out, sizeof out)); CHECK_STR(out, "D:\\c d.mp3");
    CHECK(!drop_next(&p, out, sizeof out));
    char uri[] = "file:///C:/My%20Music/a.mp3";
    CHECK_STR(uri_to_path(uri), "C:/My Music/a.mp3");
#else
    p = "'/m/a b.mp3' /m/It\\'s\\ on.mp3 \"/m/c d.mp3\" '/m/don'\\''t.mp3'\n";
    CHECK(drop_next(&p, out, sizeof out)); CHECK_STR(out, "/m/a b.mp3");
    CHECK(drop_next(&p, out, sizeof out)); CHECK_STR(out, "/m/It's on.mp3");
    CHECK(drop_next(&p, out, sizeof out)); CHECK_STR(out, "/m/c d.mp3");
    CHECK(drop_next(&p, out, sizeof out)); CHECK_STR(out, "/m/don't.mp3");
    CHECK(!drop_next(&p, out, sizeof out));
    char uri[] = "file:///m/a%20b%25.mp3";
    CHECK_STR(uri_to_path(uri), "/m/a b%.mp3");
#endif

    restart(in_root("main"));
    drop1("\"%s\" \"%s\"", in_root("loose/one song.mp3"), in_root("loose/two.mp3"));
    CHECK(library_count() == 5);
    drop1("%s%s", in_root("loose/one song.mp3"), "");           /* unquoted, with a space; known already */
    CHECK(library_count() == 5);
    CHECK(sel < nview && view[sel] == track("loose/one song.mp3"));
    drop1("%s%s", in_root("loose/notes.txt"), "");
    drop1("hello world%s%s", "", "");
    CHECK(library_count() == 5);
    restart(in_root("main"));
    CHECK(library_count() == 5);                                /* remembered */

    tab = TAB_TRACKS;
    take_out(track("loose/two.mp3"));
    CHECK(library_count() == 4);
    CHECK(file_mtime(in_root("loose/two.mp3")) != 0);           /* the file stays */
    restart(in_root("main"));
    CHECK(library_count() == 4);
    drop1("%s%s", in_root("other"), "");                        /* a folder */
    CHECK(nfolders == 2 && library_count() == 6);
    folder_remove(1);
}

static void test_playlists(void) {
    CHECK(pl_name_problem("") && pl_name_problem("a/b") && pl_name_problem("NUL") && pl_name_problem("com1") && pl_name_problem("x."));
    CHECK(!pl_name_problem("Road trip " PERSIAN) && !pl_name_problem("common"));

    restart(in_root("main"));
    int m = pl_get("Mix");
    CHECK(pl_add(&pls[m], track("main/b.mp3")) && pl_add(&pls[m], track("main/a.mp3")));
    CHECK(!pl_add(&pls[m], track("main/a.mp3")));               /* once is enough */
    CHECK(pl_save(&pls[m]));
    toggle_favorite(track("main/a.mp3"));
    CHECK(pl_find("favorites") == 0 && pl_find("MIX") == 1);    /* Favorites first */

    restart(in_root("main"));
    CHECK(npls == 2 && (tracks[track("main/a.mp3")].flags & TF_FAV));
    m = pl_find("Mix");
    CHECK(pls[m].n == 2 && pls[m].item[0] == track("main/b.mp3"));

    /* a playlist still plays when its folder isn't part of the library */
    restart(in_root("other"));
    m = pl_find("Mix");
    CHECK(pls[m].n == 2 && library_count() == 3);               /* 2 + the dropped song */
    CHECK(!in_library(&tracks[pls[m].item[0]]) && !(tracks[pls[m].item[0]].flags & TF_GONE));

    /* a file that disappears keeps its place, also after a save */
    CHECK(file_replace(in_root("main/b.mp3"), in_root("moved.mp3")));
    restart(in_root("main"));
    m = pl_find("Mix");
    CHECK(pls[m].n == 2 && (tracks[pls[m].item[0]].flags & TF_GONE) && library_count() == 3);
    CHECK(pl_save(&pls[m]));
    CHECK(file_replace(in_root("moved.mp3"), in_root("main/b.mp3")));
    restart(in_root("main"));
    m = pl_find("Mix");
    CHECK(pls[m].n == 2 && in_library(&tracks[pls[m].item[0]]));

    CHECK(pl_rename(m, "Favorites") < 0);
    m = pl_rename(m, "aaa");
    CHECK(m == 1 && pls[m].n == 2 && !file_mtime(in_root("playlists/Mix.m3u8")) && file_mtime(in_root("playlists/aaa.m3u8")));

    put("loose/import.m3u8", "\xEF\xBB\xBF#EXTM3U\r\n#EXTINF:1,x\r\ntwo.mp3\r\n../main/a.mp3\r\nhttp://radio/x.mp3\r\ntwo.mp3\r\n");
    int i = pl_import(in_root("loose/import.m3u8"));
    CHECK(i >= 0 && pls[i].n == 2);
    CHECK(pls[i].item[0] == track("loose/two.mp3") && pls[i].item[1] == track("main/a.mp3"));
    i = pl_import(in_root("loose/import.m3u8"));
    CHECK_STR(pls[i].name, "import (2)");
    CHECK(pl_delete(i) && !file_mtime(in_root("playlists/import (2).m3u8")) && track("main/a.mp3") >= 0);

    /* when a track is deleted, the numbers in every list follow */
    int a = track("main/a.mp3"), last = ntracks - 1;
    char *path = tracks[last].path;
    cur = last; q_last = last; upnext[0] = last; nupnext = 1;
    forget_track(a);
    CHECK(tracks[cur].path == path && tracks[q_last].path == path && tracks[upnext[0]].path == path);
    CHECK(path_find(path) == last - 1 && track("main/a.mp3") < 0);
    CHECK(pls[pl_find("aaa")].n == 1 && pls[pl_find("aaa")].item[0] == track("main/b.mp3"));
    CHECK(pls[pl_find("Favorites")].n == 0);
    cur = q_last = -1; nupnext = 0;
}

static void test_queue(void) {
    restart(in_root("main"));
    CHECK(nqueue == nview && nview == 4);             /* a, b, c, one song */
    /* the queue belongs to the list the song was started from */
    cur = q_last = view[1];
    rebuild_view();
    CHECK(queue[1] == view[1] && queue[2] == view[2]);   /* not shuffled around the current song */
    tab = TAB_FOLDERS;
    build_albums(); rebuild_albums_view();
    CHECK(nalbums == 3);
    for (int i = 0; i < nalbums; i++) if (!strcmp(albums[i], "sub")) open_album(i);
    CHECK(nview == 1 && nqueue == 4);
    switch_tab(TAB_TRACKS);
    CHECK(sel == 1);                                  /* back on the playing song */
    /* a search in that same list narrows it, clearing it brings it back */
    strcpy(query, "song"); qlen = 4;
    rebuild_view();
    CHECK(nview == 1 && nqueue == 1);
    clear_query(); rebuild_view();
    CHECK(nqueue == 4);
    /* shuffle: the current song first, every song once, stable while browsing */
    shuffle = 1;
    build_queue();
    CHECK(queue[0] == cur && nqueue == 4);
    int before[4], sum = 0;
    memcpy(before, queue, sizeof before);
    rebuild_view();
    CHECK(!memcmp(before, queue, sizeof before));
    for (int i = 0; i < 4; i++) sum += 1 << queue_pos(view[i]);
    CHECK(sum == 15);
    shuffle = 0;
    cur = q_last = -1;
}

/* ---- playing from a search, with the real keys ---- */

/* programs called ffplay and ffprobe that do nothing, first on PATH */
static void stand_ins(void) {
#ifdef _WIN32
    static WCHAR self[PATH_MAX], to[PATH_MAX], path[32768];
    GetModuleFileNameW(NULL, self, PATH_MAX);            /* this program: see main() */
    utf8_to_wide(in_root("ffplay.exe"), to, PATH_MAX);
    CHECK(CopyFileW(self, to, FALSE));
    utf8_to_wide(in_root("ffprobe.exe"), to, PATH_MAX);
    CHECK(CopyFileW(self, to, FALSE));
    int n = utf8_to_wide(root, path, PATH_MAX) ? (int)wcslen(path) : 0;
    path[n++] = L';';
    GetEnvironmentVariableW(L"PATH", path + n, (DWORD)(32768 - n));
    SetEnvironmentVariableW(L"PATH", path);
#else
    static char path[32768];
    put("ffplay", "#!/bin/sh\n"); put("ffprobe", "#!/bin/sh\n");
    CHECK(!chmod(in_root("ffplay"), 0755) && !chmod(in_root("ffprobe"), 0755));
    snprintf(path, sizeof path, "%s:%s", root, getenv("PATH") ? getenv("PATH") : "");
    setenv("PATH", path, 1);
#endif
}

#define ESC "\x1b"
static void keys(const char *s) { for (; *s; s++) handle_key((unsigned char)*s); }

static void open_in(char tab_key, const char *name) {
    handle_key(tab_key);
    select_album(name);
    handle_key('\r');
    CHECK(in_album && !strcasecmp(cur_album, name));
}

/* the playing song, without the extension */
static const char *playing(void) {
    static char name[1024];
    if (cur < 0) return "(nothing)";
    snprintf(name, sizeof name, "%s", base_name(tracks[cur].path));
    *strrchr(name, '.') = '\0';
    return name;
}
static int highlighted(void) { return sel < nview && view[sel] == cur; }

/* "2" finds jazz 2 and rock 2; jazz 2 is played */
static void play_found(void) {
    restart(in_root("mix"));
    keys("/2\r");
    CHECK(nview == 2);
    CHECK_STR(playing(), "jazz 2");
}

static void test_search_queue(void) {
    make_dir(in_root("mix")); make_dir(in_root("mix/jazz")); make_dir(in_root("mix/rock"));
    put("mix/jazz/jazz 1.mp3", "x"); put("mix/jazz/jazz 2.mp3", "x"); put("mix/jazz/jazz 3.mp3", "x");
    put("mix/rock/rock 1.mp3", "x"); put("mix/rock/rock 2.mp3", "x"); put("mix/rock/rock 3.mp3", "x");
    stand_ins();
    guide_open = 0;

    /* while the filter is on, its results are the list */
    play_found();
    keys("n"); CHECK_STR(playing(), "rock 2");

    /* esc: the whole list, with the highlight on the song and going along */
    play_found();
    keys(ESC); CHECK(nview > 2 && highlighted());
    keys("n"); CHECK_STR(playing(), "jazz 3"); CHECK(highlighted());
    keys("b"); CHECK_STR(playing(), "jazz 2"); CHECK(highlighted());

    /* any other way out does the same */
    play_found();
    keys("\tn"); CHECK_STR(playing(), "jazz 3");
    play_found();
    keys("6n"); CHECK_STR(playing(), "jazz 3");
    play_found();
    keys("\t1"); CHECK(highlighted());
    keys("n"); CHECK_STR(playing(), "jazz 3");

    /* a list opened after the search is what plays next, and then stays the queue */
    for (int esc = 0; esc < 2; esc++) {
        play_found();
        if (esc) keys(ESC);
        open_in('3', "rock");
        keys("n"); CHECK_STR(playing(), "rock 1"); CHECK(highlighted());
        open_in('3', "jazz");
        keys("n"); CHECK_STR(playing(), "rock 2");
    }
    play_found();                                     /* also after a song from no list on the screen */
    keys("\tn");
    open_in('3', "rock");
    keys("n"); CHECK_STR(playing(), "rock 1");

    /* an empty list has nothing to go on with */
    play_found();
    pl_get("Empty");
    open_in('5', "Empty");
    CHECK(nview == 0);
    keys("n"); CHECK_STR(playing(), "jazz 3");

    /* a search inside a list goes back to that list */
    restart(in_root("mix"));
    open_in('3', "rock");
    keys("/1\r\tn"); CHECK_STR(playing(), "rock 2");

    /* shuffled: every song of the opened list, and no search results from elsewhere */
    play_found();
    shuffle = 1;
    build_queue();
    open_in('3', "rock");
    int seen = 0;
    for (int i = 0; i < 3; i++) { keys("n"); CHECK(!strncmp(playing(), "rock ", 5)); seen |= 1 << (playing()[5] - '1'); }
    CHECK(seen == 7);
    shuffle = 0;

    /* a song picked from a list keeps that list, whatever is searched or opened */
    restart(in_root("mix"));
    keys("\r"); CHECK_STR(playing(), "jazz 1");
    open_in('3', "rock");
    keys("n"); CHECK_STR(playing(), "jazz 2");
    keys("1/zzz\r"); CHECK(nview == 0);
    keys("\tn"); CHECK_STR(playing(), "jazz 3");       /* found nothing: the music goes on */
    int all = nqueue;
    keys("3/rock");                                   /* filters the folders, not the queue */
    refresh_lists(0);
    CHECK(nqueue == all && nalview == 1);
    keys(ESC);

    stop_child();
    probe_cancel(&lyric_probe);
    cur = q_last = -1;
}

static void test_cache(void) {
    restart(in_root("main"));
    int a = track("main/b.mp3");
    tracks[a].title = strpool("Tab\\n title"); tracks[a].dur = 12.5; tracks[a].trackno = 7;
    put("library.tsv", "1\t5.000\t0\tGone\t\t\t");
    FILE *f = u8_fopen(cache_file, "ab");
    put_escaped(f, in_root("main/deleted.mp3")); fputs("\n1\t6.000\t0\tElsewhere\t\t\t", f);
    put_escaped(f, in_root("elsewhere/x.mp3")); fputs("\n", f);
    fclose(f);
    save_cache();
    load_cache();
    int gone = 0, elsewhere = 0;
    for (int i = 0; i < ncache; i++) {
        gone += cache[i].title && !strcmp(cache[i].title, "Gone");
        elsewhere += cache[i].title && !strcmp(cache[i].title, "Elsewhere");
    }
    CHECK(!gone && elsewhere == 1);                   /* stale entries go, other folders' stay */
    free_cache();
    tracks[a].probed = 0; tracks[a].title = NULL; tracks[a].dur = -1;
    cache_fill();
    CHECK(tracks[a].probed && tracks[a].dur == 12.5 && tracks[a].trackno == 7);
    CHECK_STR(tracks[a].title ? tracks[a].title : "(none)", "Tab\\n title");
}

static void test_text(void) {
    char buf[64], small[8] = "ab";
    int n = 2;
    CHECK_STR(fit_text("abc", buf, sizeof buf, 5), "abc  ");
    CHECK_STR(fit_text("\xE6\x97\xA5\xE6\x9C\xAC", buf, sizeof buf, 3), "\xE6\x97\xA5 ");   /* wide letters take two cells */
    snprintf(paste_buf, sizeof paste_buf, PERSIAN);
    CHECK(!text_edit(small, sizeof small, &n, KEY_PASTE, 0) && n == 2);     /* no room: unchanged */
    n = snprintf(buf, sizeof buf, "x" PERSIAN);
    CHECK(text_edit(buf, sizeof buf, &n, 127, 0) && n == 7);                /* one letter, two bytes */
}

int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) return 0;                           /* started as ffplay or ffprobe: see stand_ins() */
    setup();
    test_folders();
    test_drops();
    test_playlists();
    test_queue();
    test_search_queue();
    test_cache();
    test_text();
#ifdef _WIN32
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof cmd, "rmdir /s /q \"%.3000s\"", root);
#else
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof cmd, "rm -rf '%.3000s'", root);
#endif
    if (strlen(root) > 8 && system(cmd) != 0) fprintf(stderr, "could not clean up %s\n", root);
    if (failures) { fprintf(stderr, "%d of %d checks failed\n", failures, checks); return 1; }
    printf("ok: %d library checks\n", checks);
    return 0;
}
