/*
 * FastView - Win32 Image Viewer
 * Supports: JPG/JPEG, PNG, GIF, BMP
 * 
 * Build (MinGW/GCC):
 *   gcc imageviewer.c -o imageviewer.exe -lgdi32 -lole32 -lshlwapi -lcomdlg32 -lshell32 -municode -mwindows
 *
 * Build (MSVC):
 *   cl imageviewer.c /link gdi32.lib ole32.lib shlwapi.lib comdlg32.lib shell32.lib
 *
 * NOTE: gdiplus.dll is loaded at runtime via LoadLibrary — no import lib needed.
 *
 * Usage: imageviewer.exe [imagefile]
 *
 * Keyboard Shortcuts:
 *   Left/Right Arrow  - Previous/Next image in folder
 *   +/-               - Zoom in/out
 *   0                 - Fit to window
 *   1                 - Actual size (100%)
 *   F                 - Toggle fullscreen
 *   R                 - Rotate 90° clockwise
 *   L                 - Rotate 90° counter-clockwise
 *   Del               - Delete current file (with confirmation)
 *   Ctrl+C            - Copy image to clipboard
 *   Ctrl+O            - Open file dialog
 *   Escape            - Exit (or exit fullscreen)
 *   F1                - Show help
 *
 * Mouse:
 *   Scroll wheel      - Zoom in/out
 *   Click+drag        - Pan image
 *   Double-click      - Toggle fullscreen
 */

/*
 * Prevent gdiplus.h from pulling in C++ types.
 * We load GDI+ manually via GetProcAddress so we only need
 * the numeric constants and a plain-C struct.
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <windowsx.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")

/* ── Constants ────────────────────────────────────────────── */
#define APP_NAME    L"FastView"
#define MAX_FILES   16384
#define ZOOM_MIN    0.02f
#define ZOOM_MAX    32.0f
#define ZOOM_STEP   1.2f
#define TITLE_LEN   512

/* ── Minimal GDI+ types (pure C, no gdiplus.h needed) ───── */
typedef struct {
    UINT32    GdiplusVersion;
    ULONG_PTR DebugEventCallback;
    BOOL      SuppressBackgroundThread;
    BOOL      SuppressExternalCodecs;
} GdiplusStartupInput;

typedef DWORD ARGB;
typedef void* GpImage;
typedef void* GpGraphics;
typedef void* GpBitmap;

/* GDI+ calling convention (stdcall on x86, same as __cdecl on x64) */
#ifndef WINGDIPAPI
#define WINGDIPAPI __stdcall
#endif

/* GDI+ status */
typedef int GpStatus;

/* GDI+ RotateFlip constants */
#define RotateNoneFlipNone  0
#define Rotate90FlipNone    1
#define Rotate180FlipNone   2
#define Rotate270FlipNone   3

/* GDI+ function pointers */
typedef GpStatus (WINGDIPAPI *PFN_GdiplusStartup)(ULONG_PTR*, const GdiplusStartupInput*, void*);
typedef void     (WINGDIPAPI *PFN_GdiplusShutdown)(ULONG_PTR);
typedef GpStatus (WINGDIPAPI *PFN_GdipLoadImageFromFile)(const WCHAR*, GpImage**);
typedef GpStatus (WINGDIPAPI *PFN_GdipDisposeImage)(GpImage*);
typedef GpStatus (WINGDIPAPI *PFN_GdipGetImageWidth)(GpImage*, UINT*);
typedef GpStatus (WINGDIPAPI *PFN_GdipGetImageHeight)(GpImage*, UINT*);
typedef GpStatus (WINGDIPAPI *PFN_GdipCreateFromHDC)(HDC, GpGraphics**);
typedef GpStatus (WINGDIPAPI *PFN_GdipDeleteGraphics)(GpGraphics*);
typedef GpStatus (WINGDIPAPI *PFN_GdipSetInterpolationMode)(GpGraphics*, int);
typedef GpStatus (WINGDIPAPI *PFN_GdipDrawImageRectI)(GpGraphics*, GpImage*, INT, INT, INT, INT);
typedef GpStatus (WINGDIPAPI *PFN_GdipImageRotateFlip)(GpImage*, int);
typedef GpStatus (WINGDIPAPI *PFN_GdipGraphicsClear)(GpGraphics*, ARGB);
typedef GpStatus (WINGDIPAPI *PFN_GdipCreateBitmapFromHBITMAP)(HBITMAP, HPALETTE, GpBitmap**);
typedef GpStatus (WINGDIPAPI *PFN_GdipCreateHBITMAPFromBitmap)(GpBitmap*, HBITMAP*, ARGB);

