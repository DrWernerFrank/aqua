/* aqua — a tiny, fast terminal music player.
 *
 * One source file for every platform. The whole player below is shared; only
 * the small platform layer at the edges differs, selected by the compiler:
 *
 *                    Linux / POSIX            Windows
 *   terminal         termios + ANSI           Console API + VT sequences
 *   input            select() on stdin        _kbhit()/ReadConsoleInputW()
 *   children         fork/exec + SIGSTOP      CreateProcess + thread suspend
 *   clock            clock_gettime(MONO)      QueryPerformanceCounter
 *   volume           pactl/wpctl/amixer       Core Audio session of ffplay
 *   fades            ffplay afade filter      session-volume ramp
 *   cache            ~/.cache/aqua            %LOCALAPPDATA%\aqua
 *
 * Audio output is always ffplay and durations/tags always ffprobe (ffmpeg).
 * Build:  make           (see README.md for platform-specific compiler flags)
 * Run:    aqua [directory]   (defaults to current directory)
 */

#ifdef _WIN32
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <sys/stat.h>
#include <dirent.h>       /* MinGW-w64 provides a POSIX dirent */
#include <direct.h>       /* _mkdir */
#include <io.h>
#include <fcntl.h>
#include <conio.h>        /* _kbhit / _getch */
#define COBJMACROS
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>     /* CommandLineToArgvW */
#include <tlhelp32.h>     /* Toolhelp: suspend/resume a child's threads */
#include <mmdeviceapi.h>  /* Core Audio: per-process volume without a restart */
#include <audiopolicy.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.media.h>
#include <systemmediatransportcontrolsinterop.h>

/* MinGW exposes the case-insensitive comparisons under different names */
#define strcasecmp  _stricmp
#define strncasecmp _strnicmp

/* how long the idle loop may sleep: Windows needs a steady tick for fades
 * and audio-session retries (it has no select() to wake on input) */
#define PLAT_MAX_IDLE_MS 25
#define PLAT_SCOPE_MS 4
#else
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE     /* or _POSIX_C_SOURCE hides half of the system headers */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <termios.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <limits.h>
#include <ctype.h>
#include <dlfcn.h>
#ifdef __GLIBC__
#include <malloc.h>   /* malloc_trim: hand freed cache pages back to the OS */
#endif

/* the idle loop can block in select() this long; a key wakes it at once */
#define PLAT_MAX_IDLE_MS 250
#define PLAT_SCOPE_MS 8
#endif

#include <math.h>

/* Paths are UTF-8 here. MinGW's PATH_MAX is 260, which is Windows' limit in
 * characters: a Persian or Japanese name takes 2-3 bytes per character, so a
 * buffer that size silently dropped songs with long names. */
#ifdef _WIN32
#undef PATH_MAX
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define SCAN_DEPTH 6            /* how many levels of subfolders are searched */

/* ---- palette ---- */
#define AQUA   "\033[38;5;44m"
#define AQUA_B "\033[1;38;5;44m"
#define GRAY   "\033[38;5;245m"
#define DGRAY  "\033[38;5;240m"
#define WHITE  "\033[38;5;252m"
#define RESET  "\033[0m"
#define INVAQ  "\033[7;38;5;44m"   /* reverse aqua = selected row */

/* key codes for keys that don't arrive as a single byte */
enum {
    KEY_UP = 1000, KEY_DOWN, KEY_RIGHT, KEY_LEFT,   /* arrows */
    KEY_HOME, KEY_END, KEY_PGUP, KEY_PGDN,
    KEY_DELETE, KEY_BTAB,                                      /* Shift-Tab */
    KEY_TEXT,                                      /* a non-ASCII letter, in key_utf8 */
    KEY_PASTE,                                     /* pasted or dropped text, in paste_buf */
    KEY_IGNORE = -2                                /* consumed, no action */
};

/* ---- track model ----
 * Fields are chosen for a small footprint in big libraries: `name` and
 * `abspath` are derived on demand (basename of path / canonical path in a
 * stack buffer), and folder/artist/album/group strings are interned, so
 * each distinct name is stored once no matter how many tracks share it. */
typedef struct {
    char *path;     /* full path passed to ffplay (relative to scan dir) */
    char *folder;   /* parent folder name (album fallback), interned */
    char *dir;      /* its whole path: what the Folders tab groups by */
    long  mtime;    /* file modification time, for cache validation */
    double dur;     /* seconds, -1 if unknown */
    /* metadata from tags (NULL when absent) */
    char *title;
    char *artist;   /* interned */
    char *album;    /* interned */
    char *group;    /* album if tagged, else folder; used for grouping/sort */
    int   trackno;  /* track number, 0 if unknown */
    short probed;   /* 1 once ffprobe answered (even "no duration"), or cache hit */
    short flags;    /* TF_* */
} Track;

/* Where a track came from. The library is TF_FOLDER | TF_ADDED; a track with
 * neither is only known because a playlist names it. */
enum { TF_FOLDER = 1,           /* found in one of the music folders */
       TF_ADDED  = 2,           /* dropped onto the player */
       TF_FAV    = 4,           /* in the Favorites playlist */
       TF_GONE   = 8,           /* the file is not there (deleted, drive unplugged) */
       TF_SEEN   = 16,          /* scratch bit for library_scan() and build_queue() */
       TF_DROPPED = 32,         /* taken out of the queue by hand */
       TF_QUEUED = 64,          /* explicitly appended from global search */
       TF_LIB    = TF_FOLDER | TF_ADDED };

static Track *tracks = NULL;
static int ntracks = 0, capacity = 0;

static int sel = 0;          /* highlighted row (index into view[]) */
static int cur = -1;         /* currently loaded track, -1 = none */
static int running = 1;      /* cleared to leave the main loop */

static int in_library(const Track *t) { return (t->flags & TF_LIB) && !(t->flags & TF_GONE); }

/* search/filter: view[] holds the track indices matching `query` */
static int *view = NULL;
static int nview = 0;
static char query[128] = "";
static int qlen = 0;
static int searching = 0;    /* 1 while typing a query */
static int queue_search = 0, queue_search_top = 0;
static int q_batch = 0;                 /* queue includes a confirmed global search */
static char queue_query[sizeof query];
static int queue_query_len, *queue_matches, nqueue_matches, queue_match_cap;
static int info_track = -1, info_top = 0, info_rows = 0;

/* tabs: a flat Tracks list, Albums / Folders / Artists / Playlists browsers,
 * the oscilloscope, Settings */
enum { TAB_TRACKS, TAB_ALBUMS, TAB_FOLDERS, TAB_ARTISTS, TAB_PLAYLISTS, TAB_SCOPE, TAB_SETTINGS, TAB_COUNT };
#define START_TABS 5                 /* the tabs "Start on tab" can choose: the ones before Scope */
static int tab = TAB_TRACKS;
static int in_album = 0;             /* 1 = drilled into an album's tracks */
static char *cur_album = NULL;      /* the album currently opened (owned string) */

/* album list (distinct groups), and its filtered view for search */
static char **albums = NULL;         /* points into tracks[].group (not owned) */
static int  *album_n = NULL;         /* track count per album */
static int   nalbums = 0;
static int  *alview = NULL;          /* album indices matching the query */
static int   nalview = 0;
static int   alsel = 0;              /* selection in the album list */

/* are we browsing a group list (albums/folders/artists/playlists) vs a track list? */
static int on_album_list(void) {
    return tab >= TAB_ALBUMS && tab <= TAB_PLAYLISTS && !in_album;
}

/* a list of tracks is showing (Tracks, or an opened album/folder/artist/playlist) */
static int on_track_list(void) { return tab <= TAB_PLAYLISTS && !on_album_list(); }

/* the string a track is grouped by in browse tab `bt` */
static const char *browse_key(const Track *t, int bt) {
    if (bt == TAB_FOLDERS) return t->dir;
    if (bt == TAB_ARTISTS) return (t->artist && *t->artist) ? t->artist : "(unknown)";
    return t->group;   /* albums (album tag, else folder) */
}

/* what a group is called on screen: folders are keyed by their whole path */
static const char *group_label(const char *key) {
    if (tab == TAB_PLAYLISTS && !*key) return "Recently Played";
    if (tab != TAB_FOLDERS) return key;
    const char *end = key;
    for (const char *p = key; *p; p++) if (*p == '/' || *p == '\\') end = p + 1;
    return end;
}

/* label for the active browse tab */
static const char *browse_label(void) {
    return tab == TAB_ARTISTS ? "Artists" : tab == TAB_FOLDERS ? "Folders"
         : tab == TAB_PLAYLISTS ? "Playlists" : "Albums";
}

/* the Tracks tab can be put in a different order with `o` */
static const char *const sort_names[] = { "title", "artist", "newest file", "length" };
static int track_sort = 0;

/* a short message on the line under the tabs; it goes away by itself */
static char notice_text[512] = "";
static double notice_until = 0;
static double now_sec(void);
static void notice(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice_text, sizeof notice_text, fmt, ap);
    va_end(ap);
    notice_until = now_sec() + 5;
}

/* ---- settings ----
 * Colours: the palette macros above carry the defaults (accent 44, text 252,
 * terminal background). Custom colours are stored as SGR parameters and
 * swapped in by apply_theme() as each line is flushed, so the whole UI
 * follows them. Everything here is saved to the settings file. */
enum { SET_ACCENT, SET_BG, SET_TEXT,          /* colour rows: index col[] */
       SET_SEEK, SET_VOLSTEP, SET_START, SET_MUSIC,
       SET_EXP_SCOPE,                                        /* experimental: oscilloscope on/off */
       SET_SC_MODE, SET_SC_SPAN, SET_SC_GAIN, SET_SC_TRIG,   /* oscilloscope */
       SET_SC_STYLE, SET_SC_FPS, SET_SC_DELAY,
       SET_SC_XYVIEW, SET_SC_SMOOTH,
       SET_SC_COLX, SET_SC_COLY,                             /* colour rows: col[3], col[4] */
       SET_CROSSFADE, SET_KEYBINDS,
       SET_SLEEP, SET_GUIDE, SET_RESET, SET_COUNT };
static const char *const set_names[SET_COUNT] = {
    "Accent color", "Background color", "Text color",
    "Seek step", "Volume step", "Start on tab", "Music folders",
    "Experimental: oscilloscope",
    "Scope mode", "Scope time span", "Scope gain", "Scope trigger",
    "Scope style", "Scope frame rate", "Scope sync delay",
    "Scope X-Y view", "Scope X-Y smoothing",
    "Scope X color (left)", "Scope Y color (right)",
    "Crossfade", "Custom keybinds",
    "Sleep timer", "Guide", "Reset all settings"
};
typedef struct {
    char code[12];        /* as shown to the user */
    char sgr[24];         /* what the terminal gets ("" = terminal default) */
    const char *def;      /* default code */
    int  bg;              /* 1 = background (SGR 48), 0 = foreground (38) */
} Color;
static Color col[5] = {
    { "44",      "38;5;44",  "44",      0 },
    { "default", "",         "default", 1 },
    { "252",     "38;5;252", "252",     0 },
    { "default", "",         "default", 0 },   /* scope X: "default" = the accent colour */
    { "default", "",         "default", 0 },   /* scope Y */
};

/* the colour a settings row edits, or NULL for a non-colour row */
static Color *row_color(int r) {
    if (r >= 0 && r <= SET_TEXT) return &col[r];
    if (r == SET_SC_COLX) return &col[3];
    if (r == SET_SC_COLY) return &col[4];
    return NULL;
}
static int  seek_step = 5;               /* seconds per arrow-key seek */
static int  vol_step  = 5;               /* percent per volume keypress */
static int  start_tab = TAB_TRACKS;      /* tab shown at launch */
static int  setsel = 0;                  /* selection in the Settings tab: an index into set_vis[] */
static int guide_open = 0, lyrics_visible = 0, import_open = 0;
static int import_target = -1, import_len = 0;
static char import_path[PATH_MAX] = "";

/* ---- custom keybinds ----
 * Every action keeps one key. The defaults are the keys aqua has always
 * used; changing one makes that key the action's shortcut everywhere (the
 * built-in aliases such as j/k and p keep working as well). The keybind
 * editor is opened from Settings > Custom keybinds. */
enum {
    KB_PLAY, KB_NEXT, KB_PREV, KB_SEEKF, KB_SEEKB,
    KB_UP, KB_DOWN, KB_SHUFFLE, KB_REPEAT, KB_SEARCH, KB_QUIT,
    KB_VOLUP, KB_VOLDN, KB_LYRICS, KB_IMPORT,
    KB_ADDTO, KB_FAV, KB_PLAYNEXT, KB_QUEUE, KB_QUEUESEARCH, KB_INFO, KB_COUNT
};
static const char *const kb_names[KB_COUNT] = {
    "Play / pause", "Next track", "Previous track",
    "Seek forward", "Seek back", "Move up", "Move down",
    "Shuffle", "Repeat", "Search", "Quit",
    "Volume up", "Volume down", "Show lyrics", "Import lyrics",
    "Add to playlist", "Favorite", "Play this next", "Show the queue",
    "Search to queue", "Track info"
};
static const int kb_def[KB_COUNT] = {
    ' ', 'n', 'b', KEY_RIGHT, KEY_LEFT,
    KEY_UP, KEY_DOWN, 's', 'r', '/', 'q', '+', '-', 'l', 'i',
    'a', 'f', 'N', 'u', 'Q', 't'
};
static int kb_key[KB_COUNT];
static int kb_open = 0;                  /* 1 = the keybind editor is showing */
static int kbsel = 0;                    /* selection in the keybind editor */
static int kb_capture = 0;               /* 1 = waiting for the next key press */

/* ---- fades ----
 * 0 = off; otherwise the length in seconds. The track itself fades, never the
 * system volume. On Linux ffplay runs the fade in its own filter chain (see
 * fade_filter); on Windows aqua ramps the Core Audio session volume (see
 * fade_tick). Neither restarts the stream or touches another application. */
/* crossfade: the next track starts this many seconds before the end, and the
 * old ffplay (the "tail") plays out underneath it */
static int xfade = 0;
static int crossing = 0;                 /* 1 while starting a track over a tail */
static const int xfade_opts[] = { 0, 1, 2, 3, 5, 8, 10 };
static int queue_open = 0, qsel = 0;     /* the queue page */
static const int sleep_opts[] = { 0, -1, 15, 30, 60 };
static int sleep_mode = 0;              /* -1 = at track end; positive = minutes */
static double sleep_deadline = 0;

static double fade_in_len(void) { return crossing ? xfade : 0; }
/* only a track that gets crossfaded fades out at its end */
static int has_next(void);
static double fade_out_len(double dur) { return xfade > 0 && dur >= 2.0 * xfade && has_next() ? xfade : 0; }
#ifdef _WIN32
static double fade_mult = 1.0;           /* current fade level, 0..1 */
static int    fade_in_active = 0;        /* this track started with a fade-in */
static double fade_start_pos = 0;        /* track position the fade-in began at */
static double fade_in_span = 0;          /* its length */
#endif

static void kb_defaults(void) {
    for (int i = 0; i < KB_COUNT; i++) kb_key[i] = kb_def[i];
}

/* the key that performs action `i`, as text for the UI */
static const char *key_name(int k, char *buf, size_t n) {
    switch (k) {
        case ' ':            return "Space";
        case '\t':           return "Tab";
        case '\r': case '\n':return "Enter";
        case 27:             return "Esc";
        case 127: case 8:    return "Backspace";
        case KEY_UP:         return "Up";
        case KEY_DOWN:       return "Down";
        case KEY_LEFT:       return "Left";
        case KEY_RIGHT:      return "Right";
        case KEY_HOME:       return "Home";
        case KEY_END:        return "End";
        case KEY_PGUP:       return "PgUp";
        case KEY_PGDN:       return "PgDn";
        case KEY_BTAB:       return "Shift-Tab";
        case KEY_DELETE:     return "Delete";
        default:
            if (k >= 32 && k < 127) { snprintf(buf, n, "%c", k); return buf; }
            snprintf(buf, n, "#%d", k);
            return buf;
    }
}

/* a custom key is translated to the action's built-in key, so every tab's
 * existing key handling performs the action without knowing about binds */
static int kb_translate(int k) {
    for (int i = 0; i < KB_COUNT; i++)
        if (kb_key[i] != kb_def[i] && k == kb_key[i]) return kb_def[i];
    return k;
}

/* assign `k` to the selected action; if another action already uses it,
 * the two keys swap so no action is left without one */
static void kb_assign(int k) {
    for (int i = 0; i < KB_COUNT; i++) {
        if (i != kbsel && kb_key[i] == k) {
            kb_key[i] = kb_key[kbsel];
            break;
        }
    }
    kb_key[kbsel] = k;
}

/* Experimental features ship switched off. The oscilloscope is one: until it
 * is turned on in Settings there is no Scope tab and its option rows are not
 * listed, so the app looks and behaves exactly as it does without it. */
static int  scope_on = 0;
static int  set_vis[SET_COUNT];          /* the setting rows currently listed, in order */
static int  nset = 0;

/* ---- music folders ----
 * aqua plays the folder it is started on. Settings > Music folders adds more
 * and saves the list: it is used whenever aqua starts with no folder
 * argument, or with the same argument it had when the list was saved (a
 * Start Menu shortcut or alias always passes the same one - the choice has
 * to survive that). A different folder on the command line still wins for
 * that run; the saved list is kept, just not loaded. */
#define MAX_FOLDERS 64
typedef struct {
    char *path;                          /* absolute, no trailing separator */
    int saved;                           /* listed in the settings file */
    int loaded;                          /* part of this run's library */
    int missing;                         /* not there at the last scan */
    int count;                           /* songs found at the last scan */
} MusicFolder;
static MusicFolder folders[MAX_FOLDERS];
static int  nfolders = 0;
static int  folders_override = 0;        /* a different folder was given on the command line */
static char music_from[PATH_MAX] = "";   /* the launch argument when the list was saved */
static char launch_arg[PATH_MAX] = "";   /* this run's folder argument; "" = none */
static int  mf_open = 0;                 /* 1 = the Music folders page is showing */
static int  mfsel = 0;                   /* selection there (nfolders = "Add a folder") */
static char pbuf[PATH_MAX] = "";         /* the path being typed */
static int  plen = 0;

/* resuming: the song and position aqua was closed on */
static char last_path[PATH_MAX] = "";
static double last_pos = 0;

static MusicFolder *folder_put(const char *path) {
    if (nfolders == MAX_FOLDERS) return NULL;
    MusicFolder *f = &folders[nfolders];
    memset(f, 0, sizeof *f);
    f->path = malloc(strlen(path) + 1);
    if (!f->path) { perror("malloc"); exit(1); }
    strcpy(f->path, path);
    nfolders++;
    return f;
}

static void settings_rows(void) {
    nset = 0;
    set_vis[nset++] = SET_MUSIC;         /* first: it is what people look for */
    for (int r = 0; r < SET_COUNT; r++) {
        if (r == SET_MUSIC) continue;
        if (!scope_on && r >= SET_SC_MODE && r <= SET_SC_COLY) continue;
        set_vis[nset++] = r;
    }
    if (setsel >= nset) setsel = nset - 1;
}

/* the SET_* row under the cursor */
static int set_row(void) {
    if (!nset) settings_rows();
    return set_vis[setsel < nset ? setsel : nset - 1];
}
static int  editing = 0;                 /* 1 colour code, 2 music folder */
static char ebuf[12] = "";               /* the code being typed */
static int  elen = 0;
static char eprev[12] = "";              /* colour to restore if editing is cancelled */
static const char *set_msg = "";         /* feedback for the last change */
static int  force_full = 0;              /* colours changed: repaint every line */
static char settings_file[PATH_MAX];
static int  shuffle, repeat;             /* playback modes (defined below), saved too */

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* accept "#rrggbb" / "rrggbb" / "#rgb" (true colour), "0".."255" (256-colour
 * palette index) or "default". Returns 1 and updates the colour, or 0 if the
 * code is bad. */
static int set_color(Color *c, const char *code) {
    if (strcasecmp(code, "default") == 0) code = c->def;
    if (strcmp(code, "default") == 0) {          /* terminal's own background */
        c->sgr[0] = '\0';
        snprintf(c->code, sizeof c->code, "default");
        force_full = 1;
        return 1;
    }
    int hash = (*code == '#');
    const char *p = code + hash;
    size_t L = strlen(p);
    int h[6], dec = 1, base = c->bg ? 48 : 38;
    if (L == 0 || L > 6) return 0;
    for (size_t i = 0; i < L; i++) {
        if ((h[i] = hexval((unsigned char)p[i])) < 0) return 0;
        if (h[i] > 9) dec = 0;
    }
    if (L == 6 || (hash && L == 3)) {
        int r, g, b;
        if (L == 6) { r = h[0] * 16 + h[1]; g = h[2] * 16 + h[3]; b = h[4] * 16 + h[5]; }
        else        { r = h[0] * 17;        g = h[1] * 17;        b = h[2] * 17; }
        snprintf(c->sgr, sizeof c->sgr, "%d;2;%d;%d;%d", base, r, g, b);
        snprintf(c->code, sizeof c->code, "#%02x%02x%02x", r, g, b);
        force_full = 1;
        return 1;
    }
    if (!hash && dec && L <= 3) {
        int n = atoi(p);
        if (n > 255) return 0;
        snprintf(c->sgr, sizeof c->sgr, "%d;5;%d", base, n);
        snprintf(c->code, sizeof c->code, "%d", n);
        force_full = 1;
        return 1;
    }
    return 0;
}

static const int seek_opts[] = { 5, 10, 15, 30, 60 };
static const int vol_opts[]  = { 1, 2, 5, 10 };
/* oscilloscope tab (see "oscilloscope" below) */
enum { SC_WAVE, SC_STEREO, SC_XY, SC_SPECTRUM, SC_MODE_COUNT };
static const char *const sc_mode_names[SC_MODE_COUNT] = { "Wave", "Stereo", "X-Y", "Spectrum" };
static const int sc_span_opts[]  = { 10, 20, 50, 100, 200 };      /* ms across the screen */
static const int sc_gain_opts[]  = { 0, 1, 2, 4, 8 };             /* 0 = auto */
static const int sc_fps_opts[]   = { 15, 30, 60 };
static const int sc_delay_opts[] = { 0, 100, 200, 300, 400, 500 };/* ms the picture trails the clock */
static int sc_mode   = SC_WAVE;
static int sc_span   = 50;
static int sc_gain   = 0;
static int sc_trig   = 1;      /* hold the wave still on a rising zero crossing */
static int sc_blocks = 0;      /* 0 = braille dots, 1 = half blocks */
static int sc_fps    = 30;
static int sc_delay  = 200;
/* X-Y smoothing: the signal is low-passed before it is drawn, so the beam
 * follows the bass and mids in flowing loops instead of scribbling the
 * treble into a solid blob. 0 off, 1 light (2 kHz), 2 medium (700 Hz),
 * 3 heavy (300 Hz). */
static const char *const sc_smooth_names[] = { "off", "light", "medium", "heavy" };
static int sc_smooth = 3;
/* X-Y view: 0 "L/R" is the textbook plot (left across, right up) - honest,
 * but ordinary music is nearly the same in both speakers, so it collapses
 * onto one diagonal. 1 "wide" plots what the speakers disagree on (L-R)
 * across and what they share (L+R) up, each axis scaled to fill the screen,
 * which opens that diagonal up into a full figure. */
static const char *const sc_xyview_names[] = { "L/R", "wide" };
static int sc_xyview = 1;

/* step to the next/previous allowed value (unknown values snap to the first) */
static int cycle_opt(const int *opts, int n, int v, int dir) {
    int i = 0;
    while (i < n && opts[i] != v) i++;
    if (i == n) return opts[0];
    return opts[(i + dir + n) % n];
}

static const char *tab_name(int t) {
    static const char *const names[START_TABS] = { "Tracks", "Albums", "Folders", "Artists", "Playlists" };
    return (t >= 0 && t < START_TABS) ? names[t] : names[0];
}

static FILE *u8_fopen(const char *path, const char *mode);
static FILE *save_begin(const char *path);
static int save_commit(FILE *f, const char *path);

static void load_settings(void) {
    FILE *f = u8_fopen(settings_file, "r");
    if (!f) { guide_open = 1; return; }
    char ln[PATH_MAX + 32];              /* long enough for a folder path */
    while (fgets(ln, sizeof ln, f)) {
        ln[strcspn(ln, "\r\n")] = '\0';
        char *eq = strchr(ln, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *v = eq + 1;
        int n = atoi(v);
        if      (!strcmp(ln, "accent"))     set_color(&col[SET_ACCENT], v);
        else if (!strcmp(ln, "background")) set_color(&col[SET_BG], v);
        else if (!strcmp(ln, "text"))       set_color(&col[SET_TEXT], v);
        else if (!strcmp(ln, "seek"))       seek_step = cycle_opt(seek_opts, 5, n, 0);
        else if (!strcmp(ln, "volstep"))    vol_step  = cycle_opt(vol_opts, 4, n, 0);
        else if (!strcmp(ln, "start"))      { if (n >= 0 && n < START_TABS) start_tab = n; }
        else if (!strcmp(ln, "sort"))       { if (n >= 0 && n < 4) track_sort = n; }
        else if (!strcmp(ln, "last"))       snprintf(last_path, sizeof last_path, "%s", v);
        else if (!strcmp(ln, "lastpos"))    last_pos = atof(v) > 0 ? atof(v) : 0;
        else if (!strcmp(ln, "music"))      { MusicFolder *mf = *v ? folder_put(v) : NULL; if (mf) mf->saved = 1; }   /* one line per folder */
        else if (!strcmp(ln, "musicfrom"))  snprintf(music_from, sizeof music_from, "%s", v);
        else if (!strcmp(ln, "scope"))      scope_on = (n != 0);
        else if (!strcmp(ln, "sccolx"))     set_color(&col[3], v);
        else if (!strcmp(ln, "sccoly"))     set_color(&col[4], v);
        else if (!strcmp(ln, "scmode"))     { if (n >= 0 && n < SC_MODE_COUNT) sc_mode = n; }
        else if (!strcmp(ln, "scspan"))     sc_span  = cycle_opt(sc_span_opts, 5, n, 0);
        else if (!strcmp(ln, "scgain"))     sc_gain  = cycle_opt(sc_gain_opts, 5, n, 0);
        else if (!strcmp(ln, "sctrig"))     sc_trig  = (n != 0);
        else if (!strcmp(ln, "scstyle"))    sc_blocks = (n != 0);
        else if (!strcmp(ln, "scfps"))      sc_fps   = cycle_opt(sc_fps_opts, 3, n, 0);
        else if (!strcmp(ln, "scdelay"))    sc_delay = cycle_opt(sc_delay_opts, 6, n, 0);
        else if (!strcmp(ln, "scsmooth"))   { if (n >= 0 && n < 4) sc_smooth = n; }
        else if (!strcmp(ln, "scxyview"))   sc_xyview = (n != 0);
        else if (!strcmp(ln, "shuffle"))    shuffle = (n != 0);
        else if (!strcmp(ln, "repeat"))     { if (n >= 0 && n < 3) repeat = n; }
        else if (!strcmp(ln, "crossfade"))  xfade = cycle_opt(xfade_opts, 7, n, 0);
        else if (!strncmp(ln, "bind_", 5))  {
            int i = atoi(ln + 5);
            if (i >= 0 && i < KB_COUNT && n > 0) kb_key[i] = n;
        }
    }
    fclose(f);
}

static void save_settings(void) {
    FILE *f = save_begin(settings_file);
    if (!f) return;
    fprintf(f, "accent=%s\nbackground=%s\ntext=%s\n",
            col[SET_ACCENT].code, col[SET_BG].code, col[SET_TEXT].code);
    fprintf(f, "seek=%d\nvolstep=%d\nstart=%d\nshuffle=%d\nrepeat=%d\n",
            seek_step, vol_step, start_tab, shuffle, repeat);
    fprintf(f, "scope=%d\nscmode=%d\nscspan=%d\nscgain=%d\nsctrig=%d\nscstyle=%d\nscfps=%d\nscdelay=%d\n",
            scope_on, sc_mode, sc_span, sc_gain, sc_trig, sc_blocks, sc_fps, sc_delay);
    fprintf(f, "sccolx=%s\nsccoly=%s\nscsmooth=%d\nscxyview=%d\n", col[3].code, col[4].code, sc_smooth, sc_xyview);
    fprintf(f, "crossfade=%d\n", xfade);
    for (int i = 0; i < KB_COUNT; i++) fprintf(f, "bind_%d=%d\n", i, kb_key[i]);
    fprintf(f, "sort=%d\n", track_sort);
    if (last_path[0]) fprintf(f, "last=%s\nlastpos=%.1f\n", last_path, last_pos);
    int any = 0;
    for (int i = 0; i < nfolders; i++)
        if (folders[i].saved) { fprintf(f, "music=%s\n", folders[i].path); any = 1; }
    if (any) fprintf(f, "musicfrom=%s\n", music_from);
    save_commit(f, settings_file);
}

/* change the selected option row by one step (dir = +1 / -1) */
static void setting_step(int dir) {
    switch (set_row()) {
        case SET_SEEK:    seek_step = cycle_opt(seek_opts, 5, seek_step, dir); break;
        case SET_VOLSTEP: vol_step  = cycle_opt(vol_opts, 4, vol_step, dir); break;
        case SET_START:   start_tab = (start_tab + dir + START_TABS) % START_TABS; break;
        case SET_EXP_SCOPE: scope_on = !scope_on; settings_rows(); break;   /* shows / hides the tab and its rows */
        case SET_SC_MODE:  sc_mode  = (sc_mode + dir + SC_MODE_COUNT) % SC_MODE_COUNT; break;
        case SET_SC_SPAN:  sc_span  = cycle_opt(sc_span_opts, 5, sc_span, dir); break;
        case SET_SC_GAIN:  sc_gain  = cycle_opt(sc_gain_opts, 5, sc_gain, dir); break;
        case SET_SC_TRIG:  sc_trig  = !sc_trig; break;
        case SET_SC_STYLE: sc_blocks = !sc_blocks; break;
        case SET_SC_FPS:   sc_fps   = cycle_opt(sc_fps_opts, 3, sc_fps, dir); break;
        case SET_SC_DELAY: sc_delay = cycle_opt(sc_delay_opts, 6, sc_delay, dir); break;
        case SET_SC_SMOOTH: sc_smooth = (sc_smooth + dir + 4) % 4; break;
        case SET_SC_XYVIEW: sc_xyview = !sc_xyview; break;
        case SET_CROSSFADE: xfade = cycle_opt(xfade_opts, 7, xfade, dir); break;
        default: return;
    }
    set_msg = "saved";
    save_settings();
}

static void settings_reset(void) {
    for (int i = 0; i < 5; i++) set_color(&col[i], col[i].def);
    seek_step = 5; vol_step = 5; start_tab = TAB_TRACKS;
    sc_mode = 0; sc_span = 50; sc_gain = 0; sc_trig = 1; sc_blocks = 0; sc_fps = 30; sc_delay = 200; sc_smooth = 3; sc_xyview = 1;
    xfade = 0; sleep_mode = 0; kb_defaults(); kb_open = 0; kb_capture = 0;
    scope_on = 0; settings_rows();           /* experimental features go back to off */
    set_msg = "all settings reset";
    save_settings();
}

/* ---- process lifetime ----
 * Nothing may outlive aqua: a crash, a closed window or ^C must take the
 * audio with it, and a second launch must not leave the first one playing.
 * Windows does this with a kill-on-close job plus a named mutex/event; POSIX
 * with SIGINT/SIGTERM/SIGHUP handlers that leave through the normal path. */
#ifdef _WIN32
/* Every child (ffplay, the scope decoder, ffprobe) is put in one job with
 * KILL_ON_JOB_CLOSE. If aqua dies for any reason - q, the window's X button,
 * Task Manager, a crash - Windows closes the job and takes the children with
 * it, so no ffplay is left playing in the background. */
static HANDLE g_job = NULL;

static void job_init(void) {
    g_job = CreateJobObjectA(NULL, NULL);
    if (!g_job) return;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li, sizeof li);
}

static void job_add(HANDLE h) {
    if (g_job && h) AssignProcessToJobObject(g_job, h);
}

/* Opening aqua again asks the running copy to quit (it stops ffplay on the
 * way out) and waits for it, so a second launch doesn't leave the first
 * one's audio playing underneath it. */
static HANDLE g_instance = NULL, g_quit_ev = NULL;

