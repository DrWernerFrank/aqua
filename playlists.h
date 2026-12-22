/* Playlists, and the list of songs dropped onto the player.
 *
 * Both are plain .m3u8 files next to the settings: one absolute path per line,
 * so any other player can open them and they can be edited by hand. A song that
 * has gone missing keeps its place (TF_GONE) - an unplugged drive must not
 * quietly empty a playlist. */
#define FAVORITES "Favorites"
typedef struct { char *name; int *item; int n, cap; } Playlist;   /* item[] = track numbers, in order */
static Playlist *pls = NULL;             /* Favorites first, then by name */
static int npls = 0;

/* ---- .m3u / .m3u8 files ---- */

static int hexval(int c);

/* "file:///home/me/a%20song.mp3" -> a path, in place */
static char *uri_to_path(char *s) {
    if (strncasecmp(s, "file://", 7) != 0) return s;
    s += 7;
    if (*s && !IS_SEP(*s)) {             /* file://host/path */
        char *slash = strchr(s, '/');
        if (slash) s = slash;
    }
#ifdef _WIN32
    if (*s == '/' && isalpha((unsigned char)s[1]) && s[2] == ':') s++;
#endif
    char *w = s;
    for (char *r = s; *r; ) {
        int hi = r[0] == '%' ? hexval((unsigned char)r[1]) : -1;
        int lo = hi >= 0 ? hexval((unsigned char)r[2]) : -1;
        if (lo >= 0 && (hi || lo)) { *w++ = (char)(hi * 16 + lo); r += 3; }
        else *w++ = *r++;
    }
    *w = '\0';
    return s;
}

static int is_abs(const char *p) {
#ifdef _WIN32
    return (isalpha((unsigned char)p[0]) && p[1] == ':' && IS_SEP(p[2])) || (IS_SEP(p[0]) && IS_SEP(p[1]));
#else
    return p[0] == '/';
#endif
}

/* The track a path belongs to, adding it if it is new. Being known doesn't put
 * it in the library: the caller sets TF_ADDED for that. */
static int track_for_path(const char *path) {
    int i = path_find(path);
    if (i >= 0) return i;
    long mtime = file_mtime(path);
    i = add_track(path, mtime);
    if (!mtime) tracks[i].flags |= TF_GONE;
    return i;
}

/* every entry of a playlist file, as track numbers (malloc'd); -1 = unreadable */
static int m3u_read(const char *file, int **out) {
    *out = NULL;
    FILE *f = u8_fopen(file, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    if (size < 0 || size > (64L << 20)) { fclose(f); return -1; }
    char *text = xmalloc((size_t)size + 1);
    text[fread(text, 1, (size_t)size, f)] = '\0';
    fclose(f);

    char dir[PATH_MAX];                  /* relative entries are relative to the file */
    snprintf(dir, sizeof dir, "%s", file);
    char *slash = last_sep(dir);
    if (slash) *slash = '\0'; else strcpy(dir, ".");

    int n = 0, cap = 0;
    char *p = text;
    if (!strncmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    while (*p) {
        char *line = p;
        p += strcspn(p, "\r\n");
        while (*p == '\r' || *p == '\n') *p++ = '\0';
        if (*line == '#' || !*line) continue;
        char wide[PATH_MAX];
#ifdef _WIN32
        /* an old .m3u is in the system code page, not UTF-8 */
        WCHAR w[PATH_MAX];
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1, w, PATH_MAX) &&
            MultiByteToWideChar(CP_ACP, 0, line, -1, w, PATH_MAX) &&
            wide_to_utf8(w, wide, sizeof wide)) line = wide;
#else
        (void)wide;
#endif
        line = uri_to_path(line);
        if (strstr(line, "://")) continue;                       /* a stream, not a file */
        char full[PATH_MAX], abs[PATH_MAX];
        int len = is_abs(line) ? snprintf(full, sizeof full, "%s", line)
                               : snprintf(full, sizeof full, "%s" SEP "%s", dir, line);
        if (len <= 0 || (size_t)len >= sizeof full) continue;
#ifdef _WIN32
        const char *path = abs_path(full, abs) ? abs : full;     /* unify the separators */
#else
        const char *path = is_abs(line) ? full : abs_path(full, abs) ? abs : full;
#endif
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            *out = realloc(*out, (size_t)cap * sizeof **out);
            if (!*out) { perror("realloc"); exit(1); }
        }
        (*out)[n++] = track_for_path(path);
    }
    free(text);
    return n;
}

