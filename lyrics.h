/* Lyrics for the loaded track. Cue text points into lyric_data. */
#define LYRIC_BYTES (512 * 1024)
#define LYRIC_LINES 8192
typedef struct { double time; char *text; int order; } LyricCue;
static char *lyric_data;
static LyricCue *cues;
static int cue_count, lyric_timed, plain_line;

static char *timestamp(char *p, double *value) {
    if (*p++ != '[' || !isdigit((unsigned char)*p)) return NULL;
    unsigned minutes = 0;
    while (isdigit((unsigned char)*p)) {
        if (minutes > 99999) return NULL;
        minutes = minutes * 10 + (*p++ - '0');
    }
    if (*p++ != ':' || !isdigit((unsigned char)p[0]) || !isdigit((unsigned char)p[1])) return NULL;
    int sec = (p[0]-'0')*10 + p[1]-'0';
    if (sec >= 60) return NULL;
    p += 2;
    double fraction = 0;
    if (*p == '.' || *p == ':') {
        p++;
        if (!isdigit((unsigned char)*p)) return NULL;
        for (double scale = .1; isdigit((unsigned char)*p); scale *= .1)
            fraction += (*p++ - '0') * scale;
    }
    if (*p != ']') return NULL;
    *value = minutes * 60 + sec + fraction;
    return p + 1;
}

static int cue_compare(const void *a, const void *b) {
    const LyricCue *x = a, *y = b;
    if (x->time != y->time) return x->time < y->time ? -1 : 1;
    return x->order - y->order;
}

static void parse_lyrics(char *p, int allow_plain) {
    double offset = 0;
    int nonempty = 0;
    cue_count = lyric_timed = plain_line = 0;
    if (!strncmp(p, "\xef\xbb\xbf", 3)) p += 3;
    while (*p && cue_count < LYRIC_LINES) {
        char *line = p;
        p += strcspn(p, "\r\n");
        while (*p == '\r' || *p == '\n') *p++ = 0;
        while (*line == ' ' || *line == '\t') line++;
        if (!strncasecmp(line, "[offset:", 8)) {
            char *end;
            long ms = strtol(line + 8, &end, 10);
            if (*end == ']') offset = ms / 1000.;
            continue;
        }
        double when;
        char *next;
        int first = cue_count;
        while (cue_count < LYRIC_LINES && (next = timestamp(line, &when))) {
            cues[cue_count] = (LyricCue){when, NULL, cue_count};
            cue_count++;
            line = next;
        }
        for (char *s = line; *s; s++)
            if ((unsigned char)*s < 32 || *s == 127) *s = ' ';
        if (cue_count > first) {
            for (int i = first; i < cue_count; i++) cues[i].text = line;
            if (*line) nonempty = 1;
        } else if (allow_plain && *line && !(*line == '[' && strchr(line, ':') && strchr(line, ']'))) {
            cues[cue_count] = (LyricCue){-1, line, cue_count};
            cue_count++;
        }
    }
    if (nonempty) {
        int kept = 0;
        for (int i = 0; i < cue_count; i++)
            if (cues[i].time >= 0) cues[kept++] = cues[i];
        cue_count = kept;
        lyric_timed = 1;
        qsort(cues, cue_count, sizeof *cues, cue_compare);
        for (int i = 0; i < cue_count; i++) cues[i].time -= offset;
    } else if (!allow_plain) cue_count = 0;
}

static int cue_at(double seconds) {
    if (!cue_count) return -1;
    if (!lyric_timed) return plain_line;
    int lo = 0, hi = cue_count;
    while (lo < hi) {
        int mid = lo + (hi-lo)/2;
        if (cues[mid].time <= seconds) lo = mid + 1;
        else hi = mid;
    }
    return lo - 1;
}

/* ffprobe's flat writer quotes values and escapes newlines and backslashes. */
static void read_lyric_tags(char *flat) {
    for (char *line = flat; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *eq = strchr(line, '=');
        if (eq && eq[1] == '"') {
            *eq = 0;
            char *key = strrchr(line, '.');
            if (key && (!strncasecmp(key+1,"lyrics",6) || !strcasecmp(key+1,"unsyncedlyrics") || !strcasecmp(key+1,"syncedlyrics"))) {
                char *out = lyric_data;
                char *s = eq+2;
                while (*s && *s != '"') {
                    if (*s == '\\' && s[1]) {
                        s++;
                        *out++ = *s == 'n' ? '\n' : *s == 'r' ? '\r' : *s == 't' ? ' ' : *s;
                        s++;
                    } else *out++ = *s++;
                }
                *out = 0;
                if (*s == '"' && out != lyric_data) {
                    parse_lyrics(lyric_data, 1);
                    if (cue_count) return;
                }
            }
        }
        line = next;
    }
}