static void instance_init(void) {
    g_instance = CreateMutexA(NULL, TRUE, "Local\\aqua.single");
    int first = !(g_instance && GetLastError() == ERROR_ALREADY_EXISTS);
    g_quit_ev = CreateEventA(NULL, TRUE, FALSE, "Local\\aqua.quit");
    if (first) {
        if (g_quit_ev) ResetEvent(g_quit_ev);
    } else {
        if (g_quit_ev) SetEvent(g_quit_ev);
        if (g_instance) {
            DWORD w = WaitForSingleObject(g_instance, 3000);
            if ((w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) && g_quit_ev)
                ResetEvent(g_quit_ev);
        }
    }
}

static int instance_quit_requested(void) {
    return g_quit_ev && WaitForSingleObject(g_quit_ev, 0) == WAIT_OBJECT_0;
}

static void instance_release(void) {
    if (g_instance) { ReleaseMutex(g_instance); CloseHandle(g_instance); g_instance = NULL; }
    if (g_quit_ev)  { CloseHandle(g_quit_ev); g_quit_ev = NULL; }
}

/* Ctrl-Break / console close: leave via the normal exit path so the cache
 * is written and the console is restored (Ctrl-C itself arrives as byte 3,
 * because ENABLE_PROCESSED_INPUT is off). */
static volatile int g_stop = 0;
static BOOL WINAPI on_console_ctrl(DWORD ev) {
    (void)ev;
    g_stop = 1;
    return TRUE;                        /* we'll exit cleanly on our own */
}

static void platform_init(void) {
    job_init();
    instance_init();
    SetConsoleCtrlHandler(on_console_ctrl, TRUE);
}

static void platform_release(void) { instance_release(); }
#else
/* ^C (and TERM/HUP) must leave via the normal exit path: dying by default
 * action would leave the terminal raw, ffplay running, and the metadata
 * cache unsaved. */
static volatile sig_atomic_t g_stop = 0;
static void on_stop(int s) { (void)s; g_stop = 1; }
static int instance_quit_requested(void) { return 0; }

/* a finished ffplay or ffprobe interrupts the idle select(), so the next
 * track starts at once instead of at the next tick */
static void on_child(int s) { (void)s; }

static void platform_init(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_child;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_stop);
    signal(SIGTERM, on_stop);
    signal(SIGHUP, on_stop);
}

static void platform_release(void) { }
#endif

/* ---- child (ffplay) control ---- */
#ifdef _WIN32
static HANDLE child_h = NULL;   /* ffplay process handle, NULL = none */
static DWORD  child_pid = 0;
#else
static pid_t child = -1;        /* ffplay pid, -1 = none */
#endif
static int paused = 0;
static int intentional = 0;  /* we killed ffplay, don't auto-advance */
static int play_gen = 0;     /* bumped on every (re)start: the scope decoder follows it */
static void scope_stop(void);
static int volume = 100;     /* the single source of truth for output level */
enum { REP_OFF, REP_ALL, REP_ONE };
static int repeat = REP_OFF; /* off / repeat-all (loop queue) / repeat-one (track) */
static int shuffle = 0;      /* random play order */

#ifndef _WIN32
/* Volume backends, tried in this order. `volume` is the authority; the chosen
 * backend applies it live. ffplay itself carries the volume only when no
 * backend exists (VOL_NONE), where a debounced restart is the only way to
 * change a running stream. */
enum { VOL_PACTL, VOL_WPCTL, VOL_AMIXER, VOL_NONE };
static int vol_backend = VOL_NONE;
static int vol_dirty = 0;        /* pactl: the running stream lacks `volume` */
static int vol_fails = 0;        /* consecutive backend failures -> degrade */
static int spawned_vol = 100;    /* -volume the running ffplay started with */
static double restart_at = 0;    /* debounced volume restart, 0 = none */
#endif

/* play queue: the sequence next/prev walk through. It is the list the current
 * song was started from (see "play queue" below), optionally shuffled. */
static int *queue = NULL;
static int nqueue = 0;
static int q_last = -1;      /* the last track played from the queue itself */
static int q_loose = 0;      /* 1 = the song was picked from a search, which isn't a list to stay in:
                              * the queue goes along with the list on the screen (rebuild_view) */
#define MAX_UPNEXT 256
static int upnext[MAX_UPNEXT];   /* "play this next": played before the queue goes on */
static int nupnext = 0;
/* shortcut: once edited by hand the queue stops following its list, until a
 * song is picked from a list again or shuffle is toggled */
static int q_edited = 0;

/* playback clock (seconds, monotonic) */
static double t_start_sec = 0;
static double base_elapsed = 0;

/* ---- console state ---- */
#ifdef _WIN32
static HANDLE hOut = INVALID_HANDLE_VALUE, hIn = INVALID_HANDLE_VALUE;
static DWORD  orig_out_mode = 0, orig_in_mode = 0;
static UINT   orig_out_cp = 0;

/* Keep Windows filenames as UTF-8 internally, converting only at Win32
 * boundaries. The narrow MinGW dirent APIs use the active ANSI code page and
 * silently lose Persian, Arabic, and other characters outside that page. */
static int utf8_to_wide(const char *src, WCHAR *dst, int cap) {
    return MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, cap);
}

static int wide_to_utf8(const WCHAR *src, char *dst, int cap) {
    return WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, cap, NULL, NULL);
}

static size_t quote_arg_w(WCHAR *dst, size_t cap, size_t o, const WCHAR *s) {
    size_t nbs = 0;
    if (o + 2 >= cap) return o;
    dst[o++] = L'"';
    for (const WCHAR *p = s; *p; p++) {
        if (*p == L'\\') {
            if (o + 4 >= cap) break;
            nbs++;
            dst[o++] = L'\\';
        } else if (*p == L'"') {
            if (o + nbs + 3 >= cap) break;
            while (nbs--) dst[o++] = L'\\';
            nbs = 0;
            dst[o++] = L'\\'; dst[o++] = L'"';
        } else {
            if (o + 2 >= cap) break;
            nbs = 0;
            dst[o++] = *p;
        }
    }
    while (nbs-- && o + 1 < cap) dst[o++] = L'\\';
    if (o + 1 < cap) dst[o++] = L'"';
    dst[o] = L'\0';
    return o;
}

static long file_mtime(const char *path) {
    WCHAR wpath[PATH_MAX];
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!utf8_to_wide(path, wpath, PATH_MAX) ||
        !GetFileAttributesExW(wpath, GetFileExInfoStandard, &data)) return 0;
    ULARGE_INTEGER ticks;
    ticks.HighPart = data.ftLastWriteTime.dwHighDateTime;
    ticks.LowPart = data.ftLastWriteTime.dwLowDateTime;
    return (long)(ticks.QuadPart / 10000000ULL - 11644473600ULL);
}

static long filetime_sec(const FILETIME *ft) {
    ULARGE_INTEGER ticks;
    ticks.HighPart = ft->dwHighDateTime;
    ticks.LowPart = ft->dwLowDateTime;
    return (long)(ticks.QuadPart / 10000000ULL - 11644473600ULL);
}

static int is_dir(const char *path) {
    WCHAR w[PATH_MAX];
    DWORD a = utf8_to_wide(path, w, PATH_MAX) ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static FILE *u8_fopen(const char *path, const char *mode) {
    WCHAR wp[PATH_MAX], wm[8];
    return utf8_to_wide(path, wp, PATH_MAX) && utf8_to_wide(mode, wm, 8) ? _wfopen(wp, wm) : NULL;
}

static int file_replace(const char *from, const char *to) {
    WCHAR a[PATH_MAX], b[PATH_MAX];
    return utf8_to_wide(from, a, PATH_MAX) && utf8_to_wide(to, b, PATH_MAX) &&
           MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
}

static int file_remove(const char *path) {
    WCHAR w[PATH_MAX];
    return utf8_to_wide(path, w, PATH_MAX) && DeleteFileW(w);
}

static void make_dir(const char *path) {
    WCHAR w[PATH_MAX];
    if (utf8_to_wide(path, w, PATH_MAX)) CreateDirectoryW(w, NULL);
}
#define SEP "\\"
#define IS_SEP(c) ((c) == '\\' || (c) == '/')
#else
static struct termios orig_termios;

/* modification time, or 0 when there is no such file */
static long file_mtime(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_mtime : 0;
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
static FILE *u8_fopen(const char *path, const char *mode) { return fopen(path, mode); }
static int file_replace(const char *from, const char *to) { return rename(from, to) == 0; }
static int file_remove(const char *path) { return remove(path) == 0; }
static void make_dir(const char *path) { mkdir(path, 0755); }
#define SEP "/"
#define IS_SEP(c) ((c) == '/')
#endif

/* Files aqua owns are written next to the real one and swapped in when they
 * are complete, so a crash or a full disk cannot leave half a playlist. */
static FILE *save_begin(const char *path) {
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    return u8_fopen(tmp, "wb");
}

static int save_commit(FILE *f, const char *path) {
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int ok = !ferror(f);
    if (fclose(f) != 0) ok = 0;
    if (ok && file_replace(tmp, path)) return 1;
    file_remove(tmp);
    return 0;
}

/* ---- extensions ---- */
static int is_audio(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    static const char *ext[] = {
        ".mp3",".flac",".ogg",".oga",".wav",".m4a",
        ".aac",".opus",".wma",".webm",".mp4",NULL
    };
    for (int i = 0; ext[i]; i++)
        if (strcasecmp(dot, ext[i]) == 0) return 1;
    return 0;
}

/* last path separator: Windows paths mix / and \, POSIX only uses / */
static char *last_sep(char *s) {
    char *a = strrchr(s, '/');
#ifdef _WIN32
    char *b = strrchr(s, '\\');
    return (a > b) ? a : b;
#else
    return a;
#endif
}

/* filename without extension, derived from path (no stored copy) */
static const char *track_name(const Track *t, char *buf, size_t n) {
    const char *p = last_sep(t->path);
    p = p ? p + 1 : t->path;
    const char *dot = strrchr(p, '.');
    size_t L = dot ? (size_t)(dot - p) : strlen(p);
    if (L >= n) L = n - 1;
    memcpy(buf, p, L);
    buf[L] = '\0';
    return buf;
}

/* display title: prefer the tag title, fall back to the filename */
static const char *disp_title(const Track *t, char *buf, size_t n) {
    return (t->title && *t->title) ? t->title : track_name(t, buf, n);
}

/* Windows console cells do not perform Arabic shaping. Convert common Arabic
 * and Persian letters to their Unicode contextual presentation forms before
 * asking GDI for visual order. This is a display-only copy; tags stay logical. */
#ifdef _WIN32
typedef struct { WCHAR base, isolated, final, initial, medial; } ArabicForm;
static const ArabicForm arabic_forms[] = {
    {0x0621,0xFE80,0,0,0},{0x0622,0xFE81,0xFE82,0,0},{0x0623,0xFE83,0xFE84,0,0},
    {0x0624,0xFE85,0xFE86,0,0},{0x0625,0xFE87,0xFE88,0,0},{0x0626,0xFE89,0xFE8A,0xFE8B,0xFE8C},
    {0x0627,0xFE8D,0xFE8E,0,0},{0x0628,0xFE8F,0xFE90,0xFE91,0xFE92},
    {0x0629,0xFE93,0xFE94,0,0},{0x062A,0xFE95,0xFE96,0xFE97,0xFE98},
    {0x062B,0xFE99,0xFE9A,0xFE9B,0xFE9C},{0x062C,0xFE9D,0xFE9E,0xFE9F,0xFEA0},
    {0x062D,0xFEA1,0xFEA2,0xFEA3,0xFEA4},{0x062E,0xFEA5,0xFEA6,0xFEA7,0xFEA8},
    {0x062F,0xFEA9,0xFEAA,0,0},{0x0630,0xFEAB,0xFEAC,0,0},{0x0631,0xFEAD,0xFEAE,0,0},
    {0x0632,0xFEAF,0xFEB0,0,0},{0x0633,0xFEB1,0xFEB2,0xFEB3,0xFEB4},
    {0x0634,0xFEB5,0xFEB6,0xFEB7,0xFEB8},{0x0635,0xFEB9,0xFEBA,0xFEBB,0xFEBC},
    {0x0636,0xFEBD,0xFEBE,0xFEBF,0xFEC0},{0x0637,0xFEC1,0xFEC2,0xFEC3,0xFEC4},
    {0x0638,0xFEC5,0xFEC6,0xFEC7,0xFEC8},{0x0639,0xFEC9,0xFECA,0xFECB,0xFECC},
    {0x063A,0xFECD,0xFECE,0xFECF,0xFED0},{0x0640,0x0640,0x0640,0x0640,0x0640},
    {0x0641,0xFED1,0xFED2,0xFED3,0xFED4},{0x0642,0xFED5,0xFED6,0xFED7,0xFED8},
    {0x0643,0xFED9,0xFEDA,0xFEDB,0xFEDC},{0x0644,0xFEDD,0xFEDE,0xFEDF,0xFEE0},
    {0x0645,0xFEE1,0xFEE2,0xFEE3,0xFEE4},{0x0646,0xFEE5,0xFEE6,0xFEE7,0xFEE8},
    {0x0647,0xFEE9,0xFEEA,0xFEEB,0xFEEC},{0x0648,0xFEED,0xFEEE,0,0},
    {0x0649,0xFEEF,0xFEF0,0,0},{0x064A,0xFEF1,0xFEF2,0xFEF3,0xFEF4},
    {0x067E,0xFB56,0xFB57,0xFB58,0xFB59},{0x0686,0xFB7A,0xFB7B,0xFB7C,0xFB7D},
    {0x0698,0xFB8A,0xFB8B,0,0},{0x06A9,0xFB8E,0xFB8F,0xFB90,0xFB91},
    {0x06AF,0xFB92,0xFB93,0xFB94,0xFB95},{0x06CC,0xFBFC,0xFBFD,0xFBFE,0xFBFF}
};

static const ArabicForm *arabic_form(WCHAR c) {
    for (size_t i = 0; i < sizeof arabic_forms / sizeof arabic_forms[0]; i++)
        if (arabic_forms[i].base == c) return &arabic_forms[i];
    return NULL;
}

static int arabic_mark(WCHAR c) {
    return (c >= 0x064B && c <= 0x065F) || c == 0x0670 ||
           (c >= 0x06D6 && c <= 0x06ED);
}

static void shape_arabic(WCHAR *s) {
    WCHAR in[1024];
    size_t n = wcslen(s);
    if (n >= _countof(in)) n = _countof(in) - 1;
    memcpy(in, s, n * sizeof(WCHAR));
    in[n] = 0;
    for (size_t i = 0; i < n; i++) {
        const ArabicForm *cur = arabic_form(in[i]);
        if (!cur) continue;
        const ArabicForm *prev = NULL, *next = NULL;
        for (size_t j = i; j > 0;) {
            --j;
            if (arabic_mark(in[j])) continue;
            prev = arabic_form(in[j]); break;
        }
        for (size_t j = i + 1; j < n; j++) {
            if (arabic_mark(in[j])) continue;
            next = arabic_form(in[j]); break;
        }
        int joins_prev = prev && prev->initial && cur->final;
        int joins_next = next && cur->initial && next->final;
        WCHAR form = joins_prev && joins_next ? cur->medial :
                     joins_prev ? cur->final : joins_next ? cur->initial : cur->isolated;
        if (form) s[i] = form;
    }
}
#endif

/* could this text hold right-to-left letters? Everything else is already in
 * visual order, and skipping GDI for it keeps redraws cheap. */
#ifdef _WIN32
static int has_rtl(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s, d = (unsigned char)s[1];
        if (c >= 0xD6 && c <= 0xDF) return 1;                          /* U+0580-07FF */
        if (c == 0xE0 && d >= 0xA0 && d <= 0xA3) return 1;             /* U+0800-08FF */
        if (c == 0xE2 && d == 0x80) {                                  /* right-to-left marks */
            unsigned char e = (unsigned char)s[2];
            if (e == 0x8F || e == 0xAB || e == 0xAE) return 1;
        }
        if (c == 0xEF && d >= 0xAC && d <= 0xBB) return 1;             /* presentation forms */
    }
    return 0;
}
#endif

/* Reorder only a display copy; metadata remains logical-order for sorting,
 * search, and cache storage. */
static const char *visual_text(const char *src, char *buf, size_t cap) {
#ifdef _WIN32
    if (!has_rtl(src)) { snprintf(buf, cap, "%s", src); return buf; }
    WCHAR logical[1024], visual[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, logical, _countof(logical));
    if (!n) { snprintf(buf, cap, "%s", src); return buf; }
    shape_arabic(logical);
    static HDC dc = NULL;
    if (!dc) dc = CreateCompatibleDC(NULL);
    if (!dc) { snprintf(buf, cap, "%s", src); return buf; }
    GCP_RESULTSW gcp; memset(&gcp, 0, sizeof gcp);
    gcp.lStructSize = sizeof gcp;
    gcp.lpOutString = visual;
    gcp.nGlyphs = (UINT)(n - 1);
    DWORD width = GetCharacterPlacementW(dc, logical, n - 1, 0, &gcp, GCP_REORDER);
    if (!width && n > 1) { snprintf(buf, cap, "%s", src); return buf; }
    visual[n - 1] = L'\0';
    /* joiners and direction marks have done their job: left in, they would
     * take up a cell here and none on the screen */
    WCHAR *w = visual;
    for (const WCHAR *r = visual; *r; r++)
        if (!((*r >= 0x200B && *r <= 0x200F) || (*r >= 0x202A && *r <= 0x202E) || (*r >= 0x2066 && *r <= 0x2069))) *w++ = *r;
    *w = L'\0';
    if (!WideCharToMultiByte(CP_UTF8, 0, visual, -1, buf, (int)cap, NULL, NULL))
        snprintf(buf, cap, "%s", src);
    return buf;
#else
    snprintf(buf, cap, "%s", src);
    return buf;
#endif
}

static int char_cells(unsigned cp);         /* lyrics_reader.h */

/* the character at s: its byte length, and its code point in *cp */
static int utf8_next(const char *s, unsigned *cp) {
    unsigned c = (unsigned char)*s;
    int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 1, i = 1;
    *cp = n == 1 ? c : c & (0x7Fu >> n);
    while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) *cp = (*cp << 6) | (s[i++] & 63);
    return i;
}

/* exactly `width` terminal cells of src: cut off, or padded with spaces */
static const char *fit_text(const char *src, char *buf, size_t cap, int width) {
    size_t used = 0;
    int cells = 0;
    while (*src) {
        unsigned cp;
        int len = utf8_next(src, &cp), w = char_cells(cp);
        if (cells + w > width || used + (size_t)len >= cap) break;
        memcpy(buf + used, src, (size_t)len);
        used += (size_t)len;
        src += len;
        cells += w;
    }
    while (cells < width && used + 1 < cap) { buf[used++] = ' '; cells++; }
    buf[used] = 0;
    return buf;
}

/* canonical absolute path, or NULL if it cannot be resolved */
static const char *abs_path(const char *p, char *out) {
#ifdef _WIN32
    WCHAR wp[PATH_MAX], wa[PATH_MAX];
    if (!utf8_to_wide(p, wp, PATH_MAX)) return NULL;
    DWORD n = GetFullPathNameW(wp, PATH_MAX, wa, NULL);
    return n && n < PATH_MAX && wide_to_utf8(wa, out, PATH_MAX) ? out : NULL;
#else
    return realpath(p, out);
#endif
}

/* ---- collection ---- */
static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p) { perror("malloc"); exit(1); }
    return p;
}

static char *xstrdup(const char *s) {
    char *p = malloc(strlen(s) + 1);
    if (!p) { perror("malloc"); exit(1); }
    strcpy(p, s);
    return p;
}

/* ---- string arena ----
 * Per-track strings (path, title) live in big bump-allocated blocks: one
 * allocation per 64 KiB instead of one per string, so a large library costs
 * its text and nothing else — no per-string heap headers, no fragmentation.
 * Nothing in the arena is freed; it lasts as long as aqua runs. */
static char *arena_ptr = NULL;
static size_t arena_left = 0;

static char *strpool(const char *s) {
    size_t n = strlen(s) + 1;
    if (n > arena_left) {
        size_t bs = (n > (64 << 10)) ? n : (64 << 10);
        char *b = malloc(bs);
        if (!b) { perror("malloc"); exit(1); }
        arena_ptr = b; arena_left = bs;
    }
    char *p = arena_ptr;
    memcpy(p, s, n);
    arena_ptr += n; arena_left -= n;
    return p;
}

/* ---- interning for names that repeat across tracks ----
 * Folder, artist and album names are shared by every track in the group;
 * interning stores each distinct name once (in the arena) and hands out
 * that pointer, so a 10,000-track library with 500 albums pays for 500
 * album names, not 10,000 copies of them. */
typedef struct Inode { char *s; struct Inode *next; } Inode;
static Inode **itab = NULL;
static size_t itab_mask = 0;
static size_t icount = 0;

static unsigned long long str_hash(const char *s) {
    unsigned long long h = 1469598103934665603ULL;      /* FNV-1a 64 */
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h;
}

static char *intern(const char *s) {
    if (!s || !*s) return (char *)"";
    if (!itab) {
        itab_mask = 2047;
        itab = calloc(itab_mask + 1, sizeof(Inode *));
        if (!itab) { perror("calloc"); exit(1); }
    }
    size_t i = (size_t)(str_hash(s) & itab_mask);
    for (Inode *n = itab[i]; n; n = n->next)
        if (strcmp(n->s, s) == 0) return n->s;
    /* grow when chains get long */
    if (icount > (itab_mask + 1) * 2) {
        size_t nm = itab_mask * 2 + 1;
        Inode **nt = calloc(nm + 1, sizeof(Inode *));
        if (!nt) { perror("calloc"); exit(1); }
        for (size_t b = 0; b <= itab_mask; b++)
            for (Inode *n = itab[b]; n; ) {
                Inode *nx = n->next;
                size_t j = (size_t)(str_hash(n->s) & nm);
                n->next = nt[j]; nt[j] = n;
                n = nx;
            }
        free(itab);
        itab = nt; itab_mask = nm;
        i = (size_t)(str_hash(s) & itab_mask);
    }
    Inode *n = malloc(sizeof *n);
    if (!n) { perror("malloc"); exit(1); }
    n->s = strpool(s);
    n->next = itab[i];
    itab[i] = n;
    icount++;
    return n->s;
}

/* ---- path index ----
 * path -> track number, so overlapping folders, dropped files and playlists
 * all end up at the same track. Open addressing; 0 = empty, else index + 1. */
static int *pmap = NULL;
static unsigned pmap_mask = 0;

/* Windows paths compare without case and with either separator */
static int path_fold(unsigned char c) {
#ifdef _WIN32
    if (c == '/') return '\\';
    if (c >= 'A' && c <= 'Z') return c + 32;
#endif
    return c;
}

static unsigned path_hash(const char *s) {
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned)path_fold((unsigned char)*s++); h *= 16777619u; }
    return h ^ (h >> 15);
}

static int path_eq(const char *a, const char *b) {
    while (*a && path_fold((unsigned char)*a) == path_fold((unsigned char)*b)) { a++; b++; }
    return path_fold((unsigned char)*a) == path_fold((unsigned char)*b);
}

/* is `path` inside folder `dir`? */
static int path_under(const char *path, const char *dir) {
    while (*dir && path_fold((unsigned char)*path) == path_fold((unsigned char)*dir)) { path++; dir++; }
    return !*dir && IS_SEP(*path);
}

static int path_find(const char *path) {
    if (!pmap) return -1;
    for (unsigned i = path_hash(path) & pmap_mask; pmap[i]; i = (i + 1) & pmap_mask)
        if (path_eq(tracks[pmap[i] - 1].path, path)) return pmap[i] - 1;
    return -1;
}

static void path_put(int idx) {
    unsigned i = path_hash(tracks[idx].path) & pmap_mask;
    while (pmap[i]) i = (i + 1) & pmap_mask;
    pmap[i] = idx + 1;
}

/* rebuild for the current track numbers, with room for `want` tracks */
static void path_index(int want) {
    unsigned size = 1024;
    while (size < (unsigned)want * 2) size *= 2;
    free(pmap);
    pmap = calloc(size, sizeof *pmap);
    if (!pmap) { perror("calloc"); exit(1); }
    pmap_mask = size - 1;
    for (int i = 0; i < ntracks; i++) path_put(i);
}

/* add a file that path_find() doesn't know yet; returns its track number */
static int add_track(const char *path, long mtime) {
    if (ntracks == capacity) {
        int newcap = capacity ? capacity * 2 : 4096;
#ifdef _WIN32
        /* grow via VirtualAlloc: the old block is released to the OS on the
         * spot, where a CRT realloc would leave the freed copy committed */
        Track *nu = VirtualAlloc(NULL, (SIZE_T)newcap * sizeof(Track),
                                 MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!nu) { fprintf(stderr, "out of memory\n"); exit(1); }
        if (tracks) {
            memcpy(nu, tracks, (size_t)ntracks * sizeof(Track));
            VirtualFree(tracks, 0, MEM_RELEASE);
        }
        tracks = nu;
#else
        /* start big: a single large (page-mapped) block instead of a ladder
         * of small reallocs whose freed copies would stay resident */
        tracks = realloc(tracks, (size_t)newcap * sizeof(Track));
        if (!tracks) { perror("realloc"); exit(1); }
#endif
        capacity = newcap;
    }
    Track *t = &tracks[ntracks++];
    t->path = strpool(path);

    /* parent folder name (album fallback), shared by every track in it */
    char pbuf[PATH_MAX];
    snprintf(pbuf, sizeof pbuf, "%s", path);
    char *slash = last_sep(pbuf);                /* strip filename */
    if (slash) {
        *slash = '\0';
        t->dir = intern(pbuf);
        char *par = last_sep(pbuf);              /* parent dir basename */
        t->folder = intern(par ? par + 1 : pbuf);
    } else {
        t->folder = t->dir = intern("");
    }

    t->mtime = mtime;
    t->dur = -1;
    t->title = t->artist = t->album = NULL;
    t->group = t->folder;        /* refined to album once tags are read */
    t->trackno = 0;
    t->probed = 0;
    t->flags = 0;
    if (!pmap || (unsigned)ntracks * 2 > pmap_mask) path_index(ntracks * 2);   /* includes this one */
    else path_put(ntracks - 1);
    return ntracks - 1;
}

/* a file found by the scan: new, already known, or changed on disk */
static void scan_file(const char *path, long mtime) {
    int i = path_find(path);
    if (i < 0) i = add_track(path, mtime);
    else if (tracks[i].mtime != mtime) { tracks[i].mtime = mtime; tracks[i].probed = 0; }
    tracks[i].flags |= TF_SEEN;
}

/* collect the audio files under dir; returns how many there are. `dir` has no
 * trailing separator, and one directory read answers everything needed. */
static int scan_dir(const char *dir, int depth) {
    int found = 0;
#ifdef _WIN32
    char full[PATH_MAX];
    WCHAR wpattern[PATH_MAX];
    int len = snprintf(full, sizeof full, "%s\\*", dir);
    if (len < 0 || (size_t)len >= sizeof full ||
        !utf8_to_wide(full, wpattern, PATH_MAX)) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(wpattern, FindExInfoBasic, &fd, FindExSearchNameMatch,
                                NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.cFileName[0] == L'.') continue;
        char name[MAX_PATH * 4];
        if (!wide_to_utf8(fd.cFileName, name, sizeof name)) continue;
        int n = snprintf(full, sizeof full, "%s\\%s", dir, name);
        if (n < 0 || (size_t)n >= sizeof full) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth > 0) found += scan_dir(full, depth - 1);
        } else if (is_audio(name)) { scan_file(full, filetime_sec(&fd.ftLastWriteTime)); found++; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char full[PATH_MAX];
        struct stat st;
        int n = snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        if (n < 0 || (size_t)n >= sizeof full || stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) found += scan_dir(full, depth - 1);
        } else if (is_audio(e->d_name)) { scan_file(full, (long)st.st_mtime); found++; }
    }
    closedir(d);
#endif
    return found;
}

/* group = album when tagged, otherwise the parent folder name */
static void apply_group(Track *t) {
    t->group = (t->album && *t->album) ? t->album : t->folder;
}

/* arena-copy a string with tabs/newlines flattened to spaces, or NULL if empty */
static char *dup_clean(const char *s) {
    if (!s || !*s) return NULL;
    char *p = strpool(s);
    for (char *q = p; *q; q++) if (*q == '\t' || *q == '\n' || *q == '\r') *q = ' ';
    return p;
}

/* same, but the result is interned (artist/album repeat across tracks) */
static char *intern_clean(const char *s) {
    if (!s || !*s) return NULL;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", s);
    for (char *q = buf; *q; q++)
        if (*q == '\t' || *q == '\n' || *q == '\r') *q = ' ';
    return intern(buf);
}

/* ---- metadata via ffprobe (duration + title/artist/album/track) ----
 * ffprobe is launched directly with the path as one argv element (no shell,
 * and no cmd.exe on Windows either), so filenames can't inject commands — a
 * name like $(touch pwned).mp3 is just a name. */

static void probe_line(Track *t, char *line) {
    char *eq = strchr(line, '=');
    if (!eq) return;
    *eq = '\0';
    char *key = line, *val = eq + 1;
    size_t L = strlen(val);
    while (L && (val[L-1] == '\n' || val[L-1] == '\r')) val[--L] = '\0';
    if (L > 1000) {                      /* cut an absurdly long tag between characters */
        L = 1000;
        while (L && ((unsigned char)val[L] & 0xC0) == 0x80) L--;
        val[L] = '\0';
    }
    if (strcmp(key, "duration") == 0)             t->dur = atof(val) > 0 ? atof(val) : -1;
    else if (strcasecmp(key, "TAG:title") == 0)   t->title  = dup_clean(val);
    else if (strcasecmp(key, "TAG:artist") == 0)  t->artist = intern_clean(val);
    else if (strcasecmp(key, "TAG:album") == 0)   t->album  = intern_clean(val);
    else if (strcasecmp(key, "TAG:track") == 0)   t->trackno = atoi(val);  /* "3/12" -> 3 */
}

#include "lyrics.h"
#include "lyrics_reader.h"

/* One running ffprobe. Its output is collected without blocking, so several
 * can work at once while the player keeps responding. The file is identified
 * by its path: track numbers may shift while a probe is running. */
#define PROBE_META 8192                  /* plenty for four tags and a duration */
typedef struct {
    int busy, lyrics;                    /* lyrics: read every tag, not just the main ones */
    const char *path;
    char *out;
    size_t len, cap;
#ifdef _WIN32
    HANDLE proc, rd;
#else
    pid_t pid;
    int fd;
#endif
} Probe;

static void probe_append(Probe *p, const char *buf, size_t n) {
    size_t copy = n < p->cap - p->len ? n : p->cap - p->len;
    memcpy(p->out + p->len, buf, copy);
    p->len += copy;
    p->out[p->len] = '\0';
}

/* returns 0 when ffprobe could not be started */
static int probe_start(Probe *p, const char *path, int lyrics) {
    if (!p->out) {                       /* a Probe is always used for the same kind of query */
        p->cap = lyrics ? LYRIC_BYTES : PROBE_META;
        p->out = xmalloc(p->cap + 1);
    }
    p->len = 0;
    p->out[0] = '\0';
    p->path = path;
    p->lyrics = lyrics;
#ifdef _WIN32
    WCHAR cmd[PATH_MAX + 256], wpath[PATH_MAX];
    const WCHAR *prefix = lyrics ? L"ffprobe -v error -show_entries format_tags:stream_tags -of flat -i " : L"ffprobe -v error -show_entries "
        L"format=duration:format_tags=title,artist,album,track,TITLE,ARTIST,ALBUM,TRACK "
        L"-of default=noprint_wrappers=1 -i ";
    if (!utf8_to_wide(path, wpath, PATH_MAX) || wcslen(prefix) >= _countof(cmd)) return 0;
    wcscpy(cmd, prefix);
    quote_arg_w(cmd, _countof(cmd), wcslen(cmd), wpath);

    SECURITY_ATTRIBUTES sa; memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa; sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return 0;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileA("NUL", GENERIC_WRITE, 0, &sa, OPEN_EXISTING, 0, NULL);

    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError  = (nul != INVALID_HANDLE_VALUE) ? nul : wr;
    si.hStdInput  = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof pi);
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    /* our copies go before another child is started, or it would inherit the
     * write end and this pipe would not end with its own process */
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); return 0; }
    job_add(pi.hProcess);
    CloseHandle(pi.hThread);
    p->proc = pi.hProcess;
    p->rd = rd;
