/* 轻量聊天室 · 离线微型 Win32 安装向导 (纯 C, 不链接 CRT)
 * 客户端已用 UPX --ultra-brute 压缩后原样内嵌: 安装时完全不需要联网/服务器, 也无需解压。
 * 功能: 输入/选择安装目录 -> 校验内嵌客户端 SHA-256 -> 原样写入目录与初始配置
 * 静默: 轻量聊天室安装向导.exe --silent --dir <目录> [--no-shortcuts] [--no-launch]
 * 构建: bash installer/build_installer_native.sh [--test]
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <bcrypt.h>
#include <stddef.h>
#include "meta_gen.h"

#define BUF_SZ 600
#define IDR_PAYLOAD 101

enum { IDC_EDIT_DIR = 201, IDC_BTN_BROWSE, IDC_STATUS, IDC_BTN_INSTALL };

static HINSTANCE g_inst;
static HWND g_hwnd, g_edit, g_browse, g_status, g_btn;
static int g_done, g_busy;
static wchar_t g_dir[300], g_target[320], g_tmp[340], g_cfg[320], g_msg[384];
static char g_body[256];

/* 无 CRT 时供结构体零初始化(= {})等使用的内存函数(避免被编译器内联成对自身的调用) */
void* memcpy(void* dst, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    while (n--) *d++ = *s++;
    return dst;
}
void* memset(void* dst, int v, size_t n) {
    unsigned char* d = (unsigned char*)dst;
    while (n--) *d++ = (unsigned char)v;
    return dst;
}

static int eq_w(const wchar_t* a, const wchar_t* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int starts_w(const wchar_t* s, const wchar_t* p) {
    while (*p) if (*s++ != *p++) return 0;
    return 1;
}

static void trim_path(wchar_t* s) {
    wchar_t* p = s;
    while (*p == L' ' || *p == L'\t' || *p == L'"') p++;
    if (p != s) {
        wchar_t* d = s;
        while ((*d++ = *p++) != 0) {}
    }
    int n = lstrlenW(s);
    while (n > 0 && (s[n - 1] == L' ' || s[n - 1] == L'\t' || s[n - 1] == L'"')) s[--n] = 0;
    for (wchar_t* q = s; *q; q++) if (*q == L'/') *q = L'\\';
    while (n > 3 && s[n - 1] == L'\\') s[--n] = 0;
}

static void default_dir(wchar_t* out) {
    wchar_t base[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH))
        if (!GetEnvironmentVariableW(L"USERPROFILE", base, MAX_PATH)) lstrcpynW(base, L".", MAX_PATH);
    wsprintfW(out, L"%s\\Programs\\%s", base, APP_NAME);
}

static int ensure_dir(const wchar_t* path) {
    wchar_t tmp[BUF_SZ];
    lstrcpynW(tmp, path, BUF_SZ);
    int n = lstrlenW(tmp);
    for (int i = 3; i < n; i++) {
        if (tmp[i] == L'\\') {
            tmp[i] = 0;
            CreateDirectoryW(tmp, 0);
            tmp[i] = L'\\';
        }
    }
    CreateDirectoryW(tmp, 0);
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static int sha256_ok(const unsigned char* data, DWORD len) {
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_HASH_HANDLE hash = 0;
    UCHAR* obj = 0;
    UCHAR digest[32];
    ULONG objLen = 0, got = 0;
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, 0, 0) < 0) return 0;
    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &got, 0);
    obj = HeapAlloc(GetProcessHeap(), 0, objLen ? objLen : 1);
    if (obj && BCryptCreateHash(alg, &hash, obj, objLen, 0, 0, 0) >= 0) {
        if (BCryptHashData(hash, (PUCHAR)data, len, 0) >= 0 &&
            BCryptFinishHash(hash, digest, 32, 0) >= 0) {
            ok = 1;
            for (int i = 0; i < 32; i++) if (digest[i] != CLIENT_SHA256[i]) { ok = 0; break; }
        }
        BCryptDestroyHash(hash);
    }
    if (obj) HeapFree(GetProcessHeap(), 0, obj);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static const wchar_t* err_text(int rc) {
    switch (rc) {
    case 10: return L"请选择安装目录";
    case 11: return L"无法创建安装目录，请检查路径/权限";
    case 12: return L"内存不足，无法安装客户端";
    case 13: return L"安装包损坏：解压客户端失败";
    case 15: return L"客户端校验失败（SHA-256 不符）";
    case 16: return L"无法写入安装目录，请检查磁盘空间/权限";
    case 17: return L"目标程序正在运行，请先关闭「轻量聊天室」后重试";
    case 18: return L"替换客户端程序失败";
    default: return L"安装失败";
    }
}