static void m3u_line(FILE *f, const Track *t) {
    char name[1024];
    if (strpbrk(t->path, "\r\n")) return;                        /* the format cannot hold it */
    fprintf(f, "#EXTINF:%d,%s%s%s\n%s\n", t->dur > 0 ? (int)(t->dur + 0.5) : -1,
            t->artist ? t->artist : "", t->artist && *t->artist ? " - " : "",
            disp_title(t, name, sizeof name), t->path);
}

/* ---- playlists ---- */

/* A name becomes a file name, on Windows too: why it can't be used, or NULL */
static const char *pl_name_problem(const char *s) {
    static const char *const device[] = { "con", "prn", "aux", "nul", NULL };
    size_t n = strlen(s);
    if (!n) return "Type a name first";
    if (n > 100) return "That name is too long";
    for (const char *p = s; *p; p++)
        if ((unsigned char)*p < 32 || strchr("\\/:*?\"<>|", *p)) return "A name can't contain \\ / : * ? \" < > |";
    if (*s == '.' || s[n - 1] == '.' || *s == ' ' || s[n - 1] == ' ') return "A name can't start or end with a dot or space";
    for (int i = 0; device[i]; i++) if (!strcasecmp(s, device[i])) return "Windows reserves that name";
    if ((!strncasecmp(s, "com", 3) || !strncasecmp(s, "lpt", 3)) && n == 4 && isdigit((unsigned char)s[3]))
        return "Windows reserves that name";
    return NULL;
}

static void pl_file(const char *name, char *out, size_t cap) {
    snprintf(out, cap, "%.*s" SEP "%s.m3u8", (int)(cap > 256 ? cap - 256 : 0), playlist_dir, name);
}

static int pl_find(const char *name) {
    for (int i = 0; i < npls; i++) if (!strcasecmp(pls[i].name, name)) return i;
    return -1;
}

static int pl_before(const char *a, const char *b) {
    int fa = !strcasecmp(a, FAVORITES), fb = !strcasecmp(b, FAVORITES);
    return fa != fb ? fa : strcasecmp(a, b) < 0;
}

/* the playlist called `name`, created (in memory) if needed */
static int pl_get(const char *name) {
    int i = pl_find(name);
    if (i >= 0) return i;
    pls = realloc(pls, (size_t)(npls + 1) * sizeof *pls);
    if (!pls) { perror("realloc"); exit(1); }
    for (i = npls; i > 0 && pl_before(name, pls[i - 1].name); i--) pls[i] = pls[i - 1];
    memset(&pls[i], 0, sizeof pls[i]);
    pls[i].name = xstrdup(name);
    npls++;
    return i;
}

static int pl_save(const Playlist *p) {
    char file[PATH_MAX];
    make_dir(playlist_dir);
    pl_file(p->name, file, sizeof file);
    FILE *f = save_begin(file);
    if (f) {
        fputs("#EXTM3U\n", f);
        for (int i = 0; i < p->n; i++) m3u_line(f, &tracks[p->item[i]]);
        if (save_commit(f, file)) return 1;
    }
    notice("Could not save the playlist \"%s\" - is the disk full or read-only?", p->name);
    return 0;
}

static int pl_pos(const Playlist *p, int track) {
    for (int i = 0; i < p->n; i++) if (p->item[i] == track) return i;
    return -1;
}

/* 0 if it is already there: a song is in a playlist once */
static int pl_add(Playlist *p, int track) {
    if (pl_pos(p, track) >= 0) return 0;
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 16;
        p->item = realloc(p->item, (size_t)p->cap * sizeof *p->item);
        if (!p->item) { perror("realloc"); exit(1); }
    }
    p->item[p->n++] = track;
    if (!strcasecmp(p->name, FAVORITES)) tracks[track].flags |= TF_FAV;
    return 1;
}

static void pl_remove(Playlist *p, int track) {
    int i = pl_pos(p, track);
    if (i < 0) return;
    p->n--;
    memmove(p->item + i, p->item + i + 1, (size_t)(p->n - i) * sizeof *p->item);
    if (!strcasecmp(p->name, FAVORITES)) tracks[track].flags &= ~TF_FAV;
}

static void pl_mark_favorites(const Playlist *p, int on) {
    if (strcasecmp(p->name, FAVORITES) != 0) return;
    for (int i = 0; i < p->n; i++)
        if (on) tracks[p->item[i]].flags |= TF_FAV; else tracks[p->item[i]].flags &= ~TF_FAV;
}