#else
    int fds[2];
    if (pipe(fds) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return 0; }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);
        int n = open("/dev/null", O_RDWR);
        if (n >= 0) { dup2(n, STDIN_FILENO); dup2(n, STDERR_FILENO); }
        execlp("ffprobe", "ffprobe", "-v", "error", "-show_entries",
               lyrics ? "format_tags:stream_tags" : "format=duration:format_tags=title,artist,album,track,TITLE,ARTIST,ALBUM,TRACK",
               "-of", lyrics ? "flat" : "default=noprint_wrappers=1", "-i", path, (char *)NULL);
        _exit(127);                    /* ffprobe missing */
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    p->pid = pid;
    p->fd = fds[0];
#endif
    p->busy = 1;
    return 1;
}

/* Collect what has arrived. 0 = still running, 1 = finished (even if ffprobe
 * found nothing to report), -1 = ffprobe itself could not run. */
static int probe_poll(Probe *p) {
    char buf[4096];
#ifdef _WIN32
    for (;;) {
        DWORD n = 0, avail = 0;
        if (!PeekNamedPipe(p->rd, NULL, 0, NULL, &avail, NULL)) break;      /* closed: done */
        if (!avail) return 0;
        if (!ReadFile(p->rd, buf, sizeof buf, &n, NULL) || !n) break;
        probe_append(p, buf, n);
    }
    int ok = WaitForSingleObject(p->proc, 2000) == WAIT_OBJECT_0;
    CloseHandle(p->proc);
    CloseHandle(p->rd);
#else
    for (;;) {
        ssize_t n = read(p->fd, buf, sizeof buf);
        if (n > 0) { probe_append(p, buf, (size_t)n); continue; }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        break;
    }
    close(p->fd);
    int st = 0;
    pid_t r;
    while ((r = waitpid(p->pid, &st, 0)) < 0 && errno == EINTR) {}
    int ok = r == p->pid && WIFEXITED(st) && WEXITSTATUS(st) != 127;
#endif
    p->busy = 0;
    return ok ? 1 : -1;
}

static void probe_cancel(Probe *p) {
    if (!p->busy) return;
#ifdef _WIN32
    TerminateProcess(p->proc, 0);
    CloseHandle(p->proc);
    CloseHandle(p->rd);
#else
    close(p->fd);
    kill(p->pid, SIGKILL);
    while (waitpid(p->pid, NULL, 0) < 0 && errno == EINTR) {}
#endif
    p->busy = 0;
}

/* take over the tags a finished probe reported */
static void probe_apply(Track *t, char *out) {
    t->dur = -1;
    t->title = t->artist = t->album = NULL;
    t->trackno = 0;
    while (*out) {
        char *nl = out + strcspn(out, "\n");
        int more = *nl != '\0';
        *nl = '\0';
        probe_line(t, out);
        out = nl + more;
    }
    apply_group(t);
}

/* ---- lyrics of the playing track ----
 * A sidecar .lrc is read on the spot. Embedded lyrics need ffprobe, which runs
 * in the background so a song's sound never waits for its lyrics. */
static Probe lyric_probe;
static char *sidecar_text = NULL;        /* an untimed sidecar: used if the file has no timed lyrics */

static int has_lyrics(void) { return cur >= 0 && (lyric_timed || metadata_lyrics); }

/* `flat` is ffprobe's answer, or NULL if there is none */
static void lyrics_finish(char *flat) {
    int was_open = reader_open;
    if (flat) read_lyric_tags(flat);
    if (!cue_count && sidecar_text) {
        strcpy(lyric_data, sidecar_text);
        metadata_lyrics = 1;
    }
    free(sidecar_text);
    sidecar_text = NULL;
    reader_open = was_open && (lyric_timed || metadata_lyrics);
}

static void lyrics_begin(const Track *t) {
    probe_cancel(&lyric_probe);
    free(sidecar_text);
    sidecar_text = NULL;
    cue_count = lyric_timed = metadata_lyrics = 0;
    reader_top = reader_width = 0;
    if (!lyric_data) lyric_data = xmalloc(LYRIC_BYTES + 1);
    if (!cues) cues = xmalloc(LYRIC_LINES * sizeof *cues);
    char sidecar[PATH_MAX + 5];
    snprintf(sidecar, sizeof sidecar, "%s", t->path);
    char *ext = strrchr(sidecar, '.');
    FILE *f = NULL;
    if (ext) { strcpy(ext, ".lrc"); f = u8_fopen(sidecar, "rb"); }
    if (f) {
        size_t used = fread(lyric_data, 1, LYRIC_BYTES, f);
        fclose(f);
        lyric_data[used] = 0;
        sidecar_text = used ? xstrdup(lyric_data) : NULL;
        parse_lyrics(lyric_data);
    }
    if (cue_count || !probe_start(&lyric_probe, t->path, 1)) lyrics_finish(NULL);
}

static void lyrics_tick(void) {
    int r = lyric_probe.busy ? probe_poll(&lyric_probe) : 0;
    if (r && cur >= 0 && tracks[cur].path == lyric_probe.path)
        lyrics_finish(r > 0 ? lyric_probe.out : NULL);
}

static int import_lyrics(int index, const char *source) {
    if (index < 0 || index >= ntracks || !*source) return 0;
    char target[PATH_MAX + 5];
    snprintf(target, sizeof target, "%s", tracks[index].path);
    char *ext = strrchr(target, '.');
    if (!ext) return 0;
    strcpy(ext, ".lrc");
#ifdef _WIN32
    WCHAR wsource[PATH_MAX], wtarget[PATH_MAX + 5];
    if (!utf8_to_wide(source, wsource, _countof(wsource)) ||
        !utf8_to_wide(target, wtarget, _countof(wtarget))) return 0;
    FILE *in = _wfopen(wsource, L"rb");
    if (!in) return 0;
    HANDLE out = CreateFileW(wtarget, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE) { fclose(in); return 0; }
#else
    FILE *in = fopen(source, "rb");
    if (!in) return 0;
    int fd = open(target, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) { fclose(in); return 0; }
    FILE *out = fdopen(fd, "wb");
    if (!out) { close(fd); remove(target); fclose(in); return 0; }
#endif
    char buf[8192]; size_t count, total = 0; int ok = 1;
    while ((count = fread(buf, 1, sizeof buf, in)) != 0) {
        total += count;
        if (total > LYRIC_BYTES) { ok = 0; break; }
#ifdef _WIN32
        DWORD written = 0;
        if (!WriteFile(out, buf, (DWORD)count, &written, NULL) || written != count) { ok = 0; break; }
#else
        if (fwrite(buf, 1, count, out) != count) { ok = 0; break; }
#endif
    }
    if (ferror(in) || !total) ok = 0;
    fclose(in);
#ifdef _WIN32
    if (!CloseHandle(out)) ok = 0;
    if (!ok) DeleteFileW(wtarget);
#else
    if (fclose(out)) ok = 0;
    if (!ok) remove(target);
#endif
    if (ok && index == cur) lyrics_begin(&tracks[index]);
    return ok;
}

/* ---- metadata cache ----
 * Linux: ~/.cache/aqua/library.tsv (settings in ~/.config/aqua/settings)
 * Windows: %LOCALAPPDATA%\aqua\library.tsv (settings beside it). The format
 * is shared, so a library scanned on one platform is instant on the other.
 * Each line: <mtime>\t<dur>\t<trackno>\t<title>\t<artist>\t<album>\t<abspath>
 * Only new or modified files are probed; everything else is read from here.
 * Files ffprobe couldn't get a duration from are stored with dur -1 so they
 * aren't re-probed on every launch either. Text fields are escaped with
 * put_escaped(), so newlines/tabs/backslashes can never corrupt a line.
 * The cache is only in memory while it is being merged, in either direction. */
typedef struct {
    char *path; long mtime; double dur; int trackno;
    char *title, *artist, *album;
} CacheEnt;
static CacheEnt *cache = NULL;
static int ncache = 0;
static char cache_file[PATH_MAX];
static char added_file[PATH_MAX];        /* songs dropped onto the player */
static char playlist_dir[PATH_MAX];      /* one .m3u8 per playlist */
static char recent_file[PATH_MAX];

static int cmp_cache(const void *a, const void *b) {
    return strcmp(((const CacheEnt *)a)->path, ((const CacheEnt *)b)->path);
}

static void init_cache_path(void) {
    char dir[PATH_MAX];
#ifdef _WIN32
    const WCHAR *wbase = _wgetenv(L"LOCALAPPDATA");
    char base[PATH_MAX];
    if (!wbase || !*wbase) wbase = _wgetenv(L"USERPROFILE");
    if (!wbase || !*wbase || !wide_to_utf8(wbase, base, sizeof base)) strcpy(base, ".");
    snprintf(dir, sizeof dir, "%.*s\\aqua", (int)(sizeof dir - 64), base);
    make_dir(dir);
    snprintf(cache_file, sizeof cache_file, "%.*s\\library.tsv", (int)(sizeof cache_file - 20), dir);
#else
    const char *home = getenv("HOME");
    if (!home || !*home) home = ".";
    snprintf(dir, sizeof dir, "%.*s/.cache", (int)(sizeof dir - 64), home);
    make_dir(dir);
    snprintf(dir, sizeof dir, "%.*s/.cache/aqua", (int)(sizeof dir - 64), home);
    make_dir(dir);
    snprintf(cache_file, sizeof cache_file, "%.*s/library.tsv",
             (int)(sizeof cache_file - 20), dir);
    /* settings and playlists live with other per-user config, not in the cache */
    snprintf(dir, sizeof dir, "%.*s/.config", (int)(sizeof dir - 64), home);
    make_dir(dir);
    snprintf(dir, sizeof dir, "%.*s/.config/aqua", (int)(sizeof dir - 64), home);
    make_dir(dir);
#endif
    int room = (int)(sizeof dir - 20);
    snprintf(settings_file, sizeof settings_file, "%.*s" SEP "settings", room, dir);
    snprintf(added_file, sizeof added_file, "%.*s" SEP "added.m3u8", room, dir);
    snprintf(playlist_dir, sizeof playlist_dir, "%.*s" SEP "playlists", room, dir);
    snprintf(recent_file, sizeof recent_file, "%.*s" SEP "recent.tsv", room, dir);
}

/* take the next tab-delimited field, advancing *pp past the tab */
static char *next_field(char **pp) {
    char *s = *pp;
    char *tab = strchr(s, '\t');
    if (tab) { *tab = '\0'; *pp = tab + 1; }
    else     { *pp = s + strlen(s); }
    return s;
}

/* write s with \, \n, \t, \r escaped so one cache line is always one file */
static void put_escaped(FILE *f, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '\n': fputc('\\', f); fputc('n', f); break;
        case '\t': fputc('\\', f); fputc('t', f); break;
        case '\r': fputc('\\', f); fputc('r', f); break;
        case '\\': fputc('\\', f); fputc('\\', f); break;
        default:   fputc(*s, f);
        }
    }
}

/* inverse of put_escaped, in place (the result is never longer); unknown
 * escapes are kept byte-for-byte */
static char *unescape_in(char *s) {
    char *w = s, *r = s;
    while (*r) {
        if (r[0] == '\\' && r[1] == 'n')      { *w++ = '\n'; r += 2; }
        else if (r[0] == '\\' && r[1] == 't')  { *w++ = '\t'; r += 2; }
        else if (r[0] == '\\' && r[1] == 'r')  { *w++ = '\r'; r += 2; }
        else if (r[0] == '\\' && r[1] == '\\') { *w++ = '\\'; r += 2; }
        else *w++ = *r++;
    }
    *w = '\0';
    return s;
}

/* the loaded cache: one whole-file buffer. Entries point into it, so a
 * warm 5,000-track cache costs one large (OS-returnable) allocation
 * instead of four small ones per track — and freeing it after the merge
 * hands the pages straight back instead of leaving heap holes. */
static char *cache_buf = NULL;

/* one-shot buffers: on Windows they come straight from the OS, so releasing
 * them returns the pages at once; on POSIX malloc/free is enough. */
static void *big_alloc(size_t n) {
#ifdef _WIN32
    return VirtualAlloc(NULL, n ? n : 1, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    return malloc(n ? n : 1);
#endif
}

static void big_free(void *p) {
    if (!p) return;
#ifdef _WIN32
    VirtualFree(p, 0, MEM_RELEASE);
#else
    free(p);
#endif
}

static void free_cache(void) {
    big_free(cache); cache = NULL; ncache = 0;
    big_free(cache_buf); cache_buf = NULL;
}

static void load_cache(void) {
    free_cache();
    FILE *f = u8_fopen(cache_file, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return; }
    if (sz == 0) { fclose(f); return; }
    /* one whole-file buffer: it is freed once, right after the merge */
    cache_buf = big_alloc((size_t)sz + 2);
    if (!cache_buf) { fclose(f); return; }
    size_t got = fread(cache_buf, 1, (size_t)sz, f);
    fclose(f);
    if (got == 0) { big_free(cache_buf); cache_buf = NULL; return; }
    cache_buf[got] = '\n';               /* every line ends with \n */
    cache_buf[got + 1] = '\0';

    /* exact array size: no growth churn on load. Freed whole after the
     * merge, so the pages return to the OS */
    int lines = 1;
    for (size_t i = 0; i < got; i++)
        if (cache_buf[i] == '\n') lines++;
    cache = big_alloc((size_t)lines * sizeof(CacheEnt));
    if (!cache) { big_free(cache_buf); cache_buf = NULL; return; }

    ncache = 0;
    char *p = cache_buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        else break;
        if (nl > p && nl[-1] == '\r') nl[-1] = '\0';   /* CRLF caches (text-mode writes) */
        char *q = p;
        p = nl + 1;
        long  mt   = strtol(next_field(&q), NULL, 10);
        double dur = strtod(next_field(&q), NULL);
        int   trk  = atoi(next_field(&q));
        char *title  = next_field(&q);
        char *artist = next_field(&q);
        char *album  = next_field(&q);
        char *path   = q;                 /* remainder is the path */
        if (!*path) continue;
        CacheEnt *e = &cache[ncache++];
        e->path   = unescape_in(path);    /* non-empty: checked above */
        e->mtime  = mt; e->dur = dur; e->trackno = trk;
        e->title  = *title  ? unescape_in(title)  : NULL;
        e->artist = *artist ? unescape_in(artist) : NULL;
        e->album  = *album  ? unescape_in(album)  : NULL;
    }
    if (ncache) qsort(cache, ncache, sizeof(CacheEnt), cmp_cache);
}

static CacheEnt *cache_lookup(const char *path, long mtime) {
    if (ncache == 0) return NULL;
    CacheEnt key; key.path = (char *)path;
    CacheEnt *e = bsearch(&key, cache, ncache, sizeof(CacheEnt), cmp_cache);
    return (e && e->mtime == mtime) ? e : NULL;
}

/* fill in the tags of every track that has none yet from the cache */
static void cache_fill(void) {
    int need = 0;
    for (int i = 0; i < ntracks && !need; i++) need = !tracks[i].probed;
    if (!need) return;
    load_cache();
    for (int i = 0; i < ntracks; i++) {
        Track *t = &tracks[i];
        CacheEnt *e = t->probed ? NULL : cache_lookup(t->path, t->mtime);
        if (!e) continue;
        t->dur = e->dur;                 /* may be -1: probed, no duration */
        t->trackno = e->trackno;
        t->title  = e->title  ? strpool(e->title) : NULL;
        t->artist = e->artist ? intern(e->artist) : NULL;
        t->album  = e->album  ? intern(e->album)  : NULL;
        t->probed = 1;
        apply_group(t);
    }
    free_cache();
#ifdef __GLIBC__
    malloc_trim(0);                      /* hand the buffer's pages back to the OS */
#endif
}

static void cache_line(FILE *f, long mtime, double dur, int trackno,
                       const char *title, const char *artist, const char *album, const char *path) {
    fprintf(f, "%ld\t%.3f\t%d\t", mtime, dur, trackno);
    put_escaped(f, title  ? title  : ""); fputc('\t', f);
    put_escaped(f, artist ? artist : ""); fputc('\t', f);
    put_escaped(f, album  ? album  : ""); fputc('\t', f);
    put_escaped(f, path); fputc('\n', f);
}

/* Merge this run's tracks into the file. Entries for other folders are kept;
 * entries inside a folder that was just scanned, for files that are no longer
 * there, are dropped so the cache doesn't grow forever. */
static void save_cache(void) {
    if (!cache_file[0]) return;
    load_cache();
    FILE *f = save_begin(cache_file);
    if (!f) { free_cache(); return; }
    for (int i = 0; i < ntracks; i++) {
        const Track *t = &tracks[i];
        if (t->probed) cache_line(f, t->mtime, t->dur, t->trackno, t->title, t->artist, t->album, t->path);
    }
    for (int i = 0; i < ncache; i++) {
        const CacheEnt *e = &cache[i];
        if (i && strcmp(e->path, cache[i - 1].path) == 0) continue;
        int k = path_find(e->path), stale = 0;
        if (k >= 0 && tracks[k].probed) continue;            /* written above */
        for (int d = 0; k < 0 && d < nfolders && !stale; d++)
            stale = folders[d].loaded && !folders[d].missing && path_under(e->path, folders[d].path);
        if (!stale) cache_line(f, e->mtime, e->dur, e->trackno, e->title, e->artist, e->album, e->path);
    }
    save_commit(f, cache_file);
    free_cache();
}

#include "playlists.h"

#define RECENT_LIMIT 50
static int recent[RECENT_LIMIT], nrecent;

static void recent_load(void) {
    FILE *f = u8_fopen(recent_file, "rb");
    if (!f) return;
    char line[2 * PATH_MAX + 2];
    while (nrecent < RECENT_LIMIT && fgets(line, sizeof line, f)) {
        char *end = strchr(line, '\n');
        if (!end) break;
        *end = '\0';
        const char *path = unescape_in(line);
        if (!is_abs(path) || strlen(path) >= PATH_MAX) continue;
        int track = track_for_path(path), i = 0;
        while (i < nrecent && recent[i] != track) i++;
        if (i == nrecent) recent[nrecent++] = track;
    }
    fclose(f);
}

static void recent_save(void) {
    FILE *f = save_begin(recent_file);
    if (f) {
        for (int i = 0; i < nrecent; i++) {
            put_escaped(f, tracks[recent[i]].path);
            fputc('\n', f);
        }
        if (save_commit(f, recent_file)) return;
    }
    notice("Could not save Recently Played");
}

/* ---- terminal ---- */
static void term_raw(void) {
#ifdef _WIN32
    hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    hIn  = GetStdHandle(STD_INPUT_HANDLE);

    if (GetConsoleMode(hOut, &orig_out_mode))
        SetConsoleMode(hOut, orig_out_mode | ENABLE_PROCESSED_OUTPUT
                                           | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    if (GetConsoleMode(hIn, &orig_in_mode))
        SetConsoleMode(hIn, orig_in_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT
                                           | ENABLE_PROCESSED_INPUT
                                           | ENABLE_MOUSE_INPUT | ENABLE_WINDOW_INPUT));

    orig_out_cp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);          /* render the ♬ and box-drawing glyphs */
    _setmode(_fileno(stdout), _O_BINARY); /* write our own \r\n, no translation */
#else
    tcgetattr(STDIN_FILENO, &orig_termios);
    struct termios raw = orig_termios;
    raw.c_lflag &= ~(ECHO | ICANON);   /* ISIG stays on: ^C arrives as a signal */
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
#endif
#ifndef _WIN32
    printf("\033[?2004h");    /* bracketed paste: a dropped file arrives as one paste */
#endif
    printf("\033[?25l");      /* hide cursor */
    fflush(stdout);
}

static void term_restore(void) {
#ifdef _WIN32
    if (col[SET_BG].sgr[0]) printf("\033[0m\033[2J\033[H");   /* don't leave our background behind */
    printf("\033[?7h\033[?25h\033[0m\r\n");  /* show cursor */
    fflush(stdout);
    if (hOut != INVALID_HANDLE_VALUE) SetConsoleMode(hOut, orig_out_mode);
    if (hIn  != INVALID_HANDLE_VALUE) SetConsoleMode(hIn,  orig_in_mode);
    if (orig_out_cp) SetConsoleOutputCP(orig_out_cp);
#else
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
    printf("\033[?2004l");
    if (col[SET_BG].sgr[0]) printf("\033[0m\033[2J\033[H");   /* don't leave our background behind */
    printf("\033[?7h\033[?25h\033[0m\n");  /* show cursor */
    fflush(stdout);
#endif
}

static void get_size(int *rows, int *cols) {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(hOut, &csbi)) {
        *rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
        *cols = csbi.srWindow.Right  - csbi.srWindow.Left + 1;
        if (*rows < 1) *rows = 24;
        if (*cols < 1) *cols = 80;
    } else { *rows = 24; *cols = 80; }
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row) {
        *rows = ws.ws_row; *cols = ws.ws_col;
    } else { *rows = 24; *cols = 80; }
#endif
}

/* ---- playback clock ---- */
static double now_sec(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
#endif
}

static double elapsed(void) {
    if (cur < 0) return 0;
    if (paused) return base_elapsed;
    return base_elapsed + (now_sec() - t_start_sec);
}

/* ---- pause / resume ----
 * Windows has no SIGSTOP; walk the thread table and Suspend/Resume each
 * thread of the child. This is the faithful analogue of pause/continue. */
#ifdef _WIN32
static void suspend_process(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) {
                HANDLE th = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
                if (th) { SuspendThread(th); CloseHandle(th); }
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}
static void resume_process(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) {
                HANDLE th = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
                if (th) { ResumeThread(th); CloseHandle(th); }
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

/* ---- live volume via the Windows Core Audio session of ffplay ----
 * Every audio process has a "session" on the default output device with its
 * own volume knob (the one in the Volume Mixer). We find ffplay's session by
 * pid and turn that knob, so the stream is never interrupted. The GUIDs are
 * spelled out and ole32 is loaded at runtime. */
static const GUID G_CLSID_MMDevEnum = {0xBCDE0395,0xE52F,0x467C,{0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E}};
static const GUID G_IID_MMDevEnum   = {0xA95664D2,0x9614,0x4F35,{0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6}};
static const GUID G_IID_SessMgr2    = {0x77AA99A0,0x1BD6,0x484F,{0x8B,0xC7,0x2C,0x65,0x4C,0x9A,0x9B,0x6F}};
static const GUID G_IID_SessCtl2    = {0xBFB7FF88,0x7239,0x4FC9,{0x8F,0xA2,0x07,0xC9,0x50,0xBE,0x9C,0x6D}};
static const GUID G_IID_SimpleVol   = {0x87CE5498,0x68D6,0x44E5,{0x92,0x15,0x6D,0xA4,0x7E,0xF8,0x83,0xD8}};

typedef HRESULT (WINAPI *PFN_CoInit)(LPVOID, DWORD);
typedef HRESULT (WINAPI *PFN_CoCreate)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
static PFN_CoCreate p_CoCreate = NULL;
static int com_state = 0;        /* 0 = untried, 1 = ready, -1 = unavailable */

static int com_init(void) {
    if (com_state) return com_state > 0;
    HMODULE ole = LoadLibraryA("ole32.dll");
    PFN_CoInit ci = ole ? (PFN_CoInit)(void *)GetProcAddress(ole, "CoInitializeEx") : NULL;
    p_CoCreate = ole ? (PFN_CoCreate)(void *)GetProcAddress(ole, "CoCreateInstance") : NULL;
    HRESULT hr = (ci && p_CoCreate) ? ci(NULL, COINIT_MULTITHREADED) : E_FAIL;
    com_state = (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) ? 1 : -1;
    return com_state > 0;
}

/* Read (do_set = 0, into *out) or write (do_set = 1, `level` 0..1) the session
 * volume of process `pid`. Returns 1 on success, 0 if the process has no audio
 * session yet (ffplay opens it a moment after it starts). */
static int session_volume_op(DWORD pid, int do_set, float level, float *out) {
    int ok = 0, n = 0;
    IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL;
    IAudioSessionManager2 *mgr = NULL; IAudioSessionEnumerator *se = NULL;
    if (!pid || !com_init()) return 0;
    if (FAILED(p_CoCreate(&G_CLSID_MMDevEnum, NULL, CLSCTX_ALL, &G_IID_MMDevEnum, (void **)&en))) goto done;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eMultimedia, &dev))) goto done;
    if (FAILED(IMMDevice_Activate(dev, &G_IID_SessMgr2, CLSCTX_ALL, NULL, (void **)&mgr))) goto done;
    if (FAILED(IAudioSessionManager2_GetSessionEnumerator(mgr, &se))) goto done;
    IAudioSessionEnumerator_GetCount(se, &n);
    for (int i = 0; i < n && !ok; i++) {
        IAudioSessionControl *ctl = NULL; IAudioSessionControl2 *ctl2 = NULL;
        ISimpleAudioVolume *vol = NULL;
        DWORD spid = 0;
        if (FAILED(IAudioSessionEnumerator_GetSession(se, i, &ctl))) continue;
        if (SUCCEEDED(IAudioSessionControl_QueryInterface(ctl, &G_IID_SessCtl2, (void **)&ctl2))
            && SUCCEEDED(IAudioSessionControl2_GetProcessId(ctl2, &spid)) && spid == pid
            && SUCCEEDED(IAudioSessionControl_QueryInterface(ctl, &G_IID_SimpleVol, (void **)&vol))) {
            if (do_set) {
                ok = SUCCEEDED(ISimpleAudioVolume_SetMasterVolume(vol, level, NULL));
            } else {
                float v = 0;
                ok = SUCCEEDED(ISimpleAudioVolume_GetMasterVolume(vol, &v));
                if (out) *out = v;
            }
        }
        if (vol)  ISimpleAudioVolume_Release(vol);
        if (ctl2) IAudioSessionControl2_Release(ctl2);
        IAudioSessionControl_Release(ctl);
    }
done:
    if (se)  IAudioSessionEnumerator_Release(se);
    if (mgr) IAudioSessionManager2_Release(mgr);
    if (dev) IMMDevice_Release(dev);
    if (en)  IMMDeviceEnumerator_Release(en);
    return ok;
}

/* volume bookkeeping: `volume` (declared above) is what the UI shows. */
static int    vol_known = -1;    /* level Windows will give a new ffplay session, -1 = unknown */
static int    vol_touched = 0;   /* the user changed the volume during this run */
static int    vol_sync = 0;      /* the live stream still needs to be brought to `volume` */
static double vol_sync_t0 = 0;

static void request_vol_sync(void) { vol_sync = 1; vol_sync_t0 = now_sec(); }

/* Called every loop tick while vol_sync is set (and right after a key press).
 * Until ffplay's session exists this quietly retries — it never restarts the
 * track, which is what used to cut the sound out. */
static void sync_volume(void) {
    if (!vol_sync) return;
    if (!child_h) { vol_sync = 0; return; }
    if (vol_known < 0 && !vol_touched) {
        /* first stream of this run: show what Windows actually remembered
         * rather than stomping it with our default of 100 */
        float v;
        if (session_volume_op(child_pid, 0, 0, &v)) {
            volume = (int)(v * 100.0f + 0.5f);
            vol_known = volume;
            if (fade_mult < 1.0)
                session_volume_op(child_pid, 1, (float)(volume / 100.0 * fade_mult), NULL);
            vol_sync = 0;
            return;
        }
    } else if (session_volume_op(child_pid, 1, (float)(volume / 100.0 * fade_mult), NULL)) {
        vol_known = volume;
        vol_sync = 0;
        return;
    }
    if (now_sec() - vol_sync_t0 > 5.0) vol_sync = 0;   /* no audio session: give up */
}

static HANDLE tail_h = NULL;             /* the track being crossfaded out */
static DWORD  tail_pid = 0;
static double tail_end = 0;

static void stop_tail(void) {
    if (!tail_h) return;
    TerminateProcess(tail_h, 0);
    WaitForSingleObject(tail_h, 2000);
    CloseHandle(tail_h);
    tail_h = NULL;
}

/* Ramp the live session volume for a fade-in / fade-out. Runs every loop
 * tick; it only touches the audio session when the level actually changes. */
static void fade_tick(void) {
    if (tail_h) {
        double left = tail_end - now_sec(), m = left / xfade;
        if (left <= -0.5) stop_tail();
        else session_volume_op(tail_pid, 1, (float)(volume / 100.0 * (m < 0 ? 0 : m > 1 ? 1 : m)), NULL);
    }
    if (cur < 0 || !child_h) { fade_mult = 1.0; fade_in_active = 0; return; }
    double el = elapsed();
    double m = 1.0;
    if (fade_in_active) {
        double t = el - fade_start_pos;
        if (t < 0) t = 0;
        if (t < fade_in_span) m = t / fade_in_span;
        else fade_in_active = 0;
    }
    double dur = tracks[cur].dur;
    double out = fade_out_len(dur);
    if (out > 0) {
        double rem = dur - el;
        if (rem < out) {
            double f = rem / out;
            if (f < 0) f = 0;
            if (f < m) m = f;
        }
    }
    if (m < 0) m = 0;
    if (m > 1) m = 1;
    if (m != fade_mult) {
        fade_mult = m;
        if (session_volume_op(child_pid, 1, (float)(volume / 100.0 * fade_mult), NULL))
            vol_known = volume;
    }
}

#endif  /* _WIN32: thread suspend + Core Audio */

/* ---- fades on Linux: ffplay's own filter chain ----
 * ffplay runs the track through an afade filter, so no second process and no
 * volume change outside aqua's stream is involved. A fade-out is placed at the
 * end of the audio that is left after `startpos`; ffplay resets filter
 * timestamps at -ss, so a seek keeps the fade at track end. `dur` < 0
 * (unknown length) can only take a fade-in. */
#ifndef _WIN32
static void fade_filter(char *buf, size_t n, double startpos, double dur) {
    size_t o = 0;
    buf[0] = '\0';
    double in = fade_in_len(), out = fade_out_len(dur);
    if (in > 0 && startpos <= 0.0) {
        int w = snprintf(buf, n, "afade=t=in:st=0:d=%.2f", in);
        if (w < 0) return;
        if ((size_t)w >= n) return;          /* truncated: nothing to append to */
        o = (size_t)w;
    }
    if (out > 0 && dur > 0) {
        double rem = dur - (startpos > 0 ? startpos : 0);
        if (rem > 0.05) {
            double st = rem - out;
            double d  = out;
            if (st < 0) st = 0;
            if (d > rem) d = rem;
            int w = snprintf(buf + o, n - o, "%safade=t=out:st=%.2f:d=%.2f",
                             o ? "," : "", st, d);
            if (w < 0 || (size_t)w >= n - o) buf[n - 1] = '\0';
        }
    }
}
#endif

/* ---- child control ---- */
#ifndef _WIN32
static pid_t tail = -1;                  /* the track being crossfaded out */

static void stop_tail(void) {
    if (tail <= 0) return;
    kill(tail, SIGTERM);
    waitpid(tail, NULL, 0);
    tail = -1;
}
#endif

static void stop_child(void) {
    stop_tail();
#ifdef _WIN32
    if (child_h) {
        intentional = 1;
        if (paused) resume_process(child_pid);
        TerminateProcess(child_h, 0);
        WaitForSingleObject(child_h, 2000);
        CloseHandle(child_h);
        child_h = NULL;
        child_pid = 0;
    }
    fade_mult = 1.0;
    fade_in_active = 0;
#else
    if (child > 0) {
        intentional = 1;
        if (paused) kill(child, SIGCONT);
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
        child = -1;
    }
#endif
    paused = 0;
}

/* reap a naturally-finished track; returns 1 if it just ended */
static int child_finished(void) {
#ifdef _WIN32
    if (!child_h) return 0;
    if (WaitForSingleObject(child_h, 0) != WAIT_OBJECT_0) return 0;
    CloseHandle(child_h);
    child_h = NULL;
    child_pid = 0;
    return 1;
#else
    if (child <= 0) return 0;
    int st;
    pid_t r = waitpid(child, &st, WNOHANG);
    if (r != child) return 0;
    child = -1;
    if (WIFEXITED(st) && WEXITSTATUS(st) == 127) {       /* or it would race through the whole library */
        cur = -1;
        notice("Could not start ffplay - install ffmpeg and make sure it is on PATH");
        return 0;
    }
    return 1;
#endif
}

