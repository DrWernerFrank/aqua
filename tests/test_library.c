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
    snprintf(recent_file, sizeof recent_file, "%s", in_root("recent.tsv"));
}

/* what a restart does, without the terminal */
static void restart(const char *arg) {
    while (npls) pl_free(0);
    while (nfolders) free(folders[--nfolders].path);
    ntracks = nview = nqueue = nupnext = 0;
    nrecent = queue_search = queue_open = sleep_mode = 0;
    info_track = -1;
    cur = q_last = -1; sel = 0; tab = TAB_TRACKS; in_album = 0;
    queue_fresh(); searching = q_loose = 0; clear_query();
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
    recent_load();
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
    for (int i = 0; i < nalbums; i++) if (!strcmp(group_label(albums[i]), "sub")) open_album(i);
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
    put("ffplay", "#!/bin/sh\nexec sleep 1\n"); put("ffprobe", "#!/bin/sh\n");
    CHECK(!chmod(in_root("ffplay"), 0755) && !chmod(in_root("ffprobe"), 0755));
    snprintf(path, sizeof path, "%s:%s", root, getenv("PATH") ? getenv("PATH") : "");
    setenv("PATH", path, 1);
#endif
}

#define ESC "\x1b"
static void keys(const char *s) { for (; *s; s++) handle_key((unsigned char)*s); }

