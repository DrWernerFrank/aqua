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
    /* dropped files are typed into the console: what counts as one */
    if (path_start(L"C:\\M", 4) != 1 || path_start(L"\"D:\\", 4) != 1 || path_start(L"\\\\nas", 5) != 1) return 20;
    if (path_start(L"C", 1) != -1 || path_start(L"\"", 1) != -1 || path_start(L"file:/", 6) != -1) return 21;
    if (path_start(L"n", 1) != -1 || path_start(L"nn", 2) != 0 || path_start(L"/x", 2) != 0 || path_start(L"C:x", 3) != 0) return 22;
    /* characters the keyboard layout lacks come with the release of Alt */
    INPUT_RECORD event = {0};
    event.EventType = KEY_EVENT;
    event.Event.KeyEvent.wVirtualKeyCode = VK_MENU;
    event.Event.KeyEvent.uChar.UnicodeChar = 0x2014;
    if (event_char(&event) != 0x2014) return 23;
    event.Event.KeyEvent.wVirtualKeyCode = 'A';
    if (event_char(&event)) return 24;
    /* a name or a search takes Persian letters as they are */
    searching = 1;
    key.wVirtualKeyCode = 'N';
    key.uChar.UnicodeChar = 0x0646;
    if (key_from_event(&key) != KEY_TEXT || strcmp(key_utf8, "\xD9\x86")) return 25;
    searching = 0;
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
        Probe probe = {0};
        if (!probe_start(&probe, argv[1], 1)) return 18;
        while (!probe_poll(&probe)) Sleep(5);
        memcpy(flat, probe.out, probe.len + 1);
        read_lyric_tags(flat);
        if (!lyric_timed || !cue_count) return 19;
        free(flat);
        free(lyric_data);
        free(cues);
        free(word_marks);
    }
    return 0;
}
