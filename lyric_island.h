/* Independent, non-activating desktop window. Transparent pixels pass clicks
 * through; Windows handles dragging the text like a title bar. */
static HWND island;
static HFONT island_font;
static WCHAR island_text[4096];
static int island_step;

enum { IS_EDIT = WM_APP+90, IS_MENU, IS_SCALE, IS_LOCK };
enum { MENU_EDIT=1, MENU_SMALL, MENU_LARGE, MENU_HIDE, MENU_REMOVE, MENU_FONT=10 };
static const WCHAR *const island_faces[] = {L"Consolas",L"Cascadia Mono",L"Lucida Console",L"Segoe UI",L"Georgia"};
static HHOOK island_mouse;
static RECT island_content;
static int island_edit, island_menu, island_hidden, island_dirty = 1;
static POINT island_drag;
static int island_dragging;

/* Locked text is truly click-through. Recognize intentional gestures only in
 * its small text bounds; other mouse input continues to the target window. */
static LRESULT CALLBACK island_gestures(int code, WPARAM msg, LPARAM lp) {
    static DWORD last_down;
    static POINT last_point;
    static int eat_left, eat_right;
    if (code == HC_ACTION && !island_menu && island && IsWindowVisible(island)) {
        MSLLHOOKSTRUCT *mouse = (MSLLHOOKSTRUCT *)lp;
        RECT bounds;
        GetWindowRect(island,&bounds);
        RECT text = island_content;
        OffsetRect(&text,bounds.left,bounds.top);
        int inside = PtInRect(&text,mouse->pt);
        if (msg == WM_LBUTTONDOWN) {
            if (inside && last_down && mouse->time-last_down <= GetDoubleClickTime()
                && abs(mouse->pt.x-last_point.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
                && abs(mouse->pt.y-last_point.y) <= GetSystemMetrics(SM_CYDOUBLECLK)) {
                last_down = 0;
                eat_left = 1;
                PostMessageW(island,IS_EDIT,0,0);
                return 1;
            }
            last_down = inside ? mouse->time : 0;
            last_point = mouse->pt;
        }
        if (msg == WM_LBUTTONUP && eat_left) { eat_left = 0; return 1; }
        if ((msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN)
            && !inside && island_edit) PostMessageW(island,IS_LOCK,0,0);
        if (inside && msg == WM_RBUTTONDOWN) { eat_right = 1; return 1; }
        if (msg == WM_RBUTTONUP && eat_right) {
            eat_right = 0;
            PostMessageW(island,IS_MENU,0,MAKELPARAM(mouse->pt.x,mouse->pt.y));
            return 1;
        }
        if (inside && island_edit && msg == WM_MOUSEWHEEL) {
            PostMessageW(island,IS_SCALE,(SHORT)HIWORD(mouse->mouseData)>0 ? 1 : 0,0);
            return 1;
        }
    }
    return CallNextHookEx(NULL,code,msg,lp);
}

static void island_edit_mode(int edit) {
    island_edit = edit;
    LONG_PTR ex = GetWindowLongPtrW(island,GWL_EXSTYLE);
    SetWindowLongPtrW(island,GWL_EXSTYLE,edit ? ex & ~WS_EX_TRANSPARENT : ex | WS_EX_TRANSPARENT);
    island_dirty = 1;
}

static void island_hide(void) {
    if (!island) return;
    if (island_mouse) { UnhookWindowsHookEx(island_mouse); island_mouse = NULL; }
    if (IsWindowVisible(island)) {
        island_edit_mode(0);
        ShowWindow(island,SW_HIDE);
    }
}

static void island_style(int size, int face) {
    if (size < 9) size = 9;
    if (size > 60) size = 60;
    HFONT font = CreateFontW(-size,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,
                             ANTIALIASED_QUALITY,0,island_faces[face]);
    if (!font) return;
    if (island_font) DeleteObject(island_font);
    island_font = font;
    island_size = size;
    island_face = face;
    island_dirty = 1;
}

static void island_popup(HWND w, POINT point) {
    HMENU menu = CreatePopupMenu(), fonts = CreatePopupMenu(), sizes = CreatePopupMenu();
    AppendMenuW(menu,MF_STRING,MENU_EDIT,island_edit ? L"Lock position" : L"Move or resize");
    AppendMenuW(sizes,MF_STRING,MENU_SMALL,L"Smaller");
    AppendMenuW(sizes,MF_STRING,MENU_LARGE,L"Larger");
    AppendMenuW(menu,MF_POPUP,(UINT_PTR)sizes,L"Resize");
    for (int i=0; i<(int)_countof(island_faces); i++)
        AppendMenuW(fonts,MF_STRING | (i==island_face ? MF_CHECKED : 0),MENU_FONT+i,island_faces[i]);
    AppendMenuW(menu,MF_POPUP,(UINT_PTR)fonts,L"Font");
    AppendMenuW(menu,MF_SEPARATOR,0,NULL);
    AppendMenuW(menu,MF_STRING,MENU_HIDE,L"Hide for this song");
    AppendMenuW(menu,MF_STRING,MENU_REMOVE,L"Remove until restored");
    island_menu = 1;
    SetForegroundWindow(w);
    int choice = TrackPopupMenu(menu,TPM_RETURNCMD | TPM_RIGHTBUTTON,point.x,point.y,0,w,NULL);
    DestroyMenu(menu);
    island_menu = 0;
    if (choice == MENU_EDIT) island_edit_mode(!island_edit);
    if (choice == MENU_SMALL || choice == MENU_LARGE) island_style(island_size+(choice==MENU_SMALL ? -2 : 2),island_face);
    if (choice >= MENU_FONT && choice < MENU_FONT+(int)_countof(island_faces)) island_style(island_size,choice-MENU_FONT);
    if (choice == MENU_HIDE) island_hidden = 1;
    if (choice == MENU_REMOVE) island_removed = 1;
    if (island_hidden || island_removed) island_hide();
    if (choice && choice != MENU_EDIT && choice != MENU_HIDE) save_settings();
}

static LRESULT CALLBACK island_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case IS_MENU: { POINT pt = {(SHORT)LOWORD(lp),(SHORT)HIWORD(lp)}; island_popup(w,pt); return 0; }
        case IS_EDIT: island_edit_mode(!island_edit); return 0;
        case IS_LOCK: island_edit_mode(0); return 0;
        case IS_SCALE: island_style(island_size+(wp ? 2 : -2),island_face); save_settings(); return 0;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_LBUTTONDOWN:
            if (island_edit) {
                RECT rect;
                GetWindowRect(w,&rect);
                GetCursorPos(&island_drag);
                island_drag.x -= rect.left;
                island_drag.y -= rect.top;
                SetCapture(w);
                island_dragging = 1;
            }
            return 0;
        case WM_MOUSEMOVE:
            if (island_dragging) {
                POINT pt;
                GetCursorPos(&pt);
                SetWindowPos(w,NULL,pt.x-island_drag.x,pt.y-island_drag.y,0,0,
                             SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            return 0;
        case WM_LBUTTONUP: if (island_dragging) ReleaseCapture(); return 0;
        case WM_CAPTURECHANGED: island_dragging = 0; return 0;
    }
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
    if (width > 640) width = 640;
    island = CreateWindowExW(WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        cls.lpszClassName, L"Aqua lyrics", WS_POPUP, (area.right+area.left-width)/2,
        area.bottom-160, width, 132, NULL, NULL, cls.hInstance, NULL);
    if (!island) return 0;
    island_style(island_size,island_face);
    return 1;
}

/* Draw each wrapped row twice at the same origin. The second pass clips
 * the aqua foreground at the currently sung letter. */
static void island_lines(HDC dc, RECT rect, const WCHAR *text, double progress) {
    TEXTMETRICW tm;
    GetTextMetricsW(dc,&tm);
    const WCHAR *s = text;
    int y = rect.top, consumed = 0;
    SetRectEmpty(&island_content);
    while (*s && y+tm.tmHeight <= rect.bottom) {
        SIZE size;
        int fit = 0, remaining = (int)wcslen(s);
        GetTextExtentExPointW(dc,s,remaining,rect.right-rect.left,&fit,NULL,&size);
        if (fit < 1) fit = 1;
        if (fit < remaining) {
            if (fit > 1 && IS_HIGH_SURROGATE(s[fit-1])) fit--;
            for (int j=fit; j>1; j--) if (s[j-1]==L' ') { fit=j; break; }
        }
        GetTextExtentPoint32W(dc,s,fit,&size);
        int x = (rect.right+rect.left-size.cx)/2;
        RECT row = {x-4,y-2,x+size.cx+4,y+tm.tmHeight+2};
        UnionRect(&island_content,&island_content,&row);
        SetTextColor(dc,RGB(45,45,45));
        for (int dx=-1; dx<=1; dx++) for (int dy=-1; dy<=1; dy++)
            if (dx || dy) TextOutW(dc,x+dx,y+dy,s,fit);
        SetTextColor(dc,RGB(212,212,212));
        TextOutW(dc,x,y,s,fit);
        int units=0, letters=0;
        while (units<fit && consumed+letters+1<=progress) {
            if (IS_HIGH_SURROGATE(s[units]) && units+1<fit) units++;
            units++;
            letters++;
        }
        SIZE prefix={0,0}, after={0,0};
        if (units) GetTextExtentPoint32W(dc,s,units,&prefix);
        double fraction=progress-consumed-letters;
        if (units<fit && fraction>0) {
            int next=units+1;
            if (IS_HIGH_SURROGATE(s[units]) && next<fit) next++;
            GetTextExtentPoint32W(dc,s,next,&after);
            prefix.cx += (LONG)((after.cx-prefix.cx)*fraction);
        }
        RECT clip={x,y,x+prefix.cx,y+tm.tmHeight};
        /* Follow the visual reading direction of Hebrew/Arabic lines. */
        WORD types[4096];
        if (GetStringTypeW(CT_CTYPE2,s,fit,types)) {
            for (int i=0;i<fit;i++) {
                if (types[i]==C2_LEFTTORIGHT) break;
                if (types[i]==C2_RIGHTTOLEFT) { clip.right=x+size.cx; clip.left=clip.right-prefix.cx; break; }
            }
        }
        SetTextColor(dc,RGB(120,255,228));
        ExtTextOutW(dc,x,y,ETO_CLIPPED,&clip,s,fit,NULL);
        for (int i=0;i<fit;i++) if (!IS_LOW_SURROGATE(s[i])) consumed++;
        s+=fit;
        y+=tm.tmHeight;
    }
    if (island_edit) FrameRect(dc,&island_content,(HBRUSH)GetStockObject(WHITE_BRUSH));
}


static int island_present(const WCHAR *text, int step, double progress) {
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
    island_lines(dc,rect,text,progress);
    GdiFlush();
    for (size_t i=0; i<count; i++) {
        unsigned rgb = pixels[i];
        unsigned level = (rgb>>8)&255;
        if (!level) continue;
        unsigned alpha = level < 45 ? level*5 : 255;
        pixels[i] = (alpha<<24) | ((rgb & 0xfefefe) * (alpha == 255));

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

static void update_island(const char *text, int step, double progress) {
    if (!text || !*text || island_hidden || island_removed) {
        island_hide();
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
    static int last_frame;
    int frame = (int)(progress*16);
    if (!island_dirty && last_frame==frame && IsWindowVisible(island) && step == island_step && !wcscmp(value,island_text)) return;
    if (island_present(value,step,progress)) {
        island_dirty = 0;
        last_frame = frame;
        if (!island_mouse) island_mouse = SetWindowsHookExW(WH_MOUSE_LL,island_gestures,GetModuleHandleW(NULL),0);
        wcscpy(island_text,value);
        island_step = step;
        SetWindowPos(island, HWND_TOPMOST,0,0,0,0,SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    }
}
