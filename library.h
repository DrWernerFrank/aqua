/* The library while aqua runs: scanning the music folders, adding and removing
 * them, dropping files onto the window, and reading new tags in the background. */

/* ---- reading tags in the background ---- */
#define PROBE_JOBS 6                     /* ffprobes running at once */
static Probe probes[PROBE_JOBS];
static int probe_next = 0;               /* tracks before this one are done or being probed */
static int probe_unsaved = 0;            /* new tags the cache file doesn't have yet */
static int probe_undrawn = 0;            /* new tags the lists don't show yet */
static double probe_shown = 0;

/* one round; returns 1 while there is work left */
static int probe_tick(void) {
    int running_jobs = 0, started = 0;
    for (int i = 0; i < PROBE_JOBS; i++) {
        Probe *p = &probes[i];
        int r = p->busy ? probe_poll(p) : 0, k;
        if (r > 0 && (k = path_find(p->path)) >= 0) {
            probe_apply(&tracks[k], p->out);
            tracks[k].probed = 1;
            probe_unsaved = probe_undrawn = 1;
        }
        /* starting a process takes a few ms on Windows: two per round keep the
         * keys responsive */
        while (!p->busy && probe_next < ntracks && started < 2) {
            Track *t = &tracks[probe_next++];
            if (t->probed || (t->flags & TF_GONE)) continue;
            started++;
            if (!probe_start(p, t->path, 0)) {
                probe_next = ntracks;
                notice("Could not start ffprobe - install ffmpeg and make sure it is on PATH");
            }
        }
        running_jobs += p->busy;
    }
    int working = running_jobs || probe_next < ntracks;
    /* sorting everything again is the expensive part: not for every file */
    if (probe_undrawn && (!working || now_sec() - probe_shown > 0.7)) {
        refresh_lists(0);
        probe_undrawn = 0;
        probe_shown = now_sec();
    }
    if (!working && probe_unsaved) { probe_unsaved = 0; save_cache(); }
    return working;
}

/* tracks were added or changed: tags from the cache now, the rest by ffprobe */
static void library_meta(void) {
    cache_fill();
    probe_next = 0;
}

/* ---- music folders ---- */

/* bring the library in line with what is in the loaded folders right now */
static void library_scan(void) {
    for (int i = 0; i < ntracks; i++) tracks[i].flags &= ~TF_SEEN;
    for (int i = 0; i < nfolders; i++) {
        MusicFolder *f = &folders[i];
        if (!f->loaded) continue;
        f->missing = !is_dir(*f->path ? f->path : SEP);
        f->count = f->missing ? 0 : scan_dir(f->path, SCAN_DEPTH);
    }
    for (int i = 0; i < ntracks; i++) {
        Track *t = &tracks[i];
        if (t->flags & TF_SEEN) t->flags = (short)((t->flags | TF_FOLDER) & ~TF_GONE);
        else {
            t->flags &= ~TF_FOLDER;
            if (file_mtime(t->path)) t->flags &= ~TF_GONE; else t->flags |= TF_GONE;
        }
    }
}

static int library_count(void) {
    int n = 0;
    for (int i = 0; i < ntracks; i++) n += in_library(&tracks[i]);
    return n;
}

/* absolute, without the trailing separator (so "/" is "" and "C:\" is "C:") */
static int folder_path(const char *in, char *out) {
    if (!abs_path(in, out)) return 0;
    size_t n = strlen(out);
    while (n && IS_SEP(out[n - 1])) out[--n] = '\0';
    return 1;
}

/* the last part of a path, for messages */
static const char *base_name(const char *path) {
    const char *s = last_sep((char *)path);
    return s && s[1] ? s + 1 : path;
}

/* add a folder to the library and the saved list; returns its position or -1 */
static int folder_add(const char *typed) {
    char path[PATH_MAX];
    if (!folder_path(typed, path) || !is_dir(*path ? path : SEP)) { notice("No such folder: %s", typed); return -1; }
    int at = -1;
    for (int i = 0; i < nfolders; i++) {
        if (path_eq(folders[i].path, path)) at = i;
        else if (folders[i].loaded && !folders[i].missing && path_under(path, folders[i].path)) {
            notice("Already included: it is inside %s", folders[i].path);
            return -1;
        }
    }
    if (at >= 0 && folders[at].loaded && !folders[at].missing) { notice("That folder is already in the list"); return -1; }
    int fresh = at < 0;
    if (fresh) {
        if (!folder_put(path)) { notice("That is the most folders aqua can keep (%d)", MAX_FOLDERS); return -1; }
        at = nfolders - 1;
    }
    folders[at].loaded = 1;
    int before = library_count();
    library_scan();
    if (!folders[at].count) {
        notice("No audio files in %s", path);
        if (fresh) { free(folders[at].path); nfolders--; }
        return -1;
    }
    /* once there is a saved list it replaces the launch folder, so that has
     * to be in it too - unless this run was pointed somewhere else on purpose */
    folders[at].saved = 1;
    if (!folders_override) {
        for (int i = 0; i < nfolders; i++) folders[i].saved = 1;
        snprintf(music_from, sizeof music_from, "%s", launch_arg);
    }
    save_settings();
    library_meta();
    refresh_lists(1);
    int n = library_count() - before;
    notice("Added %s: %d new song%s", base_name(path), n, n == 1 ? "" : "s");
    return at;
}

