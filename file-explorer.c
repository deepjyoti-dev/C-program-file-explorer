#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define MAX_ENTRIES 1024
#define MAX_STACK   64
#define ID_FILTER   101

typedef struct {
    char name[MAX_PATH];
    char fullPath[MAX_PATH];
    int isDir;
    ULONGLONG size;
    FILETIME modified;
} Entry;

typedef struct {
    char currentDir[MAX_PATH];
    char history[MAX_STACK][MAX_PATH];
    int historyTop;

    Entry allEntries[MAX_ENTRIES];
    int allCount;

    Entry viewEntries[MAX_ENTRIES];
    int viewCount;

    char filter[128];
    int filterActive;

    int selected;
    int scrollOffset;
    int rowHeight;

    char clipboardPath[MAX_PATH];
    int clipboardIsMove;

    int viewerActive;
    char *viewerBuf;
    int viewerLines;
    int viewerScroll;

    char statusMsg[256];
} ExplorerState;

static ExplorerState g = {0};
static HWND gFilterEdit = NULL;
static WNDPROC gOrigEditProc = NULL;

static int ends_with_ci(const char *s, const char *ext) {
    size_t ls = strlen(s), le = strlen(ext);
    if (ls < le) return 0;
    for (size_t i = 0; i < le; i++) {
        if (tolower((unsigned char)s[ls - le + i]) != tolower((unsigned char)ext[i]))
            return 0;
    }
    return 1;
}

static int contains_ci(const char *hay, const char *needle) {
    if (!needle[0]) return 1;
    size_t nh = strlen(hay), nn = strlen(needle);
    for (size_t i = 0; i + nn <= nh; i++) {
        size_t j = 0;
        while (j < nn && tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j]))
            j++;
        if (j == nn) return 1;
    }
    return 0;
}

static void set_status(const char *msg) {
    strncpy(g.statusMsg, msg, sizeof(g.statusMsg) - 1);
    g.statusMsg[sizeof(g.statusMsg) - 1] = '\0';
}

static void format_size(ULONGLONG bytes, char *out, size_t cap) {
    if (bytes < 1024ULL) snprintf(out, cap, "%llu B", bytes);
    else if (bytes < 1024ULL * 1024ULL) snprintf(out, cap, "%.1f KB", bytes / 1024.0);
    else if (bytes < 1024ULL * 1024ULL * 1024ULL) snprintf(out, cap, "%.1f MB", bytes / (1024.0 * 1024.0));
    else snprintf(out, cap, "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
}

static int cmp_entries(const void *a, const void *b) {
    const Entry *ea = (const Entry *)a;
    const Entry *eb = (const Entry *)b;
    if (ea->isDir != eb->isDir) return eb->isDir - ea->isDir; // folders first
    return _stricmp(ea->name, eb->name);
}

static void apply_filter(void) {
    g.viewCount = 0;
    for (int i = 0; i < g.allCount; i++) {
        if (contains_ci(g.allEntries[i].name, g.filter)) {
            g.viewEntries[g.viewCount++] = g.allEntries[i];
        }
    }
    if (g.selected >= g.viewCount) g.selected = g.viewCount > 0 ? g.viewCount - 1 : 0;
    if (g.selected < 0) g.selected = 0;
    g.scrollOffset = 0;
}

static void load_directory(const char *dirPath) {
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*", dirPath);

    WIN32_FIND_DATAA ffd;
    HANDLE hFind = FindFirstFileA(pattern, &ffd);
    g.allCount = 0;

    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(ffd.cFileName, ".") == 0 || strcmp(ffd.cFileName, "..") == 0)
                continue;
            if (g.allCount >= MAX_ENTRIES) break;

            Entry *e = &g.allEntries[g.allCount++];
            strncpy(e->name, ffd.cFileName, MAX_PATH - 1);
            e->name[MAX_PATH - 1] = '\0';
            snprintf(e->fullPath, sizeof(e->fullPath), "%s\\%s", dirPath, ffd.cFileName);
            e->isDir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            ULARGE_INTEGER sz;
            sz.LowPart = ffd.nFileSizeLow;
            sz.HighPart = ffd.nFileSizeHigh;
            e->size = e->isDir ? 0 : sz.QuadPart;
            e->modified = ffd.ftLastWriteTime;
        } while (FindNextFileA(hFind, &ffd));
        FindClose(hFind);
    }

    qsort(g.allEntries, g.allCount, sizeof(Entry), cmp_entries);
    strncpy(g.currentDir, dirPath, MAX_PATH - 1);
    g.currentDir[MAX_PATH - 1] = '\0';
    g.selected = 0;
    g.scrollOffset = 0;
    apply_filter();
}

