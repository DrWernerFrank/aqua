#define main aqua_main
#include "../aqua.c"
#undef main

int main(void) {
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
    return 0;
}