static int install_to(const wchar_t* dir_in) {
    lstrcpynW(g_dir, dir_in, BUF_SZ);
    trim_path(g_dir);
    if (!g_dir[0]) return 10;
    if (lstrlenW(g_dir) > 250) return 11;
    wsprintfW(g_target, L"%s\\%s", g_dir, EXE_NAME);
    wsprintfW(g_tmp, L"%s.installing", g_target);
    if (!ensure_dir(g_dir)) return 11;

    /* 读取内嵌载荷(构建期已把客户端用 UPX --ultra-brute 压到 ~309KB 后原样内嵌, 无需解压) */
    HRSRC hr = FindResourceW(g_inst, MAKEINTRESOURCEW(IDR_PAYLOAD), RT_RCDATA);
    if (!hr) return 13;
    HGLOBAL hg = LoadResource(g_inst, hr);
    const unsigned char* blob = hg ? (const unsigned char*)LockResource(hg) : 0;
    DWORD blobSize = SizeofResource(g_inst, hr);
    if (!blob || blobSize != (DWORD)CLIENT_SIZE) return 13;
    if (!sha256_ok(blob, blobSize)) return 15;

    HANDLE h = CreateFileW(g_tmp, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (h == INVALID_HANDLE_VALUE) return 16;
    DWORD written = 0;
    BOOL wok = WriteFile(h, blob, blobSize, &written, 0);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!wok || written != blobSize) {
        DeleteFileW(g_tmp);
        return 16;
    }
    if (!MoveFileExW(g_tmp, g_target, MOVEFILE_REPLACE_EXISTING)) {
        DWORD e = GetLastError();
        DeleteFileW(g_tmp);
        return (e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED) ? 17 : 18;
    }

    wsprintfW(g_cfg, L"%s\\%s", g_dir, CFG_NAME);
    if (GetFileAttributesW(g_cfg) == INVALID_FILE_ATTRIBUTES) {
        wsprintfA(g_body,
            "{\n"
            "  \"server\": \"%s\",\n"
            "  \"nickname\": \"\",\n"
            "  \"room\": \"\\u5927\\u5385\",\n"
            "  \"password\": \"\",\n"
            "  \"vad_threshold\": 0.5,\n"
            "  \"vad_hangover_ms\": 200,\n"
            "  \"agc_target_rms\": 4000.0\n"
            "}\n", DEFAULT_SERVER);
        HANDLE cf = CreateFileW(g_cfg, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
        if (cf != INVALID_HANDLE_VALUE) {
            DWORD wr = 0;
            WriteFile(cf, g_body, (DWORD)lstrlenA(g_body), &wr, 0);
            CloseHandle(cf);
        }
    }
    return 0;
}

static void browse_folder(void) {
    wchar_t cur[BUF_SZ] = {};
    wchar_t disp[MAX_PATH] = {};
    BROWSEINFOW bi = {};
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = disp;
    bi.lpszTitle = L"选择安装目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS;
    HRESULT ci = CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        if (SHGetPathFromIDListW(pidl, cur)) SetWindowTextW(g_edit, cur);
        CoTaskMemFree(pidl);
    }
    if (ci >= 0) CoUninitialize();
}

static void enable_ui(BOOL on) {
    EnableWindow(g_edit, on);
    EnableWindow(g_browse, on);
    EnableWindow(g_btn, on);
}

static HWND mk(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, DWORD ex) {
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_hwnd, (HMENU)(INT_PTR)id, g_inst, 0);
    SendMessageW(c, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    return c;
}