static void navigate_to(const char *dirPath, int pushHistory) {
    char norm[MAX_PATH];
    if (GetFullPathNameA(dirPath, MAX_PATH, norm, NULL) == 0) return;
    DWORD attr = GetFileAttributesA(norm);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return;

    if (pushHistory && g.currentDir[0] && g.historyTop < MAX_STACK - 1) {
        strcpy(g.history[++g.historyTop], g.currentDir);
    }
    load_directory(norm);
}

static void close_viewer(void) {
    g.viewerActive = 0;
    free(g.viewerBuf);
    g.viewerBuf = NULL;
    g.viewerLines = 0;
    g.viewerScroll = 0;
}

static void open_text_viewer(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        set_status("Failed to open file for preview.");
        return;
    }
    fseek(fp, 0, SEEK_END);
    long len = ftell(fp);
    rewind(fp);
    if (len > 512 * 1024) len = 512 * 1024; // cap preview at 512 KB

    close_viewer();
    g.viewerBuf = (char *)malloc((size_t)len + 1);
    if (!g.viewerBuf) {
        fclose(fp);
        return;
    }
    size_t n = fread(g.viewerBuf, 1, (size_t)len, fp);
    g.viewerBuf[n] = '\0';
    fclose(fp);

    g.viewerLines = 1;
    for (size_t i = 0; i < n; i++) {
        if (g.viewerBuf[i] == '\n') g.viewerLines++;
    }
    g.viewerActive = 1;
    g.viewerScroll = 0;
}

static int copy_file_exact(const char *src, const char *dst) {
    return CopyFileA(src, dst, FALSE) != 0;
}

static void delete_selected(HWND hwnd) {
    if (g.viewCount == 0) return;
    Entry *e = &g.viewEntries[g.selected];
    char prompt[MAX_PATH + 128];
    snprintf(prompt, sizeof(prompt), "Permanently delete %s '%s'?", e->isDir ? "folder" : "file", e->name);
    if (MessageBoxA(hwnd, prompt, "Confirm Delete", MB_YESNO | MB_ICONWARNING) != IDYES)
        return;

    BOOL ok = e->isDir ? RemoveDirectoryA(e->fullPath) : DeleteFileA(e->fullPath);
    if (ok) {
        set_status("Deleted entry.");
        load_directory(g.currentDir);
    } else {
        set_status("Delete failed (folder may not be empty or file is in use).");
    }
}

static void paste_clipboard(void) {
    if (!g.clipboardPath[0]) {
        set_status("Clipboard is empty. Press C to copy or X to cut.");
        return;
    }
    const char *base = strrchr(g.clipboardPath, '\\');
    base = base ? base + 1 : g.clipboardPath;

    char dest[MAX_PATH];
    snprintf(dest, sizeof(dest), "%s\\%s", g.currentDir, base);
    if (_stricmp(g.clipboardPath, dest) == 0) {
        snprintf(dest, sizeof(dest), "%s\\copy_%s", g.currentDir, base);
    }

    BOOL ok = g.clipboardIsMove ? MoveFileExA(g.clipboardPath, dest, MOVEFILE_REPLACE_EXISTING)
                                : CopyFileA(g.clipboardPath, dest, FALSE);
    if (ok) {
        set_status(g.clipboardIsMove ? "Moved item." : "Copied item.");
        if (g.clipboardIsMove) g.clipboardPath[0] = '\0';
        load_directory(g.currentDir);
    } else {
        set_status("Paste operation failed.");
    }
}