/* start ffplay for one track (the platform's process + volume plumbing) */
static void start_ffplay(int idx, double startpos) {
#ifdef _WIN32
    /* Build a single command line for CreateProcess. ffplay is found on PATH.
     * No -volume: the level is applied through the Windows audio session
     * (see sync_volume), so every track and every seek shares one scale. */
    WCHAR cmd[PATH_MAX + 256], wpath[PATH_MAX];
    int n;
    if (!utf8_to_wide(tracks[idx].path, wpath, PATH_MAX)) { child_h = NULL; child_pid = 0; return; }
    if (startpos > 0)
        n = swprintf(cmd, _countof(cmd), L"ffplay -nodisp -autoexit -loglevel quiet -ss %.2f ", startpos);
    else
        n = swprintf(cmd, _countof(cmd), L"ffplay -nodisp -autoexit -loglevel quiet ");
    if (n < 0 || (size_t)n >= _countof(cmd)) { child_h = NULL; child_pid = 0; return; }
    quote_arg_w(cmd, _countof(cmd), (size_t)n, wpath);

    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof pi);
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        job_add(pi.hProcess);
        CloseHandle(pi.hThread);
        child_h = pi.hProcess;
        child_pid = pi.dwProcessId;
        request_vol_sync();      /* bring the new stream to `volume` once it exists */
    } else {
        child_h = NULL;
        child_pid = 0;
    }
#else
    /* ffplay carries the volume itself only when no live backend can adjust
     * a running stream; otherwise keep software volume neutral and let the
     * backend own the level (so it is never applied twice). */
    int vol = (vol_backend == VOL_NONE) ? volume : 100;
    spawned_vol = vol;
    char ss[32] = "";
    if (startpos > 0) snprintf(ss, sizeof ss, "%.2f", startpos);
    char vols[16];
    snprintf(vols, sizeof vols, "%d", vol);
    char af[96];
    fade_filter(af, sizeof af, startpos, tracks[idx].dur);

    pid_t pid = fork();
    if (pid == 0) {
        int n = open("/dev/null", O_WRONLY);
        if (n >= 0) { dup2(n, STDOUT_FILENO); dup2(n, STDERR_FILENO); }
        char *av[16];
        int ac = 0;
        av[ac++] = "ffplay"; av[ac++] = "-nodisp"; av[ac++] = "-autoexit";
        av[ac++] = "-loglevel"; av[ac++] = "quiet";
        av[ac++] = "-volume"; av[ac++] = vols;
        if (startpos > 0) { av[ac++] = "-ss"; av[ac++] = ss; }
        if (af[0]) { av[ac++] = "-af"; av[ac++] = af; }
        av[ac++] = tracks[idx].path;
        av[ac] = NULL;
        execvp("ffplay", av);
        _exit(127);
    }
    child = pid;
#endif
}

static void play_track(int idx, double startpos) {
    if (idx < 0 || idx >= ntracks) return;
    stop_child();
    int fresh = cur != idx || startpos <= 0;
    cur = idx;
    play_gen++;
    base_elapsed = startpos > 0 ? startpos : 0;
    t_start_sec = now_sec();
    paused = 0;
#ifdef _WIN32
    fade_in_span = fade_in_len();
    fade_in_active = (fade_in_span > 0 && startpos <= 0.0);
    fade_start_pos = startpos > 0 ? startpos : 0;
    fade_mult = fade_in_active ? 0.0 : 1.0;
#else
    restart_at = 0;                    /* the new stream already carries it */
    vol_dirty = (vol_backend == VOL_PACTL && volume != 100);
#endif
    start_ffplay(idx, startpos);
    intentional = 0;
    if (fresh) lyrics_begin(&tracks[idx]);     /* after the sound: it must not wait */
#ifdef _WIN32
    if (!child_h) { cur = -1; notice("Could not start ffplay - install ffmpeg and make sure it is on PATH"); }
#endif
}

static void toggle_pause(void) {
    stop_tail();                         /* not worth pausing a fading tail */
#ifdef _WIN32
    if (!child_h) return;
    if (paused) {
        t_start_sec = now_sec();
        resume_process(child_pid);
        paused = 0;
        request_vol_sync();      /* a stream started paused has no level yet */
    } else {
        base_elapsed = elapsed();
        suspend_process(child_pid);
        paused = 1;
    }
#else
    if (child <= 0) return;
    if (paused) {
        /* if the volume changed while paused and only a respawn can apply it,
         * resume from the paused position with the new volume */
        if (vol_backend == VOL_NONE && volume != spawned_vol) {
            play_track(cur, base_elapsed);
            return;
        }
        t_start_sec = now_sec();
        kill(child, SIGCONT);
        paused = 0;
    } else {
        base_elapsed = elapsed();
        kill(child, SIGSTOP);
        paused = 1;
    }
#endif
}

/* case-insensitive substring match */
static int ci_contains(const char *hay, const char *needle) {
    if (!*needle) return 1;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

/* a track matches the query if any of its fields contain it */
static int track_matches(const Track *t, const char *q) {
    if (!*q) return 1;
    char nb[1024];
    return ci_contains(track_name(t, nb, sizeof nb), q)
        || (t->title  && ci_contains(t->title, q))
        || (t->artist && ci_contains(t->artist, q))
        || (t->album  && ci_contains(t->album, q));
}

/* compare two tracks by (track number, then title) */
static int cmp_by_trackno(const Track *ta, const Track *tb) {
    if (ta->trackno != tb->trackno) {
        if (ta->trackno == 0) return 1;
        if (tb->trackno == 0) return -1;
        return ta->trackno - tb->trackno;
    }
    char ba[1024], bb[1024];
    return strcasecmp(disp_title(ta, ba, sizeof ba), disp_title(tb, bb, sizeof bb));
}

/* What a list of tracks is made of: the tab, the album/folder/artist/playlist
 * opened in it, and the search. The visible list has one and so has the play
 * queue, which is why browsing around doesn't disturb what plays next. */
typedef struct { int tab, in; char key[PATH_MAX], query[sizeof query]; } ListSrc;
static ListSrc view_src, queue_src;

enum { BY_TITLE, BY_ARTIST, BY_NEWEST, BY_LENGTH, BY_TRACKNO, BY_ALBUM, BY_FILENAME };
static int cmp_order = BY_TITLE;         /* what cmp_view() sorts by */

static int cmp_view(const void *a, const void *b) {
    const Track *ta = &tracks[*(const int *)a];
    const Track *tb = &tracks[*(const int *)b];
    char ba[1024], bb[1024];
    int c = 0;
    switch (cmp_order) {
        case BY_TRACKNO:  c = cmp_by_trackno(ta, tb); break;
        case BY_ALBUM:    c = strcasecmp(ta->group, tb->group); if (!c) c = cmp_by_trackno(ta, tb); break;
        case BY_FILENAME: break;
        case BY_ARTIST: {                /* untagged songs last */
            const char *aa = ta->artist ? ta->artist : "", *ab = tb->artist ? tb->artist : "";
            c = (!*aa || !*ab) ? !*aa - !*ab : strcasecmp(aa, ab);
            if (!c) c = strcasecmp(ta->group, tb->group);
            if (!c) c = cmp_by_trackno(ta, tb);
            break;
        }
        case BY_NEWEST:   c = (tb->mtime > ta->mtime) - (tb->mtime < ta->mtime); break;
        case BY_LENGTH:   c = (ta->dur > tb->dur) - (ta->dur < tb->dur); break;
    }
    if (!c && cmp_order != BY_FILENAME)
        c = strcasecmp(disp_title(ta, ba, sizeof ba), disp_title(tb, bb, sizeof bb));
    if (!c) c = strcasecmp(track_name(ta, ba, sizeof ba), track_name(tb, bb, sizeof bb));
    return c ? c : *(const int *)a - *(const int *)b;    /* qsort isn't stable: decide every tie */
}

/* write the tracks of list `s`, in order, to out[]; returns how many */
static int collect(const ListSrc *s, int *out) {
    int n = 0;
    if (s->tab < 0) return 0;                           /* a search-built queue, no source list */
    if (s->in && s->tab == TAB_PLAYLISTS) {              /* in the order the user gave it */
        if (!s->key[0]) {
            for (int i = 0; i < nrecent; i++)
                if (track_matches(&tracks[recent[i]], s->query)) out[n++] = recent[i];
            return n;
        }
        int p = pl_find(s->key);
        for (int i = 0; p >= 0 && i < pls[p].n; i++)
            if (track_matches(&tracks[pls[p].item[i]], s->query)) out[n++] = pls[p].item[i];
        return n;
    }
    for (int i = 0; i < ntracks; i++) {
        if (!in_library(&tracks[i])) continue;
        if (s->in && strcasecmp(browse_key(&tracks[i], s->tab), s->key) != 0) continue;
        if (!track_matches(&tracks[i], s->query)) continue;
        out[n++] = i;
    }
    cmp_order = !s->in ? track_sort : s->tab == TAB_ARTISTS ? BY_ALBUM
              : s->tab == TAB_FOLDERS ? BY_FILENAME : BY_TRACKNO;
    qsort(out, n, sizeof(int), cmp_view);
    return n;
}

/* album list arrays, sized to hold one entry per track or playlist */
static int *album_tmp = NULL;

static void *xrealloc(void *p, size_t n) {
    p = realloc(p, n);
    if (!p) { perror("realloc"); exit(1); }
    return p;
}

/* grow the per-track arrays along with the library */
static void lists_reserve(void) {
    static int cap = 0;
    int want = ntracks > npls + 1 ? ntracks : npls + 1;
    if (want <= cap && cap) return;
    cap = want + want / 8 + 64;
    view      = xrealloc(view,      (size_t)cap * sizeof *view);
    queue     = xrealloc(queue,     (size_t)cap * sizeof *queue);
    albums    = xrealloc(albums,    (size_t)cap * sizeof *albums);
    album_n   = xrealloc(album_n,   (size_t)cap * sizeof *album_n);
    alview    = xrealloc(alview,    (size_t)cap * sizeof *alview);
    album_tmp = xrealloc(album_tmp, (size_t)cap * sizeof *album_tmp);
}

static void find_queue_matches(void) {
    nqueue_matches = 0;
    if (!queue_query[0]) return;
    if (queue_match_cap < ntracks || !queue_matches) {
        queue_match_cap = ntracks + 1;
        queue_matches = xrealloc(queue_matches, (size_t)queue_match_cap * sizeof *queue_matches);
    }
    ListSrc source = { .tab = TAB_TRACKS };
    strcpy(source.query, queue_query);
    nqueue_matches = collect(&source, queue_matches);
}

/* ---- play queue ---- */

/* position of a track within the play queue, or -1 if not queued */
static int queue_pos(int track) {
    for (int i = 0; i < nqueue; i++)
        if (queue[i] == track) return i;
    return -1;
}

static ListSrc built_src;                /* what the queue was last filled from */
static int built_shuffle = 0;

/* the next build deals the queue from scratch */
static void queue_fresh(void) {
    if (q_batch)
        for (int i = 0; i < ntracks; i++) tracks[i].flags &= ~TF_QUEUED;
    if (queue_src.tab < 0) queue_src = view_src;
    q_edited = q_batch = 0;
    built_src.tab = -2;
}

/* fill the queue from queue_src; files that aren't there are skipped. With
 * shuffle on, the current track goes first so every other one follows it. A
 * shuffled or hand-edited queue of the same list keeps its order and what was
 * taken out of it; only new songs are added, among those still to come. */
static void build_queue(void) {
    lists_reserve();
    int same_list = built_src.tab == queue_src.tab && built_src.in == queue_src.in && !strcmp(built_src.key, queue_src.key);
    int same = same_list && built_shuffle == shuffle && !strcmp(built_src.query, queue_src.query);
    int keep = same && (shuffle || q_edited || (queue_src.in && queue_src.tab == TAB_PLAYLISTS && !queue_src.key[0]));
    int old_n = nqueue;
    built_src = queue_src;
    built_shuffle = shuffle;
    int *old = xmalloc((size_t)(old_n + 1) * sizeof *old);
    memcpy(old, queue, (size_t)old_n * sizeof *old);
    int was = -1;                                    /* where the last song was */
    for (int i = 0; i < old_n; i++) if (old[i] == q_last) was = i;
    if (!same_list) for (int i = 0; i < ntracks; i++) tracks[i].flags &= ~TF_DROPPED;   /* leaving a search keeps them */

    int *got = xmalloc((size_t)(ntracks + 1) * sizeof *got), n = collect(&queue_src, got);
    nqueue = 0;
    for (int i = 0; i < ntracks; i++) {
        tracks[i].flags &= ~TF_SEEN;
        if (keep && (tracks[i].flags & (TF_QUEUED | TF_GONE | TF_DROPPED)) == TF_QUEUED)
            tracks[i].flags |= TF_SEEN;
    }
    for (int i = 0; i < n; i++)
        if (!(tracks[got[i]].flags & (TF_GONE | TF_DROPPED))) tracks[got[i]].flags |= TF_SEEN;
    if (keep)
        for (int i = 0; i < old_n; i++)
            if (tracks[old[i]].flags & TF_SEEN) { queue[nqueue++] = old[i]; tracks[old[i]].flags &= ~TF_SEEN; }
    int kept = nqueue;
    for (int i = 0; i < n; i++)
        if (tracks[got[i]].flags & TF_SEEN) { queue[nqueue++] = got[i]; tracks[got[i]].flags &= ~TF_SEEN; }
    free(got);

    if (shuffle && !keep) {
        for (int i = nqueue - 1; i > 0; i--) {           /* Fisher-Yates */
            int j = rand() % (i + 1);
            int tmp = queue[i]; queue[i] = queue[j]; queue[j] = tmp;
        }
        int p = queue_pos(q_last);
        if (p > 0) { int tmp = queue[0]; queue[0] = queue[p]; queue[p] = tmp; }
    } else if (shuffle) {                                /* slip the new songs in */
        int from = queue_pos(q_last) + 1;
        for (int i = kept > from ? kept : from; i < nqueue; i++) {
            int j = from + rand() % (i - from + 1);
            int tmp = queue[i]; queue[i] = queue[j]; queue[j] = tmp;
        }
    }
    /* the last song left the list: go on from the one before it */
    if (same && was >= 0 && queue_pos(q_last) < 0) {
        q_last = -1;
        while (--was >= 0 && q_last < 0) if (queue_pos(old[was]) >= 0) q_last = old[was];
    }
    free(old);
}

static int append_queue_matches(void) {
    if (!nqueue_matches) return 0;
    lists_reserve();
    if (cur < 0 && q_last < 0 && !q_edited) {
        /* Idle: the normal queue is only a preview of the visible list. */
        queue_src = built_src = (ListSrc){ .tab = -1 };
        built_shuffle = shuffle;
        nqueue = 0;
        q_last = -1;
    }

    for (int i = 0; i < ntracks; i++) tracks[i].flags &= ~TF_SEEN;
    for (int i = 0; i < nqueue; i++) tracks[queue[i]].flags |= TF_SEEN;
    for (int i = 0; i < nupnext; i++) tracks[upnext[i]].flags |= TF_SEEN;
    if (cur >= 0) tracks[cur].flags |= TF_SEEN;
    int before = nqueue;
    for (int i = 0; i < nqueue_matches; i++) {
        int track = queue_matches[i];
        if (tracks[track].flags & TF_SEEN) continue;
        tracks[track].flags = (short)((tracks[track].flags | TF_SEEN | TF_QUEUED) & ~TF_DROPPED);
        queue[nqueue++] = track;
    }
    if (nqueue > before || queue_src.tab < 0) { q_edited = q_batch = 1; q_loose = 0; }
    return nqueue - before;
}

/* rebuild the visible track list. While nothing plays it is also the queue;
 * after that the queue only follows searches in the list it came from. A song
 * found with a search came from no list, so then the queue is whichever list is
 * on the screen, until next/prev play something from it (play_queued). */
static void collect_view(void) {
    lists_reserve();
    view_src.tab = in_album ? tab : TAB_TRACKS;
    view_src.in = in_album;
    snprintf(view_src.key, sizeof view_src.key, "%s", in_album && cur_album ? cur_album : "");
    strcpy(view_src.query, on_album_list() ? "" : query);   /* there it filters names, not songs */
    nview = collect(&view_src, view);
    if (sel >= nview) sel = nview ? nview - 1 : 0;
    if (sel < 0) sel = 0;
}

static void rebuild_view(void) {
    collect_view();
    if (q_edited) return;
    int same = queue_src.tab == view_src.tab && queue_src.in == view_src.in && !strcmp(queue_src.key, view_src.key);
    if (cur >= 0 && !same && !(q_loose && on_track_list() && nview)) return;
    if (same && shuffle && nqueue && !strcmp(queue_src.query, view_src.query)) return;   /* don't deal again */
    queue_src = view_src;
    build_queue();
}

/* the distinct names in the current browse tab, sorted, with counts */
static int cmp_group_idx(const void *a, const void *b) {
    const char *x = browse_key(&tracks[*(const int *)a], tab),
               *y = browse_key(&tracks[*(const int *)b], tab);
    int c = strcasecmp(group_label(x), group_label(y));   /* folders: by name, then by path */
    return c ? c : strcasecmp(x, y);
}
static void build_albums(void) {
    lists_reserve();
    nalbums = 0;
    if (tab == TAB_PLAYLISTS) {
        for (; nalbums < npls; nalbums++) { albums[nalbums] = pls[nalbums].name; album_n[nalbums] = pls[nalbums].n; }
        albums[nalbums] = "";
        album_n[nalbums++] = nrecent;
        return;
    }
    int n = 0;
    for (int i = 0; i < ntracks; i++) if (in_library(&tracks[i])) album_tmp[n++] = i;
    qsort(album_tmp, n, sizeof(int), cmp_group_idx);
    for (int k = 0; k < n; k++) {
        const char *g = browse_key(&tracks[album_tmp[k]], tab);
        if (nalbums == 0 || strcasecmp(g, albums[nalbums - 1]) != 0) {
            albums[nalbums] = (char *)g; album_n[nalbums] = 1; nalbums++;
        } else album_n[nalbums - 1]++;
    }
}

/* filter the album list by the query into alview */
static void rebuild_albums_view(void) {
    nalview = 0;
    for (int i = 0; i < nalbums; i++)
        if (ci_contains(group_label(albums[i]), query)) alview[nalview++] = i;
    if (alsel >= nalview) alsel = nalview ? nalview - 1 : 0;
    if (alsel < 0) alsel = 0;
}

/* apply the current query to whichever list is active */
static void apply_query(void) {
    if (on_album_list()) rebuild_albums_view();
    else                 rebuild_view();
}

/* Every way out of a search comes through here, and it is over for the queue
 * too: otherwise next/prev would go on through results nobody sees any more. */
static void clear_query(void) {
    qlen = 0; query[0] = '\0';
    if (!queue_src.query[0] || q_batch) return;
    queue_src.query[0] = '\0';
    build_queue();
}

static int select_in_view(int track);

/* switch to a tab, resetting drill-down and any active search */
static void switch_tab(int t) {
    if (t != TAB_SCOPE) scope_stop();        /* the decoder only runs while it's watched */
    tab = t; in_album = 0;
    free(cur_album); cur_album = NULL;
    searching = 0; clear_query();
    notice_until = 0;                        /* don't cover the title of the new page */
    if (tab == TAB_TRACKS) { rebuild_view(); if (cur >= 0) select_in_view(cur); }
    else if (tab == TAB_SETTINGS) { setsel = 0; editing = 0; kb_open = 0; mf_open = 0; kb_capture = 0; set_msg = ""; settings_rows(); }
    else if (tab == TAB_SCOPE) { /* nothing to build: scope_pump() starts the decoder */ }
    else { build_albums(); rebuild_albums_view(); alsel = 0; }
}

/* Tab / Shift-Tab and the number keys walk only the tabs that are showing:
 * the Scope tab exists only while the experimental oscilloscope is on */
static int tab_step(int dir) {
    int t = tab;
    do t = (t + dir + TAB_COUNT) % TAB_COUNT; while (t == TAB_SCOPE && !scope_on);
    return t;
}

static void tab_jump(int n) {            /* n = 0 for the first tab shown */
    for (int t = 0; t < TAB_COUNT; t++) {
        if (t == TAB_SCOPE && !scope_on) continue;
        if (n-- == 0) { switch_tab(t); return; }
    }
}

/* open an album from the album list (ai indexes albums[]) */
static void open_album(int ai) {
    in_album = 1;
    free(cur_album);
    cur_album = xstrdup(albums[ai]);   /* any length: no truncation */
    searching = 0; clear_query(); sel = 0;
    notice_until = 0;
    rebuild_view();
}

/* highlight the entry called `name` in the album list, if it is there */
static void select_album(const char *name) {
    for (int i = 0; i < nalview; i++)
        if (!strcasecmp(albums[alview[i]], name)) { alsel = i; return; }
}

/* return from an opened album back to the album list */
static void back_to_albums(void) {
    char *was = cur_album;
    in_album = 0;
    cur_album = NULL;
    searching = 0; clear_query();
    build_albums(); rebuild_albums_view();
    if (was) select_album(was);
    free(was);
}

/* move the highlight to a given track index, if it's in the current view */
static int select_in_view(int track) {
    for (int i = 0; i < nview; i++)
        if (view[i] == track) { sel = i; return 1; }
    return 0;
}

static void remember_play(int track) {
    if (cur != track || (nrecent && recent[0] == track)) return;
    if (tracks[track].flags & TF_GONE) return;
    int i = 0;
    while (i < nrecent && recent[i] != track) i++;
    if (i == nrecent && nrecent < RECENT_LIMIT) nrecent++;
    if (i == RECENT_LIMIT) i--;
    memmove(recent + 1, recent, (size_t)i * sizeof *recent);
    recent[0] = track;
    recent_save();

    if (tab == TAB_PLAYLISTS) {
        album_n[npls] = nrecent;
        if (in_album && !*cur_album) {
            int selected = sel < nview ? view[sel] : -1;
            collect_view();
            select_in_view(selected);
        }
    }
}

/* esc: from the search back to the whole list, at the playing song if it is there */
static void leave_search(void) {
    int track = sel < nview ? view[sel] : -1;
    searching = 0; clear_query();
    rebuild_view();
    if (cur < 0 || !select_in_view(cur)) select_in_view(track);
}

/* The library, tags or playlists changed: redo the lists, keeping the
 * highlight on the same entry. `members` = tracks came or went, not just tags. */
static void refresh_lists(int members) {
    int track = on_track_list() && sel < nview ? view[sel] : -1;
    char *name = on_album_list() && alsel < nalview ? xstrdup(albums[alview[alsel]]) : NULL;
    if (tab >= TAB_ALBUMS && tab <= TAB_PLAYLISTS) { build_albums(); rebuild_albums_view(); }
    if (name) { select_album(name); free(name); }
    rebuild_view();
    if (track >= 0) select_in_view(track);
    if (members || !shuffle) build_queue();
    if (queue_search) find_queue_matches();
}

/* play a song the user picked from the visible list: that list is the queue now */
static void play_selected(void) {
    if (sel >= nview) return;
    int track = view[sel];
    if (tracks[track].flags & TF_GONE) {
        long mtime = file_mtime(tracks[track].path);
        if (!mtime) { notice("That file is missing: %s", tracks[track].path); return; }
        tracks[track].flags &= ~TF_GONE;                  /* the drive is back */
        tracks[track].mtime = mtime;
    }
    double from = cur < 0 && last_pos > 0 && path_eq(tracks[track].path, last_path) ? last_pos : 0;
    last_pos = 0;                                         /* resuming is offered once */
    q_last = track;
    q_loose = query[0] != '\0';
    queue_fresh();
    queue_src = view_src;
    build_queue();
    if (cur >= 0 && cur != track && sleep_mode < 0) sleep_mode = 0;
    play_track(track, from);
    remember_play(track);
}

/* play, keeping the highlight on the playing song if it was there */
static void play_and_follow(int track) {
    int follow = cur < 0 || (sel < nview && view[sel] == cur);
    if (cur >= 0 && cur != track && sleep_mode < 0) sleep_mode = 0;
    play_track(track, 0);
    remember_play(track);
    if (follow) select_in_view(track);
}

/* next/prev: play the song at `pos` in the queue. If that is the list on the
 * screen, the queue stays with it from now on, as if the song was picked there. */
static void play_queued(int pos) {
    q_last = queue[pos];
    if (q_loose && on_track_list() && nview && !query[0]) {
        q_loose = 0;
        if (!sel) select_in_view(q_last);                 /* just opened: show what plays */
    }
    play_and_follow(q_last);
}

static void queue_drop(int pos) {
    memmove(queue + pos, queue + pos + 1, (size_t)(--nqueue - pos) * sizeof *queue);
}

/* a song played from "up next" has had its turn: keep the queue from playing
 * it again, but leave it in the loop for repeat-all */
static void queue_mark_played(int track) {
    int at = queue_pos(q_last), p = queue_pos(track);
    if (p <= at) return;
    if (at < 0) { at = 0; q_last = track; }          /* nothing before it: the queue starts after it */
    memmove(queue + at + 1, queue + at, (size_t)(p - at) * sizeof *queue);
    queue[at] = track;
    q_edited = 1; q_loose = 0;
}

static void next_track(void) {
    if (nupnext) {
        int track = upnext[0];
        memmove(upnext, upnext + 1, (size_t)--nupnext * sizeof *upnext);
        queue_mark_played(track);
        play_and_follow(track);
        return;
    }
    if (nqueue == 0) { if (cur >= 0) { stop_child(); cur = -1; reader_open = 0; } return; }
    int pos = queue_pos(q_last) + 1;        /* not in the queue: start at 0 */
    if (pos >= nqueue) {
        if (repeat == REP_OFF) { stop_child(); cur = -1; q_last = -1; reader_open = 0; queue_fresh(); build_queue(); return; }
        pos = 0;
    }
    play_queued(pos);
}

static void prev_track(void) {
    if (elapsed() > 3) { play_track(cur, 0); return; }
    if (nqueue == 0) return;
    int pos = queue_pos(q_last);
    if (cur < 0 || cur == q_last || pos < 0)              /* else: back from an "up next" song */
        pos = pos > 0 ? pos - 1 : (repeat != REP_OFF ? nqueue - 1 : 0);
    play_queued(pos);
}

/* the current track is over (or about to be): what comes after it */
static void advance(void) {
    if (repeat == REP_ONE && cur >= 0) play_track(cur, 0);
    else next_track();
}

static int has_next(void) {
    if (sleep_mode < 0) return 0;
    if (repeat == REP_ONE || nupnext) return 1;
    return nqueue && (repeat != REP_OFF || queue_pos(q_last) + 1 < nqueue);
}

/* start the next track under the last `xfade` seconds of this one. Tracks of
 * unknown length, or shorter than two crossfades, just follow each other. */
static void crossfade_tick(void) {
#ifdef _WIN32
    if (tail_h && WaitForSingleObject(tail_h, 0) == WAIT_OBJECT_0) stop_tail();
    if (!child_h) return;
#else
    if (tail > 0 && waitpid(tail, NULL, WNOHANG) == tail) tail = -1;
    if (child <= 0) return;
#endif
    if (xfade <= 0 || cur < 0 || paused) return;
    double dur = tracks[cur].dur, left = dur - elapsed();
    if (dur < 2.0 * xfade || left > xfade || left <= 0 || !has_next()) return;
    /* take the process away so that starting the next one doesn't stop it */
#ifdef _WIN32
    HANDLE old = child_h;
    DWORD old_pid = child_pid;
    child_h = NULL;
    crossing = 1; advance(); crossing = 0;
    tail_h = old; tail_pid = old_pid; tail_end = now_sec() + left;
#else
    pid_t old = child;
    child = -1;
    crossing = 1; advance(); crossing = 0;
    tail = old;
#endif
}

/* the queue page lists "up next" first, then what the queue has left; a song
 * that is up next isn't listed a second time below */
static int queue_from(void) { return queue_pos(q_last) + 1; }
static int is_upnext(int track) {
    for (int i = 0; i < nupnext; i++) if (upnext[i] == track) return 1;
    return 0;
}
/* queue position of the i-th listed song below "up next", -1 past the end */
static int queue_rest(int i) {
    for (int p = queue_from(); p < nqueue; p++)
        if (!is_upnext(queue[p]) && i-- == 0) return p;
    return -1;
}
static int queue_len(void) {
    int n = nupnext;
    for (int p = queue_from(); p < nqueue; p++) n += !is_upnext(queue[p]);
    return n;
}
static int queue_item(int i) { return i < nupnext ? upnext[i] : queue[queue_rest(i - nupnext)]; }

static void upnext_remove(int i) {
    memmove(upnext + i, upnext + i + 1, (size_t)(--nupnext - i) * sizeof *upnext);
}

/* x on the queue page: out of "up next" and out of the queue */
static void queue_remove(int i) {
    int p;
    if (i < nupnext) {
        p = queue_pos(upnext[i]);
        upnext_remove(i);
        if (p < 0 || queue[p] == q_last) return;     /* the playing song keeps its place */
    } else p = queue_rest(i - nupnext);
    tracks[queue[p]].flags = (short)((tracks[queue[p]].flags | TF_DROPPED) & ~TF_QUEUED);
    queue_drop(p);
    q_edited = 1; q_loose = 0;
}

/* Shift-J / Shift-K: move a song within "up next" or within the rest */
static int queue_move(int i, int dir) {
    int to = i + dir;
    if (to < 0 || to >= queue_len() || (i < nupnext) != (to < nupnext)) return i;
    int *a, *b;
    if (i < nupnext) { a = &upnext[i]; b = &upnext[to]; }
    else {
        a = &queue[queue_rest(i - nupnext)]; b = &queue[queue_rest(to - nupnext)];
        q_edited = 1; q_loose = 0;
    }
    int t = *a; *a = *b; *b = t;
    return to;
}

/* "play this next": pressing it again takes the song back out */
static void toggle_upnext(int track) {
    char name[1024];
    const char *title = disp_title(&tracks[track], name, sizeof name);
    for (int i = 0; i < nupnext; i++) {
        if (upnext[i] != track) continue;
        nupnext--;
        memmove(upnext + i, upnext + i + 1, (size_t)(nupnext - i) * sizeof *upnext);
        notice("No longer up next: %s", title);
        return;
    }
    if (tracks[track].flags & TF_GONE) { notice("That file is missing: %s", tracks[track].path); return; }
    if (nupnext == MAX_UPNEXT) { notice("Up next is full"); return; }
    upnext[nupnext++] = track;
    notice("Up next (%d): %s", nupnext, title);
}

/* Preserve an edited queue's membership when toggling shuffle. */
static void toggle_shuffle(void) {
    shuffle = !shuffle;
    if (q_batch) {
        built_shuffle = shuffle;
        int from = queue_from();
        if (shuffle) for (int i = nqueue - 1; i > from; i--) {
            int j = from + rand() % (i - from + 1);
            int tmp = queue[i]; queue[i] = queue[j]; queue[j] = tmp;
        }
    } else { queue_fresh(); build_queue(); }
    save_settings();
}
static void cycle_repeat(void)   { repeat = (repeat + 1) % 3; save_settings(); }

static void sleep_step(int dir) {
    int count = (int)(sizeof sleep_opts / sizeof sleep_opts[0]);
    sleep_mode = cycle_opt(sleep_opts, count, sleep_mode, dir);
    if (sleep_mode < 0 && cur < 0) sleep_mode = cycle_opt(sleep_opts, count, sleep_mode, dir);
    if (sleep_mode > 0) sleep_deadline = now_sec() + 60.0 * sleep_mode;
}

static void sleep_status(char *out, size_t cap) {
    if (sleep_mode > 0) {
        double left = sleep_deadline - now_sec();
        int seconds = left > 0 ? (int)ceil(left) : 0;
        snprintf(out, cap, "%d:%02d left", seconds / 60, seconds % 60);
    } else snprintf(out, cap, "%s", sleep_mode < 0 ? "end of track" : "off");
}

static void sleep_tick(int finished, double now) {
    if (sleep_mode > 0 && now >= sleep_deadline) {
        sleep_mode = 0;
        if (cur >= 0 && !paused && !finished) toggle_pause();
        if (finished) { stop_child(); cur = -1; reader_open = 0; }
        notice("Sleep timer ended");
    } else if (sleep_mode < 0 && finished) {
        sleep_mode = 0;
        stop_child();
        cur = -1;
        reader_open = 0;
        notice("Sleep timer ended - press Next to continue");
    } else if (finished && !intentional) advance();
    else if (sleep_mode < 0 && cur < 0) sleep_mode = 0;
}

#include "library.h"

#ifdef _WIN32
enum { MEDIA_PLAY = 1, MEDIA_PAUSE, MEDIA_NEXT, MEDIA_PREVIOUS };
#define WM_AQUA_MEDIA (WM_APP + 1)

typedef __x_ABI_CWindows_CMedia_CISystemMediaTransportControls MediaControls;
typedef __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsButtonPressedEventArgs MediaButtonArgs;
typedef __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgs MediaHandler;
typedef __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgsVtbl MediaHandlerVtbl;

static MediaControls *media_controls;
static HWND media_window;
static DWORD media_thread;
static EventRegistrationToken media_token;
static int media_registered, media_ro_initialized;

static HRESULT STDMETHODCALLTYPE media_query(MediaHandler *handler, REFIID iid, void **object) {
    static const GUID handler_iid = {0x0557e996, 0x7b23, 0x5bae, {0xaa,0x81,0xea,0x0d,0x67,0x11,0x43,0xa4}};
    if (!object) return E_POINTER;
    *object = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &handler_iid)) return E_NOINTERFACE;
    *object = handler;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE media_addref(MediaHandler *handler) { (void)handler; return 2; }