/* take a folder out of the library; its files are not touched */
static void folder_remove(int i) {
    if (i < 0 || i >= nfolders) return;
    int loaded = 0;
    for (int k = 0; k < nfolders; k++) loaded += folders[k].loaded;
    if (folders[i].loaded && loaded == 1) { notice("This is the only folder playing - add another one first"); return; }
    notice("Removed %s from the library (no files were deleted)", base_name(folders[i].path));
    free(folders[i].path);
    nfolders--;
    memmove(folders + i, folders + i + 1, (size_t)(nfolders - i) * sizeof *folders);
    if (!folders_override) {
        for (int k = 0; k < nfolders; k++) folders[k].saved = 1;
        snprintf(music_from, sizeof music_from, "%s", launch_arg);
    }
    save_settings();
    library_scan();
    library_meta();
    refresh_lists(1);
}

static void library_rescan(void) {
    int before = library_count();
    library_scan();
    library_meta();
    refresh_lists(1);
    int n = library_count() - before;
    if (n > 0)      notice("Rescanned: %d new song%s", n, n == 1 ? "" : "s");
    else if (n < 0) notice("Rescanned: %d song%s gone", -n, n == -1 ? "" : "s");
    else            notice("Rescanned: nothing new");
}

/* a track number is about to disappear: everything that holds one follows */
static void fix_index(int *v, int gone) {
    if (*v == gone) *v = -1;
    else if (*v > gone) --*v;
}

static void forget_track(int index) {
    int added = tracks[index].flags & TF_ADDED;
    int old_recent = nrecent, kept = 0;
    for (int i = 0; i < old_recent; i++) {
        if (recent[i] == index) continue;
        fix_index(&recent[i], index);
        recent[kept++] = recent[i];
    }
    nrecent = kept;
    char touched[64];                    /* playlists to write; more than this just all get written */
    memset(touched, 0, sizeof touched);
    for (int p = 0; p < npls; p++) {
        int had = pl_pos(&pls[p], index) >= 0;
        if (had) pl_remove(&pls[p], index);
        if (had && p < (int)sizeof touched) touched[p] = 1;
    }
    int w = 0;
    for (int i = 0; i < nupnext; i++) if (upnext[i] != index) upnext[w++] = upnext[i];
    nupnext = w;
    int was = queue_pos(index);
    if (q_last == index) {               /* carry on from the song before it */
        int p = queue_pos(index);
        q_last = p > 0 ? queue[p - 1] : -1;
    }
    if (was >= 0) queue_drop(was);
    ntracks--;
    memmove(tracks + index, tracks + index + 1, (size_t)(ntracks - index) * sizeof *tracks);
    fix_index(&cur, index);
    fix_index(&info_track, index);
    fix_index(&q_last, index);
    for (int i = 0; i < nupnext; i++) fix_index(&upnext[i], index);
    for (int i = 0; i < nqueue; i++) fix_index(&queue[i], index);
    for (int p = 0; p < npls; p++)
        for (int i = 0; i < pls[p].n; i++) fix_index(&pls[p].item[i], index);
    path_index(ntracks);
    probe_next = 0;
    nview = 0;                           /* rebuilt by the caller */
    for (int p = 0; p < npls; p++) if (p >= (int)sizeof touched || touched[p]) pl_save(&pls[p]);
    if (added) added_save();
    if (nrecent != old_recent) recent_save();
}

/* ---- drag and drop ----
 * A terminal hands a dropped file over as pasted text: the path, quoted or
 * escaped when it contains spaces, several of them separated by spaces.
 * KDE and some others send file:// addresses. */

/* take the next path out of dropped text; 0 = no more */
static int drop_next(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    size_t n = 0;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!*p) return 0;
#ifdef _WIN32
    /* a backslash is a separator here, and an apostrophe is only a quote
     * around a whole path: C:\It's.mp3 is a fine name */
    char quote = *p == '"' || *p == '\'' ? *p++ : 0;
    while (*p && (quote ? *p != quote : !strchr(" \t\r\n", *p))) {
        if (n + 1 < cap) out[n++] = *p;
        p++;
    }
    if (quote && *p) p++;