/* ── GDI+ globals ────────────────────────────────────────── */
static HMODULE hGdiPlus = NULL;
static ULONG_PTR gdipToken = 0;

static PFN_GdiplusStartup            pfnGdiplusStartup;
static PFN_GdiplusShutdown           pfnGdiplusShutdown;
static PFN_GdipLoadImageFromFile     pfnGdipLoadImageFromFile;
static PFN_GdipDisposeImage          pfnGdipDisposeImage;
static PFN_GdipGetImageWidth         pfnGdipGetImageWidth;
static PFN_GdipGetImageHeight        pfnGdipGetImageHeight;
static PFN_GdipCreateFromHDC         pfnGdipCreateFromHDC;
static PFN_GdipDeleteGraphics        pfnGdipDeleteGraphics;
static PFN_GdipSetInterpolationMode  pfnGdipSetInterpolationMode;
static PFN_GdipDrawImageRectI        pfnGdipDrawImageRectI;
static PFN_GdipImageRotateFlip       pfnGdipImageRotateFlip;
static PFN_GdipGraphicsClear         pfnGdipGraphicsClear;
static PFN_GdipCreateHBITMAPFromBitmap pfnGdipCreateHBITMAPFromBitmap;

/* ── Application state ───────────────────────────────────── */
static HWND    g_hwnd        = NULL;
static GpImage *g_image      = NULL;
static UINT    g_imgW        = 0;
static UINT    g_imgH        = 0;

/* File list */
static WCHAR   g_fileList[MAX_FILES][MAX_PATH];
static int     g_fileCount   = 0;
static int     g_fileIndex   = -1;

/* View state */
static float   g_zoom        = 1.0f;
static int     g_panX        = 0;
static int     g_panY        = 0;
static BOOL    g_dragging    = FALSE;
static POINT   g_dragStart;
static int     g_panStartX, g_panStartY;
static BOOL    g_fullscreen  = FALSE;
static WINDOWPLACEMENT g_savedPlacement;

/* Background color */
static COLORREF g_bgColor    = RGB(30, 30, 30);

/* ── Forward declarations ────────────────────────────────── */
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
static void LoadImage_File(const WCHAR *path);
static void FitToWindow(void);
static void SetZoom(float z, int cx, int cy);
static void UpdateTitle(void);
static void NextImage(int dir);
static void BuildFileList(const WCHAR *currentFile);
static void ToggleFullscreen(void);
static void DeleteCurrentFile(void);
static void CopyToClipboard(void);
static void OpenFileDialog(void);
static void ShowHelp(void);
static void Render(HDC hdc, RECT *rc);

/* ── GDI+ loader ─────────────────────────────────────────── */
static BOOL InitGdiPlus(void)
{
    hGdiPlus = LoadLibraryW(L"gdiplus.dll");
    if (!hGdiPlus) return FALSE;

#define LOAD(name) if(!(pfn##name = (PFN_##name)GetProcAddress(hGdiPlus, #name))) return FALSE
    LOAD(GdiplusStartup);
    LOAD(GdiplusShutdown);
    LOAD(GdipLoadImageFromFile);
    LOAD(GdipDisposeImage);
    LOAD(GdipGetImageWidth);
    LOAD(GdipGetImageHeight);
    LOAD(GdipCreateFromHDC);
    LOAD(GdipDeleteGraphics);
    LOAD(GdipSetInterpolationMode);
    LOAD(GdipDrawImageRectI);
    LOAD(GdipImageRotateFlip);
    LOAD(GdipGraphicsClear);
    LOAD(GdipCreateHBITMAPFromBitmap);
#undef LOAD

    GdiplusStartupInput si = {1, 0, FALSE, FALSE};
    return pfnGdiplusStartup(&gdipToken, &si, NULL) == 0;
}

static void ShutdownGdiPlus(void)
{
    if (gdipToken) pfnGdiplusShutdown(gdipToken);
    if (hGdiPlus)  FreeLibrary(hGdiPlus);
}