static void open_selected(HWND hwnd) {
    if (g.viewCount == 0) return;
    Entry *e = &g.viewEntries[g.selected];
    if (e->isDir) {
        navigate_to(e->fullPath, 1);
        set_status("Entered folder.");
    } else if (ends_with_ci(e->name, ".txt") || ends_with_ci(e->name, ".c") ||
               ends_with_ci(e->name, ".h")  || ends_with_ci(e->name, ".md") ||
               ends_with_ci(e->name, ".json")|| ends_with_ci(e->name, ".log")) {
        open_text_viewer(e->fullPath);
    } else {
        HINSTANCE r = ShellExecuteA(hwnd, "open", e->fullPath, NULL, g.currentDir, SW_SHOWNORMAL);
        set_status((INT_PTR)r > 32 ? "Opened with default app." : "Cannot open file.");
    }
}

static void draw_icon(HDC hdc, const Entry *e, int x, int y) {
    HBRUSH br;
    if (e->isDir) br = CreateSolidBrush(RGB(234, 179, 8)); // amber folder
    else if (ends_with_ci(e->name, ".c") || ends_with_ci(e->name, ".h") || ends_with_ci(e->name, ".txt") || ends_with_ci(e->name, ".md"))
        br = CreateSolidBrush(RGB(56, 189, 248)); // sky doc
    else if (ends_with_ci(e->name, ".png") || ends_with_ci(e->name, ".jpg") || ends_with_ci(e->name, ".bmp"))
        br = CreateSolidBrush(RGB(168, 85, 247)); // purple image
    else if (ends_with_ci(e->name, ".exe"))
        br = CreateSolidBrush(RGB(34, 197, 94)); // green binary
    else
        br = CreateSolidBrush(RGB(148, 163, 184)); // slate default

    RECT rc = { x, y + 5, x + 22, y + 23 };
    FillRect(hdc, &rc, br);
    DeleteObject(br);
}

static void render_viewer(HDC hdc, RECT rc) {
    HBRUSH bg = CreateSolidBrush(RGB(15, 23, 42));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(226, 232, 240));
    TextOutA(hdc, 16, 10, "Text Preview — ESC/B: Back | Up/Down/PgUp/PgDn: Scroll", 55);

    if (!g.viewerBuf) return;
    int lineH = 18;
    int maxVis = (rc.bottom - 50) / lineH;
    int curLine = 0, y = 40;
    const char *p = g.viewerBuf;

    while (*p && y < rc.bottom - 20) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;

        if (curLine >= g.viewerScroll && curLine < g.viewerScroll + maxVis) {
            char line[512];
            size_t cpy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
            memcpy(line, p, cpy);
            line[cpy] = '\0';
            TextOutA(hdc, 16, y, line, (int)cpy);
            y += lineH;
        }
        curLine++;
        if (!eol) break;
        p = eol + 1;
    }
}