static ULONG STDMETHODCALLTYPE media_release(MediaHandler *handler) { (void)handler; return 1; }

static HRESULT STDMETHODCALLTYPE media_invoke(MediaHandler *handler, MediaControls *sender, MediaButtonArgs *args) {
    __x_ABI_CWindows_CMedia_CSystemMediaTransportControlsButton button;
    int action = 0;
    (void)handler; (void)sender;
    if (FAILED(args->lpVtbl->get_Button(args, &button))) return S_OK;
    switch (button) {
        case SystemMediaTransportControlsButton_Play: action = MEDIA_PLAY; break;
        case SystemMediaTransportControlsButton_Pause: action = MEDIA_PAUSE; break;
        case SystemMediaTransportControlsButton_Next: action = MEDIA_NEXT; break;
        case SystemMediaTransportControlsButton_Previous: action = MEDIA_PREVIOUS; break;
        default: break;
    }
    if (action) PostThreadMessageW(media_thread, WM_AQUA_MEDIA, (WPARAM)action, 0);
    return S_OK;
}

static MediaHandlerVtbl media_handler_vtbl = { media_query, media_addref, media_release, media_invoke };
static MediaHandler media_handler = { &media_handler_vtbl };

static void media_keys_init(void) {
    static const GUID interop_iid = {0xddb0472d, 0xc911, 0x4a1f, {0x86,0xd9,0xdc,0x3d,0x71,0xa9,0x5f,0x5a}};
    static const GUID controls_iid = {0x99fa3ff4, 0x1742, 0x42a6, {0x90,0x2e,0x08,0x7d,0x41,0xf9,0x65,0xec}};
    const WCHAR name[] = L"Windows.Media.SystemMediaTransportControls";
    ISystemMediaTransportControlsInterop *interop = NULL;
    HSTRING class_name = NULL;
    MSG message;
    HRESULT result = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(result)) return;
    media_ro_initialized = 1;
    media_thread = GetCurrentThreadId();
    PeekMessageW(&message, NULL, 0, 0, PM_NOREMOVE);
    media_window = CreateWindowExW(0, L"STATIC", L"aqua", 0, 0, 0, 0, 0, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!media_window || FAILED(WindowsCreateString(name, (UINT32)(sizeof name / sizeof name[0] - 1), &class_name))) return;
    result = RoGetActivationFactory(class_name, &interop_iid, (void **)&interop);
    WindowsDeleteString(class_name);
    if (FAILED(result)) return;
    result = interop->lpVtbl->GetForWindow(interop, media_window, &controls_iid, (void **)&media_controls);
    interop->lpVtbl->Release(interop);
    if (FAILED(result)) return;
    media_controls->lpVtbl->put_IsPlayEnabled(media_controls, TRUE);
    media_controls->lpVtbl->put_IsPauseEnabled(media_controls, TRUE);
    media_controls->lpVtbl->put_IsNextEnabled(media_controls, TRUE);
    media_controls->lpVtbl->put_IsPreviousEnabled(media_controls, TRUE);
    if (SUCCEEDED(media_controls->lpVtbl->add_ButtonPressed(media_controls, &media_handler, &media_token))) {
        media_registered = 1;
        media_controls->lpVtbl->put_IsEnabled(media_controls, TRUE);
    }
}

static void media_keys_poll(void) {
    MSG message;
    static int last_cur = -2, last_paused = -1, last_probed = -1;
    while (PeekMessageW(&message, NULL, WM_AQUA_MEDIA, WM_AQUA_MEDIA, PM_REMOVE)) {
        switch (message.wParam) {
            case MEDIA_PLAY: if (cur < 0) next_track(); else if (paused) toggle_pause(); break;
            case MEDIA_PAUSE: if (cur >= 0 && !paused) toggle_pause(); break;
            case MEDIA_NEXT: next_track(); break;
            case MEDIA_PREVIOUS: prev_track(); break;
        }
    }
    if (media_controls && (cur != last_cur || paused != last_paused))
        media_controls->lpVtbl->put_PlaybackStatus(media_controls,
            cur < 0 ? MediaPlaybackStatus_Stopped : paused ? MediaPlaybackStatus_Paused : MediaPlaybackStatus_Playing);
    if (media_controls && (cur != last_cur || (cur >= 0 && tracks[cur].probed != last_probed))) {
        __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater *updater = NULL;
        __x_ABI_CWindows_CMedia_CIMusicDisplayProperties *properties = NULL;
        WCHAR wide[PATH_MAX];
        char title[PATH_MAX];
        HSTRING value = NULL;
        const char *name = cur < 0 ? "aqua" : disp_title(&tracks[cur], title, sizeof title);
        if (SUCCEEDED(media_controls->lpVtbl->get_DisplayUpdater(media_controls, &updater)) && updater) {
            updater->lpVtbl->put_Type(updater, MediaPlaybackType_Music);
            if (SUCCEEDED(updater->lpVtbl->get_MusicProperties(updater, &properties)) && properties) {
                if (utf8_to_wide(name, wide, PATH_MAX) && SUCCEEDED(WindowsCreateString(wide, (UINT32)wcslen(wide), &value))) {
                    properties->lpVtbl->put_Title(properties, value);
                    WindowsDeleteString(value);
                }
                value = NULL;
                name = cur >= 0 && tracks[cur].artist ? tracks[cur].artist : "";
                if (utf8_to_wide(name, wide, PATH_MAX) && SUCCEEDED(WindowsCreateString(wide, (UINT32)wcslen(wide), &value))) {
                    properties->lpVtbl->put_Artist(properties, value);
                    WindowsDeleteString(value);
                }
                properties->lpVtbl->Release(properties);
            }
            updater->lpVtbl->Update(updater);
            updater->lpVtbl->Release(updater);
        }
    }
    last_cur = cur;
    last_paused = paused;
    last_probed = cur >= 0 ? tracks[cur].probed : -1;
}

static void media_keys_release(void) {
    if (media_controls) {
        media_controls->lpVtbl->put_IsEnabled(media_controls, FALSE);
        if (media_registered) media_controls->lpVtbl->remove_ButtonPressed(media_controls, media_token);
        media_controls->lpVtbl->Release(media_controls);
    }
    if (media_window) DestroyWindow(media_window);
    if (media_ro_initialized) RoUninitialize();
}
#elif defined(__APPLE__)
/* shortcut: no media keys on macOS, needs an MPRemoteCommandCenter (Objective-C) backend */
static void media_keys_init(void) { }
static void media_keys_poll(void) { }
static void media_keys_release(void) { }
#else
#include "media_linux.h"
#endif

static void seek(double delta) {
    if (cur < 0) return;
    double pos = elapsed() + delta;
    if (pos < 0) pos = 0;
    double dur = tracks[cur].dur;
    if (dur > 0 && pos > dur - 1) pos = dur - 1;
    int was_paused = paused;
    play_track(cur, pos);
    if (was_paused) toggle_pause();
}

/* ---- volume ----
 * `volume` itself is shared; how a change reaches the running stream is not.
 * Both platforms apply it live, without restarting the track. */
static void volume_init(void) {
#ifndef _WIN32
    /* pick the first backend that actually answers — presence alone isn't
     * enough. Windows needs no detection: Core Audio is always there. */
    if (system("pactl info >/dev/null 2>&1") == 0)              vol_backend = VOL_PACTL;
    else if (system("wpctl status >/dev/null 2>&1") == 0)       vol_backend = VOL_WPCTL;
    else if (system("amixer sget Master >/dev/null 2>&1") == 0) vol_backend = VOL_AMIXER;
    else                                                        vol_backend = VOL_NONE;
#endif
}

#ifdef _WIN32
static void set_volume(int delta) {
    volume += delta;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    vol_touched = 1;
    if (cur < 0 || !child_h) return;   /* applied when the next track starts */
    /* Turn the live stream's knob in place — no restart, so no dropout. If
     * ffplay hasn't opened its audio session yet the main loop retries. */
    request_vol_sync();
    sync_volume();
}

static void volume_tick(void) {
    sync_volume();   /* no-op unless a volume change is still waiting on the stream */
    fade_tick();     /* ramp the session volume during a fade-in / fade-out */
}

/* does the loop need to wake early for a pending volume change? */
static int volume_waiting(void) { return 0; }   /* capped by PLAT_MAX_IDLE_MS */
#else
/* Change the volume of the live ffplay stream via PulseAudio (no restart, no
 * gap). Matches the sink-input by ffplay's PID. Returns 1 on success. */
static int pulse_set_volume(pid_t pid, int pct) {
    if (vol_backend != VOL_PACTL || pid <= 0) return 0;
    char cmd[640];
    snprintf(cmd, sizeof cmd,
        "idx=$(pactl list sink-inputs 2>/dev/null | "
        "awk '/Sink Input #/{i=substr($3,2)} "
        "/application.process.id/{gsub(/\"/,\"\");if($3==%d){print i;exit}}'); "
        "[ -n \"$idx\" ] && pactl set-sink-input-volume \"$idx\" %d%% >/dev/null 2>&1",
        (int)pid, pct);
    return system(cmd) == 0;
}

/* System-level fallbacks (PipeWire's wpctl, then plain amixer). They move the
 * default sink rather than aqua's own stream, but they never interrupt audio. */
static int wire_set_volume(int pct) {
    char cmd[160];
    if (vol_backend == VOL_WPCTL)
        snprintf(cmd, sizeof cmd,
                 "wpctl set-volume @DEFAULT_AUDIO_SINK@ %d%% >/dev/null 2>&1", pct);
    else
        snprintf(cmd, sizeof cmd,
                 "amixer -q sset Master %d%% >/dev/null 2>&1", pct);
    return system(cmd) == 0;
}

static void set_volume(int delta) {
    volume += delta;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    if (vol_backend == VOL_WPCTL || vol_backend == VOL_AMIXER) {
        if (wire_set_volume(volume)) vol_fails = 0;
        else if (++vol_fails >= 3) vol_backend = VOL_NONE;  /* broken: restart instead */
        return;
    }
    if (vol_backend == VOL_PACTL) {
        /* Live, gapless change — try right now so the key press is heard
         * instantly. If ffplay hasn't registered its stream yet (right after
         * a track starts), retry from the main loop instead of restarting
         * the track — a restart is what makes the sound drop out. */
        if (pulse_set_volume(child, volume)) { vol_dirty = 0; return; }
        vol_dirty = 1;
        return;                     /* idle: the next spawn re-applies it */
    }
    /* VOL_NONE: only a respawn can change the running stream. Debounce so held
     * keys coalesce into one restart; a change made while paused is applied
     * on resume (see toggle_pause). */
    if (cur >= 0 && child > 0 && !paused)
        restart_at = now_sec() + 0.25;
}

/* keep the running stream's volume in sync (called each main-loop pass) */
static void volume_tick(void) {
    if (restart_at > 0 && now_sec() >= restart_at) {
        restart_at = 0;
        if (cur >= 0 && child > 0 && !paused) play_track(cur, elapsed());
    }
    if (vol_dirty && child <= 0)
        vol_dirty = 0;                 /* nothing to sync; next spawn carries it */
    else if (vol_dirty && child > 0) {
        if (pulse_set_volume(child, volume)) { vol_dirty = 0; vol_fails = 0; }
        else if (++vol_fails >= 20) { vol_backend = VOL_NONE; vol_dirty = 0; vol_fails = 0; }
    }
}

/* does the loop need to wake early for a pending volume change? */
static int volume_waiting(void) { return vol_dirty || restart_at > 0; }
#endif

/* ---- rendering ---- */

/* draw() builds each frame in a fixed buffer; emit() appends to it and clamps
 * the offset, so a frame that would not fit is truncated, never overflowed. */
static int emit(char *buf, size_t cap, int o, const char *fmt, ...) {
    if (o < 0 || (size_t)o + 1 >= cap) return o;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + o, cap - (size_t)o, fmt, ap);
    va_end(ap);
    if (n < 0) return o;                    /* encoding error: drop this chunk */
    o += n;
    return o < (int)cap - 1 ? o : (int)cap - 1;
}

static void fmt_time(double s, char *buf, size_t n) {
    if (s < 0) { snprintf(buf, n, "--:--"); return; }
    int t = (int)(s + 0.5);
    snprintf(buf, n, "%d:%02d", t / 60, t % 60);
}

static int scroll_top = 0;
static int page_size = 10;      /* visible rows; draw() keeps it current */
#define MAX_LIST_ROWS 400       /* cap so one frame always fits in out[] */

/* ---- oscilloscope ----
 * ffplay keeps the audio to itself, so while the Scope tab is open a second,
 * silent ffmpeg decodes the same track to raw PCM on a pipe. It decodes far
 * faster than real time and simply blocks on the full pipe; scope_pump()
 * reads exactly as many samples as the playback clock has advanced, so the
 * picture follows the music through pause, seek and track changes. Leaving
 * the tab stops the decoder: the scope costs nothing when it isn't watched. */
#define SC_RATE 44100                   /* full rate: X-Y curves need every sample */
#define SC_RING 32768                   /* frames kept (~0.74 s), power of two */
#define SC_MAXC 200                     /* draw() never goes wider */
#define SC_XY_MAX 9000                  /* longest X-Y stretch, frames (200 ms) */
static short sc_l[SC_RING], sc_r[SC_RING];
static unsigned sc_w = 0;               /* frames written so far */
static long long sc_read = 0;           /* frames consumed from the decoder */
static double sc_base = 0;              /* track position of the decoder's first frame */
static int sc_gen = -1;                 /* play_gen the decoder was started for */
static int sc_failed = 0;               /* ffmpeg could not be started */
static unsigned char sc_cells[SC_MAXC * MAX_LIST_ROWS];   /* dot bits per character cell */
static unsigned char sc_ccol[SC_MAXC * MAX_LIST_ROWS];    /* which colour the cell is drawn in: 0 = X, 1 = Y */

/* SGR sequence for scope colour 0 (X) or 1 (Y); unset follows the accent.
 * The trailing ";22" keeps apply_theme() from mistaking an explicit 44 or
 * 252 for the default accent/text colour and re-theming it. */
static const char *sc_color_seq(int k) {
    static char seq[2][40];
    k = k ? 1 : 0;
    const Color *c = &col[3 + k];
    if (!c->sgr[0]) return AQUA;
    snprintf(seq[k], sizeof seq[k], "\033[%s;22m", c->sgr);
    return seq[k];
}
static int sc_pw, sc_ph, sc_cw;         /* canvas in dots, cells per row */

static void sc_push(const short *s, int frames) {
    for (int i = 0; i < frames; i++) {
        sc_l[sc_w & (SC_RING - 1)] = s[2 * i];
        sc_r[sc_w & (SC_RING - 1)] = s[2 * i + 1];
        sc_w++;
    }
}

/* ch: 0 = mono mix, 1 = left, 2 = right */
static int sc_at(unsigned i, int ch) {
    i &= SC_RING - 1;
    return ch == 1 ? sc_l[i] : ch == 2 ? sc_r[i] : (sc_l[i] + sc_r[i]) / 2;
}

/* light one dot; returns the index of the cell it lives in, or -1 if off-canvas */
static int sc_plot(int x, int y) {
    if (x < 0 || y < 0 || x >= sc_pw || y >= sc_ph) return -1;
    int cell;
    if (sc_blocks) {
        cell = (y >> 1) * sc_cw + x;
        sc_cells[cell] |= (y & 1) ? 2 : 1;
    } else {
        static const unsigned char bit[4][2] = { {0x01, 0x08}, {0x02, 0x10}, {0x04, 0x20}, {0x40, 0x80} };
        cell = (y >> 2) * sc_cw + (x >> 1);
        sc_cells[cell] |= bit[y & 3][x & 1];
    }
    return cell;
}

#define SC_FFT 2048
/* Left and right share one complex transform. Sum each mirror pair's power
 * so a tone present in both channels still shows up if their phases differ. */
static void sc_spectrum(double *power) {
    static double window[SC_FFT], cosine[SC_FFT / 2], sine[SC_FFT / 2];
    const double tau = 6.283185307179586;
    if (!cosine[0]) {
        for (int i = 0; i < SC_FFT; i++) window[i] = 0.5 - 0.5 * cos(tau * i / SC_FFT);
        for (int i = 0; i < SC_FFT / 2; i++) {
            cosine[i] = cos(tau * i / SC_FFT);
            sine[i] = -sin(tau * i / SC_FFT);
        }
    }
    double real[SC_FFT], imag[SC_FFT];
    for (unsigned i = 0, j = 0; i < SC_FFT; i++) {
        unsigned sample = sc_w - SC_FFT + i;
        real[j] = sc_at(sample, 1) * window[i];
        imag[j] = sc_at(sample, 2) * window[i];
        for (unsigned bit = SC_FFT / 2; bit != 0; bit >>= 1)
            if ((j ^= bit) & bit) break;
    }
    for (int span = 2; span <= SC_FFT; span *= 2) {
        int half = span / 2, step = SC_FFT / span;
        for (int base = 0; base < SC_FFT; base += span) for (int i = 0; i < half; i++) {
            int a = base + i, b = a + half, angle = i * step;
            double r = real[b] * cosine[angle] - imag[b] * sine[angle];
            double im = real[b] * sine[angle] + imag[b] * cosine[angle];
            real[b] = real[a] - r; imag[b] = imag[a] - im;
            real[a] += r; imag[a] += im;
        }
    }
    const double full = 32768.0 * SC_FFT / 4.0;
    for (int i = 1; i < SC_FFT / 2; i++) {
        int mirror = SC_FFT - i;
        power[i] = (real[i] * real[i] + imag[i] * imag[i] +
                    real[mirror] * real[mirror] + imag[mirror] * imag[mirror]) / (2 * full * full);
    }
}

static void sc_spectrum_bars(void) {
    if (sc_w < SC_FFT) return;
    double power[SC_FFT / 2];
    sc_spectrum(power);
    const int edges[] = { 1, 2, 3, 4, 6, 8, 11, 15, 20, 27, 37, 50, 67, 91,
                          123, 166, 225, 304, 411, 556, 752, 930 };
    int bands = (int)(sizeof edges / sizeof edges[0]) - 1;
    int bars = sc_cw < bands ? sc_cw : bands;
    for (int i = 0; i < bars; i++) {
        double peak = 0;
        for (int k = edges[i * bands / bars]; k < edges[(i + 1) * bands / bars]; k++)
            if (power[k] > peak) peak = power[k];
        /* Fixed -60 to 0 dBFS scale; silence remains blank. */
        if (peak <= 0.000001) continue;
        double level = 1.0 + log10(peak) / 6.0;
        int height = level >= 1.0 ? sc_ph : (int)(level * sc_ph + 0.5);
        int dots = sc_blocks ? 1 : 2;
        int from = i * sc_cw / bars * dots, to = (i + 1) * sc_cw / bars * dots;
        if (to - from > dots) to -= dots;
        for (int x = from; x < to; x++)
            for (int y = sc_ph - height; y < sc_ph; y++) sc_plot(x, y);
    }
}

/* one trace across the full width, inside the band [ytop, ytop + yh) */
static void sc_trace(unsigned start, int n, int ch, int ytop, int yh, float gain, int color) {
    float half = (yh - 1) / 2.0f, mid = ytop + half;
    int pt = 0, pb = 0;
    for (int x = 0; x < sc_pw; x++) {
        int a = (int)((long long)x * n / sc_pw), b = (int)((long long)(x + 1) * n / sc_pw);
        if (b <= a) b = a + 1;
        int mn = 32767, mx = -32768;
        for (int i = a; i < b; i++) {
            int v = sc_at(start + (unsigned)i, ch);
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        int t  = (int)(mid - mx / 32768.0f * gain * half + 0.5f);
        int bt = (int)(mid - mn / 32768.0f * gain * half + 0.5f);
        if (t < ytop) t = ytop;
        if (t > ytop + yh - 1) t = ytop + yh - 1;
        if (bt < ytop) bt = ytop;
        if (bt > ytop + yh - 1) bt = ytop + yh - 1;
        if (x) {                         /* join up with the previous column */
            if (t > pb + 1) t = pb + 1;
            if (bt < pt - 1) bt = pt - 1;
        }
        for (int y = t; y <= bt; y++) {
            int cell = sc_plot(x, y);
            if (cell >= 0) sc_ccol[cell] = (unsigned char)color;
        }
        pt = t; pb = bt;
    }
}

/* rasterise the newest samples into sc_cells[] for a cols x h character area */
static void scope_render(int cols, int h) {
    if (cols > SC_MAXC) cols = SC_MAXC;
    if (h > MAX_LIST_ROWS) h = MAX_LIST_ROWS;
    sc_cw = cols;
    sc_pw = sc_blocks ? cols : cols * 2;
    sc_ph = sc_blocks ? h * 2 : h * 4;
    memset(sc_cells, 0, (size_t)cols * h);
    memset(sc_ccol, 0, (size_t)cols * h);

    if (sc_mode == SC_SPECTRUM) { sc_spectrum_bars(); return; }

    int n = sc_span * SC_RATE / 1000;
    int have = sc_w > SC_RING ? SC_RING : (int)sc_w;
    if (have < n + 2) return;            /* decoder still catching up */
    unsigned start = sc_w - (unsigned)n;

    if (sc_trig && sc_mode != SC_XY) {   /* newest rising zero crossing */
        int lim = have - n - 2;
        if (lim > 2048) lim = 2048;
        for (int k = 0; k < lim; k++) {
            unsigned i = start - (unsigned)k;
            if (sc_at(i - 1, 0) < 0 && sc_at(i, 0) >= 0) { start = i; break; }
        }
    }

    static float agc = 1.0f;
    static unsigned gain_w = 0;              /* sc_w the followers last saw */
    int moved = (sc_w != gain_w);            /* paused: no new samples, hold every scale */
    gain_w = sc_w;
    float gain = (float)sc_gain;
    if (!sc_gain && moved) {
        /* auto: scale to the loudest sample of everything still in the ring
         * (~0.7 s), not just the slice on screen, and ease upward slowly - the
         * picture keeps its proportions instead of breathing with every beat */
        int peak = 0;
        for (int i = 0; i < have; i++) {
            int a = abs(sc_l[i]), b = abs(sc_r[i]);
            if (a > peak) peak = a;
            if (b > peak) peak = b;
        }
        if (peak > 150) {
            float want = 0.9f * 32768.0f / peak;
            if (want > 16.0f) want = 16.0f;
            if (want < agc) agc = want; else agc += (want - agc) * 0.02f;
        }
    }
    if (!sc_gain) gain = agc;

    if (sc_mode == SC_WAVE) sc_trace(start, n, 0, 0, sc_ph, gain, 0);
    else if (sc_mode == SC_STEREO) {
        int h2 = sc_ph / 2;
        sc_trace(start, n, 1, 0, h2, gain, 0);
        sc_trace(start, n, 2, h2, sc_ph - h2, gain, 1);
    } else {
        /* X-Y. Stateless: every frame redraws the last stretch of signal as
         * one smooth curve - a Catmull-Rom spline through the samples, stepped
         * a dot at a time - with the newest part in the X colour and the older
         * tail in the Y colour. The stretch is never shorter than two frames,
         * so successive pictures overlap and the figure glides instead of
         * jumping; nothing is accumulated, and a paused track holds still.
         *
         * Raw music scribbles so densely that on/off dots turn it into a
         * filled blob, so (unless smoothing is off) both channels first go
         * through a two-pole low-pass: what is left is the slow, large motion
         * - open loops that turn with the bass. Each axis follows its own
         * slowly-falling peak, so the figure doesn't pump with the beat. */
        static float fx[SC_XY_MAX + 4], fy[SC_XY_MAX + 4];
        static float envx = 0, envy = 0;         /* peak followers of what is drawn */
        static const float coef[4] = { 1.0f, 0.2480f, 0.0949f, 0.0418f };  /* 1 - exp(-2*pi*fc/SC_RATE) */
        int m = n, two = 2 * SC_RATE / sc_fps;
        if (m < two) m = two;
        if (m > SC_XY_MAX) m = SC_XY_MAX;
        if (m > have - 3) m = have - 3;
        int warm = have - m - 3;                 /* let the filter settle before the part we draw */
        if (warm > 4096) warm = 4096;
        unsigned s0 = sc_w - (unsigned)m - 1;    /* fx[0] is the sample before the stretch */
        float a = coef[sc_smooth & 3], l1 = 0, l2 = 0, r1 = 0, r2 = 0, pkx = 0, pky = 0;
        for (int i = -warm; i <= m; i++) {
            unsigned j = (s0 + (unsigned)i) & (SC_RING - 1);
            if (i == -warm) { l1 = l2 = sc_l[j]; r1 = r2 = sc_r[j]; }
            l1 += (sc_l[j] - l1) * a; l2 += (l1 - l2) * a;
            r1 += (sc_r[j] - r1) * a; r2 += (r1 - r2) * a;
            if (i >= 0) {
                float vx = sc_xyview ? (l2 - r2) * 0.5f : l2;    /* wide: side across */
                float vy = sc_xyview ? (l2 + r2) * 0.5f : r2;    /*       mid up      */
                fx[i] = vx; fy[i] = vy;
                if (vx < 0) vx = -vx;
                if (vy < 0) vy = -vy;
                if (vx > pkx) pkx = vx;
                if (vy > pky) pky = vy;
            }
        }
        float gx = gain, gy = gain;
        if (!sc_gain) {
            if (moved) {
                if (!sc_xyview) { if (pky > pkx) pkx = pky; else pky = pkx; }   /* L/R: one scale, true shape */
                if (pkx > envx) envx = pkx; else envx -= (envx - pkx) * 0.01f;
                if (pky > envy) envy = pky; else envy -= (envy - pky) * 0.01f;
            }
            /* wide may overshoot the edge on the loudest peaks: a bigger
             * figure the rest of the time is worth a clipped tip now and then */
            float fill = sc_xyview ? 1.25f : 0.92f;
            gy = envy > 100.0f ? fill * 32768.0f / envy : 1.0f;
            gx = envx > 100.0f ? fill * 32768.0f / envx : gy;
            if (gy > 40.0f) gy = 40.0f;
            if (gx > gy * 12.0f) gx = gy * 12.0f;    /* a mono track stays a line, not amplified noise */
        }
        /* L/R keeps a square plot (true shape); wide has independent axes
         * anyway, so it takes the whole width */
        int side = sc_pw < sc_ph ? sc_pw : sc_ph;
        float rx = ((sc_xyview ? sc_pw : side) - 1) / 2.0f / 32768.0f * gx;
        float ry = ((sc_xyview ? sc_ph : side) - 1) / 2.0f / 32768.0f * gy;
        float cx = (sc_pw - 1) / 2.0f, cy = (sc_ph - 1) / 2.0f;
        int head = m - m * 2 / 5;                /* the newest 40% is the beam */
        memset(sc_ccol, 1, (size_t)cols * h);
        for (int i = 0; i + 3 <= m; i++) {
            float x0 = fx[i], x1 = fx[i + 1], x2 = fx[i + 2], x3 = fx[i + 3];
            float y0 = fy[i], y1 = fy[i + 1], y2 = fy[i + 2], y3 = fy[i + 3];
            float dx = (x2 - x1) * rx, dy = (y2 - y1) * ry;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            int k = (int)(dx > dy ? dx : dy) + 1;    /* one step per dot travelled */
            if (k > 24) k = 24;                      /* a fast jump is only dotted in */
            for (int q = 0; q < k; q++) {
                float t = (float)q / k, t2 = t * t, t3 = t2 * t;
                float px = 0.5f * (2 * x1 + (x2 - x0) * t + (2 * x0 - 5 * x1 + 4 * x2 - x3) * t2
                                   + (3 * x1 - x0 - 3 * x2 + x3) * t3);
                float py = 0.5f * (2 * y1 + (y2 - y0) * t + (2 * y0 - 5 * y1 + 4 * y2 - y3) * t2
                                   + (3 * y1 - y0 - 3 * y2 + y3) * t3);
                int cell = sc_plot((int)(cx + px * rx + 0.5f), (int)(cy - py * ry + 0.5f));
                if (cell >= 0 && i >= head) sc_ccol[cell] = 0;
            }
        }
    }
}

/* the decoder process: ffmpeg writes PCM into a pipe we read without
 * blocking, so the picture follows the playback clock. */
#ifdef _WIN32
static HANDLE sc_proc = NULL, sc_pipe = NULL;

static void scope_stop(void) {
    if (sc_proc) {
        TerminateProcess(sc_proc, 0);
        WaitForSingleObject(sc_proc, 1000);
        CloseHandle(sc_proc);
        sc_proc = NULL;
    }
    if (sc_pipe) { CloseHandle(sc_pipe); sc_pipe = NULL; }
    sc_gen = -1;
}

static void scope_start(void) {
    scope_stop();
    sc_gen = play_gen;
    sc_read = 0; sc_w = 0;
    memset(sc_l, 0, sizeof sc_l); memset(sc_r, 0, sizeof sc_r);
    double pos = elapsed() - sc_delay / 1000.0;
    if (pos < 0) pos = 0;
    sc_base = pos;

    SECURITY_ATTRIBUTES sa; sa.nLength = sizeof sa; sa.lpSecurityDescriptor = NULL; sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) { sc_failed = 1; return; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);      /* our end stays ours */
    HANDLE nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (nul == INVALID_HANDLE_VALUE) nul = NULL;

    WCHAR cmd[PATH_MAX + 256], wpath[PATH_MAX];
    if (!utf8_to_wide(tracks[cur].path, wpath, PATH_MAX)) {
        CloseHandle(rd); CloseHandle(wr); if (nul) CloseHandle(nul);
        sc_failed = 1; return;
    }
    int cn = swprintf(cmd, _countof(cmd), L"ffmpeg -v quiet -nostdin -ss %.3f -i ", pos);
    if (cn < 0 || (size_t)cn >= _countof(cmd)) {
        CloseHandle(rd); CloseHandle(wr); if (nul) CloseHandle(nul);
        sc_failed = 1; return;
    }
    cn = (int)quote_arg_w(cmd, _countof(cmd), (size_t)cn, wpath);
    if ((size_t)cn + 64 >= _countof(cmd)) {
        CloseHandle(rd); CloseHandle(wr); if (nul) CloseHandle(nul);
        sc_failed = 1; return;
    }
    wcscat(cmd, L" -vn -f s16le -ac 2 -ar 44100 -");
    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul; si.hStdOutput = wr; si.hStdError = nul;
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof pi);
    if (CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        job_add(pi.hProcess);
        CloseHandle(pi.hThread);
        sc_proc = pi.hProcess;
        sc_pipe = rd;
        sc_failed = 0;
    } else {
        CloseHandle(rd);
        sc_failed = 1;
    }
    CloseHandle(wr);
    if (nul) CloseHandle(nul);
}

/* called every main-loop tick while the Scope tab is showing */
static void scope_pump(void) {
    if (cur < 0 || !child_h) { if (sc_proc) scope_stop(); return; }
    if (sc_gen != play_gen) scope_start();
    if (!sc_pipe) return;
    long long target = (long long)((elapsed() - sc_delay / 1000.0 - sc_base) * SC_RATE);
    static unsigned char buf[16384];
    for (int budget = 64; sc_read < target && budget > 0; budget--) {
        DWORD avail = 0, got = 0;
        if (!PeekNamedPipe(sc_pipe, NULL, 0, NULL, &avail, NULL) || avail < 4) break;
        long long want = (target - sc_read) * 4;
        if (want > (long long)sizeof buf) want = sizeof buf;
        if (want > (long long)avail) want = avail & ~(DWORD)3;
        if (!ReadFile(sc_pipe, buf, (DWORD)want, &got, NULL) || got < 4) break;
        sc_push((const short *)(void *)buf, (int)(got / 4));
        sc_read += got / 4;
    }
}
#else
static pid_t sc_pid = -1;
static int sc_fd = -1;