/* ── Helpers ─────────────────────────────────────────────── */
static BOOL IsImageFile(const WCHAR *name)
{
    const WCHAR *ext = PathFindExtensionW(name);
    return (_wcsicmp(ext, L".jpg")  == 0 ||
            _wcsicmp(ext, L".jpeg") == 0 ||
            _wcsicmp(ext, L".png")  == 0 ||
            _wcsicmp(ext, L".gif")  == 0 ||
            _wcsicmp(ext, L".bmp")  == 0);
}

static int CompareFiles(const void *a, const void *b)
{
    return _wcsicmp((const WCHAR*)a, (const WCHAR*)b);
}

static void BuildFileList(const WCHAR *currentFile)
{
    WCHAR dir[MAX_PATH];
    wcscpy_s(dir, MAX_PATH, currentFile);
    PathRemoveFileSpecW(dir);

    WCHAR pattern[MAX_PATH];
    swprintf_s(pattern, MAX_PATH, L"%s\\*", dir);

    g_fileCount = 0;
    g_fileIndex = -1;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        /* single file fallback */
        wcscpy_s(g_fileList[0], MAX_PATH, currentFile);
        g_fileCount = 1;
        g_fileIndex = 0;
        return;
    }

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!IsImageFile(fd.cFileName)) continue;
        if (g_fileCount >= MAX_FILES) break;

        swprintf_s(g_fileList[g_fileCount], MAX_PATH, L"%s\\%s", dir, fd.cFileName);
        g_fileCount++;
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    /* Sort */
    qsort(g_fileList, g_fileCount, MAX_PATH * sizeof(WCHAR), CompareFiles);

    /* Find current */
    for (int i = 0; i < g_fileCount; i++) {
        if (_wcsicmp(g_fileList[i], currentFile) == 0) {
            g_fileIndex = i;
            break;
        }
    }
    if (g_fileIndex < 0 && g_fileCount > 0) g_fileIndex = 0;
}

/* ── Image loading ───────────────────────────────────────── */
static void LoadImage_File(const WCHAR *path)
{
    if (g_image) {
        pfnGdipDisposeImage(g_image);
        g_image = NULL;
        g_imgW = g_imgH = 0;
    }

    if (!path || !*path) { UpdateTitle(); InvalidateRect(g_hwnd, NULL, FALSE); return; }

    GpStatus st = pfnGdipLoadImageFromFile(path, &g_image);
    if (st != 0) {
        g_image = NULL;
        WCHAR msg[MAX_PATH + 64];
        swprintf_s(msg, ARRAYSIZE(msg), L"Failed to load:\n%s", path);
        MessageBoxW(g_hwnd, msg, APP_NAME, MB_ICONERROR);
        UpdateTitle();
        InvalidateRect(g_hwnd, NULL, FALSE);
        return;
    }

    pfnGdipGetImageWidth(g_image, &g_imgW);
    pfnGdipGetImageHeight(g_image, &g_imgH);
    FitToWindow();
    UpdateTitle();
    InvalidateRect(g_hwnd, NULL, FALSE);
}

static void NextImage(int dir)
{
    if (g_fileCount <= 1) return;
    g_fileIndex = (g_fileIndex + dir + g_fileCount) % g_fileCount;
    LoadImage_File(g_fileList[g_fileIndex]);
}

/* ── Zoom / Pan ──────────────────────────────────────────── */
static void FitToWindow(void)
{
    if (!g_image) return;
    RECT rc; GetClientRect(g_hwnd, &rc);
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return;

    UINT iw = g_imgW;
    UINT ih = g_imgH;

    float zx = (float)cw / iw;
    float zy = (float)ch / ih;
    g_zoom = (zx < zy) ? zx : zy;
    if (g_zoom > 1.0f) g_zoom = 1.0f; /* don't upscale by default */
    g_panX = (int)((cw - iw * g_zoom) / 2);
    g_panY = (int)((ch - ih * g_zoom) / 2);
}

static void SetZoom(float z, int cx, int cy)
{
    if (z < ZOOM_MIN) z = ZOOM_MIN;
    if (z > ZOOM_MAX) z = ZOOM_MAX;
    float ratio = z / g_zoom;
    g_panX = (int)(cx - (cx - g_panX) * ratio);
    g_panY = (int)(cy - (cy - g_panY) * ratio);
    g_zoom = z;
}

