/* Independent, non-activating desktop window. Transparent pixels pass clicks
 * through; Windows handles dragging the text like a title bar. */
static HWND island;
static HFONT island_font;
static WCHAR island_text[4096];
static int island_step;

static LRESULT CALLBACK island_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTCAPTION;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(w,msg,wp,lp);
}

static int island_create(void) {
    WNDCLASSW cls = {0};
    cls.lpfnWndProc = island_proc;
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpszClassName = L"AquaLyricIsland";
    cls.hCursor = LoadCursor(NULL, IDC_SIZEALL);
    RegisterClassW(&cls);
    POINT cursor;
    GetCursorPos(&cursor);
    MONITORINFO monitor = { .cbSize = sizeof monitor };
    if (!GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &monitor)) return 0;
    RECT area = monitor.rcWork;
    int width = area.right - area.left;
    if (width > 800) width = 800;
    island = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        cls.lpszClassName, L"Aqua lyrics", WS_POPUP, (area.right+area.left-width)/2,
        area.bottom-160, width, 132, NULL, NULL, cls.hInstance, NULL);
    if (!island) return 0;
    island_font = CreateFontW(-34,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,
                              ANTIALIASED_QUALITY,0,L"Segoe UI");
    return 1;
}

static int island_present(const WCHAR *text, int step) {
    RECT rect;
    GetClientRect(island,&rect);
    SIZE size = {rect.right, rect.bottom};
    BITMAPINFO info = {0};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size.cx;
    info.bmiHeader.biHeight = -size.cy;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(NULL);
    DWORD *pixels = NULL;
    HBITMAP bmp = CreateDIBSection(dc,&info,DIB_RGB_COLORS,(void **)&pixels,NULL,0);
    if (!dc || !bmp) { if (bmp) DeleteObject(bmp); if (dc) DeleteDC(dc); return 0; }
    HGDIOBJ old = SelectObject(dc,bmp);
    HGDIOBJ oldfont = SelectObject(dc,island_font);
    size_t count = (size_t)size.cx * size.cy;
    memset(pixels,0,count*sizeof *pixels);
    SetBkMode(dc,TRANSPARENT);
    rect.top = 4+step;
    rect.left = 4;
    rect.right -= 4;
    UINT flags = DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS;
    SetTextColor(dc,RGB(64,64,64));
    for (int dx=-2; dx<=2; dx+=2) {
        for (int dy=-2; dy<=2; dy+=2) {
            RECT stroke = rect;
            OffsetRect(&stroke,dx,dy);
            DrawTextW(dc,text,-1,&stroke,flags);
        }
    }
    SetTextColor(dc,RGB(255,255,255));
    DrawTextW(dc,text,-1,&rect,flags);
    GdiFlush();
    for (size_t i=0; i<count; i++) {
        unsigned mask = pixels[i] & 255;
        if (!mask) continue;
        unsigned alpha = mask < 64 ? mask*3 : 192+(mask-64)/3;
        unsigned tint = mask < 64 ? 0 : (mask-64)*255/191;
        unsigned r = (22+158*tint/255)*alpha/255;
        unsigned g = (26+222*tint/255)*alpha/255;
        unsigned b = (30+209*tint/255)*alpha/255;
        pixels[i] = alpha<<24 | r<<16 | g<<8 | b;
    }
    POINT origin = {0,0};
    BLENDFUNCTION blend = {AC_SRC_OVER,0,255,AC_SRC_ALPHA};
    BOOL ok = UpdateLayeredWindow(island,NULL,NULL,&size,dc,&origin,0,&blend,ULW_ALPHA);
    SelectObject(dc,oldfont);
    SelectObject(dc,old);
    DeleteObject(bmp);
    DeleteDC(dc);
    return ok;
}

static void update_island(const char *text, int step) {
    if (!text || !*text) {
        if (island && IsWindowVisible(island)) ShowWindow(island, SW_HIDE);
        return;
    }
    if (!island && !island_create()) return;
    WCHAR value[4096];
    int bytes = (int)strlen(text);
    if (bytes > 4094) {
        bytes = 4094;
        while (((unsigned char)text[bytes] & 0xc0) == 0x80) bytes--;
    }
    int n = MultiByteToWideChar(CP_UTF8,0,text,bytes,value,4095);
    value[n] = 0;
    if (IsWindowVisible(island) && step == island_step && !wcscmp(value,island_text)) return;
    if (island_present(value,step)) {
        wcscpy(island_text,value);
        island_step = step;
        SetWindowPos(island, HWND_TOPMOST,0,0,0,0,SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    }
}