static void scope_stop(void) {
    if (sc_pid > 0) {
        kill(sc_pid, SIGKILL);
        waitpid(sc_pid, NULL, 0);
        sc_pid = -1;
    }
    if (sc_fd >= 0) { close(sc_fd); sc_fd = -1; }
    sc_gen = -1;
}

static void scope_start(void) {
    scope_stop();
    sc_gen = play_gen;
    sc_read = 0; sc_w = 0;
    memset(sc_l, 0, sizeof sc_l); memset(sc_r, 0, sizeof sc_r);
    double pos = elapsed() - sc_delay / 1000.0;
    if (pos < 0) pos = 0;
    sc_base = pos;

    int p[2];
    if (pipe(p) != 0) { sc_failed = 1; return; }
    char ss[32], rate[16];
    snprintf(ss, sizeof ss, "%.3f", pos);
    snprintf(rate, sizeof rate, "%d", SC_RATE);
    pid_t pid = fork();
    if (pid == 0) {
        int n = open("/dev/null", O_RDWR);
        if (n >= 0) { dup2(n, STDIN_FILENO); dup2(n, STDERR_FILENO); }
        dup2(p[1], STDOUT_FILENO);
        close(p[0]); close(p[1]);
        execlp("ffmpeg", "ffmpeg", "-v", "quiet", "-nostdin", "-ss", ss,
               "-i", tracks[cur].path, "-vn", "-f", "s16le", "-ac", "2",
               "-ar", rate, "-", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) { close(p[0]); sc_failed = 1; return; }
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    sc_pid = pid;
    sc_fd = p[0];
    sc_failed = 0;
}

/* called every main-loop tick while the Scope tab is showing */
static void scope_pump(void) {
    if (cur < 0 || child <= 0) { if (sc_pid > 0) scope_stop(); return; }
    if (sc_gen != play_gen) scope_start();
    if (sc_fd < 0) return;
    long long target = (long long)((elapsed() - sc_delay / 1000.0 - sc_base) * SC_RATE);
    static unsigned char buf[16384];
    static int carry = 0;                /* bytes of a split frame kept in buf[] */
    if (sc_read == 0 && sc_w == 0) carry = 0;
    for (int budget = 64; sc_read < target && budget > 0; budget--) {
        long long want = (target - sc_read) * 4 - carry;
        if (want > (long long)sizeof buf - carry) want = (long long)sizeof buf - carry;
        if (want <= 0) break;
        ssize_t got = read(sc_fd, buf + carry, (size_t)want);
        if (got < 0) break;              /* nothing ready (or interrupted): next tick */
        if (got == 0) {                  /* decoder finished - or never started */
            int st;
            if (waitpid(sc_pid, &st, WNOHANG) == sc_pid) {
                if (WIFEXITED(st) && WEXITSTATUS(st) == 127) sc_failed = 1;   /* no ffmpeg */
                sc_pid = -1;
            }
            close(sc_fd); sc_fd = -1;
            break;
        }
        int have = carry + (int)got, frames = have / 4;
        sc_push((const short *)(void *)buf, frames);
        sc_read += frames;
        carry = have - frames * 4;
        if (carry) memmove(buf, buf + frames * 4, (size_t)carry);
    }
}
#endif

/* ---- flicker-free rendering ----
 * The last painted frame is remembered as one 64-bit hash per screen line
 * (a few KB, not a text copy of the screen): draw() emits only the lines
 * whose hash changed, each positioned absolutely, inside synchronized-
 * update brackets, so the terminal never shows a partial frame. An
 * unchanged screen emits nothing at all — the display sits still instead
 * of repainting (and flashing) at 10 Hz. Resizes repaint in place;
 * \033[2J (blank, then redraw = a hard flash) happens exactly once, at
 * startup. Output accumulates in a small chunk buffer that is flushed as
 * it fills, so even a full repaint never needs a whole-frame buffer. */
#define MAX_LINE 4096                       /* one rendered screen line (scope rows switch colour per cell) */
#define MAX_FRAME_LINES (MAX_LIST_ROWS + 8)
static unsigned long long shadow_hash[MAX_FRAME_LINES];
static int  shadow_count = 0;               /* rows valid in the shadow */

/* the current delta: bounded chunk buffer + whether anything was written */
typedef struct { char buf[16384]; int n; int wrote; } Delta;

/* write a whole chunk. POSIX retries past partial writes and EINTR. On
 * Windows, send UTF-16 directly to a console handle: relying on the active
 * console output code page can replace UTF-8 track names with question marks.
 * Redirected output remains UTF-8 bytes. */
static void write_all(const char *buf, int n) {
#ifdef _WIN32
    if (n <= 0) return;
    DWORD mode;
    if (hOut != INVALID_HANDLE_VALUE && GetConsoleMode(hOut, &mode)) {
        int wn = MultiByteToWideChar(CP_UTF8, 0, buf, n, NULL, 0);
        if (wn > 0) {
            WCHAR *wide = (WCHAR *)malloc((size_t)wn * sizeof(WCHAR));
            if (wide) {
                if (MultiByteToWideChar(CP_UTF8, 0, buf, n, wide, wn) == wn) {
                    fflush(stdout);
                    DWORD off = 0;
                    while (off < (DWORD)wn) {
                        DWORD written = 0;
                        if (!WriteConsoleW(hOut, wide + off, (DWORD)wn - off,
                                           &written, NULL) || written == 0)
                            break;
                        off += written;
                    }
                    free(wide);
                    return;
                }
                free(wide);
            }
        }
    }
    fwrite(buf, 1, (size_t)n, stdout);
    fflush(stdout);
#else
    size_t left = (size_t)n;
    while (left > 0) {
        ssize_t w = write(STDOUT_FILENO, buf, left);
        if (w > 0) { buf += w; left -= (size_t)w; }
        else if (w < 0 && errno == EINTR) continue;
        else break;                          /* terminal gone: drop the frame */
    }
#endif
}

static void delta_flush(Delta *del) {
    if (del->n) { write_all(del->buf, del->n); del->n = 0; }
}

/* swap the default colours for the configured ones (see settings above);
 * every screen line passes through here on its way out. A custom text or
 * background colour rides on every reset, so plain text and erased cells
 * (\033[K) pick it up too. */
#define THEME_SLACK 1024                    /* room for longer colour codes */
static const char *apply_theme(const char *line, char *out, size_t cap) {
    const char *acc = col[SET_ACCENT].sgr, *bg = col[SET_BG].sgr, *tx = col[SET_TEXT].sgr;
    int ca = strcmp(acc, "38;5;44") != 0, ct = strcmp(tx, "38;5;252") != 0, cb = (*bg != '\0');
    if (!ca && !ct && !cb) return line;
    char rst[64] = "";                       /* what a reset becomes */
    if (ct || cb)
        snprintf(rst, sizeof rst, "\033[0;%s%s%sm", ct ? tx : "", (ct && cb) ? ";" : "", cb ? bg : "");
    size_t rl = strlen(rst), al = strlen(acc), tl = strlen(tx), o = 0;
    if (rl) { memcpy(out, rst, rl); o = rl; }
    while (*line && o + 64 < cap) {
        if (ca && line[0] == '3' && strncmp(line, "38;5;44m", 8) == 0) {
            memcpy(out + o, acc, al); o += al; out[o++] = 'm'; line += 8;
        } else if (ct && line[0] == '3' && strncmp(line, "38;5;252m", 9) == 0) {
            memcpy(out + o, tx, tl); o += tl; out[o++] = 'm'; line += 9;
        } else if (rl && line[0] == '\033' && strncmp(line, "\033[0m", 4) == 0) {
            memcpy(out + o, rst, rl); o += rl; line += 4;
        } else out[o++] = *line++;
    }
    out[o] = '\0';
    return out;
}

/* overwrite one screen line unless its hash says it's already shown */
static void flush_line(Delta *del, int row, const char *line) {
    if (row >= MAX_FRAME_LINES) return;
    char themed[MAX_LINE + THEME_SLACK];
    line = apply_theme(line, themed, sizeof themed);
    unsigned long long h = str_hash(line);
    if (row < shadow_count && shadow_hash[row] == h) return;
    if (!del->wrote) {                      /* first change opens the bracket */
        del->n = emit(del->buf, sizeof del->buf, del->n, "\033[?2026h");
        del->wrote = 1;
    }
    del->n = emit(del->buf, sizeof del->buf, del->n, "\033[%d;1H%s\033[K", row + 1, line);
    if (del->n > (int)sizeof del->buf - MAX_LINE - THEME_SLACK - 32) delta_flush(del);
    shadow_hash[row] = h;
}

static int delete_target = -1;

static int trash_audio(const char *path) {
#ifdef _WIN32
    WCHAR relative[PATH_MAX], absolute[PATH_MAX];
    if (!utf8_to_wide(path,relative,PATH_MAX)) return 0;
    DWORD length = GetFullPathNameW(relative,PATH_MAX,absolute,NULL);
    if (!length || length >= PATH_MAX) return 0;
    IFileOperation *op = NULL;
    IShellItem *item = NULL;
    HRESULT init = CoInitializeEx(NULL,COINIT_APARTMENTTHREADED);
    HRESULT hr = CoCreateInstance(&CLSID_FileOperation,NULL,CLSCTX_ALL,&IID_IFileOperation,(void **)&op);
    if (SUCCEEDED(hr)) hr = IFileOperation_SetOperationFlags(op,FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_SILENT | FOF_NOERRORUI | FOF_WANTNUKEWARNING);
    if (SUCCEEDED(hr)) hr = SHCreateItemFromParsingName(absolute,NULL,&IID_IShellItem,(void **)&item);
    if (SUCCEEDED(hr)) hr = IFileOperation_DeleteItem(op,item,NULL);
    if (SUCCEEDED(hr)) hr = IFileOperation_PerformOperations(op);
    BOOL aborted = TRUE;
    if (SUCCEEDED(hr)) hr = IFileOperation_GetAnyOperationsAborted(op,&aborted);
    if (item) IShellItem_Release(item);
    if (op) IFileOperation_Release(op);
    if (SUCCEEDED(init)) CoUninitialize();
    return SUCCEEDED(hr) && !aborted && GetFileAttributesW(absolute)==INVALID_FILE_ATTRIBUTES;
#else
    pid_t pid = fork();
#ifdef __APPLE__
    /* the path is an argument to the script, never part of its source */
    if (!pid) { execlp("osascript","osascript","-e","on run argv","-e","set f to POSIX file (item 1 of argv)",
                       "-e","tell application \"Finder\" to delete f","-e","end run",path,(char *)NULL); _exit(127); }
#else
    if (!pid) { execlp("gio","gio","trash","--",path,(char *)NULL); _exit(127); }
#endif
    int status;
    if (pid < 0) return 0;
    while (waitpid(pid,&status,0)<0) if (errno!=EINTR) return 0;
    return WIFEXITED(status) && WEXITSTATUS(status)==0;
#endif
}

static void delete_selected(int index) {
    if (index < 0 || index >= ntracks) return;
    char absolute[PATH_MAX];
    const char *path = abs_path(tracks[index].path,absolute);
    if (!path) { notice("Could not move the song to Trash"); return; }
    int was_current = index==cur, was_paused = paused;
    double pos = was_current ? elapsed() : 0;
    if (was_current) stop_child();
    if (!trash_audio(path)) {
        if (was_current) { play_track(index,pos); if (was_paused) toggle_pause(); }
        notice("Could not move the song to Trash");
        return;
    }
    if (was_current) { cur=-1; paused=reader_open=0; if (sleep_mode < 0) sleep_mode = 0; }
    forget_track(index);
    refresh_lists(1);
    save_cache();
}

/* ---- pages and prompts on top of the tabs ---- */
static int pick_open = 0;                /* choosing the playlist to add pick_tracks[] to */
static int picksel = 0;                  /* selection there (npls = "New playlist") */
static int *pick_tracks = NULL, npick = 0;
static char pick_last[1024] = "";        /* the playlist used last is offered first */
enum { NAME_NEW = 1, NAME_NEW_PICK, NAME_RENAME };
static int name_open = 0;                /* typing a playlist name, and what for */
static char name_buf[128] = "";
static int name_len = 0;
static int pl_target = -1;               /* the playlist being renamed or deleted */
static int pl_confirm = 0;               /* 1 = asking whether to delete it */

/* is the next key text rather than a command? */
static int typing_text(void) {
    return queue_search || searching || import_open || name_open || (tab == TAB_SETTINGS && editing == 2);
}

/* the help line: "key what" pairs, as many as fit */
static void help_line(char *line, size_t cap, int cols, ...) {
    va_list ap;
    va_start(ap, cols);
    int o = emit(line, cap, 0, "  "), used = 2;
    const char *key, *what;
    while ((key = va_arg(ap, const char *)) && (what = va_arg(ap, const char *))) {
        if (!*key) continue;                               /* not available right now */
        int w = 3 + (int)strlen(what);
        for (const char *p = key; *p; ) { unsigned cp; p += utf8_next(p, &cp); w += char_cells(cp); }
        if (used + w - 2 > cols) break;
        o = emit(line, cap, o, DGRAY "%s" GRAY " %s  ", key, what);
        used += w;
    }
    emit(line, cap, o, RESET);
    va_end(ap);
}

static void plain_display(char *text) {
    for (char *p = text; *p; p++) if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
}

/* Wrap without losing the tail of a long path. Metadata is plain text. */
static int draw_info(Delta *del, int rows, int cols) {
    const Track *t = &tracks[info_track];
    char title[1024], duration[24], number[24];
    fmt_time(t->dur, duration, sizeof duration);
    snprintf(number, sizeof number, "%d", t->trackno);
    const char *labels[] = { "Title", "Artist", "Album", "Track", "Duration", "Path" };
    const char *values[] = { disp_title(t, title, sizeof title), t->artist, t->album,
                            t->trackno > 0 ? number : NULL, t->dur >= 0 ? duration : NULL, t->path };
    char line[MAX_LINE], fitted[1024];
    int row = 0, count = 0, width = cols > 2 ? cols - 2 : 1;
    page_size = rows > 2 ? rows - 2 : 1;
    emit(line, sizeof line, 0, AQUA_B "%s" RESET,
         fit_text(" Track info", fitted, sizeof fitted, cols));
    flush_line(del, row++, line);
    for (size_t field = 0; field < sizeof values / sizeof values[0]; field++) {
        char text[PATH_MAX + 32], shown[sizeof text];
        snprintf(text, sizeof text, "%s: %s", labels[field], values[field] && *values[field] ? values[field] : "Unknown");
        plain_display(text);
        const char *p = visual_text(text, shown, sizeof shown);
        while (*p) {
            const char *start = p;
            int cells = 0;
            do {
                unsigned cp;
                int len = utf8_next(p, &cp), w = char_cells(cp);
                if (p != start && (cells + w > width || p - start + len >= MAX_LINE - 20)) break;
                p += len;
                cells += w;
            } while (*p);
            if (count++ < info_top || row >= rows - 1) continue;
            emit(line, sizeof line, 0, " %.*s", (int)(p - start), start);
            flush_line(del, row++, line);
        }
    }
    info_rows = count;
    while (row < rows - 1) flush_line(del, row++, "");
    if (row < rows) {
        emit(line, sizeof line, 0, GRAY "%s" RESET,
             fit_text(" Up/Down scroll   Esc back", fitted, sizeof fitted, cols));
        flush_line(del, row++, line);
    }
    int last_top = count > page_size ? count - page_size : 0;
    if (info_top > last_top) info_top = last_top;
    return row;
}

static void draw(void) {
    int rows, cols;
    get_size(&rows, &cols);
    if (cols > 200) cols = 200;

    int header = 2;        /* tab bar + breadcrumb/search */
    int footer = 6;        /* divider, playback modes, nowtitle, bar, help, pad */
    int show_lyrics = lyrics_visible && cur >= 0 && cue_count && rows >= 10;
    if (show_lyrics) footer++;
    int list_h = rows - header - footer;
    if (list_h < 1) list_h = 1;
    if (list_h > MAX_LIST_ROWS) list_h = MAX_LIST_ROWS;
    page_size = list_h;

    int album_list = on_album_list();
    int settings = (tab == TAB_SETTINGS);
    int kb = settings && kb_open;
    int scope = (tab == TAB_SCOPE);
    int mf = settings && mf_open;
    int asel   = pick_open ? picksel : kb ? kbsel : mf ? mfsel : settings ? setsel
               : scope ? 0 : album_list ? alsel : sel;                             /* active selection */
    int acount = settings ? nset : album_list ? nalview : nview;                   /* active list length */

    /* keep the active selection on screen */
    if (asel < scroll_top) scroll_top = asel;
    if (asel >= scroll_top + list_h) scroll_top = asel - list_h + 1;
    int rows_in_list = pick_open ? npls + 1 : kb ? KB_COUNT : mf ? nfolders + 1
                     : settings ? nset + 5 : acount;     /* settings: the hint lines under the rows */
    if (scroll_top > rows_in_list - list_h)
        scroll_top = rows_in_list - list_h;          /* a taller window fills up again */
    if (scroll_top < 0) scroll_top = 0;

    /* a resize changes geometry: repaint everything in place, no blanking */
    static int last_rows = -1, last_cols = -1, last_reader = 0;
    int full = (rows != last_rows || cols != last_cols || force_full || reader_open != last_reader);
    last_reader = reader_open;
    force_full = 0;
    if (full) { shadow_count = 0; last_rows = rows; last_cols = cols; }

    Delta del = {{0}, 0, 0};                 /* bounded output chunk */
    char line[MAX_LINE];
    int lo = 0, row = 0;

    if (guide_open) {
        char k1[20], k2[20], k3[20], k4[20], k5[20], lyric_help[160], list_help[160], extra_help[160];
        snprintf(lyric_help, sizeof lyric_help, "  %s: show lyrics, when the song has any    %s: import an LRC for the selected song",
                 key_name(kb_key[KB_LYRICS], k1, sizeof k1), key_name(kb_key[KB_IMPORT], k2, sizeof k2));
        snprintf(list_help, sizeof list_help, "  %s: add to a playlist    %s: favorite    %s: play this next",
                 key_name(kb_key[KB_ADDTO], k3, sizeof k3), key_name(kb_key[KB_FAV], k4, sizeof k4),
                 key_name(kb_key[KB_PLAYNEXT], k5, sizeof k5));
        snprintf(extra_help, sizeof extra_help, "  %s: search to queue    %s: track info",
                 key_name(kb_key[KB_QUEUESEARCH], k1, sizeof k1), key_name(kb_key[KB_INFO], k2, sizeof k2));
        const char *guide[] = {
            "  AQUA GUIDE", "",
            "  Drag songs, folders or .m3u8 playlists onto this window to add them",
            "", "  Up / Down: choose a track    Enter: play    Space: pause",
            "  Left / Right: seek    N / B: next / previous    .: go to the playing song",
            "  Tab / Shift-Tab: browse tabs    /: search    O: sort    Shift-R: rescan folders",
            list_help, lyric_help, extra_help,
            "  Delete: move the selected song to Trash (asks first)",
            "  U: see the queue and reorder what is up next",
            "  In a playlist    X or Delete: take the song out    Shift-J / Shift-K: move it",
            "  Settings: music folders, colors, keybinds, sleep timer",
            "", "  Press Enter or Esc to continue. ? opens this guide again."
        };
        for (size_t i = 0; i < sizeof guide / sizeof guide[0] && row < rows; i++) {
            char fitted[2048];
            emit(line, sizeof line, 0, "%s", fit_text(guide[i], fitted, sizeof fitted, cols));
            flush_line(&del, row++, line);
        }
        while (row < rows) { line[0] = 0; flush_line(&del, row++, line); }
        goto publish;
    }

    if (info_track >= 0) {
        if (rows > MAX_FRAME_LINES) rows = MAX_FRAME_LINES;
        row = draw_info(&del, rows, cols);
        goto publish;
    }

    if (queue_search) {
        if (rows > MAX_FRAME_LINES) rows = MAX_FRAME_LINES;
        page_size = rows > 3 ? rows - 3 : 1;
        int last_top = nqueue_matches > page_size ? nqueue_matches - page_size : 0;
        if (queue_search_top > last_top) queue_search_top = last_top;
        char header_text[128], fitted[2048], shown[2048];
        snprintf(header_text, sizeof header_text, " Search to queue: %d matches", nqueue_matches);
        emit(line, sizeof line, 0, AQUA_B "%s" RESET, fit_text(header_text, fitted, sizeof fitted, cols));
        flush_line(&del, row++, line);
        if (row < rows) {
            visual_text(queue_query[0] ? queue_query : "Type a title, artist, album or filename", shown, sizeof shown);
            emit(line, sizeof line, 0, AQUA "/ " WHITE "%s" RESET,
                 fit_text(shown, fitted, sizeof fitted, cols - 2));
            flush_line(&del, row++, line);
        }
        while (row < rows - 1) {
            int i = queue_search_top + row - 2;
            line[0] = 0;
            if (i < nqueue_matches) {
                char title[1024], item[2048];
                const Track *t = &tracks[queue_matches[i]];
                snprintf(item, sizeof item, "%s%s%s", disp_title(t, title, sizeof title),
                         t->artist && *t->artist ? " - " : "", t->artist ? t->artist : "");
                plain_display(item);
                emit(line, sizeof line, 0, "  %s", fit_text(visual_text(item, shown, sizeof shown), fitted, sizeof fitted, cols - 2));
            }
            flush_line(&del, row++, line);
        }
        if (row < rows) {
            emit(line, sizeof line, 0, GRAY "%s" RESET,
                 fit_text(" Enter append matches   Up/Down scroll   Esc cancel", fitted, sizeof fitted, cols));
            flush_line(&del, row++, line);
        }
        goto publish;
    }

    if (queue_open) {
        if (rows > MAX_FRAME_LINES) rows = MAX_FRAME_LINES;
        int n = queue_len(), page = rows > 2 ? rows - 2 : 1;
        if (qsel >= n) qsel = n > 0 ? n - 1 : 0;
        page_size = page;
        int top = qsel >= page ? qsel - page + 1 : 0;
        emit(line, sizeof line, 0, AQUA_B " Queue  " RESET GRAY "%d songs, %d up next" RESET, n, nupnext);
        flush_line(&del, row++, line);
        while (row < rows - 1) {
            int i = top + row - 1;
            line[0] = 0;
            if (i < n) {
                char title[1024], visual[2048], fitted[2048];
                const char *name = disp_title(&tracks[queue_item(i)], title, sizeof title);
                name = fit_text(visual_text(name, visual, sizeof visual), fitted, sizeof fitted, cols > 6 ? cols - 6 : 1);
                emit(line, sizeof line, 0, "%s %s %s " RESET, i == qsel ? INVAQ : WHITE,
                     i < nupnext ? "\xC2\xBB" : " ", name);
            } else if (!n && row == 1)
                emit(line, sizeof line, 0, "  " DGRAY "Nothing queued." RESET);
            flush_line(&del, row++, line);
        }
        if (row < rows) {
            char fitted[512];
            emit(line, sizeof line, 0, GRAY "%s" RESET,
                 fit_text("  Enter play   N up next   J/K move   x remove   Esc back", fitted, sizeof fitted, cols));
            flush_line(&del, row++, line);
        }
        goto publish;
    }

    /* the next song's lyrics are still being read: keep the page as it is */
    if (reader_open && lyric_probe.busy && !full) return;

    if (delete_target < 0 && cur >= 0 && lyric_timed && reader_open) {
        if (rows > MAX_FRAME_LINES) rows = MAX_FRAME_LINES;
        int active = cue_at(elapsed());
        int page = rows > 2 ? rows - 2 : 1;
        int top = active > page / 2 ? active - page / 2 : 0;
        if (top > cue_count - page) top = cue_count - page;
        if (top < 0) top = 0;
        char title[1024], visual[2048], fitted[2048];
        const char *name = disp_title(&tracks[cur], title, sizeof title);
        emit(line, sizeof line, 0, AQUA_B " Lyrics  " RESET "%s",
             fit_text(visual_text(name, visual, sizeof visual), fitted, sizeof fitted, cols - 9));
        flush_line(&del, row++, line);
        while (row < rows - 1) {
            int index = top + row - 1;
            line[0] = 0;
            if (index < cue_count) {
                const char *text = fit_text(visual_text(cues[index].text, visual, sizeof visual),
                                            fitted, sizeof fitted, cols > 4 ? cols - 4 : 1);
                emit(line, sizeof line, 0, index == active ? AQUA_B "  > %s" RESET : GRAY "    %s" RESET, text);
            }
            flush_line(&del, row++, line);
        }
        if (row < rows) {
            emit(line, sizeof line, 0, GRAY "  Timed lyrics   Left/Right seek   Space pause   Esc library" RESET);
            flush_line(&del, row++, line);
        }
        goto publish;
    }

    if (delete_target < 0 && cur >= 0 && metadata_lyrics && reader_open) {
        if (rows > MAX_FRAME_LINES) rows = MAX_FRAME_LINES;
        reader_page = rows > 2 ? rows-2 : 1;
        reader_layout(cols > 4 ? cols-4 : 1);
        reader_scroll(0);
        char title[1024], visual[2048], fitted[2048];
        const char *name = disp_title(&tracks[cur],title,sizeof title);
        emit(line,sizeof line,0,AQUA_B " Lyrics  " RESET "%s",
             fit_text(visual_text(name,visual,sizeof visual),fitted,sizeof fitted,cols-9));
        flush_line(&del,row++,line);
        while (row < rows-1) {
            int index = reader_top+row-1;
            line[0] = 0;
            if (index < reader_count) {
                ReaderRow item = reader_rows[index];
                char slice[1024];
                snprintf(slice,sizeof slice,"%.*s",(int)item.bytes,item.start);
                emit(line,sizeof line,0,"  %s",visual_text(slice,visual,sizeof visual));
            }
            flush_line(&del,row++,line);
        }
        if (row < rows) {
            char help[160];
            snprintf(help,sizeof help," %d/%d   Up/Down scroll   PgUp/PgDn page   Esc library   Space pause",
                     reader_top+1,reader_count);
            emit(line,sizeof line,0,GRAY "%s" RESET,fit_text(help,fitted,sizeof fitted,cols));
            flush_line(&del,row++,line);
        }
        goto publish;
    }

    /* ---- tab bar ---- */
    static const char *const tab_names[TAB_COUNT] = {
        " Tracks ", " Albums ", " Folders ", " Artists ", " Playlists ", " Scope ", " Settings "
    };
    int wide = 0, from = 0;
    for (int i = 0; i < TAB_COUNT; i++) if (i != TAB_SCOPE || scope_on) wide += (int)strlen(tab_names[i]);
    lo = 0;
    line[0] = '\0';
    if (wide + 10 <= cols) lo = emit(line, sizeof line, 0, AQUA_B "  \xE2\x99\xAC AQUA  " RESET);   /* the tabs matter more */
    /* a narrow window: leave out tabs on the left until the current one fits */
    for (int upto = 0, i = 0; i <= tab; i++) {
        if (i != TAB_SCOPE || scope_on) upto += (int)strlen(tab_names[i]);
        while (i == tab && upto > cols && from < tab) {
            if (from != TAB_SCOPE || scope_on) upto -= (int)strlen(tab_names[from]);
            from++;
        }
    }
    for (int i = from, used = 0; i < TAB_COUNT; i++) {
        if (i == TAB_SCOPE && !scope_on) continue;        /* experimental, off: no tab */
        used += (int)strlen(tab_names[i]);
        if (used > cols) break;
        lo = emit(line, sizeof line, lo, "%s%s" RESET, i == tab ? INVAQ : DGRAY, tab_names[i]);
    }
    flush_line(&del, row++, line);

    /* ---- breadcrumb / search line ---- */
    if (name_open)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "%s: " WHITE "%s" AQUA "\xE2\x96\x88" RESET,
            name_open == NAME_RENAME ? "Rename playlist" : "New playlist name", name_buf);
    else if (pl_confirm) {
        char fit[600];
        lo = emit(line, sizeof line, 0, "  Delete the playlist %s? Its songs are kept.  Y / Esc",
                  visual_text(pls[pl_target].name, fit, sizeof fit));
    } else if (pick_open) {
        char name[1024], fit[1100];
        const char *what = npick == 1 ? disp_title(&tracks[pick_tracks[0]], name, sizeof name) : "";
        if (npick == 1) lo = emit(line, sizeof line, 0, "  " DGRAY "Add " AQUA "%s" DGRAY " to a playlist" RESET,
                                  visual_text(what, fit, sizeof fit));
        else            lo = emit(line, sizeof line, 0, "  " DGRAY "Add " AQUA "%d songs" DGRAY " to a playlist" RESET, npick);
    }
    else if (settings && kb_open)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "Settings \xE2\x96\xB8 " AQUA "Keybinds" DGRAY "   %s" RESET,
            kb_capture ? "press a key (esc cancels)" : "Enter: change   Backspace: reset   Esc: back");
    else if (settings && editing == 2) {              /* a long path: keep the end you are typing in view */
        int room = cols - 20;
        if (room < 10) room = 10;
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "Add folder:   " WHITE "%s" AQUA "\xE2\x96\x88" RESET,
            plen > room ? pbuf + plen - room : pbuf);
    }
    else if (now_sec() < notice_until && !searching && !editing && !import_open && delete_target < 0) {
        char fit[2048], shown[1024];
        lo = emit(line, sizeof line, 0, "  " AQUA "%s" RESET,
                  fit_text(visual_text(notice_text, shown, sizeof shown), fit, sizeof fit, cols > 4 ? cols - 3 : 1));
    }
    else if (mf)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "Settings \xE2\x96\xB8 " AQUA "Music folders" DGRAY "%s" RESET,
            folders_override ? "   this run plays the folder it was started on" : "");
    else if (settings && editing)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "%s code: " WHITE "%s" AQUA "\xE2\x96\x88" RESET
            DGRAY "   #rrggbb, 0-255 or default" RESET, set_names[set_row()], ebuf);
    else if (settings)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "Settings%s" AQUA "%s" RESET, *set_msg ? "   " : "", set_msg);
    else if (scope && sc_mode == SC_SPECTRUM)
        lo = emit(line, sizeof line, 0, "  " AQUA "Spectrum" DGRAY "   20 Hz - 20 kHz   -60 to 0 dBFS" RESET);
    else if (scope) {
        char gb[16];
        if (sc_gain) snprintf(gb, sizeof gb, "%dx", sc_gain); else snprintf(gb, sizeof gb, "auto");
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "Oscilloscope   " AQUA "%s" DGRAY "   %d ms   gain %s%s" RESET,
            sc_mode_names[sc_mode], sc_span, gb,
            sc_mode == SC_XY ? (sc_xyview ? "   wide" : "   L/R") : sc_trig ? "   triggered" : "");
    }
    else if (searching)
        lo = emit(line, sizeof line, 0,
            "  " AQUA "/" WHITE "%s" AQUA "\xE2\x96\x88" RESET
            DGRAY "   %d matches" RESET, query, acount);
    else if (in_album) {
        char album_text[1024];
        const char *shown_album = visual_text(cur_album ? group_label(cur_album) : "",
                                              album_text, sizeof album_text);
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "%s \xE2\x96\xB8 " AQUA "%s" DGRAY
            "   %d tracks%s%s  (esc: back)" RESET,
            browse_label(), shown_album, nview,
            query[0] ? "  filter: " : "", query[0] ? query : "");
    }
    else if (query[0])
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "filter: " AQUA "%s" DGRAY "  (esc to clear)" RESET, query);
    else if (album_list)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "%d %s" RESET,
            nalbums, tab == TAB_ARTISTS ? "artists" : tab == TAB_FOLDERS ? "folders"
                   : tab == TAB_PLAYLISTS ? (nalbums == 1 ? "playlist" : "playlists") : "albums");
    else
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "%d tracks%s%s" RESET, nview, track_sort ? "   by " : "", track_sort ? sort_names[track_sort] : "");
    if (on_track_list() && nview && !searching && !pick_open && !name_open) {
        if (delete_target >= 0) {
            char name[1024], fit[1024];
            const char *file = track_name(&tracks[delete_target],name,sizeof name);
            emit(line,sizeof line,0,"  Trash %s?  Y / Esc",fit_text(file,fit,sizeof fit,cols>22 ? cols-22 : 1));
        } else if (import_open)
            emit(line,sizeof line,0,"  " DGRAY "LRC file (type, paste or drop it): " WHITE "%s" AQUA "\xE2\x96\x88" RESET, import_path);
    }
    flush_line(&del, row++, line);

    /* ---- list body ---- */
    int scope_live = scope && cur >= 0 && !sc_failed;
    if (scope_live) scope_render(cols, list_h);
    for (int i = 0; i < list_h; i++) {
        int r = scroll_top + i;
        if (pick_open || mf) {                   /* ---- playlist chooser, music folders ---- */
            int n = pick_open ? npls : nfolders, on = r == asel;
            char left[PATH_MAX], fit[2048], right[24] = "";
            line[0] = '\0';
            if (r < n && pick_open) {
                visual_text(pls[r].name, left, sizeof left);
                snprintf(right, sizeof right, "%d \xE2\x99\xAA", pls[r].n);
            } else if (r < n) {
                const MusicFolder *f = &folders[r];
                int room = cols - 16, pl = (int)strlen(f->path);
                const char *shown = f->path + (pl > room && room > 0 ? pl - room : 0);   /* the end says which one */
                while (((unsigned char)*shown & 0xC0) == 0x80) shown++;
                visual_text(shown, left, sizeof left);
                if (!f->loaded)      snprintf(right, sizeof right, "not used");
                else if (f->missing) snprintf(right, sizeof right, "not found");
                else                 snprintf(right, sizeof right, "%d \xE2\x99\xAA", f->count);
            } else if (r == n)
                snprintf(left, sizeof left, "%s", pick_open ? "+ New playlist" : "+ Add a folder");
            else if (mf && r == n + 2)
                emit(line, sizeof line, 0, "  " DGRAY "You can also drag a folder onto this window at any time" RESET);
            if (r <= n) {
                int nw = cols - 14;
                if (nw < 8) nw = 8;
                emit(line, sizeof line, 0, on ? INVAQ " %s %*s " RESET : " " WHITE "%s" RESET " " DGRAY "%*s " RESET,
                     fit_text(left, fit, sizeof fit, nw), strstr(right, "\xE2") ? 11 : 9, right);
            }
            flush_line(&del, row++, line);
            continue;
        }
        if (scope) {                             /* ---- oscilloscope row ---- */
            lo = 0;
            line[0] = '\0';
            if (!scope_live) {
                if (i == list_h / 2)
                    lo = emit(line, sizeof line, 0, "  " DGRAY "%s" RESET,
                        sc_failed ? "The oscilloscope needs ffmpeg on PATH (it decodes the playing track)."
                                  : "Nothing playing - press space to start a track.");
            } else {
                const unsigned char *cr = sc_cells + (size_t)i * cols;
                int last = cols - 1;
                while (last >= 0 && !cr[last]) last--;
                if (last >= 0) {
                    const unsigned char *cc = sc_ccol + (size_t)i * cols;
                    int curc = -1;               /* colour currently switched on */
                    for (int x = 0; x <= last && lo < (int)sizeof line - 64; x++) {
                        unsigned char c = cr[x];
                        if (!c) { line[lo++] = ' '; continue; }
                        if (cc[x] != curc) {
                            curc = cc[x];
                            line[lo] = '\0';
                            lo = emit(line, sizeof line, lo, "%s", sc_color_seq(curc));
                        }
                        if (sc_blocks) {         /* upper half, lower half, full block */
                            line[lo++] = '\xE2'; line[lo++] = '\x96';
                            line[lo++] = (char)(c == 1 ? 0x80 : c == 2 ? 0x84 : 0x88);
                        } else {                 /* U+2800 + dot bits */
                            line[lo++] = '\xE2';
                            line[lo++] = (char)(0xA0 | (c >> 6));
                            line[lo++] = (char)(0x80 | (c & 0x3F));
                        }
                    }
                    line[lo] = '\0';
                    lo = emit(line, sizeof line, lo, RESET);
                }
            }
            flush_line(&del, row++, line);
            continue;
        }
        if (settings) {                          /* ---- settings row ---- */
            if (kb) {                            /* ---- keybind editor row ---- */
                if (r < KB_COUNT) {
                    char kn[16];
                    const char *ks = key_name(kb_key[r], kn, sizeof kn);
                    int nw = cols - 13;
                    if (nw < 8) nw = 8;
                    if (r == kbsel)
                        lo = emit(line, sizeof line, 0,
                            INVAQ " %-*.*s %7s " RESET, nw, nw, kb_names[r], ks);
                    else
                        lo = emit(line, sizeof line, 0,
                            " " WHITE "%-*.*s" RESET " %s%7s" RESET,
                            nw, nw, kb_names[r], GRAY, ks);
                } else if (r == KB_COUNT + 1)
                    lo = emit(line, sizeof line, 0,
                        "  " DGRAY "Enter: press the new key.  Backspace: back to the default.  Esc: Settings" RESET);
                else if (r == KB_COUNT + 2)
                    lo = emit(line, sizeof line, 0,
                        "  " DGRAY "Built-in aliases (j/k, p, =, _, g/G, Home/End, PgUp/PgDn) keep working" RESET);
                else {
                    lo = 0;
                    line[0] = '\0';
                }
                flush_line(&del, row++, line);
                continue;
            }
            if (r < nset) {
                int id = set_vis[r];             /* which setting this line shows */
                char vbuf[24] = "";
                const char *val = vbuf;
                if (row_color(id))            val = row_color(id)->code;
                else if (id == SET_EXP_SCOPE) val = scope_on ? "on" : "off";
                else if (id == SET_SEEK)      snprintf(vbuf, sizeof vbuf, "%ds", seek_step);
                else if (id == SET_VOLSTEP)   snprintf(vbuf, sizeof vbuf, "%d%%", vol_step);
                else if (id == SET_START)     val = tab_name(start_tab);
                else if (id == SET_SC_MODE)   val = sc_mode_names[sc_mode];
                else if (id == SET_SC_SPAN)   snprintf(vbuf, sizeof vbuf, "%dms", sc_span);
                else if (id == SET_SC_GAIN)   { if (sc_gain) snprintf(vbuf, sizeof vbuf, "%dx", sc_gain); else val = "auto"; }
                else if (id == SET_SC_TRIG)   val = sc_trig ? "on" : "off";
                else if (id == SET_SC_STYLE)  val = sc_blocks ? "blocks" : "braille";
                else if (id == SET_SC_FPS)    snprintf(vbuf, sizeof vbuf, "%dfps", sc_fps);
                else if (id == SET_SC_DELAY)  snprintf(vbuf, sizeof vbuf, "%dms", sc_delay);
                else if (id == SET_SC_SMOOTH) val = sc_smooth_names[sc_smooth];
                else if (id == SET_SC_XYVIEW) val = sc_xyview_names[sc_xyview];
                else if (id == SET_CROSSFADE) { if (xfade > 0) snprintf(vbuf, sizeof vbuf, "%ds", xfade); else val = "off"; }
                else if (id == SET_SLEEP)      sleep_status(vbuf, sizeof vbuf);
                else if (id == SET_KEYBINDS)  val = "edit";
                else if (id == SET_GUIDE)     val = "open";
                if (id == SET_MUSIC) {               /* a path gets the rest of the line */
                    char many[32], shown[PATH_MAX];
                    int room = cols - 20, used = 0, at = 0;
                    for (int d = 0; d < nfolders; d++) if (folders[d].loaded) { used++; at = d; }
                    snprintf(many, sizeof many, "%d folders", used);
                    const char *text = used == 1 ? folders[at].path : many;
                    int pl = (int)strlen(text);
                    if (room < 8) room = 8;
                    if (pl > room) { text += pl - room; while (((unsigned char)*text & 0xC0) == 0x80) text++; }
                    visual_text(text, shown, sizeof shown);
                    for (const char *c = shown; *c; c++) room += ((unsigned char)*c & 0xC0) == 0x80;   /* %*s counts bytes */
                    if (r == setsel)
                        lo = emit(line, sizeof line, 0,
                            INVAQ " %-13s %*s " RESET, set_names[id], room, shown);
                    else
                        lo = emit(line, sizeof line, 0,
                            " " WHITE "%-13s" RESET " " GRAY "%*s" RESET, set_names[id], room, shown);
                    flush_line(&del, row++, line);
                    continue;
                }
                int val_width = (int)strlen(val);
                if (val_width < 7) val_width = 7;
                int nw = cols - val_width - 6;
                if (nw < 8) nw = 8;
                if (r == setsel)
                    lo = emit(line, sizeof line, 0,
                         INVAQ " %-*.*s %*s " RESET, nw, nw, set_names[id], val_width, val);
                else
                    lo = emit(line, sizeof line, 0,
                         " " WHITE "%-*.*s" RESET " %s%*s" RESET,
                         nw, nw, set_names[id], (id == SET_ACCENT) ? AQUA : GRAY, val_width, val);
            } else if (r == nset + 1)
                lo = emit(line, sizeof line, 0,
                    "  " DGRAY "Color codes: hex #rrggbb, 0-255 (256-color palette), or \"default\"" RESET);
            else if (r == nset + 2)
                lo = emit(line, sizeof line, 0,
                    "  " DGRAY "Shuffle and repeat are remembered between runs" RESET);
            else if (r == nset + 3 && !scope_on)
                lo = emit(line, sizeof line, 0,
                    "  " DGRAY "Experimental features are off by default and may still change; turning one on adds its tab and options" RESET);
            else if (r == nset + 3)
                lo = emit(line, sizeof line, 0,
                    "  " DGRAY "Scope: raise the sync delay if the picture runs ahead of the sound; style \"blocks\" if dots show as boxes" RESET);
            else if (r == nset + 4 && scope_on)
                lo = emit(line, sizeof line, 0,
                    "  " DGRAY "Scope X color: the wave, the left channel, the X-Y beam.  Y color: the right channel, the X-Y tail.  default = accent" RESET);
            else {
                lo = 0;
                line[0] = '\0';
            }
            flush_line(&del, row++, line);
            continue;
        }
        if (r >= acount) {
            if (acount == 0 && i == 0)
                lo = emit(line, sizeof line, 0,
                    "  " DGRAY "%s" RESET,
                    query[0] ? "No matches." :
                    album_list ? (tab == TAB_ARTISTS ? "No artists." :
                                  tab == TAB_FOLDERS ? "No folders." :
                                  tab == TAB_PLAYLISTS ? "No playlists yet. Press c to create one, or a on any song."
                                                       : "No albums.")
                     : tab == TAB_PLAYLISTS ? (cur_album && !*cur_album ? "No recently played tracks."
                             : "This playlist is empty. Drop songs here, or press a on a song in any other tab.")
                                           : "No music here yet. Drag songs or a folder onto this window to add them.");
            else {
                lo = 0;
                line[0] = '\0';
            }
            flush_line(&del, row++, line);
            continue;
        }

        if (album_list) {                        /* ---- album row ---- */
            int ai = alview[r];
            const char *an = albums[ai];
            char album_text[1024];
            const char *label = group_label(an);
            const char *shown_album = visual_text(*label ? label : "(unknown)",
                                                  album_text, sizeof album_text);
            char cbuf[24];
            snprintf(cbuf, sizeof cbuf, "%d \xE2\x99\xAA", album_n[ai]);
            int nw = cols - 12;
            if (nw < 8) nw = 8;
            char fitted_album[2048];
            shown_album = fit_text(shown_album, fitted_album, sizeof fitted_album, nw);
            if (r == alsel)
                lo = emit(line, sizeof line, 0,
                    INVAQ " %s %6s " RESET,
                    shown_album, cbuf);
            else
                lo = emit(line, sizeof line, 0,
                    " " WHITE "%s" RESET " " DGRAY "%6s" RESET,
                    shown_album, cbuf);
            flush_line(&del, row++, line);
            continue;
        }

        /* ---- track row ---- */
        int idx = view[r];
        Track *t = &tracks[idx];
        int gone = t->flags & TF_GONE;
        char dbuf[16];
        if (gone) snprintf(dbuf, sizeof dbuf, "gone");
        else      fmt_time(t->dur, dbuf, sizeof dbuf);
        const char *fav = t->flags & TF_FAV ? "\xE2\x99\xA5" : " ";

        char num[16];
        if (t->trackno > 0) snprintf(num, sizeof num, "%2d", t->trackno);
        else                snprintf(num, sizeof num, "  ");

        const char *marker = (idx == cur) ? (paused ? "\xE2\x9D\x9A " : "\xE2\x96\xB6 ") : "  ";
        /* the artist gets a column of its own when there is room for one */
        int artist_w = cols >= 72 && !(in_album && tab == TAB_ARTISTS) ? (cols - 16) * 3 / 10 : 0;
        int name_w = cols - 16 - artist_w;
        if (name_w < 8) name_w = 8;
        char nbuf[1024];
        const char *title = disp_title(t, nbuf, sizeof nbuf);
        char title_text[1024];
        title = visual_text(title, title_text, sizeof title_text);
        char fitted_title[2048];
        title = fit_text(title, fitted_title, sizeof fitted_title, name_w - (artist_w ? 2 : 0));
        char artist_text[1024], fitted_artist[2048] = "";
        if (artist_w) {
            fitted_artist[0] = fitted_artist[1] = ' ';
            fit_text(visual_text(t->artist ? t->artist : "", artist_text, sizeof artist_text),
                     fitted_artist + 2, sizeof fitted_artist - 2, artist_w);
        }

        if (r == sel)
            lo = emit(line, sizeof line, 0,
                INVAQ " %s%s %s%s %5s %s " RESET,
                marker, num, title, fitted_artist, dbuf, fav);
        else {
            const char *col = (idx == cur) ? AQUA : gone ? DGRAY : WHITE;
            lo = emit(line, sizeof line, 0,
                " %s%s" DGRAY "%s " RESET "%s%s" RESET GRAY "%s" RESET " " DGRAY "%5s " AQUA "%s" RESET,
                col, marker, num, col, title, fitted_artist, dbuf, fav);
        }
        flush_line(&del, row++, line);
    }

    /* footer */
    lo = emit(line, sizeof line, 0, DGRAY);
    for (int i = 0; i < cols && i < 200 && lo < (int)sizeof line - 2; i++) line[lo++] = '-';
    emit(line, sizeof line, lo, RESET);
    flush_line(&del, row++, line);

    char next_up[32] = "";
    char timer[40] = "", timer_status[24];
    if (nupnext) snprintf(next_up, sizeof next_up, "   Up next: %d", nupnext);
    if (sleep_mode) {
        sleep_status(timer_status, sizeof timer_status);
        snprintf(timer, sizeof timer, "   Sleep: %s", timer_status);
    }
    emit(line, sizeof line, 0, "  %sShuffle: %s" RESET "   %sRepeat: %s" RESET "   " GRAY "Volume: %d%%" AQUA "%s%s" RESET,
         shuffle ? AQUA : GRAY, shuffle ? "on" : "off",
         repeat != REP_OFF ? AQUA : GRAY,
         repeat == REP_ONE ? "one" : repeat == REP_ALL ? "all" : "off", volume, next_up, timer);
    flush_line(&del, row++, line);

    if (cur >= 0) {
        double el = elapsed(), dur = tracks[cur].dur;
        char e[16], d[16];
        fmt_time(el, e, sizeof e);
        fmt_time(dur, d, sizeof d);

        const char *state = paused ? GRAY "PAUSED" : AQUA "PLAYING";
        /* "Title — Artist" when an artist tag exists */
        char now[1024], tbuf[1024];
        const char *dtitle = disp_title(&tracks[cur], tbuf, sizeof tbuf);
        if (tracks[cur].artist && *tracks[cur].artist)
            snprintf(now, sizeof now, "%s \xE2\x80\x94 %s",
                     dtitle, tracks[cur].artist);
        else
            snprintf(now, sizeof now, "%s", dtitle);
        char now_text[1024];
        const char *shown_now = visual_text(now, now_text, sizeof now_text);
        char fitted_now[2048];
        shown_now = fit_text(shown_now, fitted_now, sizeof fitted_now, cols - 14);
        lo = emit(line, sizeof line, 0,
            "  %s" RESET " " WHITE "%s" RESET,
            state, shown_now);
        flush_line(&del, row++, line);

        if (show_lyrics) {
            int active = cue_at(el);
            const char *lyric = active >= 0 ? cues[active].text : "";
            int sung = (int)sung_letters(active, el, dur);
            int width = cols > 4 ? cols-4 : 1;
            /* Page long lines as the sung boundary crosses the right edge. */
            int skip = sung > width ? ((sung-1)/width)*width : 0;
            const char *start = lyric, *split = lyric, *end = lyric;
            int pos = 0;
            while (*end && pos < skip+width) {
                if (pos == skip) start = end;
                if (pos == sung) split = end;
                end++;
                while (((unsigned char)*end & 0xc0) == 0x80) end++;
                pos++;
            }
            if (sung >= pos) split = end;
            char prefix[1024], suffix[1024], first[1024], rest[1024];
            snprintf(prefix,sizeof prefix,"%.*s",(int)(split-start),start);
            snprintf(suffix,sizeof suffix,"%.*s",(int)(end-split),split);
            emit(line,sizeof line,0,"  " AQUA_B "%s" RESET WHITE "%s" RESET,
                 visual_text(prefix,first,sizeof first),visual_text(suffix,rest,sizeof rest));
            flush_line(&del,row++,line);
        }
        /* progress bar */
        int bar_w = cols - 20;
        if (bar_w < 4) bar_w = 4;
        int fill = (dur > 0) ? (int)(bar_w * (el / dur)) : 0;
        if (fill > bar_w) fill = bar_w;
        if (fill < 0) fill = 0;
        lo = emit(line, sizeof line, 0, "  " GRAY "%5s " AQUA, e);
        for (int i = 0; i < fill; i++)      lo = emit(line, sizeof line, lo, "\xE2\x96\x88");
        lo = emit(line, sizeof line, lo, DGRAY);
        for (int i = fill; i < bar_w; i++)  lo = emit(line, sizeof line, lo, "\xE2\x94\x80");
        emit(line, sizeof line, lo, " " GRAY "%5s" RESET, d);
        flush_line(&del, row++, line);
    } else {
        emit(line, sizeof line, 0, "  " GRAY "Nothing playing" RESET);
        flush_line(&del, row++, line);
        line[0] = '\0';
        flush_line(&del, row++, line);
    }

    /* help line: only what works right now. Lyrics are offered when the
     * playing song has some, and not otherwise. */
    char kl[20], ka[20], kf[20];
    const char *lyr = has_lyrics() ? key_name(kb_key[KB_LYRICS], kl, sizeof kl) : "";
    const char *add = key_name(kb_key[KB_ADDTO], ka, sizeof ka), *favk = key_name(kb_key[KB_FAV], kf, sizeof kf);