static void render_explorer(HDC hdc, RECT rc) {
    HBRUSH bg = CreateSolidBrush(RGB(15, 23, 42));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    // Header bar
    RECT hdr = { 0, 0, rc.right, 44 };
    HBRUSH hdrBr = CreateSolidBrush(RGB(30, 41, 59));
    FillRect(hdc, &hdr, hdrBr);
    DeleteObject(hdrBr);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(248, 250, 252));
    char title[MAX_PATH + 32];
    snprintf(title, sizeof(title), "Path: %s  (%d items)", g.currentDir, g.viewCount);
    TextOutA(hdc, 14, 14, title, (int)strlen(title));

    int listTop = 52;
    int listBottom = rc.bottom - 30;
    int visibleRows = (listBottom - listTop) / g.rowHeight;
    if (visibleRows < 1) visibleRows = 1;

    for (int i = 0; i < visibleRows && (g.scrollOffset + i) < g.viewCount; i++) {
        int idx = g.scrollOffset + i;
        Entry *e = &g.viewEntries[idx];
        int y = listTop + i * g.rowHeight;

        if (idx == g.selected) {
            RECT sel = { 8, y, rc.right - 8, y + g.rowHeight - 2 };
            HBRUSH selBr = CreateSolidBrush(RGB(37, 99, 235));
            FillRect(hdc, &sel, selBr);
            DeleteObject(selBr);
        }

        draw_icon(hdc, e, 16, y);

        SetTextColor(hdc, idx == g.selected ? RGB(255, 255, 255) : RGB(226, 232, 240));
        TextOutA(hdc, 48, y + 7, e->name, (int)strlen(e->name));

        char szBuf[32];
        if (e->isDir) strcpy(szBuf, "<DIR>");
        else format_size(e->size, szBuf, sizeof(szBuf));

        SetTextColor(hdc, idx == g.selected ? RGB(219, 234, 254) : RGB(148, 163, 184));
        TextOutA(hdc, rc.right - 140, y + 7, szBuf, (int)strlen(szBuf));
    }

    // Status bar
    RECT st = { 0, rc.bottom - 28, rc.right, rc.bottom };
    HBRUSH stBr = CreateSolidBrush(RGB(30, 41, 59));
    FillRect(hdc, &st, stBr);
    DeleteObject(stBr);

    SetTextColor(hdc, RGB(148, 163, 184));
    char bar[512];
    snprintf(bar, sizeof(bar), "Enter:Open  Bksp:Up  Alt+Left:Back  C:Copy  X:Cut  V:Paste  Del:Delete  /:Filter | %s", g.statusMsg);
    TextOutA(hdc, 12, rc.bottom - 21, bar, (int)strlen(bar));
}

