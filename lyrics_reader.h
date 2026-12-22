/* Cache byte ranges for visual rows so paging never reparses a long tag. */
typedef struct { const char *start; size_t bytes; } ReaderRow;
static ReaderRow *reader_rows;
static int reader_count, reader_capacity, reader_width, reader_page, reader_top;

static void reader_add(const char *start, size_t bytes) {
    if (reader_count == reader_capacity) {
        int capacity = reader_capacity ? reader_capacity * 2 : 128;
        ReaderRow *rows = realloc(reader_rows, (size_t)capacity * sizeof *rows);
        if (!rows) { perror("lyrics"); exit(1); }
        reader_rows = rows;
        reader_capacity = capacity;
    }
    reader_rows[reader_count++] = (ReaderRow){start, bytes};
}

/* terminal cells one character takes: 2 for CJK and emoji */
static int char_cells(unsigned cp) {
    return (cp >= 0x1100 && (cp <= 0x115f || (cp >= 0x2e80 && cp <= 0xa4cf)
        || (cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0xf900 && cp <= 0xfaff)
        || (cp >= 0xff01 && cp <= 0xff60) || cp >= 0x1f300)) ? 2 : 1;
}

static void reader_layout(int width) {
    if (width < 1) width = 1;
    if (width == reader_width) return;
    reader_width = width;
    reader_count = 0;
    const char *s = lyric_data;
    for (;;) {
        const char *start = s, *boundary = NULL;
        int cells = 0;
        while (*s && *s != '\n' && *s != '\r') {
            unsigned c = (unsigned char)*s;
            int n = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 ? 2 : 1;
            unsigned cp = n == 1 ? c : c & (0x7f >> n);
            int i = 1;
            while (i < n && ((unsigned char)s[i] & 0xc0) == 0x80)
                cp = (cp << 6) | (s[i++] & 63);
            int advance = char_cells(cp);
            if (cells && cells + advance > width) {
                if (boundary) s = boundary;
                break;
            }
            cells += advance;
            s += i;
            if (c == ' ') boundary = s;
        }
        reader_add(start, (size_t)(s-start));
        if (!*s) break;
        if (*s == '\r') { s++; if (*s == '\n') s++; }
        else if (*s == '\n') s++;
    }
}

static void reader_scroll(int delta) {
    reader_top += delta;
    if (reader_top > reader_count-reader_page) reader_top = reader_count-reader_page;
    if (reader_top < 0) reader_top = 0;
}