#define UPDOWN "\xE2\x86\x91\xE2\x86\x93"
#define ENTER  "\xE2\x86\xB5"
    if (name_open)
        help_line(line, sizeof line, cols, ENTER, name_open == NAME_RENAME ? "rename" : "create", "esc", "cancel", NULL);
    else if (pick_open)
        help_line(line, sizeof line, cols, UPDOWN, "move", ENTER, "add", "c", "new playlist", "esc", "cancel", NULL);
    else if (mf && !editing)
        help_line(line, sizeof line, cols, UPDOWN, "move", "a", "add a folder", "x", "remove from library", "esc", "back", NULL);
    else if (settings && kb_open)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "\xE2\x86\x91\xE2\x86\x93" GRAY " move  " DGRAY "\xE2\x86\xB5" GRAY " change key  "
            DGRAY "Backspace" GRAY " reset  " DGRAY "Esc" GRAY " back" RESET);
    else if (settings && editing == 2)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "type, paste or drop a folder   " DGRAY "\xE2\x86\xB5" GRAY " add it  "
            DGRAY "esc" GRAY " cancel" RESET);
    else if (settings && editing)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "type a color code   " DGRAY "\xE2\x86\xB5" GRAY " apply  "
            DGRAY "esc" GRAY " cancel" RESET);
    else if (settings)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "\xE2\x86\x91\xE2\x86\x93" GRAY " move  " DGRAY "\xE2\x86\xB5" GRAY " change  "
            DGRAY "\xE2\x86\x90\xE2\x86\x92" GRAY " adjust  "
            DGRAY "\xE2\x87\xA5" GRAY " tabs  " DGRAY "q" GRAY " quit" RESET);
    else if (scope)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "m" GRAY " mode  %s"
            DGRAY "space" GRAY " play  " DGRAY "n/b" GRAY " next/prev  "
            DGRAY "\xE2\x86\x90\xE2\x86\x92" GRAY " seek  " DGRAY "-/+" GRAY " vol %d%%  "
            DGRAY "\xE2\x87\xA5" GRAY " tabs  " DGRAY "q" GRAY " quit" RESET,
            sc_mode == SC_SPECTRUM ? "" : DGRAY "\xE2\x86\x91\xE2\x86\x93" GRAY " time span  ", volume);
    else if (searching)
        lo = emit(line, sizeof line, 0,
            "  " DGRAY "type to filter   " DGRAY "\xE2\x86\xB5" GRAY " keep  "
            DGRAY "esc" GRAY " clear  " DGRAY "\xE2\x86\x91\xE2\x86\x93" GRAY " move" RESET);
    else if (album_list && tab == TAB_PLAYLISTS && alsel < nalview && alview[alsel] == npls)
        help_line(line, sizeof line, cols, ENTER, "open history", "/", "search", "c", "create playlist", "?", "help", NULL);
    else if (album_list && tab == TAB_PLAYLISTS)
        help_line(line, sizeof line, cols, ENTER, "open", "c", "create", "e", "rename", "x", "delete",
                  lyr, "lyrics", "\xE2\x87\xA5", "tabs", "/", "search", "?", "help", "q", "quit", NULL);
    else if (album_list)
        help_line(line, sizeof line, cols, ENTER, "open", add, "add to playlist", lyr, "lyrics",
                  "\xE2\x87\xA5", "tabs", "/", "search", "?", "help", "q", "quit", NULL);
    else if (tab == TAB_PLAYLISTS && cur_album && !*cur_album)
        help_line(line, sizeof line, cols, ENTER, "play", "/", "search", favk, "favorite", "esc", "back", NULL);
    else if (tab == TAB_PLAYLISTS)
        help_line(line, sizeof line, cols, ENTER, "play", "x", "take out", "J/K", "move song", favk, "favorite",
                  lyr, "lyrics", "esc", "back", "?", "help", "q", "quit", NULL);
    else
        help_line(line, sizeof line, cols, ENTER, "play", add, "add to playlist", favk, "favorite", lyr, "lyrics",
                  "/", "search", "\xE2\x87\xA5", "tabs", "?", "help", "q", "quit", NULL);
    flush_line(&del, row++, line);

publish:
    /* wipe leftovers below a shortened frame, then publish the delta */
    if (full && row < rows) {
        if (!del.wrote) { del.n = emit(del.buf, sizeof del.buf, del.n, "\033[?2026h"); del.wrote = 1; }
        del.n = emit(del.buf, sizeof del.buf, del.n, "\033[%d;1H\033[J", row + 1);
    }
    shadow_count = row;

    if (del.wrote) {                        /* nothing changed: emit nothing */
        delta_flush(&del);
        write_all("\033[?2026l", 8);
    }
}

/* ---- input ---- */
static char key_utf8[8];                 /* the letter behind KEY_TEXT */
static char paste_buf[96 * 1024];        /* the text behind KEY_PASTE */

#ifdef _WIN32
/* Letter keys on the QWERTY row/rows, by hardware scan code, so that the
 * same physical key still works when a non-Latin keyboard layout is active. */
static int latin_for_scan(const KEY_EVENT_RECORD *ke) {
    static const struct { WORD sc; char ch; } keys[] = {
        {0x10,'q'}, {0x11,'w'}, {0x12,'e'}, {0x13,'r'}, {0x14,'t'}, {0x15,'y'},
        {0x16,'u'}, {0x17,'i'}, {0x18,'o'}, {0x19,'p'}, {0x1E,'a'}, {0x1F,'s'},
        {0x20,'d'}, {0x21,'f'}, {0x22,'g'}, {0x23,'h'}, {0x24,'j'}, {0x25,'k'},
        {0x26,'l'}, {0x2C,'z'}, {0x2D,'x'}, {0x2E,'c'}, {0x2F,'v'}, {0x30,'b'},
        {0x31,'n'}, {0x32,'m'}, {0x35,'/'},
        {0x02,'1'}, {0x03,'2'}, {0x04,'3'}, {0x05,'4'}, {0x06,'5'}, {0x07,'6'}, {0x08,'7'},
    };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        if (keys[i].sc != ke->wVirtualScanCode) continue;
        char ch = keys[i].ch;
        if (ch == '/' && (ke->dwControlKeyState & SHIFT_PRESSED)) ch = '?';
        if (ch >= 'a' && ch <= 'z') {
            int shift = (ke->dwControlKeyState & SHIFT_PRESSED) != 0;
            if (shift) ch = (char)(ch - 'a' + 'A');
        }
        return ch;
    }
    return -1;
}

/* Returns an ASCII byte, a KEY_* code, or -1 (no key / ignored key).
 * Reads key-down events from the console input queue, so the characters are
 * those of the active keyboard layout. Non-ASCII letters (Persian, Russian,
 * Greek...) fall back to the Latin letter on the same physical key. Windows
 * console "extended" keys (arrows, Home/End/PgUp/PgDn...) are mapped by their
 * virtual key, and the rest are dropped (-1) so they can't leak into the query. */
static int key_from_event(const KEY_EVENT_RECORD *ke) {
    switch (ke->wVirtualKeyCode) {
        case VK_UP:     return KEY_UP;
        case VK_DOWN:   return KEY_DOWN;
        case VK_RIGHT:  return KEY_RIGHT;
        case VK_LEFT:   return KEY_LEFT;
        case VK_HOME:   return KEY_HOME;
        case VK_END:    return KEY_END;
        case VK_PRIOR:  return KEY_PGUP;
        case VK_NEXT:   return KEY_PGDN;
        case VK_DELETE: return KEY_DELETE;
        case VK_TAB:
            if (ke->dwControlKeyState & SHIFT_PRESSED) return KEY_BTAB;
            break;
    }
    WCHAR u = ke->uChar.UnicodeChar;
    if ((ke->dwControlKeyState & CAPSLOCK_ON) &&
        ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z')))
        u ^= 0x20;
    if (u > 0 && u < 0x80) return u;
    if (u >= 0x80 && typing_text()) {        /* a name or a search takes the letter itself */
        static WCHAR high = 0;               /* first half of an emoji */
        WCHAR w[3] = { u, 0, 0 };
        if (u >= 0xD800 && u < 0xDC00) { high = u; return KEY_IGNORE; }
        if (u >= 0xDC00 && u < 0xE000) { w[0] = high; w[1] = u; }
        return wide_to_utf8(w, key_utf8, sizeof key_utf8) ? KEY_TEXT : KEY_IGNORE;
    }
    if (u >= 0x80) return latin_for_scan(ke);
    return -1;
}

/* the character an event types, or 0. Characters the keyboard layout lacks
 * are pasted as Alt+numpad: the character comes with the release of Alt. */
static WCHAR event_char(const INPUT_RECORD *ir) {
    if (ir->EventType != KEY_EVENT) return 0;
    const KEY_EVENT_RECORD *ke = &ir->Event.KeyEvent;
    return ke->bKeyDown || ke->wVirtualKeyCode == VK_MENU ? ke->uChar.UnicodeChar : 0;
}

/* Does typed text begin like the path of a dropped file ("C:\, C:\, \\nas,
 * file://)? 1 = yes, 0 = no, -1 = can't tell from so few characters. */
static int path_start(const WCHAR *s, int n) {
    static const WCHAR uri[] = L"file://";
    if (n && (*s == L'"' || *s == L'\'')) { s++; n--; }
    if (n < 1) return -1;
    if (*s == L'\\') return n < 2 ? -1 : s[1] == L'\\';
    int i = 0;
    while (i < n && i < 7 && s[i] == uri[i]) i++;
    if (i == 7) return 1;
    if (i == n) return -1;
    if (!((*s >= L'A' && *s <= L'Z') || (*s >= L'a' && *s <= L'z'))) return 0;
    if (n < 2) return -1;
    if (s[1] != L':') return 0;
    return n < 3 ? -1 : s[2] == L'\\' || s[2] == L'/';
}

/* A file dropped on the window is typed into it by the terminal, all at once.
 * `first` has just been read: if it and what is already waiting behind it
 * start a path, take the whole text into paste_buf. */
static int read_drop(WCHAR first) {
    INPUT_RECORD ir[64];
    WCHAR head[8];
    DWORD n;
    int got, is;
    /* only something that starts like a drop is worth waiting a moment for */
    int patience = first == L'"' || first == L'\'' || first == L'\\' || (first >= L'A' && first <= L'Z') ? 4 : 0;
    for (;;) {
        head[0] = first; got = 1;
        if (!PeekConsoleInputW(hIn, ir, 64, &n)) n = 0;
        for (DWORD i = 0; i < n && got < 8; i++) if (event_char(&ir[i])) head[got++] = event_char(&ir[i]);
        is = path_start(head, got);
        if (is >= 0 || patience-- <= 0) break;
        Sleep(5);
    }
    if (is != 1) return 0;

    static WCHAR text[32 * 1024];
    int len = 0;
    text[len++] = first;
    while (WaitForSingleObject(hIn, 60) == WAIT_OBJECT_0) {      /* a pause ends the drop */
        if (!ReadConsoleInputW(hIn, ir, 64, &n) || !n) break;
        for (DWORD i = 0; i < n; i++) {
            WCHAR c = event_char(&ir[i]);
            int times = c && ir[i].Event.KeyEvent.wRepeatCount > 1 ? ir[i].Event.KeyEvent.wRepeatCount : 1;
            while (c && times-- && len < (int)_countof(text) - 1) text[len++] = c;
        }
    }
    text[len] = 0;
    return wide_to_utf8(text, paste_buf, sizeof paste_buf);
}

static int read_key(void) {
    INPUT_RECORD ir;
    DWORD n = 0;
    while (PeekConsoleInputW(hIn, &ir, 1, &n) && n == 1) {
        ReadConsoleInputW(hIn, &ir, 1, &n);
        if (reader_open && ir.EventType == MOUSE_EVENT && ir.Event.MouseEvent.dwEventFlags == MOUSE_WHEELED)
            return (SHORT)HIWORD(ir.Event.MouseEvent.dwButtonState) > 0 ? KEY_UP : KEY_DOWN;
        WCHAR c = event_char(&ir);
        if (c && read_drop(c)) return KEY_PASTE;
        if (ir.EventType != KEY_EVENT || (!ir.Event.KeyEvent.bKeyDown && !c)) continue;
        return key_from_event(&ir.Event.KeyEvent);
    }
    return -1;
}

/* wait up to ms for a key; 1 = one is ready. The console input handle is
 * waitable, so a key wakes the loop at once instead of after a sleep. So does
 * the end of the playing song, which keeps the gap to the next one short. */
static int wait_key(int ms) {
    static int mouse_enabled = 0;
    int want_mouse = (cur >= 0 && reader_open);
    if (want_mouse != mouse_enabled) {
        DWORD mode;
        if (GetConsoleMode(hIn,&mode)) {
            if (want_mouse) mode = (mode | ENABLE_EXTENDED_FLAGS | ENABLE_MOUSE_INPUT) & ~ENABLE_QUICK_EDIT_MODE;
            else mode = (mode & ~(ENABLE_MOUSE_INPUT | ENABLE_QUICK_EDIT_MODE)) | (orig_in_mode & ENABLE_QUICK_EDIT_MODE);
            SetConsoleMode(hIn,mode);
        }
        mouse_enabled = want_mouse;
    }
    HANDLE wait[2] = { hIn, child_h };
    DWORD status = WaitForMultipleObjects(child_h ? 2 : 1, wait, FALSE, (DWORD)ms);
    if (status == WAIT_FAILED) Sleep((DWORD)ms);
    return status == WAIT_OBJECT_0;
}
#else
static int read_byte(void) {
    unsigned char c;
    return (read(STDIN_FILENO, &c, 1) == 1) ? c : -1;
}

static int wait_key(int ms);

/* the text between ESC[200~ and ESC[201~ */
static int read_paste(void) {
    static const char end[] = "\033[201~";
    size_t n = 0, e = sizeof end - 1;
    for (;;) {
        int c = read_byte();
        if (c < 0) {
            if (wait_key(300)) c = read_byte();
            if (c < 0) break;                        /* the terminal never finished it */
        }
        if (n + 1 < sizeof paste_buf) paste_buf[n++] = (char)c;
        else { memmove(paste_buf, paste_buf + 1, n - 1); paste_buf[n - 1] = (char)c; }   /* absurdly long */
        if (n >= e && !memcmp(paste_buf + n - e, end, e)) { n -= e; break; }
    }
    paste_buf[n] = '\0';
    return KEY_PASTE;
}

/* Read one key: a single byte, a lone Esc, or a decoded CSI/SS3 sequence.
 * Unknown sequences (Home variants, F-keys, mouse reports, modifiers) are
 * consumed whole and returned as KEY_IGNORE instead of masquerading as Esc
 * and leaking their tail bytes as garbage keystrokes. */
static int read_key(void) {
    static int pending = -1;            /* one-byte pushback */
    if (pending >= 0) { int p = pending; pending = -1; return p; }

    int c = read_byte();
    if (c < 0) return -1;
    if (c != '\033') return c;

    int s0 = read_byte();
    if (s0 < 0) return '\033';                                  /* lone Esc */
    if (s0 != '[' && s0 != 'O') { pending = s0; return '\033'; } /* Alt+key */

    /* CSI '[' / SS3 'O': parameter bytes, then one final byte */
    int num = 0, b;
    while ((b = read_byte()) >= 0) {
        if (b >= '0' && b <= '9') { num = num * 10 + (b - '0'); continue; }
        if (b == ';' || b == '<' || b == '>' || b == '?' || b == ':' || b == ' ') {
            num = 0;                     /* sub-parameter: start a new number */
            continue;
        }
        if (s0 == 'O')
            switch (b) {
                case 'A': return KEY_UP;
                case 'B': return KEY_DOWN;
                case 'C': return KEY_RIGHT;
                case 'D': return KEY_LEFT;
                default:  return KEY_IGNORE;
            }
        switch (b) {
            case 'A': return KEY_UP;
            case 'B': return KEY_DOWN;
            case 'C': return KEY_RIGHT;
            case 'D': return KEY_LEFT;
            case 'H': return KEY_HOME;
            case 'F': return KEY_END;
            case 'Z': return KEY_BTAB;
            case '~':
                switch (num) {
                    case 1: case 7: return KEY_HOME;
                    case 4: case 8: return KEY_END;
                    case 3: return KEY_DELETE;
                    case 5: return KEY_PGUP;
                    case 6: return KEY_PGDN;
                    case 200: return read_paste();
                    default:  return KEY_IGNORE;   /* Ins, Del, F-keys */
                }
            default: return KEY_IGNORE;            /* mouse, modifiers, ... */
        }
    }
    return KEY_IGNORE;   /* sequence cut short */
}

/* wait up to ms for input (0 = poll); 1 = a key is waiting */
static int wait_key(int ms) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    int rv = select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv);
    return rv > 0 && FD_ISSET(STDIN_FILENO, &fds);
}
#endif