static void pl_free(int i) {
    pl_mark_favorites(&pls[i], 0);
    free(pls[i].name);
    free(pls[i].item);
    npls--;
    memmove(pls + i, pls + i + 1, (size_t)(npls - i) * sizeof *pls);
}

/* removes the list, never the songs */
static int pl_delete(int i) {
    char file[PATH_MAX];
    pl_file(pls[i].name, file, sizeof file);
    if (!file_remove(file) && file_mtime(file)) return 0;
    pl_free(i);
    return 1;
}

/* returns the new position (the list is sorted), or -1 */
static int pl_rename(int i, const char *name) {
    char from[PATH_MAX], to[PATH_MAX];
    int clash = pl_find(name);
    if (clash >= 0 && clash != i) return -1;
    pl_file(pls[i].name, from, sizeof from);
    pl_file(name, to, sizeof to);
    if (!file_replace(from, to)) return -1;
    pl_mark_favorites(&pls[i], 0);
    Playlist p = pls[i];
    npls--;
    memmove(pls + i, pls + i + 1, (size_t)(npls - i) * sizeof *pls);
    int k = pl_get(name);
    pls[k].item = p.item; pls[k].n = p.n; pls[k].cap = p.cap;
    free(p.name);
    pl_mark_favorites(&pls[k], 1);
    return k;
}

static void pl_load(const char *filename) {
    char name[1024], file[PATH_MAX];
    size_t n = strlen(filename);
    if (n < 6 || n - 5 >= sizeof name || strcasecmp(filename + n - 5, ".m3u8") != 0) return;
    snprintf(name, sizeof name, "%.*s", (int)(n - 5), filename);
    int len = snprintf(file, sizeof file, "%s" SEP "%s", playlist_dir, filename), *items;
    if (len < 0 || (size_t)len >= sizeof file) return;
    int count = m3u_read(file, &items);
    if (count < 0) return;
    int k = pl_get(name);
    for (int i = 0; i < count; i++) pl_add(&pls[k], items[i]);
    free(items);
}

static void pl_load_all(void) {
#ifdef _WIN32
    char pattern[PATH_MAX + 8], name[MAX_PATH * 4];
    WCHAR wide[PATH_MAX];
    WIN32_FIND_DATAW fd;
    snprintf(pattern, sizeof pattern, "%s\\*.m3u8", playlist_dir);
    HANDLE h = utf8_to_wide(pattern, wide, PATH_MAX) ? FindFirstFileW(wide, &fd) : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) return;
    do if (wide_to_utf8(fd.cFileName, name, sizeof name)) pl_load(name); while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(playlist_dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d)); ) if (e->d_name[0] != '.') pl_load(e->d_name);
    closedir(d);
#endif
}

/* copy someone else's playlist file into aqua; returns its position, or -1 */
static int pl_import(const char *file) {
    char stem[128], name[160];
    int *items, count = m3u_read(file, &items);
    if (count <= 0) { free(items); return -1; }
    const char *base = last_sep((char *)file);
    base = base ? base + 1 : file;
    const char *dot = strrchr(base, '.');
    int n = dot ? (int)(dot - base) : (int)strlen(base);
    if (n > 90) n = 90;
    while (n > 0 && ((unsigned char)base[n] & 0xC0) == 0x80) n--;
    snprintf(stem, sizeof stem, "%.*s", n, base);
    for (char *p = stem; *p; p++) if ((unsigned char)*p < 32 || strchr("\\/:*?\"<>|", *p)) *p = '_';
    if (pl_name_problem(stem)) strcpy(stem, "Imported");
    snprintf(name, sizeof name, "%s", stem);
    for (int i = 2; pl_find(name) >= 0; i++) snprintf(name, sizeof name, "%s (%d)", stem, i);
    int k = pl_get(name);
    for (int i = 0; i < count; i++) pl_add(&pls[k], items[i]);
    free(items);
    pl_save(&pls[k]);
    return k;
}

/* ---- songs dropped onto the player ---- */

static void added_load(void) {
    int *items, n = m3u_read(added_file, &items);
    for (int i = 0; i < n; i++) tracks[items[i]].flags |= TF_ADDED;
    free(items);
}

static void added_save(void) {
    FILE *f = save_begin(added_file);
    int ok = 0;
    if (f) {
        fputs("#EXTM3U\n", f);
        for (int i = 0; i < ntracks; i++) if (tracks[i].flags & TF_ADDED) m3u_line(f, &tracks[i]);
        ok = save_commit(f, added_file);
    }
    if (!ok) notice("Could not save the list of added songs - is the disk full or read-only?");
}