/* ── Rendering ───────────────────────────────────────────── */
static void Render(HDC hdc, RECT *rc)
{
    int cw = rc->right - rc->left;
    int ch = rc->bottom - rc->top;

    /* Double-buffer */
    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

    /* Background */
    HBRUSH bgBrush = CreateSolidBrush(g_bgColor);
    FillRect(memDC, rc, bgBrush);
    DeleteObject(bgBrush);

    if (g_image) {
        int dw = (int)(g_imgW * g_zoom);
        int dh = (int)(g_imgH * g_zoom);

        GpGraphics *gfx = NULL;
        pfnGdipCreateFromHDC(memDC, &gfx);
        /* InterpolationMode: 7=HighQualityBicubic, 1=NearestNeighbor */
        int interp = (g_zoom >= 2.0f) ? 1 : 7;
        pfnGdipSetInterpolationMode(gfx, interp);
        pfnGdipDrawImageRectI(gfx, g_image, g_panX, g_panY, dw, dh);
        pfnGdipDeleteGraphics(gfx);

        /* Zoom/index overlay (small text) */
        SetBkMode(memDC, TRANSPARENT);
        SetTextColor(memDC, RGB(220, 220, 220));
        HFONT hf = CreateFontW(16, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(memDC, hf);
        WCHAR info[128];
        swprintf_s(info, ARRAYSIZE(info), L"%.0f%%   %d / %d",
                   g_zoom * 100.0f, g_fileIndex + 1, g_fileCount);
        TextOutW(memDC, 8, 8, info, (int)wcslen(info));
        SelectObject(memDC, oldFont);
        DeleteObject(hf);
    } else {
        /* No image message */
        SetBkMode(memDC, TRANSPARENT);
        SetTextColor(memDC, RGB(150, 150, 150));
        HFONT hf = CreateFontW(20, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(memDC, hf);
        const WCHAR *msg = L"No image — Press Ctrl+O to open or drag & drop a file";
        RECT tr = *rc;
        DrawTextW(memDC, msg, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(memDC, oldFont);
        DeleteObject(hf);
    }

    BitBlt(hdc, 0, 0, cw, ch, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDC);
}

/* ── Title ───────────────────────────────────────────────── */
static void UpdateTitle(void)
{
    WCHAR title[TITLE_LEN];
    if (g_fileIndex >= 0 && g_fileIndex < g_fileCount) {
        const WCHAR *name = PathFindFileNameW(g_fileList[g_fileIndex]);
        swprintf_s(title, TITLE_LEN, L"%s — %s [%d/%d] %.0f%%",
                   APP_NAME, name, g_fileIndex + 1, g_fileCount, g_zoom * 100.0f);
    } else {
        wcscpy_s(title, TITLE_LEN, APP_NAME);
    }
    SetWindowTextW(g_hwnd, title);
}

/* ── Fullscreen ──────────────────────────────────────────── */
static void ToggleFullscreen(void)
{
    if (!g_fullscreen) {
        g_savedPlacement.length = sizeof(g_savedPlacement);
        GetWindowPlacement(g_hwnd, &g_savedPlacement);
        SetWindowLongW(g_hwnd, GWL_STYLE,
                       GetWindowLongW(g_hwnd, GWL_STYLE) & ~(WS_CAPTION | WS_THICKFRAME));
        HMONITOR hm = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {sizeof(mi)};
        GetMonitorInfoW(hm, &mi);
        SetWindowPos(g_hwnd, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOZORDER | SWP_FRAMECHANGED);
        g_fullscreen = TRUE;
    } else {
        SetWindowLongW(g_hwnd, GWL_STYLE,
                       GetWindowLongW(g_hwnd, GWL_STYLE) | WS_CAPTION | WS_THICKFRAME);
        SetWindowPlacement(g_hwnd, &g_savedPlacement);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        g_fullscreen = FALSE;
    }
    FitToWindow();
    InvalidateRect(g_hwnd, NULL, FALSE);
}

/* ── Delete file ─────────────────────────────────────────── */
static void DeleteCurrentFile(void)
{
    if (g_fileIndex < 0 || g_fileCount == 0) return;
    WCHAR msg[MAX_PATH + 64];
    swprintf_s(msg, ARRAYSIZE(msg), L"Delete file?\n\n%s",
               PathFindFileNameW(g_fileList[g_fileIndex]));
    if (MessageBoxW(g_hwnd, msg, APP_NAME, MB_YESNO | MB_ICONWARNING) != IDYES) return;

    WCHAR path[MAX_PATH];
    wcscpy_s(path, MAX_PATH, g_fileList[g_fileIndex]);

    /* Unload image first */
    if (g_image) { pfnGdipDisposeImage(g_image); g_image = NULL; }

    /* Delete */
    if (!DeleteFileW(path)) {
        MessageBoxW(g_hwnd, L"Could not delete file.", APP_NAME, MB_ICONERROR);
        LoadImage_File(path);
        return;
    }

    /* Remove from list */
    for (int i = g_fileIndex; i < g_fileCount - 1; i++)
        memcpy(g_fileList[i], g_fileList[i + 1], MAX_PATH * sizeof(WCHAR));
    g_fileCount--;

    if (g_fileCount == 0) { g_fileIndex = -1; UpdateTitle(); InvalidateRect(g_hwnd, NULL, FALSE); return; }
    if (g_fileIndex >= g_fileCount) g_fileIndex = g_fileCount - 1;
    LoadImage_File(g_fileList[g_fileIndex]);
}

/* ── Clipboard ───────────────────────────────────────────── */
static void CopyToClipboard(void)
{
    if (!g_image) return;

    /* Create a DIB from the GDI+ image */
    HBITMAP hbm = NULL;
    /* Use GdipCreateHBITMAPFromBitmap via casting—image is a GpBitmap */
    GpStatus st = pfnGdipCreateHBITMAPFromBitmap((GpBitmap*)g_image, &hbm, 0xFFFFFFFF);
    if (st != 0 || !hbm) { MessageBoxW(g_hwnd, L"Clipboard copy failed.", APP_NAME, MB_ICONERROR); return; }

    if (OpenClipboard(g_hwnd)) {
        EmptyClipboard();
        SetClipboardData(CF_BITMAP, hbm);
        CloseClipboard();
        /* hbm now owned by clipboard */
    } else {
        DeleteObject(hbm);
    }
}

/* ── Open file dialog ────────────────────────────────────── */
static void OpenFileDialog(void)
{
    WCHAR path[MAX_PATH] = {0};
    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = g_hwnd;
    ofn.lpstrFilter = L"Image Files\0*.jpg;*.jpeg;*.png;*.gif;*.bmp\0All Files\0*.*\0";
    ofn.lpstrFile   = path;
    ofn.nMaxFile    = MAX_PATH;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
    ofn.lpstrTitle  = L"Open Image";

    if (GetOpenFileNameW(&ofn)) {
        BuildFileList(path);
        LoadImage_File(path);
    }
}

/* ── Help ────────────────────────────────────────────────── */
static void ShowHelp(void)
{
    MessageBoxW(g_hwnd,
        L"FastView — Keyboard Shortcuts\n\n"
        L"←/→          Previous / Next image\n"
        L"+/-           Zoom in / out\n"
        L"0             Fit to window\n"
        L"1             Actual size (100%)\n"
        L"R             Rotate 90° clockwise\n"
        L"L             Rotate 90° counter-clockwise\n"
        L"F             Toggle fullscreen\n"
        L"Del           Delete current file\n"
        L"Ctrl+C        Copy image to clipboard\n"
        L"Ctrl+O        Open file\n"
        L"Esc           Exit / exit fullscreen\n"
        L"F1            This help\n\n"
        L"Mouse:\n"
        L"Scroll        Zoom\n"
        L"Drag          Pan\n"
        L"Double-click  Toggle fullscreen",
        L"FastView Help", MB_ICONINFORMATION);
}

/* ── Window procedure ────────────────────────────────────── */
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {

    case WM_CREATE:
        DragAcceptFiles(hwnd, TRUE);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        Render(hdc, &rc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1; /* handled in WM_PAINT */

    case WM_SIZE:
        FitToWindow();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_KEYDOWN: {
        BOOL ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (ctrl) {
            if (wp == 'O') { OpenFileDialog(); return 0; }
            if (wp == 'C') { CopyToClipboard(); return 0; }
        }
        switch (wp) {
        case VK_LEFT:   NextImage(-1); break;
        case VK_RIGHT:  NextImage(+1); break;
        case VK_OEM_PLUS: case VK_ADD: {
            RECT r; GetClientRect(hwnd, &r);
            SetZoom(g_zoom * ZOOM_STEP, r.right/2, r.bottom/2);
            UpdateTitle(); InvalidateRect(hwnd, NULL, FALSE); break;
        }
        case VK_OEM_MINUS: case VK_SUBTRACT: {
            RECT r; GetClientRect(hwnd, &r);
            SetZoom(g_zoom / ZOOM_STEP, r.right/2, r.bottom/2);
            UpdateTitle(); InvalidateRect(hwnd, NULL, FALSE); break;
        }
        case '0': FitToWindow(); UpdateTitle(); InvalidateRect(hwnd, NULL, FALSE); break;
        case '1': {
            RECT r; GetClientRect(hwnd, &r);
            g_panX = r.right/2  - (int)g_imgW/2;
            g_panY = r.bottom/2 - (int)g_imgH/2;
            g_zoom = 1.0f; UpdateTitle(); InvalidateRect(hwnd, NULL, FALSE); break;
        }
        case 'F': ToggleFullscreen(); break;
        case 'R': {
            if (!g_image) break;
            pfnGdipImageRotateFlip(g_image, 1); /* 90 CW */
            UINT tmp = g_imgW; g_imgW = g_imgH; g_imgH = tmp;
            FitToWindow(); UpdateTitle(); InvalidateRect(hwnd, NULL, FALSE); break;
        }
        case 'L': {
            if (!g_image) break;
            pfnGdipImageRotateFlip(g_image, 3); /* 90 CCW */
            UINT tmp = g_imgW; g_imgW = g_imgH; g_imgH = tmp;
            FitToWindow(); UpdateTitle(); InvalidateRect(hwnd, NULL, FALSE); break;
        }
        case VK_DELETE: DeleteCurrentFile(); break;
        case VK_F1:     ShowHelp(); break;
        case VK_ESCAPE:
            if (g_fullscreen) ToggleFullscreen();
            else PostQuitMessage(0);
            break;
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        float factor = (delta > 0) ? ZOOM_STEP : 1.0f / ZOOM_STEP;
        SetZoom(g_zoom * factor, pt.x, pt.y);
        UpdateTitle(); InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_LBUTTONDOWN:
        if (!g_image) break;
        g_dragging  = TRUE;
        g_dragStart.x = GET_X_LPARAM(lp);
        g_dragStart.y = GET_Y_LPARAM(lp);
        g_panStartX = g_panX;
        g_panStartY = g_panY;
        SetCapture(hwnd);
        return 0;

    case WM_MOUSEMOVE:
        if (g_dragging) {
            g_panX = g_panStartX + (GET_X_LPARAM(lp) - g_dragStart.x);
            g_panY = g_panStartY + (GET_Y_LPARAM(lp) - g_dragStart.y);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_LBUTTONUP:
        if (g_dragging) { g_dragging = FALSE; ReleaseCapture(); }
        return 0;

    case WM_LBUTTONDBLCLK:
        ToggleFullscreen();
        return 0;

    case WM_DROPFILES: {
        WCHAR path[MAX_PATH];
        if (DragQueryFileW((HDROP)wp, 0, path, MAX_PATH)) {
            BuildFileList(path);
            LoadImage_File(path);
        }
        DragFinish((HDROP)wp);
        return 0;
    }

    case WM_DESTROY:
        if (g_image) pfnGdipDisposeImage(g_image);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ── Entry point ─────────────────────────────────────────── */
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    LPWSTR lpCmdLine, int nCmdShow)
{
    (void)hPrevInstance;

    if (!InitGdiPlus()) {
        MessageBoxW(NULL, L"Failed to initialize GDI+.\nPlease ensure gdiplus.dll is available.",
                    APP_NAME, MB_ICONERROR);
        return 1;
    }

    /* Register window class */
    WNDCLASSEXW wc = {0};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hIcon         = LoadIconW(NULL, IDI_APPLICATION);
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(30, 30, 30));
    wc.lpszClassName = L"FastViewClass";
    wc.hIconSm       = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassExW(&wc);

    /* Create window */
    g_hwnd = CreateWindowExW(
        WS_EX_ACCEPTFILES,
        L"FastViewClass", APP_NAME,
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 900, 650,
        NULL, NULL, hInstance, NULL);

    if (!g_hwnd) { ShutdownGdiPlus(); return 1; }

    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    /* Load file from command line if provided */
    int argc;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2) {
        WCHAR fullPath[MAX_PATH];
        GetFullPathNameW(argv[1], MAX_PATH, fullPath, NULL);
        BuildFileList(fullPath);
        LoadImage_File(fullPath);
        LocalFree(argv);
    } else {
        if (argv) LocalFree(argv);
        UpdateTitle();
    }

    /* Message loop */
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ShutdownGdiPlus();
    return (int)msg.wParam;
}