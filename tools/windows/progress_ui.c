// Native Win32 C progress window with determinate percentage bar for Engage Recomp rebuilds.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define TIMER_POLL_ID 1
#define TIMER_CLOSE_ID 2
#define LINE_BUF_CAP 1024

typedef enum {
    MODE_REBUILD = 0,
    MODE_COBALT = 1,
    MODE_INSTALL = 2,
} ProgressMode;

typedef struct {
    wchar_t log_path[MAX_PATH];
    wchar_t done_file[MAX_PATH];
    wchar_t title[256];
    wchar_t detail[256];
    wchar_t note[256];
    wchar_t log_name[128];
    ULONGLONG file_offset;
    ULONGLONG initial_offset;
    DWORD parent_pid;
    HANDLE parent_proc;
    ProgressMode mode;
    int pct;
    bool closing_ready;
    bool spanish;
    char line_buf[LINE_BUF_CAP];
    size_t line_len;
    UINT dpi;
    HFONT font_title;
    HFONT font_pct;
    HFONT font_detail;
    HICON icon_big;
    HICON icon_small;
} AppState;

static AppState g_app;

static bool is_spanish_ui(void) {
    return (GetUserDefaultUILanguage() & 0x3ff) == LANG_SPANISH;
}

static int scale_dpi(int px) {
    return MulDiv(px, (int)(g_app.dpi ? g_app.dpi : 96), 96);
}

static void utf8_to_wide(const char *src, wchar_t *dst, int dst_cap) {
    if (!dst || dst_cap <= 0) return;
    dst[0] = L'\0';
    if (!src || !*src) return;
    if (!MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dst_cap)) {
        MultiByteToWideChar(CP_ACP, 0, src, -1, dst, dst_cap);
    }
    dst[dst_cap - 1] = L'\0';
}

static void set_detail_from_utf8(const char *line) {
    if (!line || !*line) return;
    wchar_t wide[256];
    utf8_to_wide(line, wide, 256);
    if (!wide[0]) return;
    size_t n = wcslen(wide);
    if (n > 88) {
        wide[85] = L'.';
        wide[86] = L'.';
        wide[87] = L'.';
        wide[88] = L'\0';
    }
    wcscpy_s(g_app.detail, 256, wide);
}

static bool parse_compile_counts(const char *line, const char *prefix, int *out_done, int *out_total) {
    size_t plen = strlen(prefix);
    if (strncmp(line, prefix, plen) != 0) return false;
    const char *p = line + plen;
    if (*p != '[') return false;
    p++;
    char *end1 = NULL;
    long d = strtol(p, &end1, 10);
    if (!end1 || end1 == p || *end1 != '/') return false;
    char *end2 = NULL;
    long t = strtol(end1 + 1, &end2, 10);
    if (!end2 || end2 == end1 + 1 || *end2 != ']' || t <= 0 || d < 0) return false;
    if (d > t) d = t;
    *out_done = (int)d;
    *out_total = (int)t;
    return true;
}

static void bump_pct(int *pct, int candidate) {
    if (candidate > 99) candidate = 99;
    if (candidate > *pct) *pct = candidate;
}

