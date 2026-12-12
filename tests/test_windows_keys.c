#define main aqua_main
#include "../aqua.c"
#undef main

int main(int argc, char **argv) {
    KEY_EVENT_RECORD key = {0};
    key.wVirtualScanCode = 0x31;
    key.wVirtualKeyCode = 'N';

    key.uChar.UnicodeChar = 'n';
    if (key_from_event(&key) != 'n') return 1;
    key.dwControlKeyState = CAPSLOCK_ON;
    key.uChar.UnicodeChar = 'N';
    if (key_from_event(&key) != 'n') return 2;
    key.dwControlKeyState = CAPSLOCK_ON | SHIFT_PRESSED;
    key.uChar.UnicodeChar = 'n';
    if (key_from_event(&key) != 'N') return 3;
    key.uChar.UnicodeChar = 0x0646;
    if (key_from_event(&key) != 'N') return 4;
    key.dwControlKeyState = CAPSLOCK_ON;
    if (key_from_event(&key) != 'n') return 5;
    key.uChar.UnicodeChar = '1';
    if (key_from_event(&key) != '1') return 6;
    key.wVirtualKeyCode = VK_UP;
    if (key_from_event(&key) != KEY_UP) return 7;
    key.wVirtualKeyCode = VK_DELETE;
    if (key_from_event(&key) != KEY_DELETE) return 8;
    kb_defaults();
    kbsel = KB_LYRICS;
    kb_assign('z');
    if (kb_translate('z') != 'l') return 9;
    kbsel = KB_IMPORT;
    kb_assign('x');
    if (kb_translate('x') != 'i') return 10;
    char directory[MAX_PATH], unique[MAX_PATH], song[MAX_PATH + 32], source[MAX_PATH + 32], sidecar[MAX_PATH + 32];
    if (!GetTempPathA(MAX_PATH, directory) || !GetTempFileNameA(directory, "aqt", 0, unique)) return 11;
    if (!DeleteFileA(unique) || !CreateDirectoryA(unique, NULL)) return 12;
    snprintf(song, sizeof song, "%s\\song.mp3", unique);
    snprintf(source, sizeof source, "%s\\source.lrc", unique);
    snprintf(sidecar, sizeof sidecar, "%s\\song.lrc", unique);
    FILE *file = fopen(source, "wb");
    if (!file) return 13;
    fputs("[00:01]hello\n", file);
    fclose(file);
    Track track = {0};
    track.path = song;
    tracks = &track;
    ntracks = 1;
    if (!import_lyrics(0, source) || import_lyrics(0, source)) return 14;
    file = fopen(sidecar, "rb");
    if (!file) return 15;
    char content[32] = {0};
    fread(content, 1, sizeof content - 1, file);
    fclose(file);
    if (strcmp(content, "[00:01]hello\n")) return 16;
    DeleteFileA(sidecar);
    DeleteFileA(source);
    RemoveDirectoryA(unique);
    if (argc > 1) {
        char *flat = calloc(LYRIC_BYTES + 1, 1);
        lyric_data = malloc(LYRIC_BYTES + 1);
        cues = malloc(LYRIC_LINES * sizeof *cues);
        if (!flat || !lyric_data || !cues) return 17;
        track.path = argv[1];
        if (!probe_track(&track, flat)) return 18;
        read_lyric_tags(flat);
        if (!lyric_timed || !cue_count) return 19;
        free(flat);
        free(lyric_data);
        free(cues);
        free(word_marks);
    }
    return 0;
}
