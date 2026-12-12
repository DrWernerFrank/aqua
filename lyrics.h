/* Lyrics for the loaded track. Cue text points into lyric_data. */
#define LYRIC_BYTES (512 * 1024)
#define LYRIC_LINES 8192
typedef struct { double time; char *text; int order, letters, marks, nmarks; } LyricCue;
static char *lyric_data;
static LyricCue *cues;
static int cue_count, lyric_timed, metadata_lyrics, reader_open;

static char *timestamp(char *p, double *value) {
    char close = *p == '<' ? '>' : ']';
    if ((*p != '[' && *p != '<') || !isdigit((unsigned char)*++p)) return NULL;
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
    if (*p != close) return NULL;
    *value = minutes * 60 + sec + fraction;
    return p + 1;
}

typedef struct { double delay; int letter; } WordMark;
static WordMark *word_marks;
static int mark_count, mark_capacity;

static void lyric_words(LyricCue *cue) {
    char *in = cue->text, *out = in;
    cue->marks = mark_count;
    while (*in) {
        double when;
        char *next = *in == '<' ? timestamp(in, &when) : NULL;
        if (next) {
            double delay = when-cue->time;
            if (delay >= 0 && (!cue->nmarks || delay >= word_marks[mark_count-1].delay)) {
                if (mark_count == mark_capacity) {
                    int cap = mark_capacity ? mark_capacity*2 : 128;
                    WordMark *p = realloc(word_marks,cap*sizeof *p);
                    if (!p) { perror("lyrics"); exit(1); }
                    word_marks = p;
                    mark_capacity = cap;
                }
                word_marks[mark_count++] = (WordMark){delay,cue->letters};
                cue->nmarks++;
            }
            in = next;
        } else {
            if (((unsigned char)*in & 0xc0) != 0x80) cue->letters++;
            *out++ = *in++;
        }
    }
    *out = 0;
}

static double sung_letters(int index, double seconds, double duration) {
    if (index < 0) return 0;
    LyricCue *cue = &cues[index];
    double pos = seconds-cue->time;
    double end = index+1 < cue_count ? cues[index+1].time : duration;
    double from = 0, to = end-cue->time;
    int first = 0, last = cue->letters;
    for (int i=0; i<cue->nmarks; i++) {
        WordMark mark = word_marks[cue->marks+i];
        if (mark.delay > pos) { to = mark.delay; last = mark.letter; break; }
        first = mark.letter;
        from = mark.delay;
    }
    if (to <= from) to = from+4;
    if (pos <= from) return first;
    if (pos >= to) return last;
    return first + (last-first)*(pos-from)/(to-from);
}


static int cue_compare(const void *a, const void *b) {
    const LyricCue *x = a, *y = b;
    if (x->time != y->time) return x->time < y->time ? -1 : 1;
    return x->order - y->order;
}

static void parse_lyrics(char *p) {
    mark_count = 0;
    double offset = 0;
    int nonempty = 0;
    cue_count = lyric_timed = 0;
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
        while (cue_count < LYRIC_LINES && *line == '[' && (next = timestamp(line, &when))) {
            cues[cue_count] = (LyricCue){.time=when, .order=cue_count};
            cue_count++;
            line = next;
        }
        for (char *s = line; *s; s++)
            if ((unsigned char)*s < 32 || *s == 127) *s = ' ';
        if (cue_count > first) {
            cues[first].text = line;
            lyric_words(&cues[first]);
            for (int i = first+1; i < cue_count; i++) {
                cues[i].text = line;
                cues[i].letters = cues[first].letters;
                cues[i].marks = cues[first].marks;
                cues[i].nmarks = cues[first].nmarks;
            }
            if (*line) nonempty = 1;

        }
    }
    if (nonempty) {
        lyric_timed = 1;
        qsort(cues, cue_count, sizeof *cues, cue_compare);
        for (int i = 0; i < cue_count; i++) cues[i].time -= offset;
    } else cue_count = 0;
}

static int cue_at(double seconds) {
    if (!cue_count) return -1;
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
    char *fallback = NULL;
    cue_count = lyric_timed = metadata_lyrics = 0;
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
                        *out++ = *s == 'n' ? '\n' : *s == 'r' ? '\r' : *s == 't' ? '\t' : *s;
                        s++;
                    } else *out++ = *s++;
                }
                *out = 0;
                if (*s == '"' && out != lyric_data) {
                    for (char *c = lyric_data; *c; c++)
                        if (((unsigned char)*c < 32 && *c != '\r' && *c != '\n' && *c != '\t') || *c == 127) *c = ' ';
                    char *original = malloc((size_t)(out - lyric_data) + 1);
                    if (!original) { perror("lyrics"); exit(1); }
                    strcpy(original, lyric_data);
                    parse_lyrics(lyric_data);
                    if (cue_count) {
                        free(original);
                        free(fallback);
                        reader_open = 0;
                        return;
                    }
                    if (!fallback) fallback = original;
                    else free(original);
                }
            }
        }
        line = next;
    }
    if (fallback) {
        strcpy(lyric_data, fallback);
        metadata_lyrics = 1;
        reader_open = 0;
        free(fallback);
    }
}