static void open_in(char tab_key, const char *name) {
    handle_key(tab_key);
    for (int i = 0; i < nalview; i++)
        if (!strcasecmp(group_label(albums[alview[i]]), name)) alsel = i;
    handle_key('\r');
    CHECK(in_album && !strcasecmp(group_label(cur_album), name));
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

static void test_queue_page_and_crossfade(void) {
    restart(in_root("main"));
    stand_ins();
    sel = 0; play_selected();
    CHECK(queue_len() == nqueue - 1);
    int first = queue_item(0), second = queue_item(1);
    qsel = 0; queue_key('N');                         /* both to "up next" */
    qsel = 1; queue_key('N');
    CHECK(nupnext == 2 && upnext[0] == first);
    CHECK(queue_len() == nqueue - 1);                 /* up next isn't listed twice */
    qsel = 0; queue_key('J');
    CHECK(upnext[0] == second && upnext[1] == first && qsel == 1);
    queue_key('x');                                   /* gone from the whole list */
    CHECK(nupnext == 1 && upnext[0] == second && queue_len() == 2 && queue_pos(first) < 0);
    int third = queue_item(1);
    qsel = 1; queue_key('x');                         /* x below "up next" too */
    CHECK(queue_len() == 1 && queue_pos(third) < 0);
    refresh_lists(1);                                 /* and it stays gone */
    CHECK(queue_len() == 1 && queue_pos(third) < 0);

    xfade = 2;
    tracks[cur].dur = 100; base_elapsed = 0; t_start_sec = now_sec();
    crossfade_tick();                                 /* too early */
    CHECK(nupnext == 1);
    base_elapsed = 99;
    crossfade_tick();
    CHECK(cur == second && nupnext == 0);
#ifdef _WIN32
    CHECK(tail_h != NULL);
    stop_child();
    CHECK(tail_h == NULL);
#else
    CHECK(tail > 0);
    stop_child();
    CHECK(tail == -1);
#endif
    xfade = 0; cur = -1;
    probe_cancel(&lyric_probe);
}

/* one frame at the default 24x80 (no terminal), thrown away */
static void draw_quietly(void) {
#ifndef _WIN32
    fflush(stdout);
    int keep = dup(STDOUT_FILENO), null = open("/dev/null", O_WRONLY);
    dup2(null, STDOUT_FILENO);
    draw();
    dup2(keep, STDOUT_FILENO);
    close(keep); close(null);
#else
    draw();
#endif
}

static void test_ui_fixes(void) {
    restart(in_root("mix"));
    guide_open = 0;

    /* Backspace after a swap */
    kbsel = KB_NEXT; kb_assign('s');                  /* next = s, shuffle = n */
    kb_open = 1; keybinds_key(127); kb_open = 0;
    CHECK(kb_key[KB_NEXT] == 'n' && kb_key[KB_SHUFFLE] == 's');

    /* a fixed key or a built-in alias warns */
    for (const char *c = "xoceJ.?jG_"; *c; c++) {
        kb_open = 1; kbsel = KB_FAV; kb_capture = 1;
        keybinds_key(*c);
        CHECK(strstr(set_msg, "now off") != NULL);
        kb_defaults();
    }
    kb_open = 0;

    /* a taller window fills up again */
    tab = TAB_TRACKS; rebuild_view(); sel = nview - 1; scroll_top = sel;
    draw_quietly();
    CHECK(scroll_top == 0);
    tab = TAB_SETTINGS; settings_rows(); setsel = nset - 1; scroll_top = setsel;
    draw_quietly();
    CHECK(scroll_top < setsel && scroll_top <= (nset + 5 > 16 ? nset + 5 - 16 : 0));

    /* pasting a colour code */
    tab = TAB_SETTINGS; settings_rows();
    for (int i = 0; i < nset; i++) if (set_vis[i] == SET_ACCENT) setsel = i;
    settings_key('\r');
    CHECK(editing == 1);
    snprintf(paste_buf, sizeof paste_buf, "#ff0000\n");
    handle_key(KEY_PASTE);
    handle_key('\r');
    CHECK_STR(col[SET_ACCENT].code, "#ff0000");
    set_color(&col[SET_ACCENT], col[SET_ACCENT].def);
    setsel = 0;

    /* custom Up / Down / Quit in the playlist picker */
    kbsel = KB_DOWN; kb_assign('y');
    kbsel = KB_UP;   kb_assign('w');
    kbsel = KB_QUIT; kb_assign('z');
    switch_tab(TAB_TRACKS); sel = 0;
    pl_get("One"); pl_get("Two");
    keys("a");
    CHECK(pick_open);
    picksel = 0;
    keys("y"); CHECK(picksel == 1);
    keys("w"); CHECK(picksel == 0);
    keys("z"); CHECK(!pick_open);
    kb_defaults();

    /* esc after searching a list of names keeps the highlight */
    for (int typing = 0; typing < 2; typing++) {
        switch_tab(TAB_FOLDERS); alsel = 0;
        keys("/rock"); if (!typing) keys("\r");
        if (!typing && in_album) { back_to_albums(); }
        keys(ESC);
        CHECK(!query[0] && alsel < nalview && !strcmp(group_label(albums[alview[alsel]]), "rock"));
    }

    /* 'a' on an empty playlist says something */
    notice_text[0] = '\0';
    switch_tab(TAB_PLAYLISTS); select_album("One"); keys("a");
    CHECK(!pick_open && notice_text[0]);

    /* shuffle and repeat work in the lyrics view */
    int was = repeat;
    reader_key('r'); CHECK(repeat != was);
    repeat = was;

#ifdef _WIN32
    /* a non-Latin layout: the key's position counts */
    KEY_EVENT_RECORD ke = { .wVirtualScanCode = 0x02, .uChar.UnicodeChar = 0x6F1 };
    CHECK(key_from_event(&ke) == '1');
    ke.wVirtualScanCode = 0x35; ke.uChar.UnicodeChar = 0x61F; ke.dwControlKeyState = SHIFT_PRESSED;
    CHECK(key_from_event(&ke) == '?');
#endif

    /* folders with the same name stay apart */
    make_dir(in_root("x")); make_dir(in_root("x/live")); make_dir(in_root("y")); make_dir(in_root("y/live"));
    put("x/live/1.mp3", "x"); put("y/live/2.mp3", "x"); put("y/live/3.mp3", "x");
    restart(in_root("x"));
    CHECK(folder_add(in_root("y")) >= 0);
    switch_tab(TAB_FOLDERS);
    CHECK(nalbums == 3 && !strcmp(group_label(albums[0]), "live") && !strcmp(group_label(albums[1]), "live"));
    keys("/live\r"); CHECK(in_album || nalview == 2);
    if (in_album) back_to_albums();
    clear_query(); rebuild_albums_view();
    alsel = 1; keys("a"); CHECK(pick_open && npick == 2); keys(ESC);
    keys("\r"); CHECK(in_album && nview == 2);
    library_rescan();
    CHECK(in_album && nview == 2);
    keys(ESC); CHECK(!in_album && alsel == 1);
    folder_remove(1);
}

#ifndef _WIN32
/* stand-ins for the GLib calls behind the MPRIS metadata: record the strings */
static char mpris_seen[2048];
static GVariant *fake_string(const char *s) {
    size_t n = strlen(mpris_seen);
    snprintf(mpris_seen + n, sizeof mpris_seen - n, "%s|", s);
    return (GVariant *)1;
}
static GVariant *fake_wrap(GVariant *v) { return v; }
static GVariant *fake_entry(GVariant *k, GVariant *v) { (void)v; return k; }
static GVariant *fake_array(const GVariantType *t, GVariant *const *v, size_t n) { (void)t; (void)v; (void)n; return (GVariant *)1; }
static GVariant *fake_strv(const char *const *v, long n) { if (n == 1) fake_string(v[0]); return (GVariant *)1; }
static int fake_utf8(const char *s, long n, const char **e) { (void)s; (void)n; (void)e; return 1; }
#endif

/* the playlist "Fix" with the first four songs of mix/, open, `at` playing */
static void open_fix(int at) {
    restart(in_root("mix"));
    guide_open = 0; shuffle = 0; repeat = REP_OFF;
    int old = pl_find("Fix");
    if (old >= 0) pl_delete(old);
    int p = pl_get("Fix");
    const char *songs[] = { "mix/jazz/jazz 1.mp3", "mix/jazz/jazz 2.mp3", "mix/jazz/jazz 3.mp3", "mix/rock/rock 1.mp3" };
    for (int i = 0; i < 4; i++) pl_add(&pls[p], track(songs[i]));
    pl_save(&pls[p]);
    open_in('5', "Fix");
    sel = at; play_selected();
    CHECK(nqueue == 4);
}

static void test_playback_fixes(void) {
    /* removing the playing song goes on from where it was */
    open_fix(1);
    keys("x"); CHECK(nqueue == 3);
    next_track(); CHECK_STR(playing(), "jazz 3");
    open_fix(2);
    toggle_favorite(cur); toggle_favorite(cur);
    open_in('5', FAVORITES); sel = 0; play_selected();
    toggle_favorite(track("mix/jazz/jazz 1.mp3")); toggle_favorite(cur);
    toggle_favorite(track("mix/jazz/jazz 1.mp3"));

    /* renaming the playing playlist keeps the queue, also when it fails */
    open_fix(1);
    pl_target = pl_find("Fix"); name_start(NAME_RENAME, "Fixed"); name_finish();
    CHECK(nqueue == 4 && !strcmp(queue_src.key, "Fixed"));
    CHECK(file_remove(in_root("playlists/Fixed.m3u8")));
    pl_target = pl_find("Fixed"); name_start(NAME_RENAME, "Other"); name_finish();
    refresh_lists(1);
    CHECK(nqueue == 4 && !strcmp(queue_src.key, "Fixed"));
    /* deleting it goes on to all tracks */
    pl_save(&pls[pl_find("Fixed")]);
    pl_target = pl_find("Fixed"); pl_confirm = 1; keys("y");
    CHECK(pl_find("Fixed") < 0 && nqueue >= 6);

    /* shuffled: f, a, a drop and a rescan leave what was dealt alone */
    open_fix(0);
    toggle_shuffle();
    next_track(); next_track();
    int dealt[4]; memcpy(dealt, queue, sizeof dealt);
    int at = queue_pos(q_last);
    toggle_favorite(cur); library_rescan();
    pl_add(&pls[pl_find("Fix")], track("mix/rock/rock 2.mp3")); refresh_lists(1);
    drop1("\"%s\"%s", in_root("loose/two.mp3"), "");
    CHECK(nqueue >= 5 && queue_pos(q_last) == at && !memcmp(dealt, queue, (size_t)(at + 1) * sizeof *queue));
    int n = 0;
    for (int i = 0; i < nqueue; i++) if (n < 4 && queue[i] == dealt[n]) n++;
    CHECK(n == 4);                                    /* and in the same order */
    toggle_favorite(cur);
    shuffle = 0;

    /* seeking while paused stays paused */
    open_fix(0);
    tracks[cur].dur = 100;
    toggle_pause(); seek(10);
    CHECK(paused && elapsed() >= 9 && elapsed() < 12);
#ifdef _WIN32
    CHECK(WaitForSingleObject(child_h, 300) == WAIT_TIMEOUT);   /* suspended, or it would have exited */   /* the stand-in would exit at once */
#else
    int st = 0;
    CHECK(waitpid(child, &st, WUNTRACED) == child && WIFSTOPPED(st));
#endif
    stop_child();

    /* s, r and the volume key on the lyrics page; none of them seeks */
    open_fix(0);
    tracks[cur].dur = 100; base_elapsed = 50; t_start_sec = now_sec();
    int was_shuffle = shuffle, was_repeat = repeat, was_volume = volume, gen = play_gen;
    reader_key('s'); CHECK(shuffle != was_shuffle);
    reader_key('r'); CHECK(repeat != was_repeat);
    reader_key('_'); CHECK(volume < was_volume || !was_volume);
    CHECK(play_gen == gen);
    shuffle = was_shuffle; repeat = was_repeat; volume = was_volume; save_settings();

    /* no fade-out into silence */
    open_fix(3);
    xfade = 2;
    CHECK(!has_next() && fade_out_len(100) == 0);
    tracks[cur].dur = 100; base_elapsed = 99; t_start_sec = now_sec();
    crossfade_tick();
    CHECK_STR(playing(), "rock 1");
    repeat = REP_ALL; CHECK(fade_out_len(100) == 2);
    repeat = REP_OFF; xfade = 0;

    /* "up next" after the last removed song, or with nothing played: once only */
    open_fix(0);
    keys("x");                                        /* the playing one, the first */
    toggle_upnext(track("mix/jazz/jazz 3.mp3"));
    next_track(); CHECK_STR(playing(), "jazz 3");
    next_track(); CHECK_STR(playing(), "jazz 2");
    next_track(); CHECK_STR(playing(), "rock 1");

    /* x on the queue page takes out an "up next" song already played, too */
    open_fix(2);
    int first = track("mix/jazz/jazz 1.mp3");
    toggle_upnext(first);
    qsel = 0; queue_key('x');
    CHECK(!nupnext && queue_pos(first) < 0 && nqueue == 3);

    /* hand edits: songs added and removed around them, and a search left */
    open_fix(0);
    queue_key('x');                                   /* jazz 2 */
    int gone = track("mix/jazz/jazz 2.mp3"), fix = pl_find("Fix");
    pl_add(&pls[fix], track("mix/rock/rock 2.mp3")); refresh_lists(1);
    pl_remove(&pls[fix], track("mix/rock/rock 1.mp3")); refresh_lists(1);
    CHECK(queue_pos(gone) < 0 && nqueue == 3 && queue_pos(track("mix/rock/rock 2.mp3")) == 2);
    open_fix(0);
    keys("/jazz\r"); play_selected();
    queue_key('x');
    keys(ESC);
    CHECK(queue_pos(gone) < 0 && nqueue == 3);

#ifndef _WIN32
    /* MPRIS: title and artist, the file name without a tag, never the path */
    media_bus.variant_string = fake_string;
    media_bus.variant_object_path = fake_string;
    media_bus.variant_wrap = fake_wrap;
    media_bus.variant_entry = fake_entry;
    media_bus.variant_array = fake_array;
    media_bus.variant_strv = fake_strv;
    media_bus.utf8_validate = fake_utf8;
    mpris_seen[0] = '\0';
    media_property(NULL, NULL, NULL, NULL, "Metadata", NULL, NULL);
    CHECK(strstr(mpris_seen, "xesam:title|") && strstr(mpris_seen, "jazz 1|") && !strstr(mpris_seen, root));
    tracks[cur].title = strpool("Blue"); tracks[cur].artist = strpool("Miles");
    mpris_seen[0] = '\0';
    media_property(NULL, NULL, NULL, NULL, "Metadata", NULL, NULL);
    CHECK(strstr(mpris_seen, "Blue|") && strstr(mpris_seen, "Miles|") && strstr(mpris_seen, "xesam:artist|"));
    memset(&media_bus, 0, sizeof media_bus);
#endif

    stop_child();
    probe_cancel(&lyric_probe);
    pl_delete(pl_find("Fix"));
    cur = q_last = -1; nupnext = 0;
}

static void test_new_features(void) {
    open_fix(0);
    int original[4]; memcpy(original, queue, sizeof original);
    int rock2 = track("mix/rock/rock 2.mp3"), rock3 = track("mix/rock/rock 3.mp3");
    keys("Qrock");
    CHECK(queue_search && nqueue_matches == 3 && !memcmp(original, queue, sizeof original));
    keys(ESC);
    CHECK(!queue_search && nqueue == 4);
    keys("Qrock\r");
    CHECK(!queue_search && !queue_open && nqueue == 6 && !memcmp(original, queue, sizeof original));
    CHECK(queue[4] == rock2 && queue[5] == rock3 && cur == original[0]);
    keys("Qrock\r");
    CHECK(nqueue == 6);
    keys("1/jazz"); keys(ESC);
    refresh_lists(1);
    CHECK(nqueue == 6 && queue[4] == rock2 && queue[5] == rock3);
    keys("u"); qsel = queue_len() - 1;
    keys("t"); CHECK(info_track == rock3); keys(ESC);
    CHECK(queue_open && info_track < 0);
    keys("x"); refresh_lists(1);
    CHECK(queue_pos(rock3) < 0 && queue_pos(rock2) >= 0);
    keys(ESC);
    int played = cur, generation = play_gen;
    select_in_view(rock2); keys("t");
    CHECK(info_track == rock2 && cur == played && play_gen == generation);
    keys(ESC);
    play_and_follow(rock2);
    CHECK(nrecent >= 2 && recent[0] == rock2 && recent[1] == played);
    seek(10);
    CHECK(nrecent >= 2 && recent[0] == rock2 && recent[1] == played);

    stop_child(); restart(in_root("mix")); guide_open = 0;
    open_in('5', "Recently Played");
    rock2 = track("mix/rock/rock 2.mp3");
    CHECK(in_album && cur_album && !*cur_album && nview >= 2 && view[0] == rock2);
    keys("/rock 2\r");
    CHECK(cur == rock2 && nview == 1);
    stop_child(); cur = q_last = -1;
    keys("1Qrock\r");
    CHECK(nqueue == 3 && q_batch && cur == -1);
    keys(" "); CHECK_STR(playing(), "rock 1");
    for (int i = 0; i < RECENT_LIMIT + 5; i++) {
        char name[32]; snprintf(name, sizeof name, "history-%d.mp3", i);
        cur = track_for_path(in_root(name));
        tracks[cur].flags &= ~TF_GONE;
        remember_play(cur);
    }
    CHECK(nrecent == RECENT_LIMIT && recent[0] == cur);
    stop_child(); restart(in_root("mix"));
    CHECK(nrecent == RECENT_LIMIT && recent[0] == track("history-54.mp3"));
    CHECK(recent[RECENT_LIMIT - 1] == track("history-5.mp3"));
    forget_track(recent[0]);
    CHECK(nrecent == RECENT_LIMIT - 1 && recent[0] == track("history-53.mp3"));

    open_fix(0);
    xfade = 2; repeat = REP_ONE;
    switch_tab(TAB_SETTINGS);
    for (setsel = 0; setsel < nset - 1 && set_row() != SET_SLEEP; setsel++) { }
    keys("\r");
    CHECK(sleep_mode == -1 && !has_next());
    tracks[cur].dur = 100; base_elapsed = 99; t_start_sec = now_sec();
    crossfade_tick(); CHECK(cur == queue[0]);
    sleep_tick(1, now_sec());
    CHECK(!sleep_mode && cur < 0 && queue_from() == 1);
    next_track(); CHECK_STR(playing(), "jazz 2");
    keys("\r\r");
    CHECK(sleep_mode == 15 && sleep_deadline > now_sec());
    sleep_tick(0, sleep_deadline);
    CHECK(!sleep_mode && paused && cur >= 0);
    stop_child(); xfade = 0; repeat = REP_OFF;

    short samples[SC_FFT * 2];
    for (int i = 0; i < SC_FFT; i++) {
        samples[2 * i] = (short)(25000 * sin(6.283185307179586 * 46 * i / SC_FFT));
        samples[2 * i + 1] = (short)-samples[2 * i];        /* opposite phase must still show */
    }
    sc_w = SC_RING - 10;
    sc_push(samples, SC_FFT);
    double power[SC_FFT / 2];
    sc_spectrum(power);
    CHECK(power[46] > 0.5 && power[20] < 0.000001 && power[100] < 0.000001);
    sc_mode = SC_SPECTRUM;
    for (sc_blocks = 0; sc_blocks <= 1; sc_blocks++) {
        scope_render(64, 10);
        int lit = 0;
        for (int i = 0; i < 640; i++) lit += sc_cells[i] != 0;
        CHECK(lit > 0 && lit < 320);
    }
    memset(samples, 0, sizeof samples);
    sc_push(samples, SC_FFT);
    scope_render(64, 10);
    int lit = 0;
    for (int i = 0; i < 640; i++) lit += sc_cells[i] != 0;
    CHECK(!lit);
    save_settings(); sc_mode = SC_WAVE; load_settings(); CHECK(sc_mode == SC_SPECTRUM);
    probe_cancel(&lyric_probe);
}

int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) {                                   /* started as ffplay or ffprobe: see stand_ins() */
#ifdef _WIN32
        if (strstr(argv[0], "ffplay")) Sleep(200);    /* long enough to be paused */
#endif
        return 0;
    }
    setup();
    test_folders();
    test_drops();
    test_playlists();
    test_queue();
    test_search_queue();
    test_ui_fixes();
    test_queue_page_and_crossfade();
    test_playback_fixes();
    test_cache();
    test_text();
    test_new_features();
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