/* ---- what the keys do ---- */

/* edit a line of text; returns 1 if it changed. `path` fields take dropped
 * files without the quotes a terminal puts around them. */
static int text_edit(char *buf, int cap, int *len, int k, int path) {
    char one[8];
    const char *add = NULL;
    if (k == 127 || k == 8) {
        if (!*len) return 0;
        do --*len; while (*len && ((unsigned char)buf[*len] & 0xC0) == 0x80);   /* a whole character */
        buf[*len] = '\0';
        return 1;
    }
    if (k == KEY_TEXT) add = key_utf8;
    else if (k == KEY_PASTE) {
        static char clean[PATH_MAX];
        if (path) drop_plain(paste_buf, clean, sizeof clean);
        else {
            snprintf(clean, sizeof clean, "%.4000s", paste_buf);
            for (char *s = clean; *s; s++) if ((unsigned char)*s < 32) *s = ' ';
        }
        add = clean;
    } else if (k >= 32 && k < 256) { one[0] = (char)k; one[1] = '\0'; add = one; }
    if (!add) return 0;
    int n = (int)strlen(add);
    if (n > cap - 1 - *len) return 0;
    memcpy(buf + *len, add, (size_t)n + 1);
    *len += n;
    return 1;
}

static void pick_start(int *list, int n) {       /* takes over `list` */
    free(pick_tracks);
    pick_tracks = list;
    npick = n;
    if (!n) { notice("Nothing to add"); return; }
    int last = pl_find(pick_last);
    pick_open = 1;
    picksel = last >= 0 ? last : npls ? 0 : npls;
}

static void pick_finish(int p) {
    int added = 0;
    for (int i = 0; i < npick; i++) added += pl_add(&pls[p], pick_tracks[i]);
    pick_open = 0;
    snprintf(pick_last, sizeof pick_last, "%s", pls[p].name);
    if (added) notice("Added %d song%s to %s", added, added == 1 ? "" : "s", pls[p].name);
    else       notice("Already in %s", pls[p].name);
    if (added) pl_save(&pls[p]);
    refresh_lists(1);
}

static void name_start(int why, const char *text) {
    name_open = why;
    snprintf(name_buf, sizeof name_buf, "%s", text);
    name_len = (int)strlen(name_buf);
}

static void name_finish(void) {
    const char *problem = pl_name_problem(name_buf);
    if (!problem && pl_find(name_buf) >= 0 && !(name_open == NAME_RENAME && pl_find(name_buf) == pl_target))
        problem = "There already is a playlist with that name";
    int why = name_open;
    name_open = 0;
    if (problem) { notice("%s", problem); return; }
    int p;
    if (why == NAME_RENAME) {
        int playing = 0;
        if (queue_src.tab == TAB_PLAYLISTS && queue_src.in && !strcmp(queue_src.key, pls[pl_target].name)) {
            playing = 1;
        }
        p = pl_rename(pl_target, name_buf);
        if (p < 0) { notice("Could not rename the playlist"); return; }
        if (playing) {
            snprintf(queue_src.key, sizeof queue_src.key, "%s", name_buf);
            snprintf(built_src.key, sizeof built_src.key, "%s", name_buf);
        }
        notice("Renamed to %s", name_buf);
    } else {
        p = pl_get(name_buf);
        pl_save(&pls[p]);
        if (why == NAME_NEW_PICK) { pick_finish(p); return; }
        notice("Created %s. Press %s on a song to add it, or open it and drop files", name_buf,
               key_name(kb_key[KB_ADDTO], (char[20]){0}, 20));
    }
    refresh_lists(1);
    select_album(name_buf);
}

static void toggle_favorite(int track) {
    int p = pl_get(FAVORITES), on = !(tracks[track].flags & TF_FAV);
    char name[1024];
    if (on) pl_add(&pls[p], track); else pl_remove(&pls[p], track);
    notice(on ? "Added to Favorites: %s" : "Removed from Favorites: %s", disp_title(&tracks[track], name, sizeof name));
    pl_save(&pls[p]);
    refresh_lists(1);
}

/* x: out of the open playlist, or a dropped song out of the library */
static void take_out(int track) {
    char name[1024];
    const char *title = disp_title(&tracks[track], name, sizeof name);
    if (tab == TAB_PLAYLISTS) {
        int p = pl_find(cur_album);
        if (p < 0) return;
        pl_remove(&pls[p], track);
        notice("Taken out of %s: %s", pls[p].name, title);
        pl_save(&pls[p]);
    } else if (tracks[track].flags & TF_FOLDER) {
        notice("That song is in one of your music folders. Delete moves the file to Trash");
        return;
    } else {
        tracks[track].flags &= ~TF_ADDED;
        notice("Removed from the library, the file is kept: %s", title);
        added_save();
    }
    refresh_lists(1);
}

static void move_in_playlist(int dir) {
    int p = pl_find(cur_album);
    if (query[0]) { notice("Clear the search first (Esc) to move songs"); return; }
    if (p < 0 || sel + dir < 0 || sel + dir >= pls[p].n) return;
    int *it = pls[p].item, tmp = it[sel];
    it[sel] = it[sel + dir]; it[sel + dir] = tmp;
    pl_save(&pls[p]);
    refresh_lists(0);                                /* the highlight moves along */
}

static void show_lyrics_key(void) {
    if (has_lyrics()) { reader_open = 1; force_full = 1; }
    else if (cur < 0) notice("Nothing is playing");
    else if (lyric_probe.busy) notice("Still looking for this song's lyrics");
    else notice("This song has no lyrics. Select it and press %s to add an .lrc file",
                key_name(kb_key[KB_IMPORT], (char[20]){0}, 20));
}

static void quit_aqua(void) { running = 0; }

/* the keys that mean the same in every tab */
static void common_key(int k) {
    switch (k) {
        case ' ': case 'p':
            if (cur >= 0) toggle_pause();
            else if (on_track_list() && !q_batch) play_selected();
            else next_track();
            break;
        case 'n': next_track(); break;
        case 'b': prev_track(); break;
        case '-': case '_': set_volume(-vol_step); break;
        case '+': case '=': set_volume(vol_step); break;
        case 'r': cycle_repeat(); break;
        case 's': toggle_shuffle(); break;
        case 'l': case 'L': show_lyrics_key(); break;
        case '.':
            if (cur < 0) notice("Nothing is playing");
            else if (!on_track_list() || !select_in_view(cur)) {
                if (in_library(&tracks[cur])) switch_tab(TAB_TRACKS);   /* highlights the playing song */
                else notice("The playing song isn't in this list");
            }
            break;
        case 'R': library_rescan(); break;
        case '?': guide_open = 1; break;
        case 'u': queue_open = 1; qsel = 0; force_full = 1; break;
        case 'Q':
            queue_search = 1; queue_query_len = queue_search_top = nqueue_matches = 0;
            queue_query[0] = '\0'; force_full = 1;
            break;
        case 't':
            info_track = on_track_list() && sel < nview ? view[sel] : cur;
            if (info_track >= 0) { info_top = 0; force_full = 1; }
            else notice("Select a track first");
            break;
        case '\t': switch_tab(tab_step(1)); break;
        case KEY_BTAB: switch_tab(tab_step(-1)); break;
        case '1': case '2': case '3': case '4': case '5': case '6': case '7':
            tab_jump(k - '1'); break;                /* jump straight to a tab */
        case 'q': case 3: quit_aqua(); break;        /* Ctrl-C = byte 3 here */
    }
}

/* up/down/home/end/page keys on a list of n entries; 1 = it was one of them.
 * While typing a search the letters are text, not movement. */
static int move_key(int k, int *at, int n, int letters) {
    int to = *at;
    switch (k) {
        case 'k': if (!letters) return 0; to--; break;
        case 'j': if (!letters) return 0; to++; break;
        case 'g': if (!letters) return 0; to = 0; break;
        case 'G': if (!letters) return 0; to = n - 1; break;
        case KEY_UP:   to--; break;
        case KEY_DOWN: to++; break;
        case KEY_HOME: to = 0; break;
        case KEY_END:  to = n - 1; break;
        case KEY_PGUP: to -= page_size; break;
        case KEY_PGDN: to += page_size; break;
        default: return 0;
    }
    if (to > n - 1) to = n - 1;
    if (to < 0) to = 0;
    *at = to;
    return 1;
}

static void folders_key(int k) {
    if (move_key(k, &mfsel, nfolders + 1, 1)) return;
    switch (k) {
        case '\r': case '\n': if (mfsel < nfolders) break;       /* fall through */
        case 'a': editing = 2; plen = 0; pbuf[0] = '\0'; break;
        case 'x': case KEY_DELETE: case 8: case 127:
            if (mfsel < nfolders) folder_remove(mfsel);
            break;
        case 27: case 'q': case KEY_LEFT: mf_open = 0; break;
        default: common_key(k);
    }
}

static void folder_typed(void) {
    char path[PATH_MAX];
    if (!plen) return;
    snprintf(path, sizeof path, "%s", pbuf);
#ifndef _WIN32
    const char *home = getenv("HOME");
    if (path[0] == '~' && (path[1] == '/' || !path[1]) && home)   /* no shell here to expand ~ */
        snprintf(path, sizeof path, "%.1000s%.3000s", home, pbuf + 1);
#endif
    if (!is_dir(path)) drop_plain(pbuf, path, sizeof path);       /* typed with quotes */
    int at = folder_add(path);
    if (at >= 0) mfsel = at;
}

static void keybinds_key(int k) {
    if (kb_capture) {
        if (k == 27) { kb_capture = 0; set_msg = "cancelled"; }
        else if (k == 3) kb_capture = 0;
        else if (k > 0 && k != KEY_PASTE && k != KEY_TEXT) {
            kb_assign(k);
            kb_capture = 0;
            save_settings();
            set_msg = k < 127 && strchr("xoceJKRAm.?1234567jkgGpL_=", k)
                      ? "key updated - its old list command is now off" : "key updated";
        }
        return;
    }
    if (move_key(k, &kbsel, KB_COUNT, 1)) return;
    switch (k) {
        case '\r': case '\n': kb_capture = 1; set_msg = ""; break;
        case 127: case 8:
            kb_assign(kb_def[kbsel]);        /* swaps, so two actions never share a key */
            save_settings();
            set_msg = "default restored";
            break;
        case 27: case 'q': kb_open = 0; set_msg = ""; break;
        case 3: quit_aqua(); break;
    }
}

static void color_key(int k) {                       /* typing a colour code (valid codes preview live) */
    Color *ec = row_color(set_row());
    if (k == KEY_PASTE) {                            /* a pasted colour code */
        for (const char *c = paste_buf; *c; c++)
            if (*c > 32 && *c < 127) color_key(*c);
        return;
    }
    if (k == 3) { set_color(ec, eprev); quit_aqua(); }
    else if (k == 27) { editing = 0; set_color(ec, eprev); }
    else if (k == '\r' || k == '\n') {
        editing = 0;
        if (elen == 0) set_color(ec, eprev);
        else if (set_color(ec, ebuf)) { save_settings(); set_msg = "color updated"; }
        else {
            set_color(ec, eprev);
            set_msg = "invalid code - use #rrggbb, 0-255 or default";
        }
    } else if (k == 127 || k == 8 || (k > 32 && k < 127)) {
        text_edit(ebuf, sizeof ebuf, &elen, k, 0);
        if ((ebuf[0] == '#' && elen == 4) || !set_color(ec, ebuf))
            set_color(ec, eprev);                    /* #rgb shorthand applies on enter only */
    }
}

static void settings_key(int k) {
    if (move_key(k, &setsel, nset, 1)) return;
    int row = set_row();
    if (row == SET_SLEEP && (k == '\r' || k == '\n' || k == KEY_RIGHT || k == KEY_LEFT)) {
        sleep_step(k == KEY_LEFT ? -1 : 1);
        set_msg = "";
        return;
    }
    switch (k) {
        case '\r': case '\n': case KEY_RIGHT:
            set_msg = "";
            if (row == SET_MUSIC) { mf_open = 1; mfsel = 0; }
            else if (row_color(row)) {
                editing = 1; elen = 0; ebuf[0] = '\0';
                snprintf(eprev, sizeof eprev, "%s", row_color(row)->code);
            } else if (row == SET_KEYBINDS) { kb_open = 1; kbsel = 0; kb_capture = 0; }
            else if (row == SET_GUIDE) guide_open = 1;
            else if (row == SET_RESET) { if (k != KEY_RIGHT) settings_reset(); }
            else setting_step(1);
            break;
        case KEY_LEFT: setting_step(-1); break;
        default: common_key(k);
    }
}

static void scope_key(int k) {
    switch (k) {
        case 'm': sc_mode = (sc_mode + 1) % SC_MODE_COUNT; save_settings(); break;
        case KEY_UP: case 'k': case KEY_DOWN: case 'j':
            if (sc_mode != SC_SPECTRUM) {
                sc_span = cycle_opt(sc_span_opts, 5, sc_span, k == KEY_UP || k == 'k' ? 1 : -1);
                save_settings();
            }
            break;
        case KEY_RIGHT: seek(seek_step); break;
        case KEY_LEFT: seek(-seek_step); break;
        default: common_key(k);
    }
}

static void search_key(int k) {
    int alist = on_album_list();
    if (alist ? move_key(k, &alsel, nalview, 0) : move_key(k, &sel, nview, 0)) return;
    switch (k) {
        case '\r': case '\n':
            searching = 0;                           /* keep the filter */
            if (!alist) play_selected();
            else if (nalview > 0) open_album(alview[alsel]);
            break;
        case 27:
            if (!alist) { leave_search(); break; }
            {
                const char *at = alsel < nalview ? albums[alview[alsel]] : NULL;
                searching = 0; clear_query(); rebuild_albums_view();
                if (at) select_album(at);
            }
            break;
        case 3: quit_aqua(); break;
        default: if (text_edit(query, sizeof query, &qlen, k, 0)) apply_query();
    }
}

static void album_list_key(int k) {
    if (move_key(k, &alsel, nalview, 1)) return;
    int at = alsel < nalview ? alview[alsel] : -1, lists = tab == TAB_PLAYLISTS;
    switch (k) {
        case '\r': case '\n': case KEY_RIGHT: if (at >= 0) open_album(at); break;
        case '/': searching = 1; break;
        case 27:
            if (query[0]) {
                clear_query(); rebuild_albums_view();
                if (at >= 0) select_album(albums[at]);
            }
            break;
        case 'a':
            if (at >= 0) {                           /* everything in it */
                ListSrc s = { .tab = tab, .in = 1 };
                snprintf(s.key, sizeof s.key, "%s", albums[at]);
                int *list = xmalloc((size_t)(ntracks + 1) * sizeof *list);
                pick_start(list, collect(&s, list));
            }
            break;
        case 'c': if (lists) name_start(NAME_NEW, ""); break;
        case 'e': if (lists && at >= 0 && at < npls) { pl_target = at; name_start(NAME_RENAME, pls[at].name); } break;
        case 'x': case KEY_DELETE: if (lists && at >= 0 && at < npls) { pl_target = at; pl_confirm = 1; } break;
        default: common_key(k);
    }
}

static void track_list_key(int k) {
    if (tab == TAB_PLAYLISTS && (k == 'J' || k == 'K')) { move_in_playlist(k == 'J' ? 1 : -1); return; }
    if (move_key(k, &sel, nview, 1)) return;
    int track = sel < nview ? view[sel] : -1;
    switch (k) {
        case '\r': case '\n': play_selected(); return;
        case KEY_RIGHT: seek(seek_step); return;
        case KEY_LEFT: seek(-seek_step); return;
        case '/': searching = 1; return;
        case 27:                                     /* esc: clear filter, else leave album */
            if (query[0]) leave_search();
            else if (in_album) back_to_albums();
            return;
        case 'o':
            if (tab != TAB_TRACKS) return;
            track_sort = (track_sort + 1) % 4;
            save_settings();
            refresh_lists(0);
            notice("Sorted by %s", sort_names[track_sort]);
            return;
    }
    if (track >= 0) switch (k) {                     /* the ones that need a song */
        case 'a': case 'A': {
            int n = k == 'a' ? 1 : nview;            /* A: the whole list */
            int *list = xmalloc((size_t)n * sizeof *list);
            memcpy(list, k == 'a' ? &track : view, (size_t)n * sizeof *list);
            pick_start(list, n);
            return;
        }
        case 'f': toggle_favorite(track); return;
        case 'N': toggle_upnext(track); return;
        case 'x': take_out(track); return;
        case KEY_DELETE:
            if (tab == TAB_PLAYLISTS) take_out(track);
            else delete_target = track;
            return;
        case 'i': import_target = track; import_open = 1; import_len = 0; import_path[0] = '\0'; return;
    }
    common_key(k);
}

static void queue_key(int k) {
    int n = queue_len();
    if (move_key(k, &qsel, n, 1)) return;
    if (qsel >= n) qsel = n > 0 ? n - 1 : 0;
    switch (k) {
        case '\r': case '\n':
            if (qsel >= n) break;
            if (qsel < nupnext) { int t = upnext[qsel]; upnext_remove(qsel); queue_mark_played(t); play_and_follow(t); }
            else play_queued(queue_rest(qsel - nupnext));
            qsel = 0;
            break;
        case 'x': case KEY_DELETE: if (qsel < n) queue_remove(qsel); break;
        case 'N': if (qsel < n) toggle_upnext(queue_item(qsel)); break;
        case 't': if (qsel < n) { info_track = queue_item(qsel); info_top = 0; force_full = 1; } break;
        case 'J': case 'K': qsel = queue_move(qsel, k == 'J' ? 1 : -1); break;
        case 27: case 'q': case 'u': queue_open = 0; force_full = 1; break;
        case ' ': case 'p': case 'n': case 'b': case '-': case '_': case '+': case '=':
        case 's': case 'r': case 'Q': case 3:
            common_key(k); break;
    }
}

static void reader_key(int k) {
    switch (k) {
        case KEY_UP: case 'k': reader_scroll(-1); break;
        case KEY_DOWN: case 'j': reader_scroll(1); break;
        case KEY_PGUP: reader_scroll(-reader_page); break;
        case KEY_PGDN: reader_scroll(reader_page); break;
        case KEY_HOME: case 'g': reader_top = 0; break;
        case KEY_END: case 'G': reader_top = reader_count; break;
        case 27: case 'L': case 'l': reader_open = 0; force_full = 1; break;
        case KEY_LEFT: seek(-seek_step); break;
        case KEY_RIGHT: seek(seek_step); break;
        case ' ': case 'p': case 'n': case 'b': case '-': case '_': case '+': case '=': case 'q': case 3:
        case 's': case 'r':
            common_key(k); break;
    }
}

/* one key press, sent to whatever is on top */
static void handle_key(int k) {
    if (k < 0) return;
    if (k == KEY_PASTE && !typing_text() && !(tab == TAB_SETTINGS && editing == 1)) {
        if (kb_capture || pl_confirm || delete_target >= 0 || editing) return;
        if (guide_open) { guide_open = 0; save_settings(); }
        reader_open = 0;                             /* show what became of it */
        queue_open = 0;
        info_track = -1;
        handle_drop(paste_buf);
        force_full = 1;
        return;
    }
    if (guide_open) {
        if (k == 3 || kb_translate(k) == 'q') quit_aqua();
        else if (k == 27 || k == '\r' || k == '\n' || k == ' ' || k == '?') {
            guide_open = 0; save_settings(); force_full = 1;
        }
        return;
    }
    if (name_open) {
        if (k == 3) quit_aqua();
        else if (k == 27) name_open = 0;
        else if (k == '\r' || k == '\n') name_finish();
        else text_edit(name_buf, sizeof name_buf, &name_len, k, 0);
        return;
    }
    if (import_open) {
        if (k == 3) quit_aqua();
        else if (k == 27) import_open = 0;
        else if (k == '\r' || k == '\n') {
            char path[PATH_MAX];
            drop_plain(import_path, path, sizeof path);
            if (file_mtime(import_path)) snprintf(path, sizeof path, "%s", import_path);
            notice(import_lyrics(import_target, path) ? "Lyrics imported"
                   : "Import failed: check the path, the size, and that the song has no .lrc yet");
            import_open = 0;
        } else text_edit(import_path, sizeof import_path, &import_len, k, 1);
        return;
    }
    if (pl_confirm) {
        pl_confirm = 0;
        if (k == 'y' || k == 'Y') {
            char name[1024];
            snprintf(name, sizeof name, "%s", pls[pl_target].name);
            int playing = queue_src.tab == TAB_PLAYLISTS && queue_src.in && !strcmp(queue_src.key, name);
            if (pl_delete(pl_target)) {
                notice("Deleted the playlist %s", name);
                if (playing) { memset(&queue_src, 0, sizeof queue_src); queue_fresh(); }  /* on to all tracks */
            }
            else                      notice("Could not delete the playlist %s", name);
            refresh_lists(1);
        }
        return;
    }
    if (delete_target >= 0) {
        int track = delete_target;
        delete_target = -1;
        if (k == 'y' || k == 'Y') delete_selected(track);
        return;
    }
    if (pick_open) {
        k = kb_translate(k);
        if (move_key(k, &picksel, npls + 1, 1)) return;
        if (k == 3) quit_aqua();
        else if (k == 27 || k == 'q') pick_open = 0;
        else if (k == 'c' || ((k == '\r' || k == '\n') && picksel == npls)) name_start(NAME_NEW_PICK, "");
        else if (k == '\r' || k == '\n') pick_finish(picksel);
        return;
    }
    if (info_track >= 0) {
        int key = kb_translate(k);
        if (k == 3) quit_aqua();
        else if (k == 27 || key == 't' || key == 'q') { info_track = -1; force_full = 1; }
        else move_key(key, &info_top, info_rows >= page_size ? info_rows - page_size + 1 : 1, 1);
        return;
    }
    if (queue_search) {
        int offsets = nqueue_matches >= page_size ? nqueue_matches - page_size + 1 : 1;
        if (k == 3) quit_aqua();
        else if (k == 27) { queue_search = 0; force_full = 1; }
        else if (k == '\r' || k == '\n') {
            if (nqueue_matches) {
                int added = append_queue_matches();
                queue_open = 0; queue_search = 0; force_full = 1;
                notice("Added %d track%s to the queue", added, added == 1 ? "" : "s");
            }
        } else if (!move_key(k, &queue_search_top, offsets, 0) && text_edit(queue_query, sizeof queue_query, &queue_query_len, k, 0)) {
            queue_search_top = 0;
            find_queue_matches();
        }
        return;
    }
    if (queue_open) { queue_key(kb_translate(k)); return; }
    if (reader_open && has_lyrics()) { reader_key(kb_translate(k)); return; }
    if (kb_open) { keybinds_key(k); return; }
    if (searching) { search_key(k); return; }
    if (tab == TAB_SETTINGS && editing) {
        if (editing == 1) color_key(k);
        else if (k == 3) quit_aqua();
        else if (k == 27) editing = 0;
        else if (k == '\r' || k == '\n') { editing = 0; folder_typed(); }
        else text_edit(pbuf, sizeof pbuf, &plen, k, 1);
        return;
    }
    /* a custom key stands in for the action's built-in key; never while the
     * user is typing text */
    k = kb_translate(k);
    if (tab == TAB_SETTINGS) { if (mf_open) folders_key(k); else settings_key(k); }
    else if (tab == TAB_SCOPE) scope_key(k);
    else if (on_album_list()) album_list_key(k);
    else track_list_key(k);
}

/* the longest the loop may sleep when no key arrives */
static int idle_ms(int probing, int animating) {
    if (animating) return PLAT_SCOPE_MS;
    if (probing || lyric_probe.busy) return 10;
    if (volume_waiting() || (cur >= 0 && lyric_timed && !paused)) return 30;
#ifdef _WIN32
    /* fades and audio-session retries need a steady tick; otherwise only the
     * clock and the media keys are waiting */
    double dur = cur >= 0 ? tracks[cur].dur : 0;
    if (vol_sync || fade_in_active || tail_h ||
        (cur >= 0 && !paused && xfade > 0 && dur > 0 && dur - elapsed() < xfade + 0.5))
        return PLAT_MAX_IDLE_MS;
    return 100;
#else
    return PLAT_MAX_IDLE_MS;
#endif
}

/* decide what this run plays: the saved folders, or the ones given on the
 * command line (see "music folders") */
static void startup_folders(char **dirs, int ndirs, int only_files) {
    char path[PATH_MAX];
    int saved = nfolders;
    for (int i = 0; i < nfolders; i++) {
        char *p = folders[i].path;
        size_t n = strlen(p);
        while (n > 1 && IS_SEP(p[n - 1])) p[--n] = '\0';
    }
    if (ndirs) snprintf(launch_arg, sizeof launch_arg, "%s", dirs[0]);
    if (saved && (!ndirs || (ndirs == 1 && !strcmp(launch_arg, music_from)))) {
        for (int i = 0; i < nfolders; i++) folders[i].loaded = 1;
        library_scan();
        int found = 0;
        for (int i = 0; i < nfolders; i++) found += folders[i].count;
        for (int i = 0; i < nfolders; i++)
            if (folders[i].missing) notice("Music folder not found: %s", folders[i].path);
        if (found || only_files) return;
    } else folders_override = saved > 0 || ndirs > 1;
    /* no saved list, or nothing in it is there: the folder aqua was started on */
    for (int i = 0; i < (ndirs ? ndirs : !only_files); i++) {
        if (!folder_path(ndirs ? dirs[i] : ".", path)) continue;
        int at = -1;
        for (int k = 0; k < nfolders; k++) if (path_eq(folders[k].path, path)) at = k;
        if (at < 0) { if (!folder_put(path)) break; at = nfolders - 1; }
        folders[at].loaded = 1;
    }
    library_scan();
}

int main(int argc, char **argv) {
#ifdef _WIN32
    /* the arguments in UTF-8: argv has already lost what the code page lacks */
    WCHAR **wide = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (wide) {
        argv = xmalloc((size_t)(argc + 1) * sizeof *argv);
        for (int i = 0; i < argc; i++) {
            argv[i] = xmalloc(PATH_MAX);
            if (!wide_to_utf8(wide[i], argv[i], PATH_MAX)) argv[i][0] = '\0';
        }
        LocalFree(wide);
    }
#endif
    /* folders to play, and files to add (dropped onto aqua's icon, or "Open with") */
    int ndirs = 0, nfiles = 0;
    char **dirs = xmalloc((size_t)(argc + 1) * sizeof *dirs), **files = xmalloc((size_t)(argc + 1) * sizeof *files);
    for (int i = 1; i < argc; i++) {
        if (is_dir(argv[i])) dirs[ndirs++] = argv[i];
        else if (file_mtime(argv[i])) files[nfiles++] = argv[i];
        else { fprintf(stderr, "aqua: no such file or folder: %s\n", argv[i]); return 1; }
    }

    platform_init();
    init_cache_path();
    kb_defaults();
    load_settings();                     /* first: it may name the music folders */
    settings_rows();
    startup_folders(dirs, ndirs, nfiles && !ndirs);
    added_load();
    pl_load_all();
    recent_load();
    library_meta();

    srand((unsigned)time(NULL) ^ (unsigned)(now_sec() * 1e6));
    rebuild_view();   /* initial view = all tracks; also builds the queue */
    build_albums();   /* album list for the Albums tab */
    if (start_tab != TAB_TRACKS) switch_tab(start_tab);   /* Settings: Start on tab */

    volume_init();
    media_keys_init();
    term_raw();
    printf("\033[?7l\033[2J");
    fflush(stdout);

    int last = last_path[0] ? path_find(last_path) : -1;
    if (nfiles) {
        if (tab != TAB_TRACKS) switch_tab(TAB_TRACKS);
        int first = drop_paths(files, nfiles);
        if (first >= 0 && select_in_view(first)) play_selected();
    } else if (last >= 0 && select_in_view(last) && last_pos > 5 && tab == TAB_TRACKS) {
        char name[1024], at[16];
        fmt_time(last_pos, at, sizeof at);
        notice("Press space to pick up where you left off: %s at %s", disp_title(&tracks[last], name, sizeof name), at);
    }
    free(dirs); free(files);

    draw();
    double last_draw = 0;

    while (running && !g_stop && !instance_quit_requested()) {
        media_keys_poll();
        /* reap a naturally-finished track -> advance */
        int finished = child_finished();
        sleep_tick(finished, now_sec());
        crossfade_tick();

        volume_tick();   /* live-volume retries, debounced restarts, fades */
        lyrics_tick();

        int scoping = (tab == TAB_SCOPE);
        if (scoping) scope_pump();
        int moving = scoping && cur >= 0 && !paused;   /* the scope is animating */

        /* Tags are read a few files at a time in the background, so the UI is
         * responsive immediately even with thousands of new tracks. */
        int probing = probe_tick();

        if (wait_key(idle_ms(probing, moving))) {
            handle_key(read_key());
            draw();
            last_draw = now_sec();
            continue;   /* respond to the next key immediately */
        }

        /* throttle redraws to ~10/sec so probing/progress stay smooth; the
         * oscilloscope runs at its own frame rate while a track is moving */
        double t = now_sec();
        if (t - last_draw >= (moving ? 1.0 / sc_fps : cur>=0 && lyric_timed && !paused ? 1.0/30 : 0.1)) { draw(); last_draw = t; }
    }

    if (cur >= 0) {                      /* offer to resume here next time */
        snprintf(last_path, sizeof last_path, "%s", tracks[cur].path);
        last_pos = elapsed();
    }
    if (!guide_open) save_settings();    /* no settings file yet = the guide is still to be read */
    stop_child();
    scope_stop();
    for (int i = 0; i < PROBE_JOBS; i++) { probe_cancel(&probes[i]); free(probes[i].out); }
    probe_cancel(&lyric_probe);
    if (probe_unsaved) save_cache();     /* persist anything probed this session */
    media_keys_release();
    term_restore();
    platform_release();
    return 0;                            /* the library itself goes with the process */
}