static void apply_progress_line(ProgressMode mode, const char *line, int *pct) {
    if (!line || !*line) return;
    int done = 0, total = 0;

    if (mode == MODE_COBALT) {
        if (strstr(line, "[cobalt]")) bump_pct(pct, *pct < 30 ? 30 : *pct + 8);
        else if (strstr(line, "[loader]") || strstr(line, "Loaded")) bump_pct(pct, 50);
        else if (strstr(line, "hook") || strstr(line, "Applying") || strstr(line, "il2cpp")) bump_pct(pct, 75);
        else if (strstr(line, "recorded") || strstr(line, "complete")) bump_pct(pct, 92);
        else bump_pct(pct, *pct + 2);
        return;
    }

    if (mode == MODE_INSTALL) {
        if (strstr(line, "Copying runtime") || strstr(line, "Copiando runtime")) { bump_pct(pct, 8); return; }
        if (strstr(line, "Copying game files") || strstr(line, "Copiando datos") ||
            strstr(line, "Copying ExeFS")) { bump_pct(pct, 16); return; }
        if (strstr(line, "Copying RomFS")) { bump_pct(pct, 24); return; }
        if (strstr(line, "Copying DLC")) { bump_pct(pct, 32); return; }
        if (strstr(line, "Cobalt") || strstr(line, "Downloading")) { bump_pct(pct, 38); return; }
        if (strstr(line, "Generating game C sources")) { bump_pct(pct, 42); return; }
        if (strstr(line, "Compiling ") && strstr(line, " units")) { bump_pct(pct, 45); return; }
        if (parse_compile_counts(line, "Compiling ", &done, &total)) {
            bump_pct(pct, 45 + (int)((35LL * done) / total));
            return;
        }
        if (strstr(line, "Linking engagegame")) { bump_pct(pct, 82); return; }
        if (strstr(line, "Built engagegame")) { bump_pct(pct, 85); return; }
        if (parse_compile_counts(line, "Compiling modlib ", &done, &total)) {
            bump_pct(pct, 86 + (int)((6LL * done) / total));
            return;
        }
        if (strstr(line, "Built engagemods")) { bump_pct(pct, 93); return; }
        if (strstr(line, "shader") || strstr(line, "Preparando")) { bump_pct(pct, 95); return; }
        return;
    }

    // MODE_REBUILD
    if (strstr(line, "Updating code patches")) {
        bump_pct(pct, 8);
    } else if (strstr(line, "Generating game C sources")) {
        bump_pct(pct, 6);
    } else if (strstr(line, "Rebuilding game and mod") || strstr(line, "Loading") ||
               strstr(line, "main/") || strstr(line, "sdk/") || strstr(line, "subsdk0/")) {
        if (*pct < 14) bump_pct(pct, *pct + 2);
    } else if (parse_compile_counts(line, "Compiling ", &done, &total)) {
        bump_pct(pct, 15 + (int)((55LL * done) / total));
    } else if (strstr(line, "Compiling ") && strstr(line, " units")) {
        bump_pct(pct, 15);
    } else if (strstr(line, "No code-patching cheat changes detected")) {
        bump_pct(pct, 70);
    } else if (strstr(line, "Linking engagegame")) {
        bump_pct(pct, 72);
    } else if (strstr(line, "Built engagegame")) {
        bump_pct(pct, 76);
    } else if (strstr(line, "Compiling ") && strstr(line, " modlib units")) {
        bump_pct(pct, 78);
    } else if (parse_compile_counts(line, "Compiling modlib ", &done, &total)) {
        bump_pct(pct, 78 + (int)((17LL * done) / total));
    } else if (strstr(line, "Linking engagemods")) {
        bump_pct(pct, 96);
    } else if (strstr(line, "Built engagemods")) {
        bump_pct(pct, 98);
    } else if (strstr(line, "Cobalt") || strstr(line, "hooks")) {
        bump_pct(pct, 98);
    }
}

static void trim_and_dispatch_line(void) {
    while (g_app.line_len > 0 &&
           (g_app.line_buf[g_app.line_len - 1] == ' ' || g_app.line_buf[g_app.line_len - 1] == '\t')) {
        g_app.line_len--;
    }
    size_t start = 0;
    while (start < g_app.line_len &&
           (g_app.line_buf[start] == ' ' || g_app.line_buf[start] == '\t')) {
        start++;
    }
    if (start >= g_app.line_len) {
        g_app.line_len = 0;
        return;
    }
    g_app.line_buf[g_app.line_len] = '\0';
    const char *trimmed = g_app.line_buf + start;
    set_detail_from_utf8(trimmed);
    apply_progress_line(g_app.mode, trimmed, &g_app.pct);
    g_app.line_len = 0;
}