static void on_install(void) {
    if (g_done) { DestroyWindow(g_hwnd); return; }
    if (g_busy) return;
    wchar_t dir[BUF_SZ];
    GetWindowTextW(g_edit, dir, BUF_SZ);
    g_busy = 1;
    enable_ui(FALSE);
    SetWindowTextW(g_status, L"正在安装，请稍候…");
    UpdateWindow(g_hwnd);
    int rc = install_to(dir);
    g_busy = 0;
    if (rc) {
        lstrcpynW(g_msg, err_text(rc), BUF_SZ);
        SetWindowTextW(g_status, g_msg);
        enable_ui(TRUE);
        MessageBoxW(g_hwnd, g_msg, L"轻量聊天室 安装向导", MB_OK | MB_ICONWARNING);
        return;
    }
    wsprintfW(g_msg, L"安装完成，安装位置：%s", g_target);
    SetWindowTextW(g_status, g_msg);
    SetWindowTextW(g_btn, L"完成");
    EnableWindow(g_btn, TRUE);
    SetFocus(g_btn);
    g_done = 1;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CREATE) {
        g_hwnd = hwnd;
        mk(L"STATIC", L"安装 轻量聊天室", SS_LEFT, 16, 14, 420, 26, 0, 0);
        mk(L"STATIC", L"安装目录", SS_LEFT, 16, 48, 200, 18, 0, 0);
        g_edit = mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 16, 68, 350, 24, IDC_EDIT_DIR, WS_EX_CLIENTEDGE);
        SendMessageW(g_edit, EM_SETLIMITTEXT, 250, 0);
        g_browse = mk(L"BUTTON", L"浏览…", WS_TABSTOP | BS_PUSHBUTTON, 372, 67, 76, 26, IDC_BTN_BROWSE, 0);
        g_status = mk(L"STATIC", L"准备就绪", SS_LEFT, 16, 104, 432, 38, IDC_STATUS, 0);
        g_btn = mk(L"BUTTON", L"开始安装", WS_TABSTOP | BS_DEFPUSHBUTTON, 340, 150, 108, 28, IDC_BTN_INSTALL, 0);
        default_dir(g_dir);
        SetWindowTextW(g_edit, g_dir);
        return 0;
    }
    if (msg == WM_COMMAND) {
        int id = LOWORD(wp);
        if (id == IDC_BTN_BROWSE && !g_busy && !g_done) browse_folder();
        else if (id == IDC_BTN_INSTALL) on_install();
        return 0;
    }
    if (msg == WM_CLOSE) { DestroyWindow(hwnd); return 0; }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (msg == WM_CTLCOLORSTATIC) {
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int silent_main(void) {
    int argc = 0, rc;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t* dir = 0;
    if (argv) {
        for (int i = 1; i < argc; i++) {
            if (eq_w(argv[i], L"--dir") && i + 1 < argc) dir = argv[++i];
            else if (starts_w(argv[i], L"--dir=")) dir = argv[i] + 6;
        }
    }
    if (dir) lstrcpynW(g_dir, dir, BUF_SZ);
    else default_dir(g_dir);
    rc = install_to(g_dir);
    if (argv) LocalFree(argv);
    return rc ? 1 : 0;
}

void WINAPI entry(void) {
    int argc = 0, silent = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; i++) if (eq_w(argv[i], L"--silent")) silent = 1;
        LocalFree(argv);
    }
    if (silent) ExitProcess((UINT)silent_main());

    g_inst = GetModuleHandleW(0);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(0, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"LightChatSetupC";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(WS_EX_CONTROLPARENT | WS_EX_APPWINDOW, wc.lpszClassName, L"轻量聊天室 安装向导",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT, 468, 216,
        0, 0, g_inst, 0);
    if (!g_hwnd) ExitProcess(1);
    ShowWindow(g_hwnd, SW_SHOW);
    MSG msg;
    while (GetMessageW(&msg, 0, 0, 0) > 0) {
        if (!IsDialogMessageW(g_hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    ExitProcess(0);
}