#else
    char quote = 0;
    for (; *p; p++) {
        if (quote ? *p == quote : (*p == '"' || *p == '\'')) { quote = quote ? 0 : *p; continue; }
        if (!quote && strchr(" \t\r\n", *p)) break;
        if (*p == '\\' && p[1] && (!quote || (quote == '"' && strchr("\\\"$`", p[1])))) p++;
        if (n + 1 < cap) out[n++] = *p;
    }
#endif
    out[n] = '\0';
    *pp = p;
    return 1;
}

static int has_ext(const char *path, const char *ext) {
    const char *dot = strrchr(path, '.');
    return dot && !strcasecmp(dot, ext);
}

/* one line of dropped/pasted text typed into a path field: a single path
 * loses its quotes, anything else goes in as it is */
static void drop_plain(const char *text, char *out, size_t cap) {
    const char *p = text;
    char one[PATH_MAX], more[8];
    if (drop_next(&p, one, sizeof one) && !drop_next(&p, more, sizeof more))
        snprintf(out, cap, "%s", uri_to_path(one));
    else snprintf(out, cap, "%s", text);
    for (char *s = out; *s; s++) if ((unsigned char)*s < 32) *s = ' ';
}

/* Songs join the library (and the open playlist, if one is showing), folders
 * become music folders, playlist files are imported. Everything is remembered;
 * the files stay where they are. Returns the first song's track number or -1. */
static int drop_paths(char **items, int n) {
    int added = 0, known = 0, bad = 0, others = 0, first = -1, listed = 0;
    int pl = tab == TAB_PLAYLISTS && in_album && cur_album ? pl_find(cur_album) : -1;
    char path[PATH_MAX];

    for (int k = 0; k < n; k++) {
        if (!*items[k] || !abs_path(items[k], path)) { bad++; continue; }
        if (is_dir(path)) {
            char dir[PATH_MAX];
            folder_add(path);            /* says what happened */
            if (pl >= 0 && folder_path(path, dir)) {
                for (int i = 0; i < ntracks; i++)
                    if (in_library(&tracks[i]) && path_under(tracks[i].path, dir)) listed += pl_add(&pls[pl], i);
            }
            others++;
        } else if (!file_mtime(path)) bad++;
        else if (has_ext(path, ".m3u") || has_ext(path, ".m3u8")) {
            int p = pl_import(path);
            if (p < 0) { bad++; continue; }
            notice("Imported playlist %s (%d song%s)", pls[p].name, pls[p].n, pls[p].n == 1 ? "" : "s");
            library_meta();
            if (pl >= 0) pl = pl_find(cur_album);                /* positions may have moved */
            others++;
        } else if (has_ext(path, ".lrc")) {
            if (!on_track_list() || sel >= nview) notice("Select the song first, then drop its lyrics");
            else if (import_lyrics(view[sel], path)) notice("Lyrics added to the selected song");
            else notice("Lyrics not added: the song already has an .lrc file, or this one can't be read");
            others++;
        } else if (is_audio(path)) {
            int i = track_for_path(path);
            if (in_library(&tracks[i])) known++;
            else { tracks[i].flags = (short)((tracks[i].flags | TF_ADDED) & ~TF_GONE); added++; }
            if (first < 0) first = i;
            if (pl >= 0) listed += pl_add(&pls[pl], i);
        } else bad++;
    }
    if (added) library_meta();
    if (added || listed || others) refresh_lists(1);
    if (first >= 0 && on_track_list()) select_in_view(first);

    if (listed)            notice("Added %d song%s to %s", listed, listed == 1 ? "" : "s", pls[pl].name);
    else if (added && bad) notice("Added %d song%s, skipped %d that aren't audio files", added, added == 1 ? "" : "s", bad);
    else if (added)        notice("Added %d song%s to your library", added, added == 1 ? "" : "s");
    else if (known)        notice(pl >= 0 ? "Already in this playlist" : known == 1 ? "That song is already in your library"
                                                                              : "Those songs are already in your library");
    else if (!others)      notice("Nothing to add there - drop audio files, folders or .m3u8 playlists");
    /* last, so that a failure to save is what the user gets to read */
    if (listed) pl_save(&pls[pl]);
    if (added) added_save();
    return first;
}

static int handle_drop(const char *text) {
    char item[PATH_MAX], **items = NULL;
    int n = 0;
    /* a single path with spaces may come without quotes */
    size_t len = strlen(text);
    if (len && len < sizeof item) {
        strcpy(item, text);
        while (len && strchr(" \r\n\t", item[len - 1])) item[--len] = '\0';
        if (len && (file_mtime(item) || is_dir(item))) {
            char *one = item;
            return drop_paths(&one, 1);
        }
    }
    for (const char *p = text; drop_next(&p, item, sizeof item); ) {
        items = xrealloc(items, (size_t)(n + 1) * sizeof *items);
        items[n++] = xstrdup(uri_to_path(item));
    }
    int first = drop_paths(items, n);
    for (int i = 0; i < n; i++) free(items[i]);
    free(items);
    return first;
}