static bool poll_log_file(void) {
    if (!g_app.log_path[0]) return false;
    HANDLE h = CreateFileW(g_app.log_path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz;
    bool changed = false;
    if (GetFileSizeEx(h, &fsz)) {
        ULONGLONG total = (ULONGLONG)fsz.QuadPart;
        if (total < g_app.file_offset) {
            g_app.file_offset = 0;
            g_app.line_len = 0;
        }
        if (total > g_app.file_offset) {
            LARGE_INTEGER seek_pos;
            seek_pos.QuadPart = (LONGLONG)g_app.file_offset;
            if (SetFilePointerEx(h, seek_pos, NULL, FILE_BEGIN)) {
                char buf[8192];
                DWORD got = 0;
                while (ReadFile(h, buf, sizeof(buf), &got, NULL) && got > 0) {
                    g_app.file_offset += got;
                    changed = true;
                    for (DWORD i = 0; i < got; i++) {
                        char ch = buf[i];
                        if (ch == '\r' || ch == '\n') {
                            trim_and_dispatch_line();
                        } else if (g_app.line_len + 1 < LINE_BUF_CAP) {
                            g_app.line_buf[g_app.line_len++] = ch;
                        }
                    }
                }
                if (g_app.line_len > 0) {
                    // Peek partial line without flushing out-of-band counts unless terminated
                    g_app.line_buf[g_app.line_len] = '\0';
                    set_detail_from_utf8(g_app.line_buf);
                }
            }
        }
    }
    CloseHandle(h);
    return changed;
}

static void create_fonts(void) {
    int title_h = -MulDiv(10, (int)g_app.dpi, 72);
    int pct_h = -MulDiv(10, (int)g_app.dpi, 72);
    int detail_h = -MulDiv(9, (int)g_app.dpi, 72);
    g_app.font_title = CreateFontW(title_h, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_app.font_pct = CreateFontW(pct_h, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_app.font_detail = CreateFontW(detail_h, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

static void paint_window(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT client;
    GetClientRect(hwnd, &client);
    int w = client.right - client.left;
    int h = client.bottom - client.top;

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP old_bmp = (HBITMAP)SelectObject(mem, bmp);

    HBRUSH bg_brush = CreateSolidBrush(RGB(244, 246, 249));
    FillRect(mem, &client, bg_brush);
    DeleteObject(bg_brush);

    SetBkMode(mem, TRANSPARENT);
    int pad = scale_dpi(18);
    int inner_w = w - pad * 2;

    // Header title
    HFONT old_font = (HFONT)SelectObject(mem, g_app.font_title);
    SetTextColor(mem, RGB(17, 24, 39));
    RECT r_title = {pad, pad, w - pad, pad + scale_dpi(24)};
    DrawTextW(mem, g_app.title, -1, &r_title, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Determinate progress bar frame
    int bar_top = pad + scale_dpi(32);
    int bar_h = scale_dpi(26);
    RECT r_bar = {pad, bar_top, pad + inner_w, bar_top + bar_h};
    HBRUSH track_brush = CreateSolidBrush(RGB(226, 232, 240));
    FillRect(mem, &r_bar, track_brush);
    DeleteObject(track_brush);

    int fill_w = (inner_w - 2) * g_app.pct / 100;
    RECT r_fill = {r_bar.left + 1, r_bar.top + 1, r_bar.left + 1 + fill_w, r_bar.bottom - 1};
    if (fill_w > 0) {
        HBRUSH fill_brush = CreateSolidBrush(RGB(22, 163, 74));
        FillRect(mem, &r_fill, fill_brush);
        DeleteObject(fill_brush);
    }

    HBRUSH border_brush = CreateSolidBrush(RGB(203, 213, 225));
    FrameRect(mem, &r_bar, border_brush);
    DeleteObject(border_brush);

    // Centered percentage inside the bar with dual-tone clipping for contrast
    wchar_t pct_buf[16];
    swprintf(pct_buf, 16, L"%d%%", g_app.pct);
    SelectObject(mem, g_app.font_pct);

    SaveDC(mem);
    IntersectClipRect(mem, r_bar.left + 1 + fill_w, r_bar.top, r_bar.right, r_bar.bottom);
    SetTextColor(mem, RGB(15, 23, 42));
    DrawTextW(mem, pct_buf, -1, &r_bar, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    RestoreDC(mem, -1);

    if (fill_w > 0) {
        SaveDC(mem);
        IntersectClipRect(mem, r_bar.left + 1, r_bar.top, r_fill.right, r_bar.bottom);
        SetTextColor(mem, RGB(255, 255, 255));
        DrawTextW(mem, pct_buf, -1, &r_bar, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        RestoreDC(mem, -1);
    }

    // Live file/stage line under the bar
    SelectObject(mem, g_app.font_detail);
    SetTextColor(mem, RGB(30, 41, 59));
    RECT r_detail = {pad, bar_top + bar_h + scale_dpi(10), w - pad, bar_top + bar_h + scale_dpi(30)};
    DrawTextW(mem, g_app.detail, -1, &r_detail, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Log name / note
    SetTextColor(mem, RGB(100, 116, 139));
    RECT r_note = {pad, bar_top + bar_h + scale_dpi(32), w - pad, bar_top + bar_h + scale_dpi(52)};
    DrawTextW(mem, g_app.note, -1, &r_note, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    SelectObject(mem, old_font);
    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint_window(hwnd);
        return 0;
    case WM_CLOSE:
        swprintf(g_app.note, 256, L"%ls",
                 g_app.spanish ? L"Espera a que termine el proceso…" : L"Please wait for the operation to finish…");
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_TIMER:
        if (wp == TIMER_CLOSE_ID) {
            KillTimer(hwnd, TIMER_CLOSE_ID);
            DestroyWindow(hwnd);
            return 0;
        }
        if (wp == TIMER_POLL_ID) {
            int old_pct = g_app.pct;
            wchar_t old_detail[256];
            wcscpy_s(old_detail, 256, g_app.detail);
            poll_log_file();
            bool done = g_app.done_file[0] &&
                        GetFileAttributesW(g_app.done_file) != INVALID_FILE_ATTRIBUTES;
            bool parent_exited = g_app.parent_proc &&
                                 WaitForSingleObject(g_app.parent_proc, 0) == WAIT_OBJECT_0;
            if (done || parent_exited) {
                KillTimer(hwnd, TIMER_POLL_ID);
                if (done) {
                    g_app.pct = 100;
                    InvalidateRect(hwnd, NULL, FALSE);
                    UpdateWindow(hwnd);
                    SetTimer(hwnd, TIMER_CLOSE_ID, 120, NULL);
                } else {
                    DestroyWindow(hwnd);
                }
                return 0;
            }
            if (g_app.pct != old_pct || wcscmp(g_app.detail, old_detail) != 0) {
                InvalidateRect(hwnd, NULL, FALSE);
            }
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_POLL_ID);
        KillTimer(hwnd, TIMER_CLOSE_ID);
        if (g_app.parent_proc) {
            CloseHandle(g_app.parent_proc);
            g_app.parent_proc = NULL;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int run_self_test(void) {
    int pct = 0;
    apply_progress_line(MODE_REBUILD, "Updating code patches / cheats...", &pct);
    if (pct != 8) return 1;
    apply_progress_line(MODE_REBUILD, "Compiling 100 units (-O1) with 4 workers", &pct);
    if (pct != 15) return 2;
    apply_progress_line(MODE_REBUILD, "Compiling [50/100] main_050.c", &pct);
    if (pct != 42) return 3;
    apply_progress_line(MODE_REBUILD, "Compiling [100/100] entry.c", &pct);
    if (pct != 70) return 4;
    apply_progress_line(MODE_REBUILD, "Linking engagegame.dll...", &pct);
    if (pct != 72) return 5;
    apply_progress_line(MODE_REBUILD, "Built engagegame.dll in 3.2s", &pct);
    if (pct != 76) return 6;
    apply_progress_line(MODE_REBUILD, "Compiling modlib [2/2] modlib_entry.c", &pct);
    if (pct != 95) return 7;
    apply_progress_line(MODE_REBUILD, "Built engagemods.dll (2 module(s)) in 1.1s", &pct);
    if (pct != 98) return 8;
    // Ensure monotonic behavior even if older stage text repeats
    apply_progress_line(MODE_REBUILD, "Generating game C sources...", &pct);
    if (pct != 98) return 9;
    return 0;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmdLine, int nCmdShow) {
    (void)hPrev;
    (void)cmdLine;
    (void)nCmdShow;

    SetProcessDPIAware();
    memset(&g_app, 0, sizeof(g_app));
    g_app.spanish = is_spanish_ui();
    g_app.pct = 2;
    wcscpy_s(g_app.title, 256, g_app.spanish ? L"Recompilando…" : L"Rebuilding…");
    wcscpy_s(g_app.detail, 256, g_app.spanish ? L"Iniciando…" : L"Starting…");

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"--self-test") == 0) {
            LocalFree(argv);
            return run_self_test();
        } else if (wcscmp(argv[i], L"--log") == 0 && i + 1 < argc) {
            wcscpy_s(g_app.log_path, MAX_PATH, argv[++i]);
        } else if (wcscmp(argv[i], L"--done-file") == 0 && i + 1 < argc) {
            wcscpy_s(g_app.done_file, MAX_PATH, argv[++i]);
        } else if (wcscmp(argv[i], L"--title") == 0 && i + 1 < argc) {
            wcscpy_s(g_app.title, 256, argv[++i]);
        } else if (wcscmp(argv[i], L"--offset") == 0 && i + 1 < argc) {
            g_app.initial_offset = _wcstoui64(argv[++i], NULL, 10);
            g_app.file_offset = g_app.initial_offset;
        } else if (wcscmp(argv[i], L"--pid") == 0 && i + 1 < argc) {
            g_app.parent_pid = wcstoul(argv[++i], NULL, 10);
        } else if (wcscmp(argv[i], L"--mode") == 0 && i + 1 < argc) {
            const wchar_t *m = argv[++i];
            if (wcscmp(m, L"cobalt") == 0) g_app.mode = MODE_COBALT;
            else if (wcscmp(m, L"install") == 0) g_app.mode = MODE_INSTALL;
            else g_app.mode = MODE_REBUILD;
        }
    }
    LocalFree(argv);

    if (g_app.mode == MODE_COBALT && g_app.pct < 10) g_app.pct = 10;

    if (g_app.log_path[0]) {
        const wchar_t *slash = wcsrchr(g_app.log_path, L'\\');
        const wchar_t *fslash = wcsrchr(g_app.log_path, L'/');
        if (fslash && (!slash || fslash > slash)) slash = fslash;
        wcscpy_s(g_app.log_name, 128, slash ? slash + 1 : g_app.log_path);
        swprintf(g_app.note, 256, L"%ls: %ls", g_app.spanish ? L"Registro" : L"Log", g_app.log_name);
        wcscpy_s(g_app.detail, 256, g_app.log_name);
    }
    if (g_app.parent_pid) {
        g_app.parent_proc = OpenProcess(SYNCHRONIZE, FALSE, g_app.parent_pid);
    }

    HDC screen = GetDC(NULL);
    g_app.dpi = screen ? (UINT)GetDeviceCaps(screen, LOGPIXELSX) : 96;
    if (screen) ReleaseDC(NULL, screen);
    if (!g_app.dpi) g_app.dpi = 96;
    create_fonts();

    g_app.icon_big = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    g_app.icon_small = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                         GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.hIcon = g_app.icon_big;
    wc.hIconSm = g_app.icon_small;
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"EngageProgressWindow";
    RegisterClassExW(&wc);

    int cw = scale_dpi(500);
    int ch = scale_dpi(148);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr = {0, 0, cw, ch};
    AdjustWindowRect(&wr, style, FALSE);
    int ww = wr.right - wr.left;
    int wh = wr.bottom - wr.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Engage Recomp", style,
                                sx, sy, ww, wh, NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;
    if (g_app.icon_big) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_app.icon_big);
    if (g_app.icon_small) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_app.icon_small);

    poll_log_file();
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    SetTimer(hwnd, TIMER_POLL_ID, 100, NULL);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_app.font_title) DeleteObject(g_app.font_title);
    if (g_app.font_pct) DeleteObject(g_app.font_pct);
    if (g_app.font_detail) DeleteObject(g_app.font_detail);
    if (g_app.icon_big) DestroyIcon(g_app.icon_big);
    if (g_app.icon_small) DestroyIcon(g_app.icon_small);
    return 0;
}
