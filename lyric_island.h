/* Color-keyed tool window. Only the painted glyphs receive mouse input. */
static HWND island;
static WCHAR island_text[4096];
static int island_step, island_dragging;
static POINT island_grip;
static HFONT island_font;

static LRESULT CALLBACK island_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_LBUTTONDOWN:
        GetCursorPos(&island_grip);
        RECT bounds;
        GetWindowRect(w, &bounds);
        island_grip.x -= bounds.left;
        island_grip.y -= bounds.top;
        island_dragging = 1;
        SetCapture(w);
        return 0;
    case WM_MOUSEMOVE:
        if (island_dragging) {
            POINT p;
            GetCursorPos(&p);
            SetWindowPos(w, NULL, p.x-island_grip.x, p.y-island_grip.y, 0, 0,
                         SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    case WM_LBUTTONUP: ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: island_dragging = 0; return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        RECT rect;
        GetClientRect(w, &rect);
        FillRect(dc, &rect, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(dc, TRANSPARENT);
        HGDIOBJ old = SelectObject(dc, island_font);
        rect.top += island_step;
        UINT flags = DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS;
        OffsetRect(&rect, 1, 2);
        SetTextColor(dc, RGB(32,36,40));
        DrawTextW(dc, island_text, -1, &rect, flags);
        OffsetRect(&rect, -1, -2);
        SetTextColor(dc, RGB(160,245,237));
        DrawTextW(dc, island_text, -1, &rect, flags);
        SelectObject(dc, old);
        EndPaint(w, &ps);
        return 0;
    }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static void update_island(const char *text, int step) {
    if (!text || !*text) {
        if (island && IsWindowVisible(island)) ShowWindow(island, SW_HIDE);
        return;
    }
    if (!island) {
        WNDCLASSW cls = {0};
        cls.lpfnWndProc = island_proc;
        cls.hInstance = GetModuleHandleW(NULL);
        cls.lpszClassName = L"AquaLyricIsland";
        cls.hCursor = LoadCursor(NULL, IDC_SIZEALL);
        RegisterClassW(&cls);
        RECT area;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
        int width = area.right-area.left;
        if (width > 880) width = 880;
        island = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            cls.lpszClassName, L"Aqua lyrics", WS_POPUP, (area.right+area.left-width)/2,
            area.bottom-150, width, 110, NULL, NULL, cls.hInstance, NULL);
        if (!island) return;
        island_font = CreateFontW(-30,0,0,0,FW_SEMIBOLD,0,0,0,DEFAULT_CHARSET,0,0,
                                  ANTIALIASED_QUALITY,0,L"Segoe UI");
        SetLayeredWindowAttributes(island, RGB(0,0,0), 255, LWA_COLORKEY);
    }
    WCHAR value[4096];
    int bytes = (int)strlen(text);
    if (bytes > 4094) {
        bytes = 4094;
        while (((unsigned char)text[bytes] & 0xc0) == 0x80) bytes--;
    }
    int n = MultiByteToWideChar(CP_UTF8,0,text,bytes,value,4095);
    value[n] = 0;
    if (!IsWindowVisible(island) || wcscmp(value,island_text) || step != island_step) {
        wcscpy(island_text,value);
        island_step = step;
        ShowWindow(island, SW_SHOWNOACTIVATE);
        InvalidateRect(island,NULL,FALSE);
        UpdateWindow(island);
    }
}