static void paint_buffered(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);

    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

    if (g.viewerActive) render_viewer(memDC, rc);
    else render_explorer(memDC, rc);

    BitBlt(hdc, 0, 0, rc.right, rc.bottom, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDC);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK FilterEditProc(HWND hEdit, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE) {
        g.filterActive = 0;
        g.filter[0] = '\0';
        SetWindowTextA(hEdit, "");
        ShowWindow(hEdit, SW_HIDE);
        apply_filter();
        SetFocus(GetParent(hEdit));
        InvalidateRect(GetParent(hEdit), NULL, FALSE);
        return 0;
    }
    return CallWindowProcA(gOrigEditProc, hEdit, msg, wParam, lParam);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            gFilterEdit = CreateWindowExA(
                WS_EX_CLIENTEDGE, "EDIT", "",
                WS_CHILD | ES_AUTOHSCROLL,
                420, 10, 260, 24,
                hwnd, (HMENU)ID_FILTER, GetModuleHandleA(NULL), NULL
            );
            gOrigEditProc = (WNDPROC)SetWindowLongPtrA(gFilterEdit, GWLP_WNDPROC, (LONG_PTR)FilterEditProc);
            return 0;
        }
        case WM_COMMAND: {
            if (LOWORD(wParam) == ID_FILTER && HIWORD(wParam) == EN_CHANGE) {
                GetWindowTextA(gFilterEdit, g.filter, sizeof(g.filter));
                apply_filter();
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }
        case WM_SIZE: {
            RECT rc;
            GetClientRect(hwnd, &rc);
            if (gFilterEdit) {
                MoveWindow(gFilterEdit, max(260, rc.right - 300), 10, 280, 24, TRUE);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (g.viewerActive) {
                g.viewerScroll -= delta / WHEEL_DELTA * 3;
                if (g.viewerScroll < 0) g.viewerScroll = 0;
            } else {
                g.selected -= delta / WHEEL_DELTA * 2;
                if (g.selected < 0) g.selected = 0;
                if (g.selected >= g.viewCount) g.selected = g.viewCount > 0 ? g.viewCount - 1 : 0;
                RECT rc; GetClientRect(hwnd, &rc);
                int vis = max(1, (rc.bottom - 80) / g.rowHeight);
                if (g.selected < g.scrollOffset) g.scrollOffset = g.selected;
                if (g.selected >= g.scrollOffset + vis) g.scrollOffset = g.selected - vis + 1;
            }
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (g.viewerActive) return 0;
            int y = HIWORD(lParam);
            int listTop = 52;
            if (y >= listTop && y < 52 + g.rowHeight * 60) {
                int idx = g.scrollOffset + (y - listTop) / g.rowHeight;
                if (idx >= 0 && idx < g.viewCount) {
                    g.selected = idx;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            if (!g.viewerActive) {
                open_selected(hwnd);
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }
        case WM_KEYDOWN: {
            if (g.viewerActive) {
                if (wParam == VK_ESCAPE || wParam == 'B') close_viewer();
                else if (wParam == VK_DOWN) g.viewerScroll++;
                else if (wParam == VK_UP && g.viewerScroll > 0) g.viewerScroll--;
                else if (wParam == VK_NEXT) g.viewerScroll += 15;
                else if (wParam == VK_PRIOR) g.viewerScroll = max(0, g.viewerScroll - 15);
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            if (wParam == VK_DOWN && g.selected + 1 < g.viewCount) g.selected++;
            else if (wParam == VK_UP && g.selected > 0) g.selected--;
            else if (wParam == VK_RETURN) open_selected(hwnd);
            else if (wParam == VK_BACK) {
                char parent[MAX_PATH];
                snprintf(parent, sizeof(parent), "%s\\..", g.currentDir);
                navigate_to(parent, 1);
            } else if (wParam == VK_LEFT && (GetKeyState(VK_MENU) & 0x8000)) {
                if (g.historyTop >= 0) {
                    load_directory(g.history[g.historyTop--]);
                    set_status("Back in history.");
                }
            } else if (wParam == 'C' && g.viewCount > 0) {
                strcpy(g.clipboardPath, g.viewEntries[g.selected].fullPath);
                g.clipboardIsMove = 0;
                set_status("Copied to clipboard.");
            } else if (wParam == 'X' && g.viewCount > 0) {
                strcpy(g.clipboardPath, g.viewEntries[g.selected].fullPath);
                g.clipboardIsMove = 1;
                set_status("Cut to clipboard.");
            } else if (wParam == 'V') paste_clipboard();
            else if (wParam == VK_DELETE) delete_selected(hwnd);
            else if (wParam == VK_OEM_2) { // '/' filter
                g.filterActive = 1;
                ShowWindow(gFilterEdit, SW_SHOW);
                SetFocus(gFilterEdit);
            } else if (wParam == VK_ESCAPE) PostQuitMessage(0);

            RECT rc; GetClientRect(hwnd, &rc);
            int vis = max(1, (rc.bottom - 80) / g.rowHeight);
            if (g.selected < g.scrollOffset) g.scrollOffset = g.selected;
            if (g.selected >= g.scrollOffset + vis) g.scrollOffset = g.selected - vis + 1;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case WM_PAINT:
            paint_buffered(hwnd);
            return 0;
        case WM_DESTROY:
            close_viewer();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmd, int nCmdShow) {
    (void)hPrev; (void)lpCmd;
    g.rowHeight = 32;
    g.historyTop = -1;
    set_status("Ready");

    char cwd[MAX_PATH];
    GetCurrentDirectoryA(MAX_PATH, cwd);
    load_directory(cwd);

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = "WinFileExplorerClass";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.style = CS_DBLCLKS;
    RegisterClassA(&wc);

    HWND hwnd = CreateWindowExA(
        0, wc.lpszClassName, "Native C File Explorer (Win32 GDI)",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 960, 620,
        NULL, NULL, hInst, NULL
    );

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}
