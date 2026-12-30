// 轻量多人聊天室 · 原生极轻量客户端 (C++ / Win32)
// 无 Python / Tk / OpenSSL / PortAudio 运行时: WinHTTP(WebSocket+TLS) + WinMM + BCrypt + GDI
// 协议: JSON WebSocket(/ws); 语音为 48kHz Opus(20ms 帧, 48/32/24/16kbps 四档自适应, FEC+DTX 冗余15%),
// 二进制帧 [0xA2][seq][opus包], 能力协商 cap.opus; 与旧 PCM 客户端同房互不互通。
// /update/* 在线更新(清单 + SHA-256 校验 + 替换重启)。

#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <winhttp.h>
#include <mmsystem.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <bcrypt.h>
#include <objbase.h>
#include <objidl.h>
#include <gdiplus.h>
#include <uxtheme.h>
#include <mmdeviceapi.h>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <thread>
#include <atomic>
#include <algorithm>
#include <functional>
#include <cmath>
#include <malloc.h>
#include <opus/opus.h>
#include "voice_quality.h"
#include "voice_dsp.h"

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

static const char* CLIENT_VERSION = "1.7.7";
static const wchar_t* APP_TITLE = L"轻量多人聊天室 · 原生客户端";
static const char* UA_CLIENT = "LightChatroomNative/1.7.7";
static const char* UA_UPDATER = "LightChatroomUpdater/1.0";

static const int SR = 48000;         // 采样率(Opus/RNNoise 原生 48kHz)
static const int CAP_FRAME = 960;    // 采集帧采样数(20ms @48kHz, Opus 帧长)
static const int OUT_BLOCK = 960;    // 播放缓冲采样数(20ms), 与采集帧 CAP_FRAME 对齐
static const int QUALITY_WINDOW_MS = 2000; // 丢包统计/码率评估窗口(2s)
static const int HIST_MAX = 1000;    // 本机每个房间最多保留条数
[[maybe_unused]] static const uint8_t BIN_MAGIC = 0xA1;       // 旧 PCM 帧(仅识别, 不再发送)
static const uint8_t BIN_MAGIC_OPUS = 0xA2;  // Opus 帧
static const int BIN_C2S_HEAD = 3;   // [0xA1][seq:2B 大端]
static const int BIN_S2C_HEAD = 7;   // [0xA1][from:4B][seq:2B][pcm...]
// 自适应抖动缓冲: 与 Python 版 native_client.py 的 push_frame 口径一致
static const int JITTER_MIN_MS = 40;   // 自动抖动缓冲默认下限 ms
static const int JITTER_MAX_MS = 80;   // 自动抖动缓冲默认上限 ms
static const int JITTER_LO_LIMIT = 20; // 可调范围极限 ms
static const int JITTER_HI_LIMIT = 200;
// 应用层心跳/半开检测: WinHTTP 内部自动回应服务端 PING, 控制帧对应用不可见,
// 所以复用服务端已有的 signal 定向回显通道做探测(不广播、不写聊天记录),
// 由看门狗按"最近一次收到服务端帧"判定半开。
static const long long HEARTBEAT_INTERVAL_MS = 20000; // 静默时的探测间隔
static const long long HALF_OPEN_TIMEOUT_MS = 45000;  // 连续无回应判定半开
static const int RECONNECT_MAX = 5;                 // 最大连续重连次数
static const int RECONNECT_BACKOFF_MS[RECONNECT_MAX] = {1000, 2000, 4000, 8000, 16000};
static long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------------- 字符串工具 ----------------
static std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
static std::string narrow(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::wstring wtrim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) a++;
    while (b > a && (s[b-1] == L' ' || s[b-1] == L'\t' || s[b-1] == L'\r' || s[b-1] == L'\n')) b--;
    return s.substr(a, b - a);
}
static std::string strim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b-1] == ' ' || s[b-1] == '\t' || s[b-1] == '\r' || s[b-1] == '\n')) b--;
    return s.substr(a, b - a);
}
static std::string to_lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
static std::wstring get_window_text(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(n, L'\0');
    if (n) GetWindowTextW(h, s.data(), n + 1);
    return s;
}
static void set_window_text(HWND h, const std::wstring& s) {
    if (h) SetWindowTextW(h, s.c_str());
}

// ---------------- 轻量 JSON 读写 ----------------
static void json_escape_into(const std::string& in, std::string& out) {
    out.push_back('"');
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf;
                } else out.push_back((char)c);
        }
    }
    out.push_back('"');
}
static std::string json_quote(const std::string& s) {
    std::string out; out.reserve(s.size() + 2); json_escape_into(s, out); return out;
}
static void append_utf8(std::string& out, unsigned cp) {
    if (cp <= 0x7F) out.push_back((char)cp);
    else if (cp <= 0x7FF) { out.push_back((char)(0xC0 | (cp >> 6))); out.push_back((char)(0x80 | (cp & 0x3F))); }
    else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
// i 指向开头的引号; 成功后 i 指向结束引号之后
static bool json_parse_string_at(const std::string& s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    i++;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') { out.push_back(c); continue; }
        if (i >= s.size()) return false;
        char e = s[i++];
        switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (i + 4 > s.size()) return false;
                unsigned cp = 0;
                for (int k = 0; k < 4; k++) { int v = hexval(s[i++]); if (v < 0) return false; cp = (cp << 4) | v; }
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i+1] == 'u') {
                    unsigned lo = 0; size_t save = i; i += 2;
                    for (int k = 0; k < 4; k++) { int v = hexval(s[i++]); if (v < 0) { i = save; break; } lo = (lo << 4) | v; }
                    if (lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    else i = save;
                }
                append_utf8(out, cp);
                break;
            }
            default: return false;
        }
    }
    return false;
}
static void json_skip_string(const std::string& s, size_t& i) {
    if (i >= s.size() || s[i] != '"') return;
    i++;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '\\') { if (i < s.size()) i++; }
        else if (c == '"') return;
    }
}
static void json_skip_value(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    if (i >= s.size()) return;
    char c = s[i];
    if (c == '"') { json_skip_string(s, i); return; }
    if (c == '{' || c == '[') {
        char open = c, close = c == '{' ? '}' : ']'; int depth = 0;
        while (i < s.size()) {
            char d = s[i];
            if (d == '"') { json_skip_string(s, i); continue; }
            if (d == open) depth++;
            else if (d == close) { depth--; i++; if (depth == 0) return; continue; }
            i++;
        }
        return;
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' && s[i] != ' ' && s[i] != '\r' && s[i] != '\n' && s[i] != '\t') i++;
}
// 在顶层对象中查找 key, 返回其值区间 [vs, ve)
static bool json_find_field(const std::string& s, const char* key, size_t& vs, size_t& ve) {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) i++;
    if (i >= s.size() || s[i] != '{') return false;
    i++;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r' || s[i] == ',')) i++;
        if (i >= s.size() || s[i] == '}') return false;
        if (s[i] != '"') return false;
        std::string k;
        if (!json_parse_string_at(s, i, k)) return false;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
        if (i >= s.size() || s[i] != ':') return false;
        i++;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
        vs = i;
        json_skip_value(s, i);
        ve = i;
        if (k == key) return true;
    }
    return false;
}
static bool json_get_string(const std::string& s, const char* key, std::string& out) {
    out.clear(); // json_parse_string_at 是追加语义, 复用同一个 out 时不能累加
    size_t vs, ve;
    if (!json_find_field(s, key, vs, ve)) return false;
    if (vs >= s.size() || s[vs] != '"') return false;
    return json_parse_string_at(s, vs, out);
}
static bool json_get_number(const std::string& s, const char* key, double& out) {
    size_t vs, ve;
    if (!json_find_field(s, key, vs, ve)) return false;
    std::string sub = s.substr(vs, ve - vs);
    char* end = nullptr;
    double v = strtod(sub.c_str(), &end);
    if (end == sub.c_str()) return false;
    out = v; return true;
}
static bool json_get_int(const std::string& s, const char* key, long long& out) {
    double d;
    if (!json_get_number(s, key, d)) return false;
    out = (long long)d; return true;
}
static bool json_get_raw(const std::string& s, const char* key, std::string& out) {
    size_t vs, ve;
    if (!json_find_field(s, key, vs, ve)) return false;
    out = s.substr(vs, ve - vs); return true;
}
static bool json_get_bool(const std::string& s, const char* key, bool& out) {
    std::string raw;
    if (!json_get_raw(s, key, raw)) return false;
    if (raw == "true") { out = true; return true; }
    if (raw == "false") { out = false; return true; }
    return false;
}

// ---------------- Base64 ----------------
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static std::string b64_encode(const uint8_t* p, size_t n) {
    std::string out;
    out.reserve(((n + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= n) {
        unsigned v = (p[i] << 16) | (p[i+1] << 8) | p[i+2];
        out.push_back(B64[(v >> 18) & 63]); out.push_back(B64[(v >> 12) & 63]);
        out.push_back(B64[(v >> 6) & 63]); out.push_back(B64[v & 63]);
        i += 3;
    }
    if (i + 1 == n) {
        unsigned v = p[i] << 16;
        out.push_back(B64[(v >> 18) & 63]); out.push_back(B64[(v >> 12) & 63]);
        out.push_back('='); out.push_back('=');
    } else if (i + 2 == n) {
        unsigned v = (p[i] << 16) | (p[i+1] << 8);
        out.push_back(B64[(v >> 18) & 63]); out.push_back(B64[(v >> 12) & 63]);
        out.push_back(B64[(v >> 6) & 63]); out.push_back('=');
    }
    return out;
}
static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
// 严格解码(同 Python base64.b64decode(validate=True)); 返回写入字节数, -1 失败
static int b64_decode(const std::string& s, uint8_t* out, size_t cap) {
    size_t n = s.size();
    if (n == 0 || (n % 4) != 0) return -1;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 4) {
        char c0 = s[i], c1 = s[i+1], c2 = s[i+2], c3 = s[i+3];
        int v0 = b64_val(c0), v1 = b64_val(c1);
        if (v0 < 0 || v1 < 0) return -1;
        bool pad2 = (c2 == '='), pad3 = (c3 == '=');
        if (pad2 && !pad3) return -1;
        if ((pad2 || pad3) && i + 4 != n) return -1;
        int v2 = pad2 ? 0 : b64_val(c2);
        int v3 = pad3 ? 0 : b64_val(c3);
        if ((!pad2 && v2 < 0) || (!pad3 && v3 < 0)) return -1;
        unsigned v = (unsigned)((v0 << 18) | (v1 << 12) | (v2 << 6) | v3);
        if (o >= cap) return -1;
        out[o++] = (uint8_t)((v >> 16) & 0xFF);
        if (!pad2) { if (o >= cap) return -1; out[o++] = (uint8_t)((v >> 8) & 0xFF); }
        if (!pad3) { if (o >= cap) return -1; out[o++] = (uint8_t)(v & 0xFF); }
    }
    return (int)o;
}

// ---------------- 地址解析 ----------------
static std::wstring http_base_from(const std::wstring& raw) {
    std::string s = strim(narrow(wtrim(raw)));
    if (s.empty()) return L"";
    bool has_scheme = s.find("://") != std::string::npos;
    if (!has_scheme) {
        std::string first = s.substr(0, s.find('/'));
        size_t cpos = first.find(':');
        if (cpos != std::string::npos && first.find(']') == std::string::npos) first = first.substr(0, cpos);
        bool local = (first == "localhost" || first == "127.0.0.1" || first == "[::1]" || first == "::1");
        s = (local ? "http://" : "https://") + s;
    }
    std::string scheme = to_lower(s.substr(0, s.find("://")));
    std::string rest = s.substr(s.find("://") + 3);
    std::string authority = rest.substr(0, rest.find('/'));
    std::string out_scheme = (scheme == "http" || scheme == "ws") ? "http" : "https";
    return widen(out_scheme + "://" + authority);
}
static std::wstring ws_url_from(const std::wstring& raw) {
    std::string s = strim(narrow(wtrim(raw)));
    if (s.empty()) return L"";
    if (s.rfind("ws://", 0) != 0 && s.rfind("wss://", 0) != 0) {
        if (s.find("://") == std::string::npos) {
            std::string first = s.substr(0, s.find('/'));
            size_t cpos = first.find(':');
            if (cpos != std::string::npos && first.find(']') == std::string::npos) first = first.substr(0, cpos);
            bool local = (first == "localhost" || first == "127.0.0.1" || first == "[::1]" || first == "::1");
            s = (local ? "http://" : "https://") + s;
        }
    }
    size_t p = s.find("://");
    if (p == std::string::npos) return L"";
    std::string scheme = to_lower(s.substr(0, p));
    std::string rest = s.substr(p + 3);
    size_t slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string path = slash == std::string::npos ? "" : rest.substr(slash);
    while (!path.empty() && path.back() == '/') path.pop_back();
    if (path.size() >= 3 && path.compare(path.size() - 3, 3, "/ws") == 0) path.erase(path.size() - 3);
    std::string out;
    if (scheme == "ws" || scheme == "http") out = "ws";
    else if (scheme == "wss" || scheme == "https") out = "wss";
    else return L"";
    return widen(out + "://" + authority + path + "/ws");
}
static bool parse_host_port(const std::string& authority, bool default_secure, std::wstring& host, INTERNET_PORT& port) {
    std::string h = authority, p;
    if (!h.empty() && h[0] == '[') {
        size_t e = h.find(']');
        if (e == std::string::npos) return false;
        host = widen(h.substr(0, e + 1));
        if (e + 1 < h.size() && h[e+1] == ':') p = h.substr(e + 2);
        else p = "";
    } else {
        size_t c = h.rfind(':');
        if (c != std::string::npos) { p = h.substr(c + 1); h = h.substr(0, c); }
        host = widen(h);
    }
    if (host.empty()) return false;
    port = default_secure ? 443 : 80;
    if (!p.empty()) {
        long v = strtol(p.c_str(), nullptr, 10);
        if (v <= 0 || v > 65535) return false;
        port = (INTERNET_PORT)v;
    }
    return true;
}
static bool parse_http_url(const std::string& url, bool& secure, std::wstring& host, INTERNET_PORT& port, std::wstring& path) {
    size_t p = url.find("://");
    if (p == std::string::npos) return false;
    std::string scheme = to_lower(url.substr(0, p));
    secure = (scheme == "https" || scheme == "wss");
    std::string rest = url.substr(p + 3);
    size_t slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string pth = slash == std::string::npos ? "/" : rest.substr(slash);
    if (!parse_host_port(authority, secure, host, port)) return false;
    path = widen(pth);
    return true;
}
static std::string url_encode_component(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out.push_back((char)c);
        else { out.push_back('%'); out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
    }
    return out;
}

// ---------------- 路径 / 配置 / 历史 ----------------
static std::wstring exe_dir() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, n);
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}
static std::wstring exe_path() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return std::wstring(buf, n);
}
// 配置放在 %APPDATA%\LightChatroom\native_client_config.json(与更新/安装目录解耦, 升级不丢设置);
// 旧版放在 exe 同目录: 首次启动自动复制迁移到 APPDATA, 保留旧文件不删.
static std::wstring config_dir() {
    wchar_t buf[1024];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (!n || n >= sizeof(buf) / sizeof(buf[0])) return exe_dir();
    std::wstring s(buf, n);
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    if (s.empty()) return exe_dir();
    return s + L"\\LightChatroom";
}
static std::wstring config_path() { return config_dir() + L"\\native_client_config.json"; }
static std::wstring legacy_config_path() { return exe_dir() + L"\\native_client_config.json"; }
static bool ensure_config_dir_rec(const std::wstring& d) {
    if (d.empty()) return false;
    if (GetFileAttributesW(d.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    size_t pos = d.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) {
        std::wstring parent = d.substr(0, pos);
        ensure_config_dir_rec(parent);
    }
    if (CreateDirectoryW(d.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}
static bool ensure_config_dir() { return ensure_config_dir_rec(config_dir()); }
static void migrate_legacy_config() {
    std::wstring prim = config_path(), legacy = legacy_config_path();
    if (prim == legacy) return;
    if (GetFileAttributesW(prim.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    if (GetFileAttributesW(legacy.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    ensure_config_dir();
    CopyFileW(legacy.c_str(), prim.c_str(), FALSE);
}

// 通话质量设置(全局一份; 音频回调/设置窗口/配置读写共用)
struct AudioSettings {
    std::atomic<bool> bitrateAuto{true};     // true=在 [bitrateMin,bitrateMax] 内自适应; false=手动固定 manualBitrate
    std::atomic<int> bitrateMin{0};          // 自适应下限 kbps 语义 0~48 (0 表示不设下限, 实际最低 6k)
    std::atomic<int> bitrateMax{48};         // 自适应上限 kbps 0~48
    std::atomic<int> manualBitrate{20000};   // 手动固定码率 bps
    std::atomic<bool> nack{false};           // NACK 重传(默认关)
    std::atomic<bool> aec{false};            // 回声消除(默认关)
    std::atomic<bool> highpass{false};       // 播放端 80Hz 高通(默认关)
    std::atomic<bool> jitterAuto{true};      // 抖动缓冲自动(默认是): 在 [jitterMin,jitterMax] 内按实测抖动自适应
    std::atomic<int> jitterMin{JITTER_MIN_MS};  // 自动抖动下限 ms (20~200)
    std::atomic<int> jitterMax{JITTER_MAX_MS};  // 自动抖动上限 ms (20~200)
    std::atomic<int> jitterMs{60};           // 手动固定抖动缓冲 ms (20~200)
    std::atomic<bool> nsEnabled{false};      // 降噪(默认关)
    std::atomic<int> nsStrength{50};         // 降噪强度 0~100
    std::atomic<double> vadThreshold{0.5};   // VAD 灵敏度 0~1 (默认 0.5 对应原峰值 100)
    std::atomic<int> vadHangoverMs{200};     // VAD 尾音 ms
    std::atomic<bool> agcEnabled{false};     // AGC(默认关)
    std::atomic<int> agcTargetRms{4000};     // AGC 目标 RMS
    std::atomic<int> fecLoss{15};            // FEC 期望丢包率 %
};
static AudioSettings g_audio;

struct ConfigData { std::wstring server, nickname, room, password, room_password, owner_token, owner_room;
                    int mic_device = 0, speaker_device = 0;
                    std::wstring mic_device_name, speaker_device_name; // 设备热插拔后按名字重新定位(索引会随增删错位)
                    bool close_to_tray = true; };                      // 点关闭按钮: true=最小化到托盘后台, false=退出
static std::wstring normalize_server(const std::wstring& s) {
    std::wstring t = wtrim(s);
    // 首次启动不预填服务器: 空地址必须由用户手动输入, 不再回落到默认域名
    if (t.empty()) return L"";
    // 用户填写的地址(协议/端口/路径/任意域名)一律原样记忆, 下次启动原样回填;
    // 不再做旧域名→新域名迁移, 否则"记忆上一次输入"会被悄悄改写。
    return t;
}
// apply_audio=true: 同时把配置里的通话质量设置装载到 g_audio(启动/测试时);
// false: 只读基础字段, 不覆盖内存里的 g_audio(保存设置时用).
static ConfigData load_config(bool apply_audio = true) {
    // 无本地配置(首次启动): 服务器/昵称/口令全部留空由用户输入, 房间允许默认大厅
    ConfigData c; c.server = L""; c.room = L"大厅";
    migrate_legacy_config();
    std::wstring cpath = config_path();
    if (GetFileAttributesW(cpath.c_str()) == INVALID_FILE_ATTRIBUTES) cpath = legacy_config_path();
    HANDLE f = CreateFileW(cpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return c;
    DWORD sz = GetFileSize(f, nullptr); if (sz == INVALID_FILE_SIZE || sz > 1024 * 1024) { CloseHandle(f); return c; }
    std::string data(sz, '\0');
    DWORD rd = 0; ReadFile(f, data.data(), sz, &rd, nullptr); CloseHandle(f);
    data.resize(rd);
    std::string v;
    if (json_get_string(data, "server", v)) c.server = normalize_server(widen(v));
    if (json_get_string(data, "nickname", v)) c.nickname = widen(v);
    if (json_get_string(data, "room", v) && !v.empty()) c.room = widen(v);
    if (json_get_string(data, "password", v)) c.password = widen(v);
    if (json_get_string(data, "room_password", v)) c.room_password = widen(v);
    if (json_get_string(data, "owner_token", v)) c.owner_token = widen(v);
    if (json_get_string(data, "owner_room", v)) c.owner_room = widen(v);
    { long long d = 0; if (json_get_int(data, "mic_device", d) && d >= 0 && d < 1000) c.mic_device = (int)d; }
    { long long d = 0; if (json_get_int(data, "speaker_device", d) && d >= 0 && d < 1000) c.speaker_device = (int)d; }
    if (json_get_string(data, "mic_device_name", v)) c.mic_device_name = widen(v);
    if (json_get_string(data, "speaker_device_name", v)) c.speaker_device_name = widen(v);
    { long long d = 1; if (json_get_int(data, "close_to_tray", d)) c.close_to_tray = (d != 0); }
    if (apply_audio) {
        long long d = 0; double dv = 0;
        if (json_get_int(data, "bitrate_auto", d)) g_audio.bitrateAuto.store(d != 0);
        if (json_get_int(data, "bitrate_min", d)) g_audio.bitrateMin.store((int)std::max(0LL, std::min(48LL, d)));
        if (json_get_int(data, "bitrate_max", d)) g_audio.bitrateMax.store((int)std::max(0LL, std::min(48LL, d)));
        if (json_get_int(data, "bitrate_bps", d)) g_audio.manualBitrate.store((int)std::max(0LL, std::min(48000LL, d)));
        if (json_get_int(data, "nack", d)) g_audio.nack.store(d != 0);
        if (json_get_int(data, "aec", d)) g_audio.aec.store(d != 0);
        if (json_get_int(data, "highpass", d)) g_audio.highpass.store(d != 0);
        if (json_get_int(data, "fec_loss", d)) g_audio.fecLoss.store((int)std::max(0LL, std::min(40LL, d)));
        if (json_get_int(data, "jitter_auto", d)) g_audio.jitterAuto.store(d != 0);
        if (json_get_int(data, "jitter_min", d)) g_audio.jitterMin.store((int)std::max((long long)JITTER_LO_LIMIT, std::min((long long)JITTER_HI_LIMIT, d)));
        if (json_get_int(data, "jitter_max", d)) g_audio.jitterMax.store((int)std::max((long long)JITTER_LO_LIMIT, std::min((long long)JITTER_HI_LIMIT, d)));
        if (json_get_int(data, "jitter_ms", d)) g_audio.jitterMs.store((int)std::max(20LL, std::min(200LL, d)));
        if (g_audio.jitterMax.load() < g_audio.jitterMin.load()) {
            int t = g_audio.jitterMin.load();
            g_audio.jitterMin.store(g_audio.jitterMax.load());
            g_audio.jitterMax.store(t);
        }
        if (json_get_int(data, "ns_enabled", d)) g_audio.nsEnabled.store(d != 0);
        if (json_get_int(data, "ns_strength", d)) g_audio.nsStrength.store((int)std::max(0LL, std::min(100LL, d)));
        if (json_get_number(data, "vad_threshold", dv)) g_audio.vadThreshold.store(std::max(0.0, std::min(1.0, dv)));
        if (json_get_int(data, "vad_hangover_ms", d)) g_audio.vadHangoverMs.store((int)std::max(0LL, std::min(1000LL, d)));
        if (json_get_int(data, "agc_enabled", d)) g_audio.agcEnabled.store(d != 0);
        if (json_get_number(data, "agc_target_rms", dv)) g_audio.agcTargetRms.store((int)std::max(500.0, std::min(20000.0, dv)));
        if (g_audio.bitrateMax.load() < g_audio.bitrateMin.load()) {
            int mx = g_audio.bitrateMin.load();
            g_audio.bitrateMin.store(g_audio.bitrateMax.load());
            g_audio.bitrateMax.store(mx);
        }
    }
    if (c.owner_room != c.room) c.owner_token.clear();
    return c;
}
static void write_config(const ConfigData& c) {
    std::string out = "{\"server\": "; out += json_quote(narrow(c.server));
    out += ", \"nickname\": "; out += json_quote(narrow(c.nickname));
    out += ", \"room\": "; out += json_quote(narrow(c.room));
    out += ", \"password\": "; out += json_quote(narrow(c.password));
    out += ", \"room_password\": "; out += json_quote(narrow(c.room_password));
    out += ", \"owner_token\": "; out += json_quote(narrow(c.owner_token));
    out += ", \"owner_room\": "; out += json_quote(narrow(c.owner_room));
    out += ", \"mic_device\": "; out += std::to_string(c.mic_device);
    out += ", \"speaker_device\": "; out += std::to_string(c.speaker_device);
    out += ", \"mic_device_name\": "; out += json_quote(narrow(c.mic_device_name));
    out += ", \"speaker_device_name\": "; out += json_quote(narrow(c.speaker_device_name));
    out += ", \"close_to_tray\": "; out += (c.close_to_tray ? "1" : "0");
    out += ", \"bitrate_auto\": "; out += (g_audio.bitrateAuto.load() ? "1" : "0");
    out += ", \"bitrate_min\": "; out += std::to_string(g_audio.bitrateMin.load());
    out += ", \"bitrate_max\": "; out += std::to_string(g_audio.bitrateMax.load());
    out += ", \"bitrate_bps\": "; out += std::to_string(g_audio.manualBitrate.load());
    out += ", \"nack\": "; out += (g_audio.nack.load() ? "1" : "0");
    out += ", \"aec\": "; out += (g_audio.aec.load() ? "1" : "0");
    out += ", \"highpass\": "; out += (g_audio.highpass.load() ? "1" : "0");
    out += ", \"fec_loss\": "; out += std::to_string(g_audio.fecLoss.load());
    out += ", \"jitter_auto\": "; out += (g_audio.jitterAuto.load() ? "1" : "0");
    out += ", \"jitter_min\": "; out += std::to_string(g_audio.jitterMin.load());
    out += ", \"jitter_max\": "; out += std::to_string(g_audio.jitterMax.load());
    out += ", \"jitter_ms\": "; out += std::to_string(g_audio.jitterMs.load());
    out += ", \"ns_enabled\": "; out += (g_audio.nsEnabled.load() ? "1" : "0");
    out += ", \"ns_strength\": "; out += std::to_string(g_audio.nsStrength.load());
    { char b[32]; snprintf(b, sizeof(b), "%.3f", g_audio.vadThreshold.load()); out += ", \"vad_threshold\": "; out += b; }
    out += ", \"vad_hangover_ms\": "; out += std::to_string(g_audio.vadHangoverMs.load());
    out += ", \"agc_enabled\": "; out += (g_audio.agcEnabled.load() ? "1" : "0");
    out += ", \"agc_target_rms\": "; out += std::to_string(g_audio.agcTargetRms.load());
    out += "}";
    ensure_config_dir();
    HANDLE f = CreateFileW(config_path().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0; WriteFile(f, out.data(), (DWORD)out.size(), &wr, nullptr); CloseHandle(f);
}
static void save_config(const std::wstring& server, const std::wstring& nick, const std::wstring& room, const std::wstring& pwd,
                        const std::wstring& roomPwd = L"", const std::wstring& ownerToken = L"", const std::wstring& ownerRoom = L"",
                        int micDev = 0, int spkDev = 0, const std::wstring& micDevName = L"", const std::wstring& spkDevName = L"",
                        bool closeToTray = true) {
    ConfigData c;
    c.server = server; c.nickname = nick; c.room = room; c.password = pwd;
    c.room_password = roomPwd; c.owner_token = ownerToken; c.owner_room = ownerRoom;
    c.mic_device = micDev; c.speaker_device = spkDev;
    c.mic_device_name = micDevName; c.speaker_device_name = spkDevName;
    c.close_to_tray = closeToTray;
    write_config(c);
}
// 只更新通话质量设置: 保留基础配置字段, 音频设置从内存 g_audio 写回
static void save_audio_prefs() {
    ConfigData c = load_config(false);
    write_config(c);
}
static std::wstring sanitize_room(const std::wstring& room) {
    std::wstring src = wtrim(room);
    if (src.empty()) src = L"大厅";
    std::wstring out;
    for (wchar_t c : src) {
        if (c < 32 || c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' || c == L'\\' || c == L'|' || c == L'?' || c == L'*') out.push_back(L'_');
        else out.push_back(c);
        if (out.size() >= 40) break;
    }
    return out.empty() ? L"大厅" : out;
}
static std::wstring history_path(const std::wstring& room) {
    return exe_dir() + L"\\chat_history_" + sanitize_room(room) + L".jsonl";
}
struct HistItem { std::wstring nickname, content; double ts; };
static std::mutex g_hist_mu;
static std::vector<HistItem> read_history(const std::wstring& room) {
    std::vector<HistItem> items;
    HANDLE f = CreateFileW(history_path(room).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return items;
    LARGE_INTEGER sz; if (!GetFileSizeEx(f, &sz) || sz.QuadPart > 64LL * 1024 * 1024) { CloseHandle(f); return items; }
    std::string data((size_t)sz.QuadPart, '\0');
    DWORD rd = 0; ReadFile(f, data.data(), (DWORD)data.size(), &rd, nullptr); CloseHandle(f);
    data.resize(rd);
    size_t pos = 0;
    while (pos < data.size()) {
        size_t e = data.find('\n', pos);
        if (e == std::string::npos) e = data.size();
        std::string line = strim(data.substr(pos, e - pos));
        pos = e + 1;
        if (line.empty()) continue;
        HistItem it; std::string n, c; double ts = 0;
        if (!json_get_string(line, "nickname", n)) continue;
        if (!json_get_string(line, "content", c)) continue;
        json_get_number(line, "ts", ts);
        it.nickname = widen(n); it.content = widen(c); it.ts = ts;
        items.push_back(std::move(it));
    }
    return items;
}
static std::wstring fmt_time(double ts) {
    time_t t = (time_t)ts;
    struct tm tmv{};
    localtime_s(&tmv, &t);
    wchar_t buf[32];
    wcsftime(buf, 32, L"%H:%M:%S", &tmv);
    return buf;
}
static std::wstring format_line(const HistItem& it) {
    return L"[" + fmt_time(it.ts) + L"] " + it.nickname + L": " + it.content;
}
static std::string hist_line_json(const HistItem& it) {
    char tsbuf[64]; snprintf(tsbuf, sizeof(tsbuf), "%.3f", it.ts);
    std::string out = "{\"nickname\": "; out += json_quote(narrow(it.nickname));
    out += ", \"content\": "; out += json_quote(narrow(it.content));
    out += ", \"ts\": "; out += tsbuf; out += "}\n";
    return out;
}
static void write_history(const std::wstring& room, const HistItem& it) {
    std::lock_guard<std::mutex> lk(g_hist_mu);
    const std::wstring path = history_path(room);
    std::string line = hist_line_json(it);
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0; WriteFile(f, line.data(), (DWORD)line.size(), &wr, nullptr); CloseHandle(f);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeHigh == 0 && fad.nFileSizeLow > 1024 * 1024) {
        auto items = read_history(room);
        if ((int)items.size() > HIST_MAX) items.erase(items.begin(), items.end() - HIST_MAX);
        std::string all;
        for (auto& x : items) all += hist_line_json(x);
        HANDLE wf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (wf != INVALID_HANDLE_VALUE) { DWORD w2 = 0; WriteFile(wf, all.data(), (DWORD)all.size(), &w2, nullptr); CloseHandle(wf); }
    }
}

// ---------------- 更新器基础 ----------------
struct UpdateInfo {
    std::string version, file, sha256, notes, released, min_version;
    long long size = 0;
    bool has_update = false;
    bool min_version_ok = true; // 本地版本是否满足清单声明的最低可升级版本
};
static bool version_newer(const std::string& remote, const std::string& local) {
    auto parse = [](const std::string& v) {
        std::vector<long long> out; size_t i = 0;
        while (i <= v.size()) {
            size_t e = v.find('.', i); if (e == std::string::npos) e = v.size();
            std::string part = v.substr(i, e - i);
            if (part.empty()) { i = e + 1; if (e == v.size()) break; continue; }
            char* end = nullptr; long long x = strtoll(part.c_str(), &end, 10);
            if (!end || *end != '\0') out.push_back(0); else out.push_back(x);
            if (e == v.size()) break; i = e + 1;
        }
        if (out.empty()) out.push_back(0);
        return out;
    };
    auto r = parse(remote), l = parse(local);
    size_t n = std::max(r.size(), l.size());
    r.resize(n, 0); l.resize(n, 0);
    return r > l;
}
static bool parse_manifest(const std::string& body, UpdateInfo& info, std::wstring& err) {
    std::string ver, file, sha, notes, rel, minv; double sz = 0;
    if (!json_get_string(body, "version", ver) || ver.empty()) { err = L"服务器返回的版本清单不完整"; return false; }
    if (!json_get_string(body, "file", file) || file.empty()) { err = L"服务器返回的版本清单不完整"; return false; }
    if (!json_get_string(body, "sha256", sha) || sha.empty()) { err = L"服务器返回的版本清单不完整"; return false; }
    if (!json_get_number(body, "size", sz) || sz <= 0) { err = L"服务器返回的版本清单不完整"; return false; }
    if (sha.size() != 64) { err = L"版本清单中的校验值非法"; return false; }
    if (file == "." || file == ".." || file.find('/') != std::string::npos || file.find('\\') != std::string::npos) { err = L"版本清单中的文件名非法"; return false; }
    json_get_string(body, "notes", notes);
    json_get_string(body, "released", rel);
    json_get_string(body, "min_version", minv);
    info.version = ver; info.file = file; info.sha256 = sha;
    info.notes = notes; info.released = rel; info.min_version = minv;
    info.size = (long long)sz;
    info.has_update = version_newer(ver, CLIENT_VERSION);
    // min_version = 允许直接在线升级到本版本的最低客户端版本。
    // 本地版本低于该门槛时, 说明配置/协议跨度过大, 增量替换不兼容, 必须拒绝下载。
    info.min_version_ok = minv.empty() || !version_newer(minv, CLIENT_VERSION);
    return true;
}

// ---------------- HTTP (WinHTTP) ----------------
struct UrlParts { bool secure = true; std::wstring host; INTERNET_PORT port = 443; std::wstring path; };
static bool http_get(const std::wstring& url_w, std::string& body, size_t max_bytes, std::wstring& err) {
    std::string url = narrow(url_w);
    UrlParts u;
    if (!parse_http_url(url, u.secure, u.host, u.port, u.path)) { err = L"地址格式错误"; return false; }
    HINTERNET hSession = WinHttpOpen(widen(UA_UPDATER).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) hSession = WinHttpOpen(widen(UA_UPDATER).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { err = L"无法初始化网络"; return false; }
    WinHttpSetTimeouts(hSession, 10000, 10000, 10000, 10000);
    HINTERNET hConnect = WinHttpConnect(hSession, u.host.c_str(), u.port, 0);
    HINTERNET hReq = hConnect ? WinHttpOpenRequest(hConnect, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, u.secure ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = false;
    if (hReq) {
        LPCWSTR hdr = L"Cache-Control: no-cache\r\n";
        if (WinHttpSendRequest(hReq, hdr, (DWORD)-1L, nullptr, 0, 0, 0) && WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0, sl = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sl, WINHTTP_NO_HEADER_INDEX);
            if (status == 200) {
                DWORD avail = 0; body.clear(); ok = true;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                    if (body.size() + avail > max_bytes) { ok = false; err = L"响应过大"; break; }
                    size_t old = body.size(); body.resize(old + avail);
                    DWORD rd = 0;
                    if (!WinHttpReadData(hReq, body.data() + old, avail, &rd)) { ok = false; err = L"读取响应失败"; break; }
                    body.resize(old + rd);
                    if (rd == 0) break;
                }
                if (ok && body.empty()) { ok = false; err = L"响应为空"; }
            } else {
                wchar_t b[64]; swprintf(b, 64, L"服务器返回 HTTP %lu", status);
                err = b;
            }
        } else {
            DWORD e = GetLastError();
            wchar_t b[64]; swprintf(b, 64, L"网络请求失败(错误码 %lu)", e); err = b;
        }
    } else { err = L"无法创建连接"; }
    if (hReq) WinHttpCloseHandle(hReq);
    if (hConnect) WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}
static std::string sha256_hex(const uint8_t* data, size_t len) {
    BCRYPT_ALG_HANDLE hAlg = nullptr; BCRYPT_HASH_HANDLE hHash = nullptr;
    uint8_t digest[32] = {0};
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return "";
    bool ok = BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0;
    if (ok) ok = BCryptHashData(hHash, (PUCHAR)data, (ULONG)len, 0) == 0;
    if (ok) ok = BCryptFinishHash(hHash, digest, 32, 0) == 0;
    if (hHash) BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    if (!ok) return "";
    static const char* hx = "0123456789abcdef";
    std::string out;
    for (uint8_t b : digest) { out.push_back(hx[b >> 4]); out.push_back(hx[b & 15]); }
    return out;
}
struct Sha256Ctx { BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE hash = nullptr; bool ok = false; ~Sha256Ctx() { if (hash) BCryptDestroyHash(hash); if (alg) BCryptCloseAlgorithmProvider(alg, 0); } bool init() { if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false; if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0) return false; ok = true; return true; } bool update(const void* p, size_t n) { return ok && BCryptHashData(hash, (PUCHAR)p, (ULONG)n, 0) == 0; } std::string final_hex() { if (!ok) return ""; uint8_t d[32]; if (BCryptFinishHash(hash, d, 32, 0) != 0) return ""; static const char* hx = "0123456789abcdef"; std::string out; for (uint8_t b : d) { out.push_back(hx[b >> 4]); out.push_back(hx[b & 15]); } return out; } };
static bool download_to_file(const std::wstring& url_w, const UpdateInfo& info, const std::wstring& dest, std::wstring& err,
                             const std::function<void(long long, long long)>& progress, const std::atomic<bool>* cancel = nullptr) {
    std::string url = narrow(url_w);
    UrlParts u;
    if (!parse_http_url(url, u.secure, u.host, u.port, u.path)) { err = L"地址格式错误"; return false; }
    HINTERNET hSession = WinHttpOpen(widen(UA_UPDATER).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) hSession = WinHttpOpen(widen(UA_UPDATER).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { err = L"无法初始化网络"; return false; }
    WinHttpSetTimeouts(hSession, 15000, 15000, 15000, 30000);
    HINTERNET hConnect = WinHttpConnect(hSession, u.host.c_str(), u.port, 0);
    HINTERNET hReq = hConnect ? WinHttpOpenRequest(hConnect, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, u.secure ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = false;
    HANDLE f = INVALID_HANDLE_VALUE;
    Sha256Ctx sha;
    if (hReq && sha.init()) {
        LPCWSTR hdr = L"Cache-Control: no-cache\r\n";
        if (WinHttpSendRequest(hReq, hdr, (DWORD)-1L, nullptr, 0, 0, 0) && WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0, sl = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sl, WINHTTP_NO_HEADER_INDEX);
            if (status == 200) {
                f = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    ok = true; long long done = 0;
                    std::vector<uint8_t> buf(64 * 1024);
                    DWORD avail = 0;
                    while (ok && WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                        if (cancel && cancel->load()) { ok = false; err = L"下载已取消"; break; }
                        if (avail > buf.size()) avail = (DWORD)buf.size();
                        DWORD rd = 0;
                        if (!WinHttpReadData(hReq, buf.data(), avail, &rd)) { ok = false; err = L"下载读取失败"; break; }
                        if (rd == 0) break;
                        done += rd;
                        if (done > info.size) { ok = false; err = L"下载内容超出清单声明的大小, 已中止"; break; }
                        if (!sha.update(buf.data(), rd)) { ok = false; err = L"校验计算失败"; break; }
                        DWORD wr = 0;
                        if (!WriteFile(f, buf.data(), rd, &wr, nullptr) || wr != rd) { ok = false; err = L"写入安装包失败"; break; }
                        if (progress) progress(done, info.size);
                    }
                    CloseHandle(f);
                    if (ok) {
                        if (done != info.size) { err = L"下载不完整"; ok = false; }
                        else if (to_lower(sha.final_hex()) != to_lower(info.sha256)) { err = L"SHA256 校验失败, 已丢弃安装包"; ok = false; }
                    }
                    if (!ok) DeleteFileW(dest.c_str());
                } else { err = L"无法写入临时安装包"; }
            } else { wchar_t b[64]; swprintf(b, 64, L"服务器返回 HTTP %lu", status); err = b; }
        } else { DWORD e = GetLastError(); wchar_t b[64]; swprintf(b, 64, L"下载失败(错误码 %lu)", e); err = b; }
    } else if (!hReq) err = L"无法创建下载连接";
    if (hReq) WinHttpCloseHandle(hReq);
    if (hConnect) WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

// ---------------- 更新替换进程 ----------------
static void log_update(const std::wstring& folder, const std::wstring& msg) {
    std::wstring path = folder + L"\\update.log";
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[64]; snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d] ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::string line = std::string(ts) + narrow(msg) + "\r\n";
    DWORD wr = 0; WriteFile(f, line.data(), (DWORD)line.size(), &wr, nullptr); CloseHandle(f);
}
static bool launch_detached(const std::wstring& exe, const std::wstring& args, bool new_group) {
    std::wstring cmd = L"\"" + exe + L"\"";
    if (!args.empty()) cmd += L" " + args;
    std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = new_group ? CREATE_NEW_PROCESS_GROUP : 0;
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi)) return false;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return true;
}
static int run_apply_mode(int argc, wchar_t** argv) {
    // argv: exe --apply-update <pid> <newfile> <target>
    if (argc < 5) return 1;
    DWORD pid = (DWORD)wcstoul(argv[2], nullptr, 10);
    std::wstring new_file = argv[3], target = argv[4];
    std::wstring folder = target.substr(0, target.find_last_of(L"\\/"));
    // 等待旧进程退出
    for (int i = 0; i < 150; i++) {
        HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) break;
        DWORD w = WaitForSingleObject(h, 200);
        CloseHandle(h);
        if (w == WAIT_OBJECT_0) break;
    }
    if (GetFileAttributesW(new_file.c_str()) == INVALID_FILE_ATTRIBUTES) { log_update(folder, L"待安装的新版本文件不存在"); return 1; }

    const std::wstring backup = target + L".bak";
    // 自愈: 上一次更新若中途失败, 可能只留下 .bak; 先把程序还原, 避免"客户端消失"。
    if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(backup.c_str()) != INVALID_FILE_ATTRIBUTES) {
        MoveFileExW(backup.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    // 备份只做一次, 之后 .bak 始终是唯一可用的回滚源, 重试过程中绝不删除。
    bool haveBackup = (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) &&
                      MoveFileExW(target.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING);
    DWORD last = GetLastError();
    for (int i = 0; i < 20; i++) {
        if (MoveFileExW(new_file.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            launch_detached(target, L"", false);
            log_update(folder, L"已更新到新版本并重新启动: " + target);
            return 0;
        }
        last = GetLastError();
        Sleep(300);
    }
    // 全部重试失败: 把 .bak 还原, 保证原程序仍在, 新版本临时文件保留供排查。
    if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES && haveBackup) {
        if (MoveFileExW(backup.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            log_update(folder, L"更新失败, 已把 .bak 还原为原程序, 可稍后重试");
        } else {
            log_update(folder, L"更新失败且回滚失败, 请手动把 .bak 改回原文件名: " + backup);
        }
    } else if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES) {
        log_update(folder, L"更新失败且原程序缺失, 请手动检查 .bak 与 .new 文件: " + backup);
    } else {
        log_update(folder, L"更新失败, 原程序未被改动");
    }
    wchar_t b[64]; swprintf(b, 64, L"替换失败(错误码 %lu)", last);
    log_update(folder, std::wstring(L"更新失败: ") + b);
    return 1;
}

// ---------------- 客户端主程序 ----------------
enum CtrlId {
    IDC_EDIT_SERVER = 1001, IDC_EDIT_NICK, IDC_EDIT_ROOM, IDC_EDIT_PWD,
    IDC_BTN_JOIN, IDC_BTN_CHECK1, IDC_LBL_UPDATE1, IDC_LBL_STATUS1,
    IDC_CHAT_VOICE_JOIN, IDC_CHAT_MUTE, IDC_CHAT_LEAVE, IDC_CHAT_VSTATUS,
    IDC_CHAT_VLIST, IDC_CHAT_MESSAGES, IDC_CHAT_INPUT, IDC_CHAT_SEND,
    IDC_CHAT_EXPORT, IDC_CHAT_CHECK, IDC_LBL_STATUS2, IDC_LBL_UPDATE2,
    IDC_VOL_PANEL, IDC_CHAT_VOLUME, IDC_VOL_RESET, IDC_CHAT_EXITROOM,
    IDC_EDIT_ROOMPWD, IDC_CHAT_ROOMPWD, IDC_LBL_ROOMHINT, IDC_CHAT_KICK,
    IDC_CHAT_MIC, IDC_CHAT_SPK,
    IDC_BTN_SETTINGS, IDC_BITRATE_SLIDER, IDC_BITRATE_EDIT, IDC_BITRATE_AUTO,
    IDC_BR_MIN_EDIT, IDC_BR_MAX_EDIT,
    IDC_OPT_NACK, IDC_OPT_AEC, IDC_OPT_HIGHPASS,
    IDC_FEC_SLIDER, IDC_FEC_EDIT,
    IDC_OPT_JITTER_AUTO, IDC_JITTER_SLIDER, IDC_JITTER_EDIT,
    IDC_OPT_NS, IDC_NS_SLIDER, IDC_NS_EDIT,
    IDC_VAD_SLIDER, IDC_VAD_EDIT, IDC_VAD_HANG_SLIDER, IDC_VAD_HANG_EDIT,
    IDC_OPT_AGC, IDC_AGC_SLIDER, IDC_AGC_EDIT, IDC_CUR_BITRATE_LBL,
    IDC_JIT_MIN_EDIT, IDC_JIT_MAX_EDIT
};
static const UINT WM_APP_EVENT = WM_APP + 1;
static const UINT WM_APP_DEVCHANGE = WM_APP + 3;  // IMMNotificationClient 回调/设备广播 -> UI 侧防抖刷新
static const UINT WM_APP_BITRATE = WM_APP + 5;    // 自适应码率变化 -> UI 线程刷新设置窗口滑块
static const UINT WM_APP_ACTIVATE = WM_APP + 7;   // 另一个实例启动: 激活并显示已有主窗口(含托盘隐藏恢复)
static const wchar_t* SINGLETON_MUTEX = L"Local\\LightChatroomNative_SingleInstance";
static const UINT WM_TRAYICON = WM_APP + 4;       // 托盘图标回调消息
static const UINT_PTR TIMER_SILENT_UPDATE = 1;
static const UINT_PTR TIMER_TRIM_WS = 2;      // 启动/退出房间/退出语音后回收工作集与空闲堆页
static const UINT_PTR TIMER_DEV_REFRESH = 3;  // 设备变化防抖
static const UINT_PTR TIMER_STATUS_HINT = 4;  // 底部状态栏临时提示自动恢复
static const int STATUS_HINT_MS = 2600;
static const UINT IDM_TRAY_RESTORE = 40001;
static const UINT IDM_TRAY_CLOSE_TO_TRAY = 40002;
static const UINT IDM_TRAY_EXIT = 40003;
static const int DEV_OPEN_TIMEOUT_MS = 2000;  // 单个音频设备打开超时(驱动无响应时不再卡死界面)
static const int DEV_OPEN_BUDGET_MS = 3000;   // 一次加入/切换流程的总等待预算(超时后回退系统默认)
static const MMRESULT MM_ERR_OPEN_TIMEOUT = 0x0000FFFE; // 自定义: 设备打开超时(非 WinMM 错误码)
// 把不再活跃的工作集页归还系统(任务管理器"内存"显示下降), 不改变 committed 堆数据;
// 仅空闲阶段调用, 不在采集/播放语音期间调用, 避免音频线程缺页。
static void trim_process_memory() {
    _heapmin();
    HeapCompact(GetProcessHeap(), 0);
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}
// 独立"成员音量"面板: 主界面不再内联滑块, 人数不受固定区域限制。
static const wchar_t* VOL_WND_CLASS = L"LightChatroomVolumeWnd";
static const int VOL_TOP_Y = 58;      // 第一行滑块的起始 y(设计坐标, 96dpi)
static const int VOL_ROW_H = 36;      // 每行高度
static const int VOL_BOTTOM_H = 48;   // 底部按钮区高度

// ---------------- 本地皮肤 (仅本机 %APPDATA%\LightChatroom\skins) ----------------
// 皮肤文件不联网、不进更新包: 启动时读取 skins\active.txt 指定皮肤; 缺失/无效则静默回退默认界面。
static HWND g_skin_chat_edit = nullptr;   // 消息只读 EDIT: 单独用聊天区配色

struct SkinPalette {
    COLORREF bg = 0, panel = 0, text = 0, textMuted = 0, accent = 0, accentText = 0, accentPress = 0;
    COLORREF btnBg = 0, btnText = 0, btnPress = 0, inputBg = 0, inputText = 0, border = 0;
    COLORREF chatBg = 0, chatText = 0, danger = 0;
    HBRUSH brBg = nullptr, brInput = nullptr, brChat = nullptr, brList = nullptr;
};
struct SkinState {
    bool enabled = false;
    bool dark = false;
    SkinPalette pal;
    std::wstring skinDir;
    std::wstring fontFamily = L"Microsoft YaHei UI";
    int fontPt = 10;
    int radius = 10;
    HBITMAP wallBmp = nullptr;
    int wallW = 0, wallH = 0;
    bool gdipReady = false;
    ULONG_PTR gdipTok = 0;
};
static SkinState g_skin;
static std::unordered_set<HWND> g_skin_hover;

static int skin_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static COLORREF skin_parse_color(const std::string& v, COLORREF def) {
    std::string s = v;
    if (!s.empty() && s[0] == '#') s.erase(0, 1);
    if (s.size() == 8) s = s.substr(2);   // AARRGGBB: 忽略 alpha
    if (s.size() != 6) return def;
    unsigned val = 0;
    for (char c : s) { int h = skin_hex(c); if (h < 0) return def; val = (val << 4) | (unsigned)h; }
    return RGB((val >> 16) & 0xFF, (val >> 8) & 0xFF, val & 0xFF);
}
static SkinPalette skin_default_palette(bool dark) {
    SkinPalette p;
    if (!dark) {
        p.bg = RGB(0xEE, 0xF1, 0xF7); p.panel = RGB(0xF7, 0xF9, 0xFE);
        p.text = RGB(0x1C, 0x1C, 0x1E); p.textMuted = RGB(0x5B, 0x5B, 0x60);
        p.accent = RGB(0x00, 0x71, 0xE3); p.accentText = RGB(0xFF, 0xFF, 0xFF); p.accentPress = RGB(0x00, 0x62, 0xCC);
        p.btnBg = RGB(0xFF, 0xFF, 0xFF); p.btnText = RGB(0x00, 0x52, 0xAD); p.btnPress = RGB(0xE4, 0xE9, 0xF3);
        p.inputBg = RGB(0xFF, 0xFF, 0xFF); p.inputText = RGB(0x1C, 0x1C, 0x1E); p.border = RGB(0xC9, 0xCF, 0xDB);
        p.chatBg = RGB(0xF7, 0xF9, 0xFE); p.chatText = RGB(0x1C, 0x1C, 0x1E); p.danger = RGB(0xB0, 0x00, 0x0D);
    } else {
        p.bg = RGB(0x0B, 0x0E, 0x16); p.panel = RGB(0x17, 0x17, 0x1D);
        p.text = RGB(0xF5, 0xF5, 0xF7); p.textMuted = RGB(0xA8, 0xA8, 0xB2);
        p.accent = RGB(0x0B, 0x6B, 0xE0); p.accentText = RGB(0xFF, 0xFF, 0xFF); p.accentPress = RGB(0x09, 0x5C, 0xC4);
        p.btnBg = RGB(0x24, 0x24, 0x2C); p.btnText = RGB(0x8C, 0xC9, 0xFF); p.btnPress = RGB(0x34, 0x34, 0x40);
        p.inputBg = RGB(0x1B, 0x1B, 0x22); p.inputText = RGB(0xF5, 0xF5, 0xF7); p.border = RGB(0x3A, 0x3A, 0x44);
        p.chatBg = RGB(0x14, 0x14, 0x1A); p.chatText = RGB(0xF5, 0xF5, 0xF7); p.danger = RGB(0xFF, 0x9A, 0x8E);
    }
    return p;
}
static void skin_apply_palette_fields(const std::string& obj, SkinPalette& p) {
    struct K { const char* key; COLORREF* dst; };
    K ks[] = {
        {"bg", &p.bg}, {"panel", &p.panel}, {"text", &p.text}, {"text_muted", &p.textMuted},
        {"accent", &p.accent}, {"accent_text", &p.accentText}, {"accent_press", &p.accentPress},
        {"btn_bg", &p.btnBg}, {"btn_text", &p.btnText}, {"btn_press", &p.btnPress},
        {"input_bg", &p.inputBg}, {"input_text", &p.inputText}, {"border", &p.border},
        {"chat_bg", &p.chatBg}, {"chat_text", &p.chatText}, {"danger", &p.danger},
    };
    std::string v;
    for (auto& k : ks) if (json_get_string(obj, k.key, v)) *k.dst = skin_parse_color(v, *k.dst);
}
static bool skin_read_file(const std::wstring& path, std::string& out, size_t maxBytes) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0 || (unsigned long long)sz.QuadPart > maxBytes) { CloseHandle(f); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    BOOL ok = out.empty() ? TRUE : ReadFile(f, out.data(), (DWORD)out.size(), &rd, nullptr);
    CloseHandle(f);
    if (!ok) return false;
    out.resize(rd);
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF) out.erase(0, 3);
    return true;
}
static std::wstring skin_root_dir() {
    wchar_t buf[1024];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (!n || n >= sizeof(buf) / sizeof(buf[0])) return L"";
    std::wstring s(buf, n);
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    if (s.empty()) return L"";
    return s + L"\\LightChatroom\\skins";
}
static bool skin_json_obj(const std::string& doc, const char* key, std::string& out) {
    size_t vs, ve;
    if (!json_find_field(doc, key, vs, ve)) return false;
    if (vs >= ve || doc[vs] != '{') return false;
    out = doc.substr(vs, ve - vs);
    return true;
}
static void skin_load_wallpaper(const std::wstring& path) {
    if (!g_skin.gdipReady) {
        Gdiplus::GdiplusStartupInput si;
        if (Gdiplus::GdiplusStartup(&g_skin.gdipTok, &si, nullptr) == Gdiplus::Ok) g_skin.gdipReady = true;
    }
    if (g_skin.gdipReady) {
        Gdiplus::Bitmap* bmp = Gdiplus::Bitmap::FromFile(path.c_str());
        if (bmp && bmp->GetLastStatus() == Gdiplus::Ok) {
            HBITMAP hb = nullptr;
            if (bmp->GetHBITMAP(Gdiplus::Color(0, 0, 0), &hb) == Gdiplus::Ok && hb) {
                g_skin.wallBmp = hb;
                g_skin.wallW = (int)bmp->GetWidth();
                g_skin.wallH = (int)bmp->GetHeight();
            }
        }
        delete bmp;
        if (g_skin.wallBmp) return;
    }
    HBITMAP hb = (HBITMAP)LoadImageW(nullptr, path.c_str(), IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE);
    if (hb) {
        BITMAP bm{};
        GetObjectW(hb, sizeof(bm), &bm);
        g_skin.wallBmp = hb;
        g_skin.wallW = bm.bmWidth;
        g_skin.wallH = bm.bmHeight;
    }
}
static void skin_unload() {
    if (g_skin.wallBmp) { DeleteObject(g_skin.wallBmp); g_skin.wallBmp = nullptr; }
    if (g_skin.pal.brBg) DeleteObject(g_skin.pal.brBg);
    if (g_skin.pal.brInput) DeleteObject(g_skin.pal.brInput);
    if (g_skin.pal.brChat) DeleteObject(g_skin.pal.brChat);
    if (g_skin.pal.brList) DeleteObject(g_skin.pal.brList);
    if (g_skin.gdipReady) { Gdiplus::GdiplusShutdown(g_skin.gdipTok); g_skin.gdipReady = false; }
    g_skin = SkinState();
    g_skin_hover.clear();
    g_skin_chat_edit = nullptr;
}
static bool skin_load() {
    skin_unload();
    std::wstring root = skin_root_dir();
    if (root.empty()) return false;
    std::string act;
    if (!skin_read_file(root + L"\\active.txt", act, 4096)) return false;
    // active.txt: 第一行 "皮肤名" 或 "皮肤名:主题", 第二行可选主题(light/dark)
    std::string name, theme;
    {
        std::vector<std::string> lines;
        size_t pos = 0;
        while (pos <= act.size()) {
            size_t e = act.find('\n', pos);
            if (e == std::string::npos) e = act.size();
            std::string line = strim(act.substr(pos, e - pos));
            if (!line.empty()) lines.push_back(line);
            if (e == act.size()) break;
            pos = e + 1;
        }
        if (lines.empty()) return false;
        name = lines[0];
        size_t c = name.find(':');
        if (c != std::string::npos) { theme = strim(name.substr(c + 1)); name = strim(name.substr(0, c)); }
        if (theme.empty() && lines.size() > 1) theme = lines[1];
    }
    if (name.empty() || name.find("..") != std::string::npos || name.find('/') != std::string::npos || name.find('\\') != std::string::npos) return false;
    std::wstring wname = widen(name);
    std::wstring dir = root + L"\\" + wname;
    std::string doc;
    if (!skin_read_file(dir + L"\\skin.json", doc, 256 * 1024) && !skin_read_file(root + L"\\" + wname + L".json", doc, 256 * 1024)) return false;
    std::string v;
    if (theme.empty() && json_get_string(doc, "theme", v)) theme = v;
    if (theme.empty()) theme = "light";
    std::string tlow = to_lower(theme);
    bool dark = (tlow == "dark");
    SkinPalette p = skin_default_palette(dark);
    std::string obj;
    if (dark) { if (skin_json_obj(doc, "dark", obj)) skin_apply_palette_fields(obj, p); }
    else { if (skin_json_obj(doc, "light", obj)) skin_apply_palette_fields(obj, p); }
    skin_apply_palette_fields(doc, p);   // 顶层直接写颜色字段也生效(覆盖 light/dark)
    if (json_get_string(doc, "font", v) && !v.empty()) g_skin.fontFamily = widen(v);
    long long n = 0;
    if (json_get_int(doc, "font_size", n) && n >= 7 && n <= 24) g_skin.fontPt = (int)n;
    if (json_get_int(doc, "radius", n) && n >= 0 && n <= 30) g_skin.radius = (int)n;
    p.brBg = CreateSolidBrush(p.bg);
    p.brInput = CreateSolidBrush(p.inputBg);
    p.brChat = CreateSolidBrush(p.chatBg);
    p.brList = CreateSolidBrush(p.inputBg);
    g_skin.pal = p;
    g_skin.dark = dark;
    g_skin.skinDir = dir;
    g_skin.enabled = true;
    std::string wp;
    if (json_get_string(doc, "wallpaper", wp) && !wp.empty()) {
        std::wstring wpath = widen(wp);
        if (wpath.find(L':') == std::wstring::npos && !(wpath.size() && (wpath[0] == L'\\' || wpath[0] == L'/')))
            wpath = dir + L"\\" + wpath;
        skin_load_wallpaper(wpath);
    }
    return true;
}
static void skin_fill_bg(HWND hwnd, HDC hdc) {
    RECT rc; GetClientRect(hwnd, &rc);
    FillRect(hdc, &rc, g_skin.pal.brBg);
    if (g_skin.wallBmp && g_skin.wallW > 0 && g_skin.wallH > 0) {
        int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return;
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP old = (HBITMAP)SelectObject(mem, g_skin.wallBmp);
        double sx = (double)cw / g_skin.wallW, sy = (double)ch / g_skin.wallH;
        double s = sx > sy ? sx : sy;
        int w = (int)(g_skin.wallW * s + 0.5), h = (int)(g_skin.wallH * s + 0.5);
        int x = rc.left + (cw - w) / 2, y = rc.top + (ch - h) / 2;
        SetStretchBltMode(hdc, HALFTONE);
        SetBrushOrgEx(hdc, 0, 0, nullptr);
        StretchBlt(hdc, x, y, w, h, mem, 0, 0, g_skin.wallW, g_skin.wallH, SRCCOPY);
        SelectObject(mem, old);
        DeleteDC(mem);
    }
}
static bool skin_ctlcolor(HWND ctl, UINT msg, WPARAM w, LRESULT& res) {
    if (!g_skin.enabled) return false;
    HDC hdc = (HDC)w;
    switch (msg) {
        case WM_CTLCOLORSTATIC:
            if (ctl == g_skin_chat_edit) {
                SetTextColor(hdc, g_skin.pal.chatText);
                SetBkColor(hdc, g_skin.pal.chatBg);
                res = (LRESULT)g_skin.pal.brChat;
                return true;
            }
            SetTextColor(hdc, g_skin.pal.text);
            SetBkColor(hdc, g_skin.pal.bg);
            res = (LRESULT)g_skin.pal.brBg;
            return true;
        case WM_CTLCOLOREDIT:
            SetTextColor(hdc, g_skin.pal.inputText);
            SetBkColor(hdc, g_skin.pal.inputBg);
            res = (LRESULT)g_skin.pal.brInput;
            return true;
        case WM_CTLCOLORLISTBOX:
            SetTextColor(hdc, g_skin.pal.text);
            SetBkColor(hdc, g_skin.pal.inputBg);
            res = (LRESULT)g_skin.pal.brList;
            return true;
        case WM_CTLCOLORBTN:
            SetTextColor(hdc, g_skin.pal.text);
            SetBkColor(hdc, g_skin.pal.bg);
            res = (LRESULT)g_skin.pal.brBg;
            return true;
    }
    return false;
}
static bool skin_draw_button(const DRAWITEMSTRUCT* dis) {
    if (!g_skin.enabled || !dis || dis->CtlType != ODT_BUTTON) return false;
    HDC dc = dis->hDC;
    RECT rc = dis->rcItem;
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return true;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    bool focused = (dis->itemState & ODS_FOCUS) != 0;
    bool hover = g_skin_hover.count(dis->hwndItem) > 0;
    std::wstring text = get_window_text(dis->hwndItem);
    bool primary = (dis->CtlID == IDC_BTN_JOIN || dis->CtlID == IDC_CHAT_SEND || dis->CtlID == IDC_CHAT_VOICE_JOIN ||
                    (dis->CtlID == IDOK && text != L"移出"));
    bool danger = (dis->CtlID == IDC_CHAT_LEAVE || text == L"移出");
    COLORREF fill, fg, border;
    if (primary) {
        fill = (pressed || (hover && !disabled)) ? g_skin.pal.accentPress : g_skin.pal.accent;
        fg = g_skin.pal.accentText;
        border = fill;
    } else {
        fill = (pressed || (hover && !disabled)) ? g_skin.pal.btnPress : g_skin.pal.btnBg;
        fg = danger ? g_skin.pal.danger : g_skin.pal.btnText;
        border = focused ? g_skin.pal.accent : g_skin.pal.border;
    }
    if (disabled) fg = g_skin.pal.textMuted;
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
    HBITMAP oldb = (HBITMAP)SelectObject(mem, bmp);
    HBRUSH bgs = CreateSolidBrush(g_skin.pal.bg);
    RECT all = {0, 0, w, h};
    FillRect(mem, &all, bgs);
    DeleteObject(bgs);
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(mem, br), op = SelectObject(mem, pen);
    int rad = g_skin.radius;
    RoundRect(mem, 0, 0, w, h, rad * 2, rad * 2);
    SelectObject(mem, ob);
    SelectObject(mem, op);
    DeleteObject(br);
    DeleteObject(pen);
    HFONT fnt = (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
    HFONT oldf = nullptr;
    if (fnt) oldf = (HFONT)SelectObject(mem, fnt);
    SetBkMode(mem, TRANSPARENT);
    SetTextColor(mem, fg);
    RECT tr = {0, 0, w, h};
    DrawTextW(mem, text.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (oldf) SelectObject(mem, oldf);
    BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldb);
    DeleteObject(bmp);
    DeleteDC(mem);
    return true;
}
static DWORD skin_btn_style(DWORD st) {
    if (!g_skin.enabled) return st;
    return (st & ~0x0FUL) | BS_OWNERDRAW;
}
static LRESULT CALLBACK skin_btn_subproc(HWND h, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    switch (msg) {
        case WM_MOUSEMOVE:
            if (!g_skin_hover.count(h)) {
                g_skin_hover.insert(h);
                InvalidateRect(h, nullptr, FALSE);
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, h, 0};
                TrackMouseEvent(&tme);
            }
            break;
        case WM_MOUSELEAVE:
            if (g_skin_hover.erase(h)) InvalidateRect(h, nullptr, FALSE);
            break;
        case WM_ERASEBKGND:
            return 1;   // 交给 WM_DRAWITEM 整块绘制, 避免闪烁
        case WM_NCDESTROY:
            g_skin_hover.erase(h);
            RemoveWindowSubclass(h, skin_btn_subproc, id);
            break;
    }
    return DefSubclassProc(h, msg, w, l);
}
static void skin_track_button(HWND h) {
    if (h && g_skin.enabled) SetWindowSubclass(h, skin_btn_subproc, 1, 0);
}

static void skin_dark_titlebar(HWND hwnd) {
    if (!g_skin.enabled || !g_skin.dark || !hwnd) return;
    static int (WINAPI* pSetAttr)(HWND, DWORD, LPCVOID, DWORD) = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE dm = LoadLibraryW(L"dwmapi.dll");
        if (dm) pSetAttr = (int (WINAPI*)(HWND, DWORD, LPCVOID, DWORD))GetProcAddress(dm, "DwmSetWindowAttribute");
    }
    if (!pSetAttr) return;
    BOOL one = TRUE;
    if (pSetAttr(hwnd, 20, &one, sizeof(one)) != 0) pSetAttr(hwnd, 19, &one, sizeof(one));
}

struct VMember { int id = 0; std::wstring name; };
struct SpeakerRing {
    // 每说话人一个按时间有界的抖动缓冲; 所有操作都在 ClientApp::audioMu 保护下进行。
    std::deque<int16_t> buf;
    int last_seq = -1;               // 上一帧序号, -1 = 尚无序号
    long long last_arrival_ms = 0;    // 上一帧到达时刻(steady_clock ms), 0 = 尚无
    double jitter = 0.0;              // 到达间隔抖动的 EWMA(秒)
    bool started = false;              // 是否已攒够目标水位并开始播放

    int target_samples() const {
        double ms;
        if (g_audio.jitterAuto.load()) {
            // 自动: 与码率一致, 在用户设定上下限内按实测抖动连续调节
            double lo = (double)g_audio.jitterMin.load(), hi = (double)g_audio.jitterMax.load();
            if (lo < JITTER_LO_LIMIT) lo = JITTER_LO_LIMIT;
            if (hi > JITTER_HI_LIMIT) hi = JITTER_HI_LIMIT;
            if (lo > hi) { double t = lo; lo = hi; hi = t; }
            ms = lo + jitter * 1000.0 * 2.0;
            if (ms < lo) ms = lo;
            if (ms > hi) ms = hi;
        } else {
            ms = (double)g_audio.jitterMs.load();   // 手动抖动缓冲 20~200ms
            if (ms < 20.0) ms = 20.0;
            if (ms > 200.0) ms = 200.0;
        }
        return (int)(ms * SR / 1000.0);
    }
    void reset() { buf.clear(); last_seq = -1; last_arrival_ms = 0; jitter = 0.0; started = false; }
    bool empty() const { return buf.empty(); }
    // 预缓冲门槛: 攒够目标水位才起播, 否则播放块会长期只拿到半帧,
    // 一半时间吐静音。清空积压后重新进入预缓冲。
    bool ready() {
        if (buf.size() < (size_t)OUT_BLOCK) return false;   // 不足一个播放块则等待, 不吐半块静音
        if (!started && buf.size() < (size_t)target_samples()) return false;  // 首次起播按抖动目标水位预缓冲
        started = true;
        return true;
    }
    bool pop(int16_t& out) {
        if (buf.empty()) return false;
        out = buf.front(); buf.pop_front();
        return true;
    }
    // 序号去重 / 抖动估计 / 短空洞渐弱 PLC / 按目标水位裁剪
    void push_frame(const int16_t* p, size_t n, int seq) {
        long long now = now_ms();
        bool hasSeq = seq >= 0;
        double dt = last_arrival_ms ? (now - last_arrival_ms) / 1000.0 : 0.0;
        if (dt > 0.0 && dt < 1.0) {
            double expected = (double)CAP_FRAME / SR;
            jitter = 0.9 * jitter + 0.1 * std::fabs(dt - expected);
        }
        int gap = 1;
        if (hasSeq && last_seq >= 0) {
            gap = (seq - last_seq) & 0xFFFF;
            if (gap == 0) return;   // 重复帧
        }
        // VAD 静音不发帧 / 长时间中断 => 新语音段: 不补偿且清空积压,
        // 否则会把"对方停顿"误判成丢包而补出机械噪声。
        if (dt > 0.3 || gap > 8) {
            buf.clear();
            started = false;          // 新语音段: 重新预缓冲, 避免起播瞬间断续
        } else if (hasSeq && gap > 1 && gap <= 3) {
            std::vector<int16_t> prev;
            if (buf.size() >= (size_t)CAP_FRAME) prev.assign(buf.end() - CAP_FRAME, buf.end());
            for (int k = 0; k < gap - 1; k++) {
                double fade = 0.6 - k * 0.25;
                if (fade < 0.0) fade = 0.0;
                if (!prev.empty()) {
                    for (int16_t v : prev) buf.push_back((int16_t)(v * fade));
                } else {
                    for (int i = 0; i < CAP_FRAME; i++) buf.push_back(0);
                }
            }
        }
        last_seq = hasSeq ? seq : -1;
        last_arrival_ms = now;
        for (size_t i = 0; i < n; i++) buf.push_back(p[i]);
        size_t limit = (size_t)target_samples() + CAP_FRAME;
        while (buf.size() > limit) buf.pop_front();
    }
};

// NACK 重传: 按说话人缓存乱序到达的 Opus 包, 在 NACK_HOLD_MS 内按序号重排解码; 超时缺口用 PLC 补帧.
struct NackStream {
    bool hasExpected = false;
    uint16_t expected = 0;
    std::map<uint16_t, std::vector<uint8_t>> frames;   // seq -> opus packet
    std::map<uint16_t, long long> lastReq;            // seq -> 上次请求时刻(ms)
    long long waitSince = 0;                          // 当前缺口等待起点(ms)
    void reset() { hasExpected = false; expected = 0; frames.clear(); lastReq.clear(); waitSince = 0; }
};
static const long long NACK_HOLD_MS = 80;             // 等重传的最长时间(约一个往返)
static const int NACK_MAX_GAP = 8;                    // 仅对 8 帧以内的缺口请求重传

struct UiEvent {
    enum Type { STATUS, APPEND, SHOW_CHAT, LOAD_HISTORY, VOICE_LIST, PWD_CLEAR, ERROR_MSG, DISCONNECTED, UPDATE_VAR, UPDATE_CHECKED, UPDATE_PROGRESS, UPDATE_DONE, NOTICE, OWNER_UI, CREATE_PWD, KICKED, SAVE_CFG };
    Type type;
    std::wstring s, s2;
    std::vector<VMember> members;
    UpdateInfo* upd = nullptr;
    bool flag = false;
    std::wstring new_file;
};

class ClientApp {
public:
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    int dpi = 96;
    HFONT hFont = nullptr, hFontTitle = nullptr, hFontSmall = nullptr;

    // login controls
    HWND hServer = nullptr, hNick = nullptr, hRoom = nullptr, hPwd = nullptr, hRoomPwd = nullptr;
    HWND hJoin = nullptr, hCheck1 = nullptr, hUpd1 = nullptr, hStatus1 = nullptr;
    // chat controls
    HWND hVoiceJoin = nullptr, hVoiceMute = nullptr, hVoiceLeave = nullptr, hVStatus = nullptr, hVList = nullptr;
    HWND hRoomPwdBtn = nullptr;   // 仅房主可见: 修改房间密码
    HWND hKickBtn = nullptr;      // 仅房主可见: 移出成员
    HWND hVolTitle = nullptr, hVolBtn = nullptr;
    HWND hExitRoom = nullptr;
    HWND hMicCombo = nullptr, hSpkCombo = nullptr;   // 语音输入/输出设备选择(1.7.2 恢复)
    int micDevIndex = 0, spkDevIndex = 0;            // 0=系统默认, k>=1 -> wave 设备 ID k-1
    std::vector<std::wstring> micDevNames, spkDevNames;
    std::wstring micDevName, spkDevName;             // 所选设备名: 热插拔重排后按名字重新定位(1.7.3)
    bool micDevGone = false, spkDevGone = false;     // 刷新时发现所选设备已不在(被拔出)
    bool deviceUiUpdating = false;                   // 刷新下拉时抑制 CBN_SELCHANGE 重入
    bool closeToTray = true;                         // 点×最小化到托盘后台运行(默认), false=直接退出
    bool exiting = false;                            // 真正退出流程(托盘退出/关闭=退出/系统关机)
    bool trayAdded = false;
    NOTIFYICONDATAW nid{};                           // 托盘图标(Shell_NotifyIcon, 无额外窗口)
    struct DevNotify;
    IMMDeviceEnumerator* devEnum = nullptr;          // 设备增删监听(IMMNotificationClient)
    DevNotify* devNotify = nullptr;
    HWND hMessages = nullptr, hInput = nullptr, hSend = nullptr, hExport = nullptr, hCheck2 = nullptr;
    HWND hStatus2 = nullptr, hUpd2 = nullptr;
    std::vector<HWND> loginCtrls, chatCtrls;
    // 独立音量面板(owned window, 关闭时只隐藏不销毁; 面板子控件随面板一起隐藏)
    HWND hVolWnd = nullptr, hVolHead = nullptr, hVolEmpty = nullptr, hVolReset = nullptr;
    struct VolCtl { int id; HWND track; HWND name; HWND pct; };
    std::vector<VolCtl> volCtls;
    int volScroll = 0;              // 当前滚动到的行号

    std::deque<std::wstring> msgLines;
    std::wstring statusText;
    std::wstring statusRestore;         // 状态栏临时提示前的原状态(1.7.4)
    bool statusHintActive = false;
    std::wstring updateText;

    // config/state snapshots
    std::wstring cfgServer, cfgNick, cfgRoom, cfgPwd, cfgRoomPwd, cfgOwnerToken, cfgOwnerRoom;
    std::wstring joinServer, joinNick, joinRoom, joinPwd, joinRoomPwd;
    std::wstring serverText, nickText, roomText, pwdText, roomPwdText;
    // 房间权限状态: ws 线程写入, UI 线程读取(ownerMu 保护 token; isOwner 原子)
    std::mutex ownerMu;
    std::wstring curOwnerToken;
    std::wstring curCreatePwd;    // 本次会话创建房间用过的服务器密码(重连时自动重建)
    std::wstring pendingRoomPwd;
    std::atomic<bool> isOwner{false};
    std::mutex membersMu;
    std::vector<VMember> roomMembers;   // 最近一次 users 推送的在线成员(id+昵称), 用于房主移出成员

    // network
    std::atomic<bool> running{false};
    std::atomic<bool> joined{false};
    std::thread wsThread;
    std::atomic<bool> wantConnected{false};
    std::atomic<bool> useBinary{false};
    std::atomic<bool> useOpus{false};  // 服务端 welcome 确认支持 Opus 后才发语音
    std::atomic<bool> serverNack{false};  // 服务端 welcome 确认支持 NACK 重传
    std::atomic<uint16_t> txSeq{0};
    struct OutMsg { bool binary = false; std::string data; };
    std::mutex sendMu;
    std::condition_variable sendCv;
    std::deque<OutMsg> sendQueue;
    std::mutex wsHandleMu;
    HINTERNET activeWs = nullptr;
    HINTERNET netSession = nullptr;  // 进程内复用的 WinHTTP 会话: 每轮进出房间不再 WinHttpOpen/Close
                                     // (系统每次开关会话会残留事件句柄, 反复进出会累积)
    std::atomic<long long> lastRxMs{0}; // 最近收到服务端帧的时间(steady_clock 毫秒)
    int myId = 0;
    std::vector<VMember> voiceMembers;
    std::wstring wsUrl;
    std::vector<char> wsRxBuf;      // 跨连接复用64KB接收缓冲, 避免反复进出房间堆碎片累积
    std::string wsAccum;
    bool everJoined = false;
    int reconnectAttempts = 0;
    std::atomic<bool> leavingRoom{false};  // 主动退出房间: 抑制 ws_loop 结束时的断线事件

    // audio
    std::atomic<bool> in_voice{false};
    std::atomic<bool> muted{false};
    std::atomic<bool> waveInActive{false};
    std::atomic<bool> waveOutActive{false};
    std::atomic<int> inCbCount{0};     // 在途 WIM_DATA 回调数(两阶段安全停止用)
    std::atomic<int> outCbCount{0};    // 在途 WOM_DONE 回调数
    bool switchingDevice = false;      // UI 线程: 正在切换设备(防止重入)
    HWAVEIN hWaveIn = nullptr;
    HWAVEOUT hWaveOut = nullptr;
    std::vector<std::vector<uint8_t>> inBufs, outBufs;
    std::vector<WAVEHDR> inHdrs, outHdrs;
    std::mutex audioMu;
    std::unordered_map<int, std::unique_ptr<SpeakerRing>> speakerBufs;
    OpusEncoder* opusEnc = nullptr;  // 仅 waveInProc(持 audioMu)使用
    std::unordered_map<int, OpusDecoder*> opusDecs;  // 每说话人一个, audioMu 保护
    std::unordered_map<int, float> speakerGain;
    // 四档自适应码率(1.7.3 起, 1.7.5 增 16k): 按接收方向丢包率在 48k/32k/24k/16k 间调整, 以下由 audioMu 保护
    voiceq::BitrateController brCtl;
    int rxWindowLost = 0, rxWindowRecv = 0;
    long long qualityWindowStartMs = 0;
    // 通话质量 DSP(全部在 audioMu 保护下使用)
    voicedsp::NoiseSuppressor nsProc;
    voicedsp::Agc agcProc;
    voicedsp::EchoSuppressor echoProc;
    voicedsp::Biquad hpOut;
    long long vadHoldUntilMs = 0;
    bool vadActive = false;
    std::unordered_map<int, NackStream> nackStreams;   // fromId -> 重传重排缓冲
    std::unordered_map<int, int> rxLastStatsSeq;       // fromId -> 上次统计序号(NACK 时独立于播放缓冲)

    // update
    std::atomic<bool> checking{false};       // 正在获取版本清单
    std::atomic<bool> downloading{false};    // 正在下载安装包(UI 线程写, 后台线程不读)
    // 取消标志用 shared_ptr 独立持有: 下载线程按值捕获副本, 不持有 this/ClientApp。
    std::shared_ptr<std::atomic<bool>> activeCancel;
    std::wstring updateBase;

    // modal password helper
    static ClientApp* g_self;

    int sc(int v) const { return MulDiv(v, dpi, 96); }

    ~ClientApp() {
        if (hwnd) { KillTimer(hwnd, TIMER_SILENT_UPDATE); KillTimer(hwnd, TIMER_TRIM_WS); KillTimer(hwnd, TIMER_DEV_REFRESH); KillTimer(hwnd, TIMER_STATUS_HINT); }
        remove_tray_icon();
        stop_dev_notify();
        shutdown_net_audio();
        if (netSession) { WinHttpCloseHandle(netSession); netSession = nullptr; }
        if (hFont) DeleteObject(hFont);
        if (hFontTitle) DeleteObject(hFontTitle);
        if (hFontSmall) DeleteObject(hFontSmall);
        skin_unload();
    }

    bool create(HINSTANCE hi) {
        hInst = hi; g_self = this;
        skin_load();                 // 本地皮肤: 仅 %APPDATA%\LightChatroom\skins, 缺失则默认外观
        HDC dc = GetDC(nullptr);
        dpi = GetDeviceCaps(dc, LOGPIXELSX);
        ReleaseDC(nullptr, dc);
        hFont = CreateFontW(-MulDiv(g_skin.fontPt, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, g_skin.fontFamily.c_str());
        hFontTitle = CreateFontW(-MulDiv(g_skin.fontPt + 1, dpi, 72), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, g_skin.fontFamily.c_str());
        hFontSmall = CreateFontW(-MulDiv(std::max(8, g_skin.fontPt - 1), dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, g_skin.fontFamily.c_str());

        ConfigData c = load_config();
        brCtl.set_range(g_audio.bitrateMin.load() * 1000, g_audio.bitrateMax.load() * 1000);
        g_audio.manualBitrate.store(brCtl.clamp_bps(g_audio.manualBitrate.load()));
        if (g_audio.bitrateAuto.load()) brCtl.reset(); else brCtl.reset_to(g_audio.manualBitrate.load());
        cfgServer = c.server; cfgNick = c.nickname; cfgRoom = c.room; cfgPwd = c.password;
        cfgRoomPwd = c.room_password; cfgOwnerToken = c.owner_token; cfgOwnerRoom = c.owner_room;
        micDevIndex = c.mic_device; spkDevIndex = c.speaker_device;
        micDevName = c.mic_device_name; spkDevName = c.speaker_device_name;
        closeToTray = c.close_to_tray;

        WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); wc.lpszClassName = L"LightChatroomNativeWnd";
        wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION); wc.hIconSm = wc.hIcon;
        if (!RegisterClassExW(&wc)) return false;
        WNDCLASSEXW vw{}; vw.cbSize = sizeof(vw);
        vw.lpfnWndProc = VolumeWndProc; vw.hInstance = hi;
        vw.hCursor = LoadCursor(nullptr, IDC_ARROW);
        vw.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        vw.lpszClassName = VOL_WND_CLASS;
        vw.hIcon = LoadIcon(nullptr, IDI_APPLICATION); vw.hIconSm = vw.hIcon;
        RegisterClassExW(&vw);
        RECT rc = {0, 0, sc(760), sc(580)};
        AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);
        hwnd = CreateWindowExW(0, wc.lpszClassName, APP_TITLE, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | (g_skin.enabled ? WS_CLIPCHILDREN : 0),
            CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, hi, this);
        if (!hwnd) return false;
        skin_dark_titlebar(hwnd);
        // owned 面板窗口: 只创建一次, 关闭时隐藏; 主窗口销毁时系统自动销毁它。
        RECT vr = {0, 0, sc(420), sc(420)};
        AdjustWindowRectEx(&vr, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VSCROLL, FALSE, WS_EX_DLGMODALFRAME);
        hVolWnd = CreateWindowExW(WS_EX_DLGMODALFRAME, VOL_WND_CLASS, L"成员音量 · 只影响本机收听",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VSCROLL | (g_skin.enabled ? WS_CLIPCHILDREN : 0),
            CW_USEDEFAULT, CW_USEDEFAULT, vr.right - vr.left, vr.bottom - vr.top,
            hwnd, nullptr, hi, this);
        if (hVolWnd) { build_volume_window(); skin_dark_titlebar(hVolWnd); }
        build_ui();
        show_login();
        ShowWindow(hwnd, SW_SHOW);   // 子控件建好后再显示, 避免外部自动化/用户看到半成品窗口
        SetTimer(hwnd, TIMER_SILENT_UPDATE, 1500, nullptr);
        SetTimer(hwnd, TIMER_TRIM_WS, 1200, nullptr);
        start_dev_notify();
        add_tray_icon();
        return true;
    }

    HWND mk(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0, DWORD ex = 0) {
        HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | style, sc(x), sc(y), sc(w), sc(h), hwnd, (HMENU)(INT_PTR)id, hInst, nullptr);
        if (c && hFont) SendMessageW(c, WM_SETFONT, (WPARAM)hFont, TRUE);
        return c;
    }
    HWND mk_label(const wchar_t* text, int x, int y, int w, int h, bool chat, DWORD style = SS_LEFT, int id = 0) {
        HWND c = mk(L"STATIC", text, WS_VISIBLE | style, x, y, w, h, id);
        if (chat) chatCtrls.push_back(c); else loginCtrls.push_back(c);
        return c;
    }
    HWND mk_button(const wchar_t* text, int id, int x, int y, int w, int h, bool chat) {
        HWND c = mk(L"BUTTON", text, WS_VISIBLE | WS_TABSTOP | skin_btn_style(BS_PUSHBUTTON), x, y, w, h, id);
        skin_track_button(c);
        if (chat) chatCtrls.push_back(c); else loginCtrls.push_back(c);
        return c;
    }
    HWND mk_edit(int id, int x, int y, int w, int h, bool chat, DWORD extra = 0) {
        HWND c = mk(L"EDIT", L"", WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extra, x, y, w, h, id, WS_EX_CLIENTEDGE);
        if (chat) chatCtrls.push_back(c); else loginCtrls.push_back(c);
        return c;
    }
    HWND mk_combo(int id, int x, int y, int w, int h, bool chat) {
        HWND c = mk(L"COMBOBOX", L"", WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, x, y, w, h, id, WS_EX_CLIENTEDGE);
        if (c) SendMessageW(c, CB_SETITEMHEIGHT, (WPARAM)-1, (LPARAM)sc(16));
        if (c && g_skin.enabled && g_skin.dark) SetWindowTheme(c, L"DarkMode_CFD", nullptr);
        if (chat) chatCtrls.push_back(c); else loginCtrls.push_back(c);
        return c;
    }

    void build_ui() {
        // ---- login ----
        mk_label(L"服务器", 14, 32, 78, 24, false);
        hServer = mk_edit(IDC_EDIT_SERVER, 96, 26, 616, 30, false);
        mk_label(L"昵称", 14, 74, 78, 24, false);
        hNick = mk_edit(IDC_EDIT_NICK, 96, 68, 616, 30, false);
        mk_label(L"房间", 14, 116, 78, 24, false);
        hRoom = mk_edit(IDC_EDIT_ROOM, 96, 110, 616, 30, false);
        mk_label(L"房间密码", 8, 158, 84, 24, false);
        hRoomPwd = mk_edit(IDC_EDIT_ROOMPWD, 96, 152, 616, 30, false, ES_PASSWORD);
        mk_label(L"房间不存在时需输入服务器密码验证才能创建并成为房主；房间内所有人离开后房间密码会被清空。",
                 24, 194, 688, 22, false, SS_LEFT, IDC_LBL_ROOMHINT);
        hJoin = mk_button(L"进入聊天室", IDC_BTN_JOIN, 24, 224, 688, 44, false);
        hCheck1 = mk_button(L"检查更新", IDC_BTN_CHECK1, 24, 284, 86, 30, false);
        mk_button(L"设置", IDC_BTN_SETTINGS, 590, 284, 112, 30, false);
        hUpd1 = mk_label(L"", 120, 290, 460, 24, false, SS_LEFT, IDC_LBL_UPDATE1);
        hStatus1 = mk_label(L"未连接", 24, 330, 680, 24, false, SS_LEFT, IDC_LBL_STATUS1);

        // ---- chat ----
        hVoiceJoin = mk_button(L"加入语音", IDC_CHAT_VOICE_JOIN, 10, 10, 88, 30, true);
        hVoiceMute = mk_button(L"静音", IDC_CHAT_MUTE, 102, 10, 66, 30, true);
        hVoiceLeave = mk_button(L"挂断", IDC_CHAT_LEAVE, 172, 10, 66, 30, true);
        EnableWindow(hVoiceMute, FALSE); EnableWindow(hVoiceLeave, FALSE);
        hVStatus = mk_label(L"语音未开启", 246, 16, 104, 24, true, SS_LEFT, IDC_CHAT_VSTATUS);
        hRoomPwdBtn = mk_button(L"改房间密码", IDC_CHAT_ROOMPWD, 354, 10, 94, 30, true);
        hKickBtn = mk_button(L"移出成员", IDC_CHAT_KICK, 452, 10, 74, 30, true);
        hVolBtn = mk_button(L"成员音量 (0)", IDC_CHAT_VOLUME, 530, 10, 112, 30, true);
        hExitRoom = mk_button(L"退出房间", IDC_CHAT_EXITROOM, 646, 10, 94, 30, true);
        hVList = mk_label(L"语音成员：无", 12, 46, 720, 24, true, SS_LEFT, IDC_CHAT_VLIST);
        hVolTitle = mk_label(L"成员音量：暂无其他语音成员，点上方「成员音量」可单独调节", 12, 74, 720, 24, true, SS_LEFT, IDC_VOL_PANEL);
        // 声音输入/输出设备选择(1.7.2): 加入语音前选择即可，语音中切换会热重启对应设备而不掉线
        mk_label(L"麦克风", 12, 106, 50, 24, true);
        hMicCombo = mk_combo(IDC_CHAT_MIC, 64, 102, 300, 220, true);
        mk_label(L"扬声器", 378, 106, 50, 24, true);
        hSpkCombo = mk_combo(IDC_CHAT_SPK, 432, 102, 316, 220, true);
        // 音量滑块已移到独立面板, 聊天区不再被动态控件覆盖
        hMessages = mk(L"EDIT", L"", WS_VISIBLE | WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_TABSTOP, 10, 136, 740, 364, IDC_CHAT_MESSAGES, WS_EX_CLIENTEDGE);
        g_skin_chat_edit = hMessages;
        if (hMessages) SendMessageW(hMessages, WM_SETFONT, (WPARAM)hFont, TRUE);
        chatCtrls.push_back(hMessages);
        hInput = mk_edit(IDC_CHAT_INPUT, 10, 510, 486, 30, true);
        hSend = mk_button(L"发送", IDC_CHAT_SEND, 502, 510, 54, 30, true);
        hExport = mk_button(L"导出", IDC_CHAT_EXPORT, 562, 510, 50, 30, true);
        hCheck2 = mk_button(L"检查更新", IDC_CHAT_CHECK, 618, 510, 64, 30, true);
        mk_button(L"设置", IDC_BTN_SETTINGS, 688, 510, 62, 30, true);
        hStatus2 = mk_label(L"未连接", 12, 550, 460, 24, true, SS_LEFT, IDC_LBL_STATUS2);
        hUpd2 = mk_label(L"", 470, 550, 280, 24, true, SS_RIGHT, IDC_LBL_UPDATE2);

        SetWindowTextW(hServer, cfgServer.c_str());
        SetWindowTextW(hNick, cfgNick.c_str());
        SetWindowTextW(hRoom, cfgRoom.c_str());
        SetWindowTextW(hRoomPwd, cfgRoomPwd.c_str());
        updateText = widen(std::string("当前版本 v") + CLIENT_VERSION);
        set_update_text(updateText);
        SetWindowSubclass(hInput, InputSubclassProc, 1, 0);
        refresh_device_lists();
        set_status(L"未连接");
    }

    void set_status(const std::wstring& s) {
        statusHintActive = false;
        if (hwnd) KillTimer(hwnd, TIMER_STATUS_HINT);
        statusText = s; set_window_text(hStatus1, s); set_window_text(hStatus2, s); update_tray_tip();
    }
    // 底部状态栏临时提示(1.7.4: 未入语音时选择设备不再写进聊天区): 显示约 2.6s 后自动恢复原状态文字
    void show_status_hint(const std::wstring& hint) {
        if (!hwnd) return;
        if (!statusHintActive) { statusRestore = statusText; statusHintActive = true; }
        statusText = hint;
        set_window_text(hStatus1, hint);
        set_window_text(hStatus2, hint);
        KillTimer(hwnd, TIMER_STATUS_HINT);
        SetTimer(hwnd, TIMER_STATUS_HINT, STATUS_HINT_MS, nullptr);
        update_tray_tip();
    }
    void restore_status_after_hint() {
        if (!statusHintActive) return;
        statusHintActive = false;
        statusText = statusRestore;
        set_window_text(hStatus1, statusRestore);
        set_window_text(hStatus2, statusRestore);
        update_tray_tip();
    }
    void set_update_text(const std::wstring& s) { updateText = s; set_window_text(hUpd1, s); set_window_text(hUpd2, s); }
    void set_check_button(const wchar_t* t) { set_window_text(hCheck1, t); set_window_text(hCheck2, t); }
    void on_check_clicked() {
        if (downloading.load()) {
            if (activeCancel) activeCancel->store(true);
            set_update_text(L"正在取消下载...");
            return;
        }
        check_update(true);
    }

    void show_login() {
        for (HWND h : chatCtrls) if (h) ShowWindow(h, SW_HIDE);
        if (hVolWnd) ShowWindow(hVolWnd, SW_HIDE);   // 面板子控件随面板一起隐藏
        for (HWND h : loginCtrls) if (h) ShowWindow(h, SW_SHOW);
        if (g_skin.enabled && hwnd) InvalidateRect(hwnd, nullptr, TRUE);
    }
    void update_owner_ui() {
        bool show = isOwner.load() && joined.load();
        if (hRoomPwdBtn) ShowWindow(hRoomPwdBtn, show ? SW_SHOW : SW_HIDE);
        if (hKickBtn) ShowWindow(hKickBtn, show ? SW_SHOW : SW_HIDE);
    }
    void show_chat() {
        for (HWND h : loginCtrls) if (h) ShowWindow(h, SW_HIDE);
        for (HWND h : chatCtrls) if (h) ShowWindow(h, SW_SHOW);
        update_owner_ui();
        if (g_skin.enabled && hwnd) InvalidateRect(hwnd, nullptr, TRUE);
    }

    // ---------- 消息显示 ----------
    void rebuild_messages() {
        std::wstring all;
        for (size_t i = 0; i < msgLines.size(); i++) {
            if (i) all += L"\r\n";
            all += msgLines[i];
        }
        set_window_text(hMessages, all);
        int len = GetWindowTextLengthW(hMessages);
        SendMessageW(hMessages, EM_SETSEL, len, len);
        SendMessageW(hMessages, EM_SCROLLCARET, 0, 0);
    }
    void append_line(const std::wstring& line) {
        msgLines.push_back(line);
        if (msgLines.size() > 600) {
            msgLines.erase(msgLines.begin(), msgLines.begin() + 200);
            rebuild_messages();
            return;
        }
        if (!hMessages) return;
        int len = GetWindowTextLengthW(hMessages);
        std::wstring text = (len > 0 ? L"\r\n" : L"") + line;
        SendMessageW(hMessages, EM_SETREADONLY, FALSE, 0);
        SendMessageW(hMessages, EM_SETSEL, len, len);
        SendMessageW(hMessages, EM_REPLACESEL, FALSE, (LPARAM)text.c_str());
        SendMessageW(hMessages, EM_SETREADONLY, TRUE, 0);
        SendMessageW(hMessages, EM_SCROLLCARET, 0, 0);
    }

    // ---------- 配置/登录 ----------
    static LRESULT CALLBACK InputSubclassProc(HWND h, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
        if (msg == WM_KEYDOWN && w == VK_RETURN) {
            PostMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(IDC_CHAT_SEND, BN_CLICKED), (LPARAM)h);
            return 0;
        }
        return DefSubclassProc(h, msg, w, l);
    }

    // 简易模态输入框(口令)
    struct PromptState { HWND edit; HWND dlg; bool ok; wchar_t value[256]; };
    static LRESULT CALLBACK PromptWndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        PromptState* ps = (PromptState*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (msg == WM_CREATE) {
            ps = (PromptState*)((CREATESTRUCTW*)l)->lpCreateParams;
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)ps);
            ps->dlg = h;
            return 0;
        }
        if (g_skin.enabled) {
            if (msg == WM_ERASEBKGND) { skin_fill_bg(h, (HDC)w); return 1; }
            if (msg == WM_DRAWITEM) { skin_draw_button((const DRAWITEMSTRUCT*)l); return TRUE; }
            LRESULT res;
            if ((msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX || msg == WM_CTLCOLORBTN) && skin_ctlcolor((HWND)l, msg, w, res)) return res;
        }
        if (msg == WM_COMMAND && ps) {
            int id = LOWORD(w);
            if (id == IDOK) {
                // 先取值再销毁窗口: 子控件随父窗口销毁后 IsWindow(edit) 为假、句柄失效
                GetWindowTextW(ps->edit, ps->value, 256);
                ps->ok = ps->value[0] != 0;
                if (ps->ok) DestroyWindow(h);
                return 0;
            }
            if (id == IDCANCEL) { ps->ok = false; DestroyWindow(h); return 0; }
        }
        if (msg == WM_CLOSE) { if (ps) ps->ok = false; DestroyWindow(h); return 0; }
        if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
        return DefWindowProcW(h, msg, w, l);
    }
    std::wstring prompt_password_modal(const wchar_t* title, const wchar_t* prompt) {
        static bool cls_reg = false;
        if (!cls_reg) {
            WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.lpfnWndProc = PromptWndProc; wc.hInstance = hInst;
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
            wc.lpszClassName = L"LightChatroomPromptWnd"; RegisterClassExW(&wc); cls_reg = true;
        }
        PromptState ps{}; ps.ok = false; ps.value[0] = 0;
        RECT rc = {0, 0, sc(400), sc(150)};
        AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, 0);
        HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LightChatroomPromptWnd", title, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | (g_skin.enabled ? WS_CLIPCHILDREN : 0),
            (GetSystemMetrics(SM_CXSCREEN) - (rc.right - rc.left)) / 2, (GetSystemMetrics(SM_CYSCREEN) - (rc.bottom - rc.top)) / 2,
            rc.right - rc.left, rc.bottom - rc.top, hwnd, nullptr, hInst, &ps);
        if (!dlg) return L"";
        skin_dark_titlebar(dlg);
        HWND lbl = CreateWindowExW(0, L"STATIC", prompt, WS_CHILD | WS_VISIBLE, sc(18), sc(16), sc(364), sc(24), dlg, nullptr, hInst, nullptr);
        ps.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, sc(18), sc(46), sc(364), sc(28), dlg, (HMENU)(INT_PTR)1001, hInst, nullptr);
        HWND okb = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | skin_btn_style(BS_DEFPUSHBUTTON), sc(220), sc(96), sc(74), sc(28), dlg, (HMENU)IDOK, hInst, nullptr);
        HWND cb = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | skin_btn_style(BS_PUSHBUTTON), sc(304), sc(96), sc(74), sc(28), dlg, (HMENU)IDCANCEL, hInst, nullptr);
        skin_track_button(okb);
        skin_track_button(cb);
        (void)lbl; (void)okb; (void)cb;
        if (hFont) { SendMessageW(lbl, WM_SETFONT, (WPARAM)hFont, TRUE); SendMessageW(ps.edit, WM_SETFONT, (WPARAM)hFont, TRUE); SendMessageW(okb, WM_SETFONT, (WPARAM)hFont, TRUE); SendMessageW(cb, WM_SETFONT, (WPARAM)hFont, TRUE); }
        EnableWindow(hwnd, FALSE);
        ShowWindow(dlg, SW_SHOW); UpdateWindow(dlg); SetFocus(ps.edit);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN) { SendMessageW(dlg, WM_COMMAND, IDOK, 0); continue; }
            if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) { SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0); continue; }
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        EnableWindow(hwnd, TRUE); SetForegroundWindow(hwnd);
        if (!ps.ok) return L"";
        return wtrim(ps.value);
    }

    void on_join_clicked() {
        if (running) return;
        serverText = wtrim(get_window_text(hServer));
        nickText = wtrim(get_window_text(hNick));
        roomText = wtrim(get_window_text(hRoom));
        roomPwdText = get_window_text(hRoomPwd);
        if (serverText.empty()) { MessageBoxW(hwnd, L"请填写服务器地址", L"提示", MB_OK | MB_ICONWARNING); return; }
        wsUrl = ws_url_from(serverText);
        if (wsUrl.empty()) { set_status(L"地址格式有误"); return; }
        if (nickText.empty()) { MessageBoxW(hwnd, L"请填写昵称", L"提示", MB_OK | MB_ICONWARNING); return; }
        if (roomText.empty()) roomText = L"大厅";
        // 房间密码: 4~32 位; 首次进入新房间时该密码会被设为房间密码并成为房主
        if (roomPwdText.size() < 4 || roomPwdText.size() > 32) {
            MessageBoxW(hwnd, L"房间密码需为 4~32 位。\n首次进入新房间时填写的房间密码会设为该房间的密码（你成为房主）；已有房间请填写该房间的房间密码。", L"房间密码", MB_OK | MB_ICONWARNING);
            SetFocus(hRoomPwd);
            return;
        }
        joinServer = serverText; joinNick = nickText; joinRoom = roomText; joinPwd = L"";
        joinRoomPwd = roomPwdText;
        {
            std::lock_guard<std::mutex> lk(ownerMu);
            curOwnerToken = (cfgOwnerRoom == roomText && !cfgOwnerToken.empty()) ? cfgOwnerToken : L"";
            curCreatePwd.clear();
            pendingRoomPwd.clear();
        }
        { std::lock_guard<std::mutex> lk(membersMu); roomMembers.clear(); }
        isOwner = false;
        // 口令验证通过前只保存其他字段与旧口令/旧房主凭据
        save_config(serverText, nickText, roomText, cfgPwd, cfgRoomPwd, cfgOwnerToken, cfgOwnerRoom, micDevIndex, spkDevIndex,
                    micDevName, spkDevName, closeToTray);
        set_status(L"连接中...");
        everJoined = false; reconnectAttempts = 0; leavingRoom = false;
        useBinary = false; useOpus = false;
        wantConnected = true; running = true; joined = false;
        if (wsThread.joinable()) wsThread.join();
        wsThread = std::thread([this]() { ws_loop(); });
    }

    void on_send_clicked() {
        std::wstring text = wtrim(get_window_text(hInput));
        if (text.empty() || !joined.load()) return;
        SetWindowTextW(hInput, L"");
        if (text.size() > 500) {
            size_t n = 500;
            // 回退到代理对边界: 保留的最后一个码元若是高位代理, 会切出半个 emoji
            if (n > 0 && n < text.size() && text[n - 1] >= 0xD800 && text[n - 1] <= 0xDBFF) n--;
            text.resize(n);
        }
        std::string payload = "{\"type\": \"chat\", \"content\": " + json_quote(narrow(text)) + "}";
        enqueue(payload);
    }

    void on_export_clicked() {
        auto items = read_history(roomText.empty() ? cfgRoom : roomText);
        if (items.empty()) { MessageBoxW(hwnd, L"本机还没有该房间的聊天记录", L"导出", MB_OK | MB_ICONINFORMATION); return; }
        wchar_t file[MAX_PATH * 2] = L"";
        std::wstring def = L"聊天记录_" + (roomText.empty() ? cfgRoom : roomText) + L".txt";
        wcsncpy(file, def.c_str(), MAX_PATH - 1);
        OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = hwnd;
        ofn.lpstrFilter = L"文本文件 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0"; ofn.nFilterIndex = 1;
        ofn.lpstrFile = file; ofn.nMaxFile = MAX_PATH; ofn.lpstrDefExt = L"txt";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
        if (!GetSaveFileNameW(&ofn)) return;
        std::string out = "\xEF\xBB\xBF"; // UTF-8 BOM: Windows 记事本不会把中文显示成乱码
        for (auto& it : items) { out += narrow(format_line(it)); out += "\n"; }
        HANDLE f = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) { MessageBoxW(hwnd, L"导出失败：无法写入文件", L"导出失败", MB_OK | MB_ICONERROR); return; }
        DWORD wr = 0; WriteFile(f, out.data(), (DWORD)out.size(), &wr, nullptr); CloseHandle(f);
    }

    // ---------- 语音 ----------
    static float get_gain_locked(ClientApp* app, int id) {
        auto it = app->speakerGain.find(id);
        return it == app->speakerGain.end() ? 1.0f : it->second;
    }
    static void CALLBACK waveInProc(HWAVEIN h, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR) {
        if (msg != WIM_DATA) return;
        ClientApp* app = (ClientApp*)inst;
        WAVEHDR* hdr = (WAVEHDR*)p1;
        if (!app || !hdr) return;
        app->inCbCount.fetch_add(1, std::memory_order_acq_rel);
        struct CbExit { std::atomic<int>* c; ~CbExit() { c->fetch_sub(1, std::memory_order_acq_rel); } } cbExit{&app->inCbCount};
        // 设备已进入停止/切换流程, 缓冲区随时可能被释放, 不再触碰它。
        if (!app->waveInActive.load()) return;
        // audioMu 与 stop_audio 释放 inBufs 互斥, 双重检查确保不会读到已释放的采集缓冲。
        std::lock_guard<std::mutex> lk(app->audioMu);
        if (!app->waveInActive.load()) return;
        if (app->in_voice.load() && !app->muted.load()) {
            int n = (int)(hdr->dwBytesRecorded / 2);
            if (n == CAP_FRAME) {
                int16_t frame[CAP_FRAME];
                memcpy(frame, hdr->lpData, (size_t)n * sizeof(int16_t));
                // 采集侧 DSP: AEC(需播放参考) -> 降噪 -> AGC (均在 audioMu 内串行执行)
                if (g_audio.aec.load()) app->echoProc.process(frame, n);
                if (g_audio.nsEnabled.load()) app->nsProc.process(frame, frame, n, g_audio.nsStrength.load() / 100.0f);
                if (g_audio.agcEnabled.load()) app->agcProc.process(frame, n, (double)g_audio.agcTargetRms.load());
                // VAD: 阈值 0~1(默认 0.5 时为原峰值 100) + 尾音保持 hangover ms
                double vt = g_audio.vadThreshold.load();
                if (vt < 0.0) vt = 0.0; if (vt > 1.0) vt = 1.0;
                int thr = (int)std::lround(100.0 + (0.5 - vt) * 200.0);
                if (thr < 1) thr = 1;
                if (thr > 400) thr = 400;
                int peak = 0;
                for (int i = 0; i < n; i++) { int a = frame[i] < 0 ? -frame[i] : frame[i]; if (a > peak) peak = a; }
                long long now = now_ms();
                bool loud = peak > thr;
                if (loud) app->vadHoldUntilMs = now + (long long)g_audio.vadHangoverMs.load();
                bool active = loud || now < app->vadHoldUntilMs;
                app->vadActive = active;
                if (active && app->useOpus.load() && app->opusEnc) {
                    // Opus 编码后发送: [0xA2][seq:2B 大端][opus包]
                    unsigned char packet[512];
                    int plen = opus_encode(app->opusEnc, frame, CAP_FRAME, packet, (opus_int32)sizeof(packet));
                    if (plen > 0) {
                        uint16_t seq = app->txSeq.fetch_add(1) & 0xFFFF;
                        std::string out;
                        out.resize(BIN_C2S_HEAD + (size_t)plen);
                        out[0] = (char)BIN_MAGIC_OPUS;
                        out[1] = (char)((seq >> 8) & 0xFF);
                        out[2] = (char)(seq & 0xFF);
                        memcpy(out.data() + BIN_C2S_HEAD, packet, (size_t)plen);
                        app->enqueue_binary(std::move(out));
                    }
                }
            }
        }
        if (app->waveInActive.load()) {
            hdr->dwBytesRecorded = 0;
            waveInAddBuffer(h, hdr, sizeof(WAVEHDR));
        }
    }
    static void CALLBACK waveOutProc(HWAVEOUT h, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR) {
        if (msg != WOM_DONE) return;
        ClientApp* app = (ClientApp*)inst;
        WAVEHDR* hdr = (WAVEHDR*)p1;
        if (!app || !hdr) return;
        app->outCbCount.fetch_add(1, std::memory_order_acq_rel);
        struct CbExit { std::atomic<int>* c; ~CbExit() { c->fetch_sub(1, std::memory_order_acq_rel); } } cbExit{&app->outCbCount};
        // 与 stop_spk 释放 outBufs 竞态: 先判活动标志, 已停止则不再访问 hdr->lpData。
        if (!app->waveOutActive.load()) return;
        app->fill_output(hdr);
        if (app->waveOutActive.load()) waveOutWrite(h, hdr, sizeof(WAVEHDR));
    }
    // 通话码率自适应(8~24kbps 连续区间; 调用方持 audioMu, 每 2s 评估一次接收丢包率):
    // 默认 20k 起步, 严重丢包 x0.5 / 连续拥塞 x0.85 / 连续稳定 x1.15, 下限 8k 上限 24k;
    // 手动模式(bitrateAuto=false)下不自动改码率。
    void maybe_adapt_bitrate_locked(long long now) {
        if (qualityWindowStartMs == 0) { qualityWindowStartMs = now; return; }
        if (now - qualityWindowStartMs < QUALITY_WINDOW_MS) return;
        qualityWindowStartMs = now;
        int lost = rxWindowLost, recv = rxWindowRecv;
        rxWindowLost = rxWindowRecv = 0;
        int frames = lost + recv;
        if (frames <= 0) return;
        if (!g_audio.bitrateAuto.load()) return;   // 手动固定码率
        if (brCtl.observe((double)lost / (double)frames, frames) && opusEnc) {
            opus_encoder_ctl(opusEnc, OPUS_SET_BITRATE(brCtl.bitrate()));
            if (hwnd) PostMessageW(hwnd, WM_APP_BITRATE, (WPARAM)brCtl.bitrate(), 0);   // 刷新设置窗口当前值
        }
    }
    void fill_output(WAVEHDR* hdr) {
        int16_t mixed[OUT_BLOCK];
        std::lock_guard<std::mutex> lk(audioMu);
        // 活动标志的检查必须在 audioMu 内: stop_audio 在同一把锁下释放 outBufs,
        // 保证"回调正在写缓冲"与"释放缓冲"严格互斥, 不会写到已经 free 的内存。
        if (!waveOutActive.load() || !hdr || !hdr->lpData) return;
        long long now = now_ms();
        maybe_adapt_bitrate_locked(now);
        drain_nack_streams_locked(now);
        for (int i = 0; i < OUT_BLOCK; i++) mixed[i] = 0;
        for (auto& kv : speakerBufs) {
            SpeakerRing* ring = kv.second.get();
            if (!ring || ring->empty() || !ring->ready()) continue;
            float gain = get_gain_locked(this, kv.first);
            for (int i = 0; i < OUT_BLOCK; i++) {
                int16_t v;
                if (!ring->pop(v)) break;
                int sum = (int)mixed[i] + (int)(v * gain);
                if (sum > 32767) sum = 32767; else if (sum < -32768) sum = -32768;
                mixed[i] = (int16_t)sum;
            }
        }
        if (g_audio.highpass.load()) hpOut.process_i16(mixed, OUT_BLOCK);   // 80Hz 高通(默认关)
        if (g_audio.aec.load()) echoProc.write_ref(mixed, OUT_BLOCK);       // AEC 播放参考
        memcpy(hdr->lpData, mixed, OUT_BLOCK * 2);
    }
    // ---------- 音频设备枚举 / 安全启停 / 热切换 (参考微信语音: 切换设备不断通话) ----------
    static std::wstring mm_err_text(bool isMic, MMRESULT e) {
        if (e == MM_ERR_OPEN_TIMEOUT) return L"设备打开超时（驱动无响应）";
        wchar_t buf[256] = L"";
        if (isMic) waveInGetErrorTextW(e, buf, 256); else waveOutGetErrorTextW(e, buf, 256);
        if (buf[0]) return buf;
        return L"错误码 " + std::to_wstring((unsigned)e);
    }
    static void wait_cb_zero(std::atomic<int>& cnt, int timeout_ms) {
        for (int i = 0; i < timeout_ms && cnt.load(std::memory_order_acquire) > 0; ++i) Sleep(1);
    }
    std::wstring device_name(bool isMic, int idx) const {
        const auto& v = isMic ? micDevNames : spkDevNames;
        if (idx >= 0 && idx < (int)v.size()) return v[idx];
        return idx <= 0 ? std::wstring(L"系统默认") : (L"设备 " + std::to_wstring(idx));
    }
    void set_combo_index(HWND combo, int idx) {
        if (!combo) return;
        bool old = deviceUiUpdating; deviceUiUpdating = true;
        SendMessageW(combo, CB_SETCURSEL, (WPARAM)idx, 0);
        deviceUiUpdating = old;
    }
    static std::vector<std::wstring> enum_dev_names(bool isMic) {
        std::vector<std::wstring> names;
        names.push_back(L"系统默认");
        if (isMic) {
            UINT n = waveInGetNumDevs();
            for (UINT i = 0; i < n; ++i) {
                WAVEINCAPSW caps{};
                std::wstring nm;
                if (waveInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) nm = caps.szPname;
                if (nm.empty()) nm = L"麦克风 " + std::to_wstring(i + 1);
                names.push_back(nm);
            }
        } else {
            UINT n = waveOutGetNumDevs();
            for (UINT i = 0; i < n; ++i) {
                WAVEOUTCAPSW caps{};
                std::wstring nm;
                if (waveOutGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) nm = caps.szPname;
                if (nm.empty()) nm = L"扬声器 " + std::to_wstring(i + 1);
                names.push_back(nm);
            }
        }
        return names;
    }
    // 重新枚举设备(打开下拉/设备增删通知/加入语音时调用); 列表项: 0=系统默认, k>=1 -> wave 设备 k-1。
    // 所选设备按名字恢复(热插拔后 wave 索引会整体错位); 名字已不存在 -> 回退系统默认并记 gone 供调用方提示/切换。
    void refresh_device_lists() {
        bool old = deviceUiUpdating;
        deviceUiUpdating = true;
        auto fill = [&](bool isMic) {
            HWND combo = isMic ? hMicCombo : hSpkCombo;
            std::vector<std::wstring> names = enum_dev_names(isMic);
            std::wstring& want = isMic ? micDevName : spkDevName;
            int& idx = isMic ? micDevIndex : spkDevIndex;
            bool& gone = isMic ? micDevGone : spkDevGone;
            gone = false;
            if (!want.empty()) {
                int found = -1;
                for (size_t i = 1; i < names.size(); ++i) if (names[i] == want) { found = (int)i; break; }
                if (found >= 0) idx = found;
                else { gone = (idx > 0); idx = 0; want.clear(); }
            } else if (idx < 0 || idx >= (int)names.size()) {
                idx = 0;   // 旧配置只有索引时: 越界即回退默认
            }
            if (idx > 0 && idx < (int)names.size()) want = names[idx]; else want.clear();
            if (combo) {
                SendMessageW(combo, CB_RESETCONTENT, 0, 0);
                for (size_t i = 0; i < names.size(); ++i) {
                    std::wstring label = (i == 0) ? names[i] : (L"设备 " + std::to_wstring(i) + L": " + names[i]);
                    SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)label.c_str());
                }
                SendMessageW(combo, CB_SETCURSEL, (WPARAM)idx, 0);
            }
            if (isMic) micDevNames = std::move(names); else spkDevNames = std::move(names);
        };
        fill(true); fill(false);
        deviceUiUpdating = old;
    }
    void save_device_prefs() {
        if (!joinServer.empty()) {
            std::wstring tok;
            { std::lock_guard<std::mutex> lk(ownerMu); tok = curOwnerToken; }
            bool owner = isOwner.load();
            save_config(joinServer, joinNick, joinRoom, joinPwd, joinRoomPwd,
                        owner ? tok : cfgOwnerToken, owner ? joinRoom : cfgOwnerRoom, micDevIndex, spkDevIndex,
                        micDevName, spkDevName, closeToTray);
        } else {
            save_config(cfgServer, cfgNick, cfgRoom, cfgPwd, cfgRoomPwd, cfgOwnerToken, cfgOwnerRoom,
                        micDevIndex, spkDevIndex, micDevName, spkDevName, closeToTray);
        }
    }
    // 设备枚举热插拔通知(1.7.3): 运行中插入/拔出设备时刷新下拉; 语音中选中设备被拔自动切默认
    void on_device_dropdown() {
        refresh_device_lists();
        handle_gone_devices();
    }
    void handle_gone_devices() {
        bool m = micDevGone, s = spkDevGone;
        micDevGone = spkDevGone = false;
        if (!m && !s) return;
        bool inCall = in_voice.load() && joined.load();
        if (m) {
            append_line(inCall ? L"[系统] 所选麦克风已断开，自动切换到系统默认设备" : L"[系统] 所选麦克风已断开，已改为系统默认");
            if (inCall) restart_audio_side(true, micDevIndex);
        }
        if (s) {
            append_line(inCall ? L"[系统] 所选扬声器已断开，自动切换到系统默认设备" : L"[系统] 所选扬声器已断开，已改为系统默认");
            if (inCall) restart_audio_side(false, spkDevIndex);
        }
        if (!inCall) save_device_prefs();
    }
    void on_devices_changed() {
        // 只有音频设备集合真的变化才刷新(避免 U 盘/摄像头等其它设备广播反复重建下拉)
        if (enum_dev_names(true) == micDevNames && enum_dev_names(false) == spkDevNames) return;
        refresh_device_lists();
        handle_gone_devices();
    }
    void schedule_dev_refresh() {
        if (!hwnd) return;
        KillTimer(hwnd, TIMER_DEV_REFRESH);
        SetTimer(hwnd, TIMER_DEV_REFRESH, 250, nullptr);
    }
    void apply_device_result(bool isMic, int wanted, int used, bool announce) {
        if (used < 0) return;
        if (used == wanted) return;
        const wchar_t* what = isMic ? L"麦克风" : L"扬声器";
        std::wstring uName = device_name(isMic, used);
        std::wstring wName = device_name(isMic, wanted);
        if (isMic) micDevIndex = used; else spkDevIndex = used;
        set_combo_index(isMic ? hMicCombo : hSpkCombo, used);
        save_device_prefs();
        if (announce) {
            if (wanted == 0)
                append_line(std::wstring(L"[系统] 默认") + what + L"打不开，已临时改用「" + uName + L"」。如需固定设备可在上方下拉选择。");
            else
                append_line(std::wstring(L"[系统] 所选") + what + L"「" + wName + L"」打不开，已改用「" + uName + L"」。");
        }
    }
    struct DevPick { int index = -1; MMRESULT err = 0; };
    // 设备打开放工作线程 + 超时(1.7.3): 蓝牙/虚拟声卡/已拔出端点的 waveInOpen/waveOutOpen 会同步阻塞数秒,
    // 以前在 UI 线程直接调用表现为"选择设备/加入语音卡死"。这里最多等 timeoutMs(受总预算 deadline 约束),
    // 超时即视为失败, 由 pick_* 按 所选 -> 系统默认 -> 其他设备 回退。打开前先 WAVE_FORMAT_QUERY(不支持直接失败)。
    struct DevOpenJob {
        bool isMic = false;
        UINT dev = 0;
        ClientApp* app = nullptr;
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        bool abandoned = false;
        HANDLE h = nullptr;
        MMRESULT err = 0;
    };
    static HANDLE open_wave_dev_blocking(bool isMic, UINT dev, ClientApp* app, MMRESULT& err) {
        WAVEFORMATEX fmt{};
        fmt.wFormatTag = WAVE_FORMAT_PCM; fmt.nChannels = 1; fmt.nSamplesPerSec = SR;
        fmt.wBitsPerSample = 16; fmt.nBlockAlign = 2; fmt.nAvgBytesPerSec = SR * 2; fmt.cbSize = 0;
        // 查询共享模式是否接受 48kHz/单声道/16bit(系统自动重采样); 不支持直接返回错误, 不再等待打开
        MMRESULT q = isMic ? waveInOpen(nullptr, dev, &fmt, 0, 0, WAVE_FORMAT_QUERY)
                           : waveOutOpen(nullptr, dev, &fmt, 0, 0, WAVE_FORMAT_QUERY);
        if (q != MMSYSERR_NOERROR) { err = q; return nullptr; }
        if (isMic) {
            HWAVEIN h = nullptr;
            err = waveInOpen(&h, dev, &fmt, (DWORD_PTR)waveInProc, (DWORD_PTR)app, CALLBACK_FUNCTION);
            return err == MMSYSERR_NOERROR ? (HANDLE)h : nullptr;
        }
        HWAVEOUT h = nullptr;
        err = waveOutOpen(&h, dev, &fmt, (DWORD_PTR)waveOutProc, (DWORD_PTR)app, CALLBACK_FUNCTION);
        return err == MMSYSERR_NOERROR ? (HANDLE)h : nullptr;
    }
    HANDLE open_wave_dev(bool isMic, UINT devId, MMRESULT& err, long long deadlineMs) {
        int waitMs = (int)(deadlineMs - now_ms());
        if (waitMs <= 0) { err = MM_ERR_OPEN_TIMEOUT; return nullptr; }
        if (waitMs > DEV_OPEN_TIMEOUT_MS) waitMs = DEV_OPEN_TIMEOUT_MS;
        auto job = std::make_shared<DevOpenJob>();
        job->isMic = isMic; job->dev = devId; job->app = this;
        std::thread([job]() {
            MMRESULT e = 0;
            HANDLE h = open_wave_dev_blocking(job->isMic, job->dev, job->app, e);
            bool closeNow = false;
            {
                std::lock_guard<std::mutex> lk(job->mu);
                job->h = h; job->err = e; job->done = true;
                if (job->abandoned && h) closeNow = true;   // UI 已超时放弃: 迟到的句柄由本线程关闭
            }
            job->cv.notify_all();
            if (closeNow) { if (job->isMic) waveInClose((HWAVEIN)h); else waveOutClose((HWAVEOUT)h); }
        }).detach();
        std::unique_lock<std::mutex> lk(job->mu);
        bool finished = job->cv.wait_for(lk, std::chrono::milliseconds(waitMs), [&] { return job->done; });
        if (!finished) finished = job->done;   // 超时边缘恰好完成: 仍接手结果
        if (finished) { err = job->err; return job->h; }
        job->abandoned = true;
        err = MM_ERR_OPEN_TIMEOUT;
        return nullptr;
    }
    static bool dev_active(bool isMic, UINT dev) {
        if (isMic) { WAVEINCAPSW caps{}; return waveInGetDevCapsW(dev, &caps, sizeof(caps)) == MMSYSERR_NOERROR; }
        WAVEOUTCAPSW caps{}; return waveOutGetDevCapsW(dev, &caps, sizeof(caps)) == MMSYSERR_NOERROR;
    }
    bool open_mic_dev(UINT devId, MMRESULT& err, long long deadlineMs) {
        const int NBUF = 4;
        inBufs.assign(NBUF, std::vector<uint8_t>(CAP_FRAME * 2, 0));
        inHdrs.assign(NBUF, WAVEHDR{});
        HANDLE hh = open_wave_dev(true, devId, err, deadlineMs);
        if (!hh) {
            std::lock_guard<std::mutex> lk(audioMu);
            inBufs.clear(); inHdrs.clear();
            return false;
        }
        HWAVEIN h = (HWAVEIN)hh;
        hWaveIn = h;
        waveInActive.store(true);
        for (int i = 0; i < NBUF; i++) {
            inHdrs[i].lpData = (LPSTR)inBufs[i].data();
            inHdrs[i].dwBufferLength = CAP_FRAME * 2;
            waveInPrepareHeader(h, &inHdrs[i], sizeof(WAVEHDR));
            waveInAddBuffer(h, &inHdrs[i], sizeof(WAVEHDR));
        }
        waveInStart(h);
        return true;
    }
    bool open_spk_dev(UINT devId, MMRESULT& err, long long deadlineMs) {
        const int NBUF = 4;
        outBufs.assign(NBUF, std::vector<uint8_t>(OUT_BLOCK * 2, 0));
        outHdrs.assign(NBUF, WAVEHDR{});
        HANDLE hh = open_wave_dev(false, devId, err, deadlineMs);
        if (!hh) {
            std::lock_guard<std::mutex> lk(audioMu);
            outBufs.clear(); outHdrs.clear();
            return false;
        }
        HWAVEOUT h = (HWAVEOUT)hh;
        hWaveOut = h;
        // 新设备起点: 清掉旧的解码余量, 让抖动缓冲重新预缓冲, 避免切到新声卡先播一段旧积压
        {
            std::lock_guard<std::mutex> lk(audioMu);
            for (auto& kv : speakerBufs) if (kv.second) kv.second->reset();
        }
        waveOutActive.store(true);
        for (int i = 0; i < NBUF; i++) {
            outHdrs[i].lpData = (LPSTR)outBufs[i].data();
            outHdrs[i].dwBufferLength = OUT_BLOCK * 2;
            memset(outHdrs[i].lpData, 0, OUT_BLOCK * 2);
            waveOutPrepareHeader(h, &outHdrs[i], sizeof(WAVEHDR));
            waveOutWrite(h, &outHdrs[i], sizeof(WAVEHDR));
        }
        return true;
    }
    // 优先用户所选 -> 系统默认 -> 任意可用设备(热插拔/被独占时自动兜底); 总等待受 deadline 预算约束
    DevPick pick_mic(int prefer, long long deadlineMs) {
        DevPick p;
        UINT n = waveInGetNumDevs();
        auto tryIdx = [&](int idx) -> bool {
            if (idx == p.index) return false;
            if (now_ms() >= deadlineMs) { p.err = MM_ERR_OPEN_TIMEOUT; return false; }
            UINT dev = idx <= 0 ? WAVE_MAPPER : (UINT)(idx - 1);
            if (idx > 0 && (idx > (int)n || !dev_active(true, dev))) { p.err = MMSYSERR_BADDEVICEID; return false; }
            MMRESULT e = 0;
            if (open_mic_dev(dev, e, deadlineMs)) { p.index = idx; p.err = 0; return true; }
            p.err = e; return false;
        };
        if (prefer > 0 && prefer <= (int)n && tryIdx(prefer)) return p;
        if (tryIdx(0)) return p;
        for (int i = 1; i <= (int)n; i++) if (i != prefer && tryIdx(i)) return p;
        return p;
    }
    DevPick pick_spk(int prefer, long long deadlineMs) {
        DevPick p;
        UINT n = waveOutGetNumDevs();
        auto tryIdx = [&](int idx) -> bool {
            if (idx == p.index) return false;
            if (now_ms() >= deadlineMs) { p.err = MM_ERR_OPEN_TIMEOUT; return false; }
            UINT dev = idx <= 0 ? WAVE_MAPPER : (UINT)(idx - 1);
            if (idx > 0 && (idx > (int)n || !dev_active(false, dev))) { p.err = MMSYSERR_BADDEVICEID; return false; }
            MMRESULT e = 0;
            if (open_spk_dev(dev, e, deadlineMs)) { p.index = idx; p.err = 0; return true; }
            p.err = e; return false;
        };
        if (prefer > 0 && prefer <= (int)n && tryIdx(prefer)) return p;
        if (tryIdx(0)) return p;
        for (int i = 1; i <= (int)n; i++) if (i != prefer && tryIdx(i)) return p;
        return p;
    }
    // 两阶段安全停止: 置标志 -> Stop/Reset 归还缓冲 -> 等在途回调全部退出 -> Unprepare/Close -> 释放缓冲。
    // 调用期间不持有 audioMu(回调需要它), 避免与回调线程互等造成切换设备时卡死。
    void stop_mic() {
        waveInActive.store(false);
        HWAVEIN h = hWaveIn; hWaveIn = nullptr;
        if (h) {
            waveInStop(h);
            waveInReset(h);
            wait_cb_zero(inCbCount, 2000);
            for (int attempt = 0; attempt < 4; ++attempt) {
                bool busy = false;
                for (auto& hd : inHdrs) {
                    MMRESULT r = waveInUnprepareHeader(h, &hd, sizeof(WAVEHDR));
                    if (r == WAVERR_STILLPLAYING) busy = true;
                }
                if (!busy) break;
                waveInReset(h);
                wait_cb_zero(inCbCount, 2000);
            }
            waveInClose(h);
        }
        std::lock_guard<std::mutex> lk(audioMu);
        inBufs.clear(); inHdrs.clear();
    }
    void stop_spk() {
        waveOutActive.store(false);
        HWAVEOUT h = hWaveOut; hWaveOut = nullptr;
        if (h) {
            waveOutReset(h);
            wait_cb_zero(outCbCount, 2000);
            for (int attempt = 0; attempt < 4; ++attempt) {
                bool busy = false;
                for (auto& hd : outHdrs) {
                    MMRESULT r = waveOutUnprepareHeader(h, &hd, sizeof(WAVEHDR));
                    if (r == WAVERR_STILLPLAYING) busy = true;
                }
                if (!busy) break;
                waveOutReset(h);
                wait_cb_zero(outCbCount, 2000);
            }
            waveOutClose(h);
        }
        std::lock_guard<std::mutex> lk(audioMu);
        outBufs.clear(); outHdrs.clear();
    }
    bool start_audio() {
        {
            std::lock_guard<std::mutex> lk(audioMu);
            brCtl.set_range(g_audio.bitrateMin.load() * 1000, g_audio.bitrateMax.load() * 1000);
            if (!opusEnc) {
                int err = 0;
                opusEnc = opus_encoder_create(SR, 1, OPUS_APPLICATION_VOIP, &err);
                if (!opusEnc || err != OPUS_OK) { opusEnc = nullptr; return false; }
            }
            opus_encoder_ctl(opusEnc, OPUS_SET_INBAND_FEC(1));      // FEC: 丢包可用下一帧重建
            opus_encoder_ctl(opusEnc, OPUS_SET_PACKET_LOSS_PERC(g_audio.fecLoss.load()));
            opus_encoder_ctl(opusEnc, OPUS_SET_DTX(1));             // 静音段极小包
            opus_encoder_ctl(opusEnc, OPUS_SET_COMPLEXITY(5));
            // 每次进入语音: 自动模式在用户范围内从起步值(默认20k)开始; 手动模式用设定值; 丢包统计窗口清零
            if (g_audio.bitrateAuto.load()) brCtl.reset(); else brCtl.reset_to(g_audio.manualBitrate.load());
            opus_encoder_ctl(opusEnc, OPUS_SET_BITRATE(g_audio.bitrateAuto.load() ? brCtl.bitrate() : g_audio.manualBitrate.load()));
            rxWindowLost = rxWindowRecv = 0;
            qualityWindowStartMs = now_ms();
            nsProc.reset(); agcProc.reset(); echoProc.reset(); hpOut.setHighpass(80.0, (double)SR); hpOut.reset();
            vadHoldUntilMs = 0; vadActive = false;
        }
        in_voice.store(true);
        long long deadline = now_ms() + DEV_OPEN_BUDGET_MS;
        DevPick mp = pick_mic(micDevIndex, deadline);
        if (mp.index < 0) {
            stop_audio();
            std::wstring msg = L"麦克风无法打开（" + mm_err_text(true, mp.err) + L"）。\n请检查: 设置>隐私和安全性>麦克风 是否允许桌面应用; 设备是否被其他程序独占; 或在上方下拉改用其他设备。";
            MessageBoxW(hwnd, msg.c_str(), L"麦克风不可用", MB_OK | MB_ICONERROR);
            return false;
        }
        DevPick sp = pick_spk(spkDevIndex, deadline);
        if (sp.index < 0) {
            stop_audio();
            std::wstring msg = L"扬声器无法打开（" + mm_err_text(false, sp.err) + L"）。\n请检查: 设备是否被其他程序独占; 或在上方下拉改用其他设备。";
            MessageBoxW(hwnd, msg.c_str(), L"扬声器不可用", MB_OK | MB_ICONERROR);
            return false;
        }
        apply_device_result(true, micDevIndex, mp.index, true);
        apply_device_result(false, spkDevIndex, sp.index, true);
        return true;
    }
    void stop_audio() {
        in_voice.store(false);
        stop_mic();
        stop_spk();
        std::lock_guard<std::mutex> lk(audioMu);
        rxWindowLost = rxWindowRecv = 0;
        nackStreams.clear(); rxLastStatsSeq.clear();
        nsProc.reset(); agcProc.reset(); echoProc.reset(); hpOut.reset();
        vadHoldUntilMs = 0; vadActive = false;
        speakerBufs.clear(); speakerGain.clear();
        for (auto& kv : opusDecs) if (kv.second) opus_decoder_destroy(kv.second);
        opusDecs.clear();
        if (opusEnc) { opus_encoder_destroy(opusEnc); opusEnc = nullptr; }
    }
    void reset_voice_ui() {
        SetWindowTextW(hVStatus, L"语音未开启");
        SetWindowTextW(hVList, L"语音成员：无");
        SetWindowTextW(hVoiceMute, L"静音");
        EnableWindow(hVoiceJoin, TRUE); EnableWindow(hVoiceMute, FALSE); EnableWindow(hVoiceLeave, FALSE);
        EnableWindow(hMicCombo, TRUE); EnableWindow(hSpkCombo, TRUE);
        muted = false;
        reset_volume_panel();
        update_tray_tip();
        trim_process_memory();
    }
    void exit_voice_on_device_error(bool isMic, MMRESULT err) {
        if (in_voice.load() && joined.load()) enqueue("{\"type\": \"voice_leave\"}");
        stop_audio();
        reset_voice_ui();
        append_line(L"[系统] 音频设备不可用，已退出语音通话");
        std::wstring what = isMic ? L"麦克风" : L"扬声器";
        std::wstring msg = L"所选" + what + L"无法打开（" + mm_err_text(isMic, err) + L"）。\n请检查: 设置>隐私和安全性>麦克风 是否允许桌面应用; 设备是否被其他程序独占; 或在上方下拉改用其他设备。";
        MessageBoxW(hwnd, msg.c_str(), L"音频设备不可用", MB_OK | MB_ICONERROR);
    }
    // 语音中切换/重开某一侧设备: 只停用并重启被切换的那一侧, 另一侧设备/Opus会话/服务器语音房间全部保持(不重发 voice_join、不掉线)
    void restart_audio_side(bool isMic, int sel) {
        if (switchingDevice) return;
        const wchar_t* what = isMic ? L"麦克风" : L"扬声器";
        switchingDevice = true;
        EnableWindow(hMicCombo, FALSE); EnableWindow(hSpkCombo, FALSE);
        if (isMic) stop_mic(); else stop_spk();
        long long deadline = now_ms() + DEV_OPEN_BUDGET_MS;
        DevPick p = isMic ? pick_mic(sel, deadline) : pick_spk(sel, deadline);
        switchingDevice = false;
        EnableWindow(hMicCombo, TRUE); EnableWindow(hSpkCombo, TRUE);
        if (p.index < 0) {
            save_device_prefs();
            exit_voice_on_device_error(isMic, p.err);
            return;
        }
        if (p.index != sel) {
            apply_device_result(isMic, sel, p.index, true);
        } else {
            set_combo_index(isMic ? hMicCombo : hSpkCombo, p.index);
            append_line(std::wstring(L"[系统] 已切换") + what + L"：" + device_name(isMic, p.index));
        }
        save_device_prefs();
    }
    void on_device_changed(bool isMic) {
        if (deviceUiUpdating || switchingDevice) return;
        HWND combo = isMic ? hMicCombo : hSpkCombo;
        int sel = (int)SendMessageW(combo, CB_GETCURSEL, 0, 0);
        if (sel == CB_ERR || sel < 0) sel = 0;
        int oldIdx = isMic ? micDevIndex : spkDevIndex;
        if (sel == oldIdx) return;
        if (isMic) { micDevIndex = sel; micDevName = sel > 0 ? device_name(true, sel) : L""; }
        else { spkDevIndex = sel; spkDevName = sel > 0 ? device_name(false, sel) : L""; }
        save_device_prefs();
        const wchar_t* what = isMic ? L"麦克风" : L"扬声器";
        if (!in_voice.load() || !joined.load()) {
            // 1.7.4: 不写入聊天区(避免误当成聊天记录), 改底部状态栏临时提示后自动恢复
            show_status_hint(std::wstring(L"已选") + what + L"：" + device_name(isMic, sel) + L"（加入语音后生效）");
            return;
        }
        restart_audio_side(isMic, sel);
    }
    void on_voice_join_clicked() {
        if (!joined.load() || in_voice.load()) return;
        if (!useOpus.load()) {
            MessageBoxW(hwnd, L"当前服务端不支持 Opus 语音，请先升级服务端到 v1.4.0。", L"语音不可用", MB_OK | MB_ICONWARNING);
            return;
        }
        refresh_device_lists();
        handle_gone_devices();   // 启动期间被拔掉的设备: 提示并回退系统默认, 不拿陈旧设备索引去打开
        if (!start_audio()) return;
        muted = false;
        SetWindowTextW(hVStatus, L"语音：已加入（服务器中继）");
        EnableWindow(hVoiceJoin, FALSE);
        EnableWindow(hVoiceMute, TRUE); SetWindowTextW(hVoiceMute, L"静音");
        EnableWindow(hVoiceLeave, TRUE);
        update_tray_tip();
        enqueue("{\"type\": \"voice_join\"}");
    }
    void on_voice_mute_clicked() {
        muted = !muted.load();
        SetWindowTextW(hVoiceMute, muted.load() ? L"取消静音" : L"静音");
    }
    void on_voice_leave_clicked() {
        if (!in_voice.load()) return;
        enqueue("{\"type\": \"voice_leave\"}");
        stop_audio();
        reset_voice_ui();   // 复位按钮/成员列表, 释放 Opus 编解码器/音频缓冲后回收工作集
        append_line(L"[系统] 已退出语音通话");
    }
    void reset_volume_panel() {
        voiceMembers.clear();
        for (auto& v : volCtls) { if (v.track) DestroyWindow(v.track); if (v.name) DestroyWindow(v.name); if (v.pct) DestroyWindow(v.pct); }
        volCtls.clear();
        volScroll = 0;
        SetWindowTextW(hVList, L"语音成员：无");
        set_volume_hint(0);
        layout_volume_panel();
    }

    // ---------- 独立"成员音量"面板 ----------
    HWND mk_vol(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | style, sc(x), sc(y), sc(w), sc(h), hVolWnd, (HMENU)(INT_PTR)id, hInst, nullptr);
        if (c && hFont) SendMessageW(c, WM_SETFONT, (WPARAM)hFont, TRUE);
        return c;
    }
    void build_volume_window() {
        hVolHead = mk_vol(L"STATIC", L"当前 0 位语音成员 · 拖动滑块调节收听音量（0–200%），仅影响本机",
            WS_VISIBLE | SS_LEFT, 12, 8, 396, 22);
        hVolEmpty = mk_vol(L"STATIC",
            L"当前没有其他成员加入语音通话。\r\n同房间其他成员点「加入语音」后，这里会出现每人一条 0–200% 的音量滑块；\r\n调节只影响你本机收听，不会改变发送出去的音频。",
            WS_VISIBLE | SS_LEFT, 12, VOL_TOP_Y + 8, 390, 96);
        hVolReset = mk_vol(L"BUTTON", L"全部恢复 100%", WS_VISIBLE | WS_TABSTOP | skin_btn_style(BS_PUSHBUTTON), 12, 0, 140, 30, IDC_VOL_RESET);
        skin_track_button(hVolReset);
        layout_volume_panel();
    }
    void set_volume_hint(size_t n) {
        wchar_t b[128];
        swprintf(b, 128, L"成员音量 (%zu)", n);
        set_window_text(hVolBtn, b);
        if (n == 0) {
            set_window_text(hVolTitle, L"成员音量：暂无其他语音成员，点上方「成员音量」可查看说明");
        } else {
            swprintf(b, 128, L"成员音量：%zu 位成员可单独调节 · 点上方「成员音量」打开面板", n);
            set_window_text(hVolTitle, b);
        }
        swprintf(b, 128, L"当前 %zu 位语音成员 · 拖动滑块调节收听音量（0–200%），仅影响本机", n);
        set_window_text(hVolHead, b);
    }
    // 面板内按行定位滑块; 超出可见行数时用 WS_VSCROLL 滚动, 人数不受限。
    void layout_volume_panel() {
        if (!hVolWnd || !IsWindow(hVolWnd)) return;
        RECT rc; GetClientRect(hVolWnd, &rc);
        int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        int rowPx = sc(VOL_ROW_H), topPx = sc(VOL_TOP_Y), bottomPx = sc(VOL_BOTTOM_H);
        int visible = (ch - topPx - bottomPx) / rowPx;
        if (visible < 1) visible = 1;
        int total = (int)volCtls.size();
        int maxScroll = total > visible ? total - visible : 0;
        if (volScroll > maxScroll) volScroll = maxScroll;
        if (volScroll < 0) volScroll = 0;
        SCROLLINFO si{}; si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0; si.nMax = total > visible ? total - 1 : 0;
        si.nPage = (UINT)visible; si.nPos = volScroll;
        SetScrollInfo(hVolWnd, SB_VERT, &si, TRUE);
        if (hVolHead) MoveWindow(hVolHead, sc(12), sc(8), cw - sc(24), sc(22), TRUE);
        if (hVolEmpty) {
            MoveWindow(hVolEmpty, sc(12), topPx + sc(8), cw - sc(28), sc(96), TRUE);
            ShowWindow(hVolEmpty, total ? SW_HIDE : SW_SHOW);
        }
        if (hVolReset) {
            MoveWindow(hVolReset, sc(12), ch - sc(38), sc(140), sc(30), TRUE);
            EnableWindow(hVolReset, total ? TRUE : FALSE);
        }
        for (size_t i = 0; i < volCtls.size(); i++) {
            int row = (int)i - volScroll;
            bool vis = row >= 0 && row < visible;
            int y = topPx + row * rowPx;
            VolCtl& c = volCtls[i];
            if (c.name) { ShowWindow(c.name, vis ? SW_SHOW : SW_HIDE); MoveWindow(c.name, sc(12), y + sc(4), sc(108), sc(24), TRUE); }
            if (c.track) { ShowWindow(c.track, vis ? SW_SHOW : SW_HIDE); MoveWindow(c.track, sc(126), y, sc(196), sc(28), TRUE); }
            if (c.pct) { ShowWindow(c.pct, vis ? SW_SHOW : SW_HIDE); MoveWindow(c.pct, sc(330), y + sc(4), sc(60), sc(24), TRUE); }
        }
    }
    void on_volume_scroll(int code) {
        if (!hVolWnd) return;
        SCROLLINFO si{}; si.cbSize = sizeof(si);
        si.fMask = SIF_POS | SIF_TRACKPOS | SIF_RANGE | SIF_PAGE;
        GetScrollInfo(hVolWnd, SB_VERT, &si);
        int p = volScroll;
        switch (code) {
            case SB_LINEUP: p--; break;
            case SB_LINEDOWN: p++; break;
            case SB_PAGEUP: p -= (int)si.nPage; break;
            case SB_PAGEDOWN: p += (int)si.nPage; break;
            case SB_THUMBTRACK: case SB_THUMBPOSITION: p = si.nTrackPos; break;
            case SB_TOP: p = 0; break;
            case SB_BOTTOM: p = (int)si.nMax; break;
            default: return;
        }
        if (p < 0) p = 0;
        if (p > (int)si.nMax) p = (int)si.nMax;
        if (p == volScroll) return;
        volScroll = p;
        layout_volume_panel();   // 内部会再 clamp 到真实可滚动范围
    }
    void open_volume_panel() {
        if (!hVolWnd) return;
        layout_volume_panel();
        ShowWindow(hVolWnd, SW_SHOW);
        SetForegroundWindow(hVolWnd);
    }
    void on_volume_reset() {
        {
            std::lock_guard<std::mutex> lk(audioMu);
            for (auto& v : volCtls) speakerGain[v.id] = 1.0f;
        }
        for (auto& v : volCtls) {
            if (v.track) SendMessageW(v.track, TBM_SETPOS, TRUE, 100);
            if (v.pct) SetWindowTextW(v.pct, L"100%");
        }
    }
    // 名单变化时增量增删滑块: 留下的成员保留滑块位置与增益, 不再整体销毁重建导致闪烁。
    void sync_volume_panel(const std::vector<VMember>& members) {
        voiceMembers = members;
        std::wstring names;
        for (auto& m : members) {
            if (!names.empty()) names += L"、";
            names += m.name;
            if (m.id == myId) names += L"（我）";
        }
        SetWindowTextW(hVList, (L"语音成员：" + (names.empty() ? std::wstring(L"无") : names)).c_str());
        std::vector<VMember> others;
        for (auto& m : members) if (m.id != myId) others.push_back(m);

        volCtls.erase(std::remove_if(volCtls.begin(), volCtls.end(), [&](const VolCtl& c) {
            for (auto& m : others) if (m.id == c.id) return false;
            if (c.track) DestroyWindow(c.track);
            if (c.name) DestroyWindow(c.name);
            if (c.pct) DestroyWindow(c.pct);
            return true;
        }), volCtls.end());

        std::vector<VolCtl> ordered;
        ordered.reserve(others.size());
        for (auto& m : others) {
            VolCtl* found = nullptr;
            for (auto& c : volCtls) if (c.id == m.id) { found = &c; break; }
            if (found) {
                std::wstring nm = m.name.substr(0, 10);
                if (found->name) SetWindowTextW(found->name, nm.c_str());
                ordered.push_back(*found);
                continue;
            }
            VolCtl c{}; c.id = m.id;
            std::wstring nm = m.name.substr(0, 10);
            c.name = mk_vol(L"STATIC", nm.c_str(), WS_VISIBLE | SS_LEFT, 12, VOL_TOP_Y + 4, 108, 24);
            c.track = mk_vol(TRACKBAR_CLASSW, L"", WS_VISIBLE | TBS_HORZ | TBS_NOTICKS, 126, VOL_TOP_Y, 196, 28);
            c.pct = mk_vol(L"STATIC", L"100%", WS_VISIBLE | SS_LEFT, 330, VOL_TOP_Y + 4, 60, 24);
            float g;
            { std::lock_guard<std::mutex> lk(audioMu); g = get_gain_locked(this, c.id); }
            SendMessageW(c.track, TBM_SETRANGE, TRUE, MAKELPARAM(0, 200));
            SendMessageW(c.track, TBM_SETPOS, TRUE, (LPARAM)(int)(g * 100 + 0.5f));
            wchar_t pb[16]; swprintf(pb, 16, L"%d%%", (int)(g * 100 + 0.5f));
            SetWindowTextW(c.pct, pb);
            ordered.push_back(c);
        }
        volCtls = std::move(ordered);
        set_volume_hint(volCtls.size());
        layout_volume_panel();
    }
    static LRESULT CALLBACK VolumeWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        ClientApp* app = nullptr;
        if (msg == WM_NCCREATE) {
            app = (ClientApp*)((CREATESTRUCTW*)lp)->lpCreateParams;
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)app);
        } else app = (ClientApp*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (!app) return DefWindowProcW(h, msg, wp, lp);
        if (g_skin.enabled) {
            if (msg == WM_ERASEBKGND) { skin_fill_bg(h, (HDC)wp); return 1; }
            if (msg == WM_DRAWITEM) { skin_draw_button((const DRAWITEMSTRUCT*)lp); return TRUE; }
            LRESULT res;
            if ((msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX || msg == WM_CTLCOLORBTN) && skin_ctlcolor((HWND)lp, msg, wp, res)) return res;
        }
        switch (msg) {
            case WM_COMMAND:
                if (LOWORD(wp) == IDC_VOL_RESET) app->on_volume_reset();
                return 0;
            case WM_HSCROLL:                       // trackbar 把消息发给父窗口(面板)
                if (lp) app->on_hscroll((HWND)lp);
                return 0;
            case WM_VSCROLL:
                app->on_volume_scroll(LOWORD(wp));
                return 0;
            case WM_SIZE:
                app->layout_volume_panel();
                return 0;
            case WM_CLOSE:
                ShowWindow(h, SW_HIDE);           // 只隐藏, 保留滑块与增益
                return 0;
            case WM_DESTROY:
                app->hVolWnd = nullptr;
                app->volCtls.clear();
                return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
    void on_hscroll(HWND track) {
        for (auto& v : volCtls) {
            if (v.track != track) continue;
            int pos = (int)SendMessageW(track, TBM_GETPOS, 0, 0);
            if (pos < 0) pos = 0; if (pos > 200) pos = 200;
            { std::lock_guard<std::mutex> lk(audioMu); speakerGain[v.id] = pos / 100.0f; }
            wchar_t pb[16]; swprintf(pb, 16, L"%d%%", pos); SetWindowTextW(v.pct, pb);
            break;
        }
    }

    // ---------- 设置窗口(通话质量: 每项注明作用与代价, 默认关闭/当前值) ----------
    HWND hBrSlider = nullptr, hBrEdit = nullptr, hBrAutoBtn = nullptr, hBrMinEdit = nullptr, hBrMaxEdit = nullptr;
    HWND hCurBrLbl = nullptr;
    HWND hOptNack = nullptr, hOptAec = nullptr, hOptHp = nullptr;
    HWND hFecSlider = nullptr, hFecEdit = nullptr;
    HWND hJitAuto = nullptr, hJitSlider = nullptr, hJitEdit = nullptr, hJitMinEdit = nullptr, hJitMaxEdit = nullptr;
    HWND hOptNs = nullptr, hNsSlider = nullptr, hNsEdit = nullptr;
    HWND hVadSlider = nullptr, hVadEdit = nullptr, hVadHangSlider = nullptr, hVadHangEdit = nullptr;
    HWND hOptAgc = nullptr, hAgcSlider = nullptr, hAgcEdit = nullptr;

    static void set_edit_int(HWND h, int v) { if (h) { wchar_t b[32]; swprintf(b, 32, L"%d", v); SetWindowTextW(h, b); } }
    static void set_edit_kbps(HWND h, int bps) { if (h) { wchar_t b[32]; swprintf(b, 32, L"%.1f", bps / 1000.0); SetWindowTextW(h, b); } }
    static int parse_int_edit(HWND h, int lo, int hi, int fallback) {
        if (!h) return fallback;
        std::wstring t = wtrim(get_window_text(h));
        wchar_t* ep = nullptr;
        long v = wcstol(t.c_str(), &ep, 10);
        if (ep == t.c_str() || *ep != 0) return fallback;
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        return (int)v;
    }
    static double parse_double_edit(HWND h, double lo, double hi, double fallback) {
        if (!h) return fallback;
        std::wstring t = wtrim(get_window_text(h));
        wchar_t* ep = nullptr;
        double v = wcstod(t.c_str(), &ep);
        if (ep == t.c_str() || *ep != 0) return fallback;
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        return v;
    }
    static LRESULT CALLBACK NumberEditSubProc(HWND h, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
        if (msg == WM_KEYDOWN && w == VK_RETURN) {
            PostMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(h), EN_KILLFOCUS), (LPARAM)h);
            return 0;
        }
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, NumberEditSubProc, id);
        return DefSubclassProc(h, msg, w, l);
    }
    static LRESULT CALLBACK SettingsWndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        ClientApp* app = nullptr;
        if (msg == WM_NCCREATE) { app = (ClientApp*)((CREATESTRUCTW*)l)->lpCreateParams; SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)app); }
        else app = (ClientApp*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (!app) return DefWindowProcW(h, msg, w, l);
        if (g_skin.enabled) {
            if (msg == WM_ERASEBKGND) { skin_fill_bg(h, (HDC)w); return 1; }
            if (msg == WM_DRAWITEM) { skin_draw_button((const DRAWITEMSTRUCT*)l); return TRUE; }
            LRESULT res;
            if ((msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX || msg == WM_CTLCOLORBTN) && skin_ctlcolor((HWND)l, msg, w, res)) return res;
        }
        switch (msg) {
            case WM_HSCROLL: {
                HWND sl = (HWND)l;
                if (sl) app->on_setting_slider(GetDlgCtrlID(sl));
                return 0;
            }
            case WM_COMMAND: {
                int id = LOWORD(w), code = HIWORD(w);
                if (code == EN_KILLFOCUS && ((id >= IDC_BITRATE_EDIT && id <= IDC_AGC_EDIT) ||
                    id == IDC_JIT_MIN_EDIT || id == IDC_JIT_MAX_EDIT)) { app->on_setting_edit(id); return 0; }
                if (code == BN_CLICKED && (id == IDC_BITRATE_AUTO || id == IDC_OPT_NACK || id == IDC_OPT_AEC ||
                    id == IDC_OPT_HIGHPASS || id == IDC_OPT_JITTER_AUTO || id == IDC_OPT_NS || id == IDC_OPT_AGC)) {
                    app->on_setting_toggle(id);
                    return 0;
                }
                if (id == IDOK || id == IDCANCEL) { DestroyWindow(h); return 0; }
                return 0;
            }
            case WM_CLOSE: DestroyWindow(h); return 0;
            case WM_DESTROY:
                app->clear_settings_handles();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(h, msg, w, l);
    }
    void clear_settings_handles() {
        hBrSlider = hBrEdit = hBrAutoBtn = hBrMinEdit = hBrMaxEdit = hCurBrLbl = nullptr;
        hOptNack = hOptAec = hOptHp = nullptr;
        hFecSlider = hFecEdit = nullptr;
        hJitAuto = hJitSlider = hJitEdit = hJitMinEdit = hJitMaxEdit = nullptr;
        hOptNs = hNsSlider = hNsEdit = nullptr;
        hVadSlider = hVadEdit = hVadHangSlider = hVadHangEdit = nullptr;
        hOptAgc = hAgcSlider = hAgcEdit = nullptr;
    }
    void sync_toggle_texts() {
        auto set = [&](HWND h, const wchar_t* base, bool on) {
            if (!h) return;
            std::wstring t = std::wstring(base) + (on ? L"：开" : L"：关");
            SetWindowTextW(h, t.c_str());
            InvalidateRect(h, nullptr, TRUE);
        };
        set(hBrAutoBtn, L"自动", g_audio.bitrateAuto.load());
        set(hOptNack, L"NACK 重传", g_audio.nack.load());
        set(hOptAec, L"AEC 回声消除", g_audio.aec.load());
        set(hOptHp, L"80Hz 高通", g_audio.highpass.load());
        set(hJitAuto, L"抖动自动", g_audio.jitterAuto.load());
        set(hOptNs, L"降噪", g_audio.nsEnabled.load());
        set(hOptAgc, L"AGC", g_audio.agcEnabled.load());
    }
    void sync_bitrate_ui() {
        if (!hBrSlider) return;
        int minK = g_audio.bitrateMin.load(), maxK = g_audio.bitrateMax.load();
        int curBps;
        {
            std::lock_guard<std::mutex> lk(audioMu);
            curBps = g_audio.bitrateAuto.load() ? brCtl.bitrate() : g_audio.manualBitrate.load();
        }
        int curK = (curBps + 50) / 100;   // 0.1kbps
        if (curK < 60) curK = 60;
        if (curK > 480) curK = 480;
        SendMessageW(hBrSlider, TBM_SETPOS, TRUE, curK);
        if (GetFocus() != hBrEdit) set_edit_kbps(hBrEdit, curK * 100);
        if (hBrMinEdit && GetFocus() != hBrMinEdit) set_edit_int(hBrMinEdit, minK);
        if (hBrMaxEdit && GetFocus() != hBrMaxEdit) set_edit_int(hBrMaxEdit, maxK);
        if (hCurBrLbl) {
            wchar_t b[96];
            swprintf(b, 96, L"当前码率：%.1f kbps（%s，范围 %d~%d）", curK / 10.0, g_audio.bitrateAuto.load() ? L"自动" : L"手动", minK, maxK);
            SetWindowTextW(hCurBrLbl, b);
        }
    }
    void sync_settings_ui() {
        sync_toggle_texts();
        sync_bitrate_ui();
        if (hFecSlider) SendMessageW(hFecSlider, TBM_SETPOS, TRUE, g_audio.fecLoss.load());
        if (hFecEdit && GetFocus() != hFecEdit) set_edit_int(hFecEdit, g_audio.fecLoss.load());
        if (hJitSlider) SendMessageW(hJitSlider, TBM_SETPOS, TRUE, g_audio.jitterMs.load());
        if (hJitEdit && GetFocus() != hJitEdit) set_edit_int(hJitEdit, g_audio.jitterMs.load());
        if (hJitMinEdit && GetFocus() != hJitMinEdit) set_edit_int(hJitMinEdit, g_audio.jitterMin.load());
        if (hJitMaxEdit && GetFocus() != hJitMaxEdit) set_edit_int(hJitMaxEdit, g_audio.jitterMax.load());
        if (hNsSlider) SendMessageW(hNsSlider, TBM_SETPOS, TRUE, g_audio.nsStrength.load());
        if (hNsEdit && GetFocus() != hNsEdit) set_edit_int(hNsEdit, g_audio.nsStrength.load());
        if (hVadSlider) SendMessageW(hVadSlider, TBM_SETPOS, TRUE, (int)std::lround(g_audio.vadThreshold.load() * 100.0));
        if (hVadEdit && GetFocus() != hVadEdit) { wchar_t b[32]; swprintf(b, 32, L"%.2f", g_audio.vadThreshold.load()); SetWindowTextW(hVadEdit, b); }
        if (hVadHangSlider) SendMessageW(hVadHangSlider, TBM_SETPOS, TRUE, g_audio.vadHangoverMs.load());
        if (hVadHangEdit && GetFocus() != hVadHangEdit) set_edit_int(hVadHangEdit, g_audio.vadHangoverMs.load());
        if (hAgcSlider) SendMessageW(hAgcSlider, TBM_SETPOS, TRUE, g_audio.agcTargetRms.load());
        if (hAgcEdit && GetFocus() != hAgcEdit) set_edit_int(hAgcEdit, g_audio.agcTargetRms.load());
        if (hNsSlider) EnableWindow(hNsSlider, g_audio.nsEnabled.load() ? TRUE : FALSE);
        if (hNsEdit) EnableWindow(hNsEdit, g_audio.nsEnabled.load() ? TRUE : FALSE);
        if (hAgcSlider) EnableWindow(hAgcSlider, g_audio.agcEnabled.load() ? TRUE : FALSE);
        if (hAgcEdit) EnableWindow(hAgcEdit, g_audio.agcEnabled.load() ? TRUE : FALSE);
        if (hJitSlider) EnableWindow(hJitSlider, g_audio.jitterAuto.load() ? FALSE : TRUE);
        if (hJitEdit) EnableWindow(hJitEdit, g_audio.jitterAuto.load() ? FALSE : TRUE);
    }
    // 把当前设置立即作用到正在进行的语音(编解码器/抖动缓冲/采集链路都直接读 g_audio)
    void apply_audio_live() {
        std::lock_guard<std::mutex> lk(audioMu);
        brCtl.set_range(g_audio.bitrateMin.load() * 1000, g_audio.bitrateMax.load() * 1000);
        if (opusEnc) {
            int want = g_audio.bitrateAuto.load() ? brCtl.bitrate() : g_audio.manualBitrate.load();
            opus_encoder_ctl(opusEnc, OPUS_SET_BITRATE(want));
            opus_encoder_ctl(opusEnc, OPUS_SET_PACKET_LOSS_PERC(g_audio.fecLoss.load()));
        }
        if (!g_audio.nack.load()) { nackStreams.clear(); rxLastStatsSeq.clear(); }
        if (!g_audio.aec.load()) echoProc.reset();
        if (!g_audio.nsEnabled.load()) nsProc.reset();
        if (!g_audio.agcEnabled.load()) agcProc.reset();
    }
    void on_setting_toggle(int id) {
        switch (id) {
            case IDC_BITRATE_AUTO: {
                bool on = !g_audio.bitrateAuto.load();
                g_audio.bitrateAuto.store(on);
                if (on) {
                    // 从当前固定值继续在范围内自适应
                    std::lock_guard<std::mutex> lk(audioMu);
                    brCtl.set_range(g_audio.bitrateMin.load() * 1000, g_audio.bitrateMax.load() * 1000);
                    brCtl.reset_to(g_audio.manualBitrate.load());
                } else {
                    std::lock_guard<std::mutex> lk(audioMu);
                    g_audio.manualBitrate.store(brCtl.bitrate());
                }
                break;
            }
            case IDC_OPT_NACK: g_audio.nack.store(!g_audio.nack.load()); break;
            case IDC_OPT_AEC: g_audio.aec.store(!g_audio.aec.load()); break;
            case IDC_OPT_HIGHPASS: g_audio.highpass.store(!g_audio.highpass.load()); break;
            case IDC_OPT_JITTER_AUTO: g_audio.jitterAuto.store(!g_audio.jitterAuto.load()); break;
            case IDC_OPT_NS: g_audio.nsEnabled.store(!g_audio.nsEnabled.load()); break;
            case IDC_OPT_AGC: g_audio.agcEnabled.store(!g_audio.agcEnabled.load()); break;
        }
        apply_audio_live();
        sync_settings_ui();
    }
    void on_setting_slider(int id) {
        if (id == IDC_BITRATE_SLIDER && hBrSlider) {
            int d = (int)SendMessageW(hBrSlider, TBM_GETPOS, 0, 0);
            int lo = brCtl.effective_min(), hi = brCtl.effective_max();
            int bps = d * 100;
            if (bps < lo) bps = lo;
            if (bps > hi) bps = hi;
            g_audio.manualBitrate.store(bps);
            g_audio.bitrateAuto.store(false);
            apply_audio_live();
            sync_settings_ui();
            return;
        }
        if (id == IDC_FEC_SLIDER && hFecSlider) {
            int v = (int)SendMessageW(hFecSlider, TBM_GETPOS, 0, 0);
            if (v < 0) v = 0; if (v > 40) v = 40;
            g_audio.fecLoss.store(v);
            apply_audio_live();
            sync_settings_ui();
            return;
        }
        if (id == IDC_JITTER_SLIDER && hJitSlider) {
            int v = (int)SendMessageW(hJitSlider, TBM_GETPOS, 0, 0);
            if (v < 20) v = 20; if (v > 200) v = 200;
            g_audio.jitterMs.store(v);
            g_audio.jitterAuto.store(false);
            apply_audio_live();
            sync_settings_ui();
            return;
        }
        if (id == IDC_NS_SLIDER && hNsSlider) {
            int v = (int)SendMessageW(hNsSlider, TBM_GETPOS, 0, 0);
            if (v < 0) v = 0; if (v > 100) v = 100;
            g_audio.nsStrength.store(v);
            sync_settings_ui();
            return;
        }
        if (id == IDC_VAD_SLIDER && hVadSlider) {
            int v = (int)SendMessageW(hVadSlider, TBM_GETPOS, 0, 0);
            if (v < 0) v = 0; if (v > 100) v = 100;
            g_audio.vadThreshold.store(v / 100.0);
            sync_settings_ui();
            return;
        }
        if (id == IDC_VAD_HANG_SLIDER && hVadHangSlider) {
            int v = (int)SendMessageW(hVadHangSlider, TBM_GETPOS, 0, 0);
            if (v < 0) v = 0; if (v > 1000) v = 1000;
            g_audio.vadHangoverMs.store(v);
            sync_settings_ui();
            return;
        }
        if (id == IDC_AGC_SLIDER && hAgcSlider) {
            int v = (int)SendMessageW(hAgcSlider, TBM_GETPOS, 0, 0);
            if (v < 500) v = 500; if (v > 20000) v = 20000;
            g_audio.agcTargetRms.store(v);
            sync_settings_ui();
            return;
        }
    }
    void on_setting_edit(int id) {
        if (id == IDC_BITRATE_EDIT) {
            if (!hBrEdit) return;
            std::wstring t = wtrim(get_window_text(hBrEdit));
            wchar_t* ep = nullptr;
            double k = wcstod(t.c_str(), &ep);
            if (ep == t.c_str() || *ep != 0 || !(k >= 6.0 && k <= 48.0)) { sync_settings_ui(); return; }
            int bps = (int)std::lround(k * 1000.0);
            {
                std::lock_guard<std::mutex> lk(audioMu);
                bps = brCtl.clamp_bps(bps);
            }
            g_audio.manualBitrate.store(bps);
            g_audio.bitrateAuto.store(false);
            apply_audio_live();
            sync_settings_ui();
            return;
        }
        if (id == IDC_BR_MIN_EDIT || id == IDC_BR_MAX_EDIT) {
            int mn = parse_int_edit(hBrMinEdit, 0, 48, g_audio.bitrateMin.load());
            int mx = parse_int_edit(hBrMaxEdit, 0, 48, g_audio.bitrateMax.load());
            if (mn > mx) { if (id == IDC_BR_MIN_EDIT) mn = mx; else mx = mn; }
            g_audio.bitrateMin.store(mn);
            g_audio.bitrateMax.store(mx);
            apply_audio_live();
            // 当前手动值也夹进新范围
            {
                std::lock_guard<std::mutex> lk(audioMu);
                int clamped = brCtl.clamp_bps(g_audio.manualBitrate.load());
                g_audio.manualBitrate.store(clamped);
            }
            sync_settings_ui();
            return;
        }
        if (id == IDC_FEC_EDIT) {
            g_audio.fecLoss.store(parse_int_edit(hFecEdit, 0, 40, g_audio.fecLoss.load()));
            apply_audio_live(); sync_settings_ui(); return;
        }
        if (id == IDC_JITTER_EDIT) {
            g_audio.jitterMs.store(parse_int_edit(hJitEdit, 20, 200, g_audio.jitterMs.load()));
            g_audio.jitterAuto.store(false);
            apply_audio_live(); sync_settings_ui(); return;
        }
        if (id == IDC_JIT_MIN_EDIT || id == IDC_JIT_MAX_EDIT) {
            int mn = parse_int_edit(hJitMinEdit, JITTER_LO_LIMIT, JITTER_HI_LIMIT, g_audio.jitterMin.load());
            int mx = parse_int_edit(hJitMaxEdit, JITTER_LO_LIMIT, JITTER_HI_LIMIT, g_audio.jitterMax.load());
            if (mn > mx) { if (id == IDC_JIT_MIN_EDIT) mn = mx; else mx = mn; }
            g_audio.jitterMin.store(mn);
            g_audio.jitterMax.store(mx);
            apply_audio_live(); sync_settings_ui(); return;
        }
        if (id == IDC_NS_EDIT) {
            g_audio.nsStrength.store(parse_int_edit(hNsEdit, 0, 100, g_audio.nsStrength.load()));
            sync_settings_ui(); return;
        }
        if (id == IDC_VAD_EDIT) {
            double v = parse_double_edit(hVadEdit, 0.0, 1.0, g_audio.vadThreshold.load());
            g_audio.vadThreshold.store(v);
            sync_settings_ui(); return;
        }
        if (id == IDC_VAD_HANG_EDIT) {
            g_audio.vadHangoverMs.store(parse_int_edit(hVadHangEdit, 0, 1000, g_audio.vadHangoverMs.load()));
            sync_settings_ui(); return;
        }
        if (id == IDC_AGC_EDIT) {
            g_audio.agcTargetRms.store(parse_int_edit(hAgcEdit, 500, 20000, g_audio.agcTargetRms.load()));
            sync_settings_ui(); return;
        }
    }
    void open_settings_modal() {
        if (hBrSlider && IsWindow(hBrSlider)) { SetForegroundWindow(GetParent(hBrSlider)); return; }
        static bool cls_reg = false;
        if (!cls_reg) {
            WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.lpfnWndProc = SettingsWndProc; wc.hInstance = hInst;
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
            wc.lpszClassName = L"LightChatroomSettingsWnd"; RegisterClassExW(&wc); cls_reg = true;
        }
        const int CW = 640, CH = 674;
        RECT rc = {0, 0, sc(CW), sc(CH)};
        AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME);
        int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
        int wy = (sh - (rc.bottom - rc.top)) / 2; if (wy < 0) wy = 0;
        HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LightChatroomSettingsWnd", L"设置",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | (g_skin.enabled ? WS_CLIPCHILDREN : 0),
            (sw - (rc.right - rc.left)) / 2, wy, rc.right - rc.left, rc.bottom - rc.top, hwnd, nullptr, hInst, this);
        if (!dlg) return;
        skin_dark_titlebar(dlg);
        auto mkc = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w2, int h2, int id, DWORD ex, HFONT fnt = nullptr) -> HWND {
            HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, sc(x), sc(y), sc(w2), sc(h2), dlg, (HMENU)(INT_PTR)id, hInst, nullptr);
            if (c) SendMessageW(c, WM_SETFONT, (WPARAM)(fnt ? fnt : hFont), TRUE);
            return c;
        };
        HFONT small = hFontSmall ? hFontSmall : hFont;
        auto label = [&](const wchar_t* t, int x, int y, int w2, int h2, int id = 0, bool smallF = false) -> HWND {
            return mkc(L"STATIC", t, SS_LEFT | SS_NOPREFIX, x, y, w2, h2, id, 0, smallF ? small : hFont);
        };
        auto toggle = [&](int id, int x, int y, int w2) -> HWND {
            HWND b = mkc(L"BUTTON", L"", WS_TABSTOP | skin_btn_style(BS_PUSHBUTTON), x, y, w2, 28, id, 0, small);
            skin_track_button(b);
            return b;
        };
        auto slider = [&](int id, int x, int y, int w2, int lo, int hi, int line, int page) -> HWND {
            HWND s = mkc(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, x, y, w2, 28, id, 0);
            SendMessageW(s, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
            SendMessageW(s, TBM_SETLINESIZE, 0, line);
            SendMessageW(s, TBM_SETPAGESIZE, 0, page);
            return s;
        };
        auto edit = [&](int id, int x, int y, int w2) -> HWND {
            HWND e = mkc(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_CENTER, x, y, w2, 24, id, WS_EX_CLIENTEDGE, small);
            SetWindowSubclass(e, NumberEditSubProc, 1, 0);
            return e;
        };

        label(L"通话质量（按需开启；每项注明作用与代价）", 16, 10, 600, 18, 0, true);
        // NACK
        hOptNack = toggle(IDC_OPT_NACK, 16, 34, 170);
        label(L"NACK 重传：丢帧自动补发，卡顿减少；\n代价：延迟增加约一个往返、弱网多耗流量。", 204, 30, 410, 40, 0, true);
        // AEC
        hOptAec = toggle(IDC_OPT_AEC, 16, 78, 170);
        label(L"AEC 回声消除：外放时消除回声；\n代价：多耗 CPU、双讲时可能压人声，戴耳机不用开。", 204, 74, 410, 40, 0, true);
        // Highpass
        hOptHp = toggle(IDC_OPT_HIGHPASS, 16, 122, 170);
        label(L"播放端 80Hz 高通：压电竞耳机低频底噪；代价：声音稍薄。", 204, 126, 410, 20, 0, true);
        // Bitrate
        hBrAutoBtn = toggle(IDC_BITRATE_AUTO, 16, 166, 126);
        label(L"范围", 150, 172, 32, 18, 0, true);
        hBrMinEdit = edit(IDC_BR_MIN_EDIT, 184, 168, 42);
        label(L"~", 230, 172, 14, 18, 0, true);
        hBrMaxEdit = edit(IDC_BR_MAX_EDIT, 246, 168, 42);
        label(L"kbps", 292, 172, 34, 18, 0, true);
        label(L"手动", 330, 172, 32, 18, 0, true);
        hBrSlider = slider(IDC_BITRATE_SLIDER, 364, 164, 138, 60, 480, 5, 10);
        hBrEdit = edit(IDC_BITRATE_EDIT, 508, 168, 50);
        label(L"kbps", 562, 172, 34, 18, 0, true);
        label(L"码率：自动时在设定范围内按丢包连续调节（默认 0~48 kbps，约 20 起步；下限 0 实际最低 6）；\n拖动滑块或输入数值即改手动固定码率。拉高音质更好，代价是占带宽、弱网更卡。", 16, 198, 600, 38, IDC_CUR_BITRATE_LBL, true);
        // FEC
        label(L"FEC 期望丢包率", 16, 264, 110, 18, 0, true);
        hFecSlider = slider(IDC_FEC_SLIDER, 130, 258, 300, 0, 40, 1, 5);
        hFecEdit = edit(IDC_FEC_EDIT, 442, 262, 46);
        label(L"%", 492, 264, 18, 18, 0, true);
        label(L"拉高抗丢包强；代价：同码率下语音可用带宽减少（默认 15%）。", 16, 288, 600, 18, 0, true);
        // Jitter(自动与码率一致: 在设定上下限内自适应; 手动固定 20~200ms)
        hJitAuto = toggle(IDC_OPT_JITTER_AUTO, 16, 312, 126);
        label(L"范围", 150, 316, 32, 18, 0, true);
        hJitMinEdit = edit(IDC_JIT_MIN_EDIT, 184, 312, 42);
        label(L"~", 230, 316, 14, 18, 0, true);
        hJitMaxEdit = edit(IDC_JIT_MAX_EDIT, 246, 312, 42);
        label(L"ms", 292, 316, 24, 18, 0, true);
        label(L"手动", 330, 316, 32, 18, 0, true);
        hJitSlider = slider(IDC_JITTER_SLIDER, 364, 308, 138, 20, 200, 5, 20);
        hJitEdit = edit(IDC_JITTER_EDIT, 508, 312, 46);
        label(L"ms", 560, 316, 24, 18, 0, true);
        label(L"抖动缓冲：自动时在设定范围内按实测抖动调节（默认 40~80ms，上下限均 20~200）；\n拖滑块或输入数值即改手动固定值（20~200ms）。拉大抗卡顿，代价是延迟变大。", 16, 340, 600, 36, 0, true);
        // NS
        hOptNs = toggle(IDC_OPT_NS, 16, 396, 140);
        hNsSlider = slider(IDC_NS_SLIDER, 166, 392, 280, 0, 100, 5, 10);
        hNsEdit = edit(IDC_NS_EDIT, 456, 396, 46);
        label(L"强度%", 506, 398, 48, 18, 0, true);
        label(L"降噪：频谱门压低环境底噪；代价：多耗 CPU、强度过高可能吞字。", 16, 424, 600, 18, 0, true);
        // VAD
        label(L"VAD 阈值", 16, 460, 64, 18, 0, true);
        hVadSlider = slider(IDC_VAD_SLIDER, 84, 454, 146, 0, 100, 2, 10);
        hVadEdit = edit(IDC_VAD_EDIT, 236, 458, 46);
        label(L"尾音", 292, 460, 34, 18, 0, true);
        hVadHangSlider = slider(IDC_VAD_HANG_SLIDER, 330, 454, 168, 0, 1000, 10, 100);
        hVadHangEdit = edit(IDC_VAD_HANG_EDIT, 504, 458, 48);
        label(L"ms", 556, 460, 22, 18, 0, true);
        label(L"VAD：阈值越高越灵敏（更不容易吞字、也更耗流量）；尾音延长句尾发帧；代价：多耗流量。", 16, 486, 600, 18, 0, true);
        // AGC
        hOptAgc = toggle(IDC_OPT_AGC, 16, 528, 120);
        hAgcSlider = slider(IDC_AGC_SLIDER, 146, 524, 300, 500, 20000, 100, 1000);
        hAgcEdit = edit(IDC_AGC_EDIT, 456, 528, 56);
        label(L"目标 RMS", 518, 530, 62, 18, 0, true);
        label(L"AGC：自动把音量拉到目标 RMS；代价：多耗 CPU、环境噪声也会被放大。", 16, 556, 600, 18, 0, true);
        // 按钮
        HWND cb = mkc(L"BUTTON", L"关闭", WS_TABSTOP | skin_btn_style(BS_DEFPUSHBUTTON), 512, 616, 104, 32, IDOK, 0);
        skin_track_button(cb);
        sync_settings_ui();
        EnableWindow(hwnd, FALSE);
        ShowWindow(dlg, SW_SHOW); UpdateWindow(dlg);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) { DestroyWindow(dlg); continue; }
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        EnableWindow(hwnd, TRUE); SetForegroundWindow(hwnd);
        save_audio_prefs();
    }

    // ---------- 在线更新 ----------
    // 后台线程只持有窗口句柄值, 不持有 this: 窗口/ClientApp 销毁后仍能安全退出。
    static bool post_event(HWND h, UiEvent* ev) {
        if (!h || !IsWindow(h) || !PostMessageW(h, WM_APP_EVENT, 0, (LPARAM)ev)) { delete ev; return false; }
        return true;
    }
    void check_update(bool manual) {
        if (hwnd) KillTimer(hwnd, TIMER_SILENT_UPDATE);
        if (checking.exchange(true)) return;
        set_update_text(L"正在检查更新...");
        // 桌面端不写死更新源: 检查更新的地址与当前输入的服务器保持一致,
        // 从该服务器的 /update/version.json 与 /update/<file> 拉取清单与安装包。
        std::wstring raw = wtrim(get_window_text(hServer));
        if (raw.empty()) raw = serverText;
        std::wstring base = http_base_from(raw);
        if (base.empty()) {
            checking = false;
            set_update_text(L"当前版本 v" + widen(CLIENT_VERSION) + L" · 请先填写服务器地址");
            if (manual) MessageBoxW(hwnd,
                L"请先在「服务器」中填写地址，检查更新会从该地址的 /update/ 目录获取版本信息。",
                L"检查更新", MB_OK | MB_ICONINFORMATION);
            return;
        }
        updateBase = base;
        HWND h = hwnd;
        std::thread([h, base, manual]() {
            std::string body; std::wstring err;
            UpdateInfo info;
            bool ok = false;
            if (http_get(base + L"/update/version.json", body, 64 * 1024, err)) {
                ok = parse_manifest(body, info, err);
            }
            UiEvent* ev = new UiEvent(); ev->type = UiEvent::UPDATE_CHECKED; ev->flag = manual;
            if (ok) ev->upd = new UpdateInfo(info); else ev->s = err.empty() ? L"无法获取版本信息" : err;
            post_event(h, ev);
        }).detach();
    }
    void start_download(const UpdateInfo& info) {
        set_update_text(L"准备下载...");
        set_check_button(L"取消下载");
        std::wstring url = updateBase + L"/update/" + widen(url_encode_component(info.file));
        std::wstring newFile = exe_path() + L".new";
        DeleteFileW(newFile.c_str());
        downloading.store(true);
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        activeCancel = cancel;
        HWND h = hwnd;
        std::thread([h, url, info, newFile, cancel]() {
            std::wstring err;
            auto lastPost = std::make_shared<long long>(0);
            bool ok = download_to_file(url, info, newFile, err, [h, lastPost](long long done, long long total) {
                if (total <= 0) return;
                if (done != total && done - *lastPost < 512 * 1024) return;
                *lastPost = done;
                UiEvent* ev = new UiEvent(); ev->type = UiEvent::UPDATE_PROGRESS;
                wchar_t b[128];
                swprintf(b, 128, L"下载中 %d%%（%.1f/%.1f MB）", (int)(done * 100 / total), done / 1048576.0, total / 1048576.0);
                ev->s = b;
                post_event(h, ev);
            }, cancel.get());
            UiEvent* ev = new UiEvent(); ev->type = UiEvent::UPDATE_DONE;
            ev->flag = cancel->load(); // 用户主动取消: UI 侧不弹"更新失败"
            if (ok) { ev->new_file = newFile; ev->upd = new UpdateInfo(info); }
            else ev->s = err;
            post_event(h, ev);
        }).detach();
    }

    // ---------- 网络 ----------
    // 组 join 报文: 房间不存在且带有服务器密码(create_password)时服务端会创建新房间;
    // 房间已存在则按加入处理(owner_token 用于房主身份)。
    std::string build_join_msg() {
        std::wstring joinTok, createPwd;
        {
            std::lock_guard<std::mutex> lk(ownerMu);
            joinTok = curOwnerToken;
            createPwd = curCreatePwd;
        }
        std::string join = "{\"type\": \"join\", \"nickname\": " + json_quote(narrow(joinNick)) +
            ", \"room\": " + json_quote(narrow(joinRoom)) +
            ", \"room_password\": " + json_quote(narrow(joinRoomPwd));
        if (!createPwd.empty()) join += ", \"create_password\": " + json_quote(narrow(createPwd));
        if (!joinTok.empty()) join += ", \"owner_token\": " + json_quote(narrow(joinTok));
        join += ", \"cap\": {\"bin\": true, \"opus\": true, \"nack\": true}}";
        return join;
    }
    void enqueue(const std::string& s) {
        { std::lock_guard<std::mutex> lk(sendMu); sendQueue.push_back(OutMsg{false, s}); }
        sendCv.notify_one();
    }
    void enqueue_binary(std::string s) {
        { std::lock_guard<std::mutex> lk(sendMu); sendQueue.push_back(OutMsg{true, std::move(s)}); }
        sendCv.notify_one();
    }
    void post(UiEvent* ev) {
        if (!ev) return;
        if (!hwnd || !PostMessageW(hwnd, WM_APP_EVENT, 0, (LPARAM)ev)) delete ev;
    }
    void post_status(const std::wstring& s) { UiEvent* ev = new UiEvent(); ev->type = UiEvent::STATUS; ev->s = s; post(ev); }
    void post_append(const std::wstring& s) { UiEvent* ev = new UiEvent(); ev->type = UiEvent::APPEND; ev->s = s; post(ev); }
    void post_disconnected() { UiEvent* ev = new UiEvent(); ev->type = UiEvent::DISCONNECTED; post(ev); }

    struct WsConn { HINTERNET hConnect = nullptr, hRequest = nullptr, hWs = nullptr; };
    static bool ws_send_text(WsConn& c, const std::string& data) {
        if (!c.hWs) return false;
        return WinHttpWebSocketSend(c.hWs, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, (PVOID)data.data(), (DWORD)data.size()) == ERROR_SUCCESS;
    }
    void ws_close(WsConn& c) {
        { std::lock_guard<std::mutex> lk(wsHandleMu); if (activeWs == c.hWs) activeWs = nullptr; }
        if (c.hWs) {
            WinHttpWebSocketClose(c.hWs, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(c.hWs); c.hWs = nullptr;
        }
        if (c.hRequest) { WinHttpCloseHandle(c.hRequest); c.hRequest = nullptr; }
        if (c.hConnect) { WinHttpCloseHandle(c.hConnect); c.hConnect = nullptr; }
    }
    // 看门狗判定半开后调用: 关闭 WebSocket 句柄, 让阻塞中的 WinHttpWebSocketReceive
    // 立即返回, 从而走已有的断线重连流程; 与 shutdown_net_audio 共用 wsHandleMu 防止重复关闭。
    void force_disconnect(WsConn& c) {
        std::lock_guard<std::mutex> lk(wsHandleMu);
        if (!c.hWs) return;
        if (activeWs == c.hWs) activeWs = nullptr;
        WinHttpCloseHandle(c.hWs);
        c.hWs = nullptr;
    }
    bool ws_connect(WsConn& c, const std::wstring& url_w, std::wstring& err) {
        std::string url = narrow(url_w);
        bool secure = false; std::wstring host, path; INTERNET_PORT port = 0;
        if (!parse_http_url(url, secure, host, port, path)) { err = L"地址格式错误"; return false; }
        if (!netSession) {
            netSession = WinHttpOpen(widen(UA_CLIENT).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!netSession) netSession = WinHttpOpen(widen(UA_CLIENT).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!netSession) { err = L"无法初始化网络"; return false; }
            // 接收超时压到 2 秒: 退出房间/关闭窗口时不再最长卡 15 秒(ws_loop 遇 ERROR_WINHTTP_TIMEOUT 会继续等)
            WinHttpSetTimeouts(netSession, 10000, 10000, 2000, 2000);
        }
        c.hConnect = WinHttpConnect(netSession, host.c_str(), port, 0);
        if (!c.hConnect) { err = L"无法连接服务器"; ws_close(c); return false; }
        c.hRequest = WinHttpOpenRequest(c.hConnect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
        if (!c.hRequest) { err = L"无法创建请求"; ws_close(c); return false; }
        WinHttpSetOption(c.hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);
        if (!WinHttpSendRequest(c.hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(c.hRequest, nullptr)) {
            DWORD e = GetLastError();
            wchar_t b[64]; swprintf(b, 64, L"连接失败(错误码 %lu)", e); err = b; ws_close(c); return false;
        }
        c.hWs = WinHttpWebSocketCompleteUpgrade(c.hRequest, 0);
        if (!c.hWs) { DWORD e = GetLastError(); wchar_t b[64]; swprintf(b, 64, L"WebSocket 握手失败(错误码 %lu)", e); err = b; ws_close(c); return false; }
        { std::lock_guard<std::mutex> lk(wsHandleMu); activeWs = c.hWs; }
        return true;
    }
    static bool ws_send_binary(WsConn& c, const std::string& data) {
        if (!c.hWs) return false;
        return WinHttpWebSocketSend(c.hWs, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, (PVOID)data.data(), (DWORD)data.size()) == ERROR_SUCCESS;
    }
    // 可打断的指数退避等待: wantConnected 被置 false 时立即返回 false
    bool wait_reconnect(int attempt) {
        int ms = RECONNECT_BACKOFF_MS[std::min(attempt, RECONNECT_MAX) - 1];
        for (int i = 0; i < ms / 100 && wantConnected.load(); i++) Sleep(100);
        return wantConnected.load();
    }
    void ws_loop() {
        while (wantConnected.load()) {
            WsConn c;
            std::wstring err;
            if (!ws_connect(c, wsUrl, err)) {
                if (!everJoined) {
                    post_status(L"连接失败：" + err);
                    wantConnected = false;
                    break;
                }
                reconnectAttempts++;
                if (reconnectAttempts > RECONNECT_MAX) { wantConnected = false; break; }
                int wait = RECONNECT_BACKOFF_MS[std::min(reconnectAttempts, RECONNECT_MAX) - 1] / 1000;
                wchar_t b[96]; swprintf(b, 96, L"连接断开，正在重连(%d/%d，%d 秒后重试)...", reconnectAttempts, RECONNECT_MAX, wait);
                post_status(b);
                if (!wait_reconnect(reconnectAttempts)) break;
                continue;
            }
            lastRxMs.store(now_ms());
            bool sendOk = ws_send_text(c, build_join_msg());
            std::atomic<bool> senderRun{true};
            std::thread sender;
            if (sendOk) {
                sender = std::thread([this, &c, &senderRun]() {
                    while (senderRun.load() && running.load() && wantConnected.load()) {
                        OutMsg m;
                        bool has = false;
                        {
                            std::unique_lock<std::mutex> lk(sendMu);
                            sendCv.wait_for(lk, std::chrono::milliseconds(50), [this, &senderRun]() {
                                return !sendQueue.empty() || !senderRun.load() || !running.load() || !wantConnected.load();
                            });
                            if (!senderRun.load() || !running.load() || !wantConnected.load()) break;
                            if (!sendQueue.empty()) { m = std::move(sendQueue.front()); sendQueue.pop_front(); has = true; }
                        }
                        if (has) {
                            bool ok = m.binary ? ws_send_binary(c, m.data) : ws_send_text(c, m.data);
                            if (!ok) { senderRun = false; running = false; break; }
                        }
                    }
                });
            }
            // 心跳与半开看门狗: 服务端 WSS heartbeat=10s 发的 PING 由 WinHTTP 内部回应,
            // 应用收不到控制帧, 因此定期用 signal 通道做一次只回给自己的探测;
            // 连续 HALF_OPEN_TIMEOUT_MS 没有任何服务端帧即强制断开, 交给既有重连流程。
            std::atomic<bool> watchRun{true};
            std::thread watchdog([this, &c, &watchRun]() {
                long long lastPing = now_ms();
                while (watchRun.load() && running.load() && wantConnected.load()) {
                    for (int k = 0; k < 10 && watchRun.load() && running.load() && wantConnected.load(); k++) Sleep(100);
                    if (!watchRun.load() || !running.load() || !wantConnected.load()) break;
                    long long now = now_ms();
                    if (now - lastRxMs.load() >= HALF_OPEN_TIMEOUT_MS) {
                        running = false;
                        sendCv.notify_all();
                        post_status(L"连接无响应，正在重连...");
                        Sleep(100);              // 让 sender 线程退出, 避免与关闭句柄并发
                        force_disconnect(c);     // 中断阻塞中的 WinHttpWebSocketReceive
                        break;
                    }
                    if (now - lastPing >= HEARTBEAT_INTERVAL_MS && joined.load() && myId != 0) {
                        enqueue("{\"type\": \"signal\", \"target\": " + std::to_string(myId) + ", \"data\": \"hb\"}");
                        lastPing = now;
                    }
                }
            });
            if (wsRxBuf.size() < 64 * 1024) wsRxBuf.resize(64 * 1024);
            std::vector<char>& buf = wsRxBuf;
            std::string& accum = wsAccum;
            accum.clear();
            bool accumBinary = false;
            while (sendOk && running.load() && wantConnected.load()) {
                DWORD bytes = 0;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
                DWORD rc = WinHttpWebSocketReceive(c.hWs, buf.data(), (DWORD)buf.size(), &bytes, &type);
                if (rc == ERROR_SUCCESS) {
                    lastRxMs.store(now_ms());   // 任何服务端帧都算一次活动(含心跳回显)
                    if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) {
                        if (accumBinary) { accum.clear(); accumBinary = false; }
                        accum.append(buf.data(), bytes);
                    } else if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                        if (!accumBinary) accum.append(buf.data(), bytes);
                        else accum.assign(buf.data(), bytes);
                        handle_message(accum);
                        accum.clear(); accumBinary = false;
                        if (joined.load()) reconnectAttempts = 0;
                    } else if (type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE) {
                        if (!accumBinary) { accum.clear(); accumBinary = true; }
                        accum.append(buf.data(), bytes);
                    } else if (type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                        if (accumBinary) {
                            accum.append(buf.data(), bytes);
                            handle_binary_audio((const uint8_t*)accum.data(), accum.size());
                            accum.clear(); accumBinary = false;
                        } else {
                            handle_binary_audio((const uint8_t*)buf.data(), bytes);
                        }
                    } else if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                        break;
                    }
                } else if (rc == ERROR_WINHTTP_TIMEOUT) {
                    continue;
                } else {
                    break;
                }
            }
            watchRun = false;
            if (watchdog.joinable()) watchdog.join();
            senderRun = false;
            sendCv.notify_all();
            if (sender.joinable()) sender.join();
            ws_close(c);
            joined = false;
            { std::lock_guard<std::mutex> lk(sendMu); sendQueue.clear(); }
            if (!wantConnected.load() || !everJoined) break;
            reconnectAttempts++;
            if (reconnectAttempts > RECONNECT_MAX) { wantConnected = false; break; }
            int wait = RECONNECT_BACKOFF_MS[std::min(reconnectAttempts, RECONNECT_MAX) - 1] / 1000;
            wchar_t b[96]; swprintf(b, 96, L"连接断开，正在重连(%d/%d，%d 秒后重试)...", reconnectAttempts, RECONNECT_MAX, wait);
            post_status(b);
            if (!wait_reconnect(reconnectAttempts)) break;
            running = true;
        }
        running = false; wantConnected = false; joined = false;
        // 主动点击「退出房间」时 UI 自己已复位, 不再投递断线事件(否则会误清空重新进入的会话)
        if (!leavingRoom.load()) post_disconnected();
    }
    void push_pcm(int speaker, const int16_t* samples, size_t count, int seq) {
        if (!in_voice.load() || count == 0) return;
        std::lock_guard<std::mutex> lk(audioMu);
        auto& ptr = speakerBufs[speaker];
        if (!ptr) ptr = std::make_unique<SpeakerRing>();
        ptr->push_frame(samples, count, seq);
    }
    OpusDecoder* decoder_locked(int from) {
        auto it = opusDecs.find(from);
        if (it != opusDecs.end()) return it->second;
        int err = 0;
        OpusDecoder* dec = opus_decoder_create(SR, 1, &err);
        if (!dec || err != OPUS_OK) return nullptr;
        opusDecs[from] = dec;
        return dec;
    }
    // 解码一个 Opus 包(pkt==nullptr 时用 Opus PLC 生成丢帧补偿) 并压入播放/抖动缓冲
    void decode_and_push_locked(int from, int seq, const uint8_t* pkt, int plen, bool fec) {
        OpusDecoder* dec = decoder_locked(from);
        if (!dec) return;
        auto& ringPtr = speakerBufs[from];
        if (!ringPtr) ringPtr = std::make_unique<SpeakerRing>();
        int16_t pcm[CAP_FRAME];
        int got;
        if (pkt) got = opus_decode(dec, pkt, plen, pcm, CAP_FRAME, fec ? 1 : 0);
        else got = opus_decode(dec, nullptr, 0, pcm, CAP_FRAME, 0);
        if (got > 0) ringPtr->push_frame(pcm, (size_t)got, seq);
    }
    // NACK 重排缓冲释放: 连续到达的包按顺序解码; 缺口等待 NACK_HOLD_MS, 超时后用 PLC 补 1~3 帧或跳到下一帧
    void drain_nack_streams_locked(long long now) {
        for (auto& kv : nackStreams) {
            NackStream& st = kv.second;
            if (!st.hasExpected || st.frames.empty()) continue;
            for (int guard = 0; guard < 128; ++guard) {
                auto it = st.frames.find(st.expected);
                if (it != st.frames.end()) {
                    std::vector<uint8_t> pkt = std::move(it->second);
                    st.frames.erase(it);
                    decode_and_push_locked(kv.first, (int)st.expected, pkt.data(), (int)pkt.size(), false);
                    st.expected = (uint16_t)(st.expected + 1);
                    st.waitSince = 0;
                    continue;
                }
                if (st.frames.empty()) break;
                if (!st.waitSince) { st.waitSince = now; break; }
                if (now - st.waitSince < NACK_HOLD_MS) break;
                // 超时: 找到最近的前向可用帧
                int nextDelta = 9999;
                for (auto& f : st.frames) {
                    int d = (f.first - st.expected) & 0xFFFF;
                    if (d > 0 && d < nextDelta) nextDelta = d;
                }
                if (nextDelta <= 0 || nextDelta > 64) { st.frames.clear(); break; }
                if (nextDelta <= 3) {
                    for (int k = 0; k < nextDelta; ++k)
                        decode_and_push_locked(kv.first, (int)((st.expected + k) & 0xFFFF), nullptr, 0, false);
                }
                st.expected = (uint16_t)((st.expected + nextDelta) & 0xFFFF);
                st.waitSince = 0;
                continue;
            }
        }
    }
    struct NackAsk { int from; std::vector<uint16_t> seqs; };
    void send_nack_asks(const std::vector<NackAsk>& asks) {
        for (const auto& a : asks) {
            std::string j = "{\"type\":\"nack\",\"target\":" + std::to_string(a.from) + ",\"seqs\":[";
            for (size_t i = 0; i < a.seqs.size(); ++i) {
                if (i) j += ",";
                j += std::to_string((int)a.seqs[i]);
            }
            j += "]}";
            enqueue(j);
        }
    }
    void handle_binary_audio(const uint8_t* p, size_t n) {
        if (n < (size_t)BIN_S2C_HEAD + 1 || p[0] != BIN_MAGIC_OPUS) return;  // 只收 Opus 帧
        uint32_t u = ((uint32_t)p[1] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 8) | (uint32_t)p[4];
        int from = (int)u; // 用无符号移位组装, 避免有符号左移进符号位的 UB
        int seq = ((int)p[5] << 8) | (int)p[6];
        if (!in_voice.load()) return;
        const uint8_t* packet = p + BIN_S2C_HEAD;
        int plen = (int)(n - BIN_S2C_HEAD);
        std::vector<NackAsk> asks;
        {
            std::lock_guard<std::mutex> lk(audioMu);
            if (!in_voice.load()) return;
            // 统计(用于自适应码率): 重复重传帧不计数
            int prevStats = -1;
            auto sit = rxLastStatsSeq.find(from);
            if (sit != rxLastStatsSeq.end()) prevStats = sit->second;
            if (prevStats >= 0) {
                int sgap = (seq - prevStats) & 0xFFFF;
                if (sgap != 0 && sgap < 0x8000) {   // 重传的旧包(序号倒退)不计入统计
                    rxWindowRecv += 1;
                    if (sgap >= 2 && sgap <= 8) rxWindowLost += sgap - 1;
                    rxLastStatsSeq[from] = seq;
                }
            } else {
                rxLastStatsSeq[from] = seq;
                rxWindowRecv += 1;
            }
            bool useNack = g_audio.nack.load() && serverNack.load();
            if (!useNack) {
                auto& ringPtr = speakerBufs[from];
                if (!ringPtr) ringPtr = std::make_unique<SpeakerRing>();
                OpusDecoder* dec = decoder_locked(from);
                if (!dec) return;
                int16_t pcm[CAP_FRAME];
                int gap = ringPtr->last_seq >= 0 ? ((seq - ringPtr->last_seq) & 0xFFFF) : 1;
                if (gap == 2) {   // 恰好丢一帧: 用本帧 FEC 重建
                    int got = opus_decode(dec, packet, plen, pcm, CAP_FRAME, 1);
                    if (got > 0) ringPtr->push_frame(pcm, (size_t)got, (seq - 1) & 0xFFFF);
                }
                int got = opus_decode(dec, packet, plen, pcm, CAP_FRAME, 0);
                if (got > 0) ringPtr->push_frame(pcm, (size_t)got, seq);
            } else {
                NackStream& st = nackStreams[from];
                if (!st.hasExpected) { st.hasExpected = true; st.expected = (uint16_t)seq; st.waitSince = 0; }
                int ahead = (seq - st.expected) & 0xFFFF;
                if (ahead > NACK_MAX_GAP && st.frames.empty() && ahead < 0x8000) {
                    // 大跳跃(新语音段/长时间停顿): 直接跳到新序号, 不对中间空洞请求重传
                    st.expected = (uint16_t)seq;
                    st.waitSince = 0;
                }
                if (!st.frames.count((uint16_t)seq))
                    st.frames.emplace((uint16_t)seq, std::vector<uint8_t>(packet, packet + plen));
                int gap = (seq - st.expected) & 0xFFFF;
                if (gap > 0 && gap <= NACK_MAX_GAP) {
                    long long now = now_ms();
                    NackAsk ask; ask.from = from;
                    for (int k = 0; k < gap && ask.seqs.size() < 8; ++k) {
                        uint16_t miss = (uint16_t)((st.expected + k) & 0xFFFF);
                        if (st.frames.count(miss)) continue;
                        auto rit = st.lastReq.find(miss);
                        if (rit == st.lastReq.end() || now - rit->second > 150) {
                            ask.seqs.push_back(miss);
                            st.lastReq[miss] = now;
                        }
                    }
                    if (!ask.seqs.empty()) asks.push_back(std::move(ask));
                    // 清理过旧的请求记录
                    for (auto it2 = st.lastReq.begin(); it2 != st.lastReq.end();) {
                        if (now - it2->second > 2000) it2 = st.lastReq.erase(it2); else ++it2;
                    }
                }
                drain_nack_streams_locked(now_ms());
            }
        }
        if (!asks.empty()) send_nack_asks(asks);
    }
    void on_audio_msg(int speaker, const std::string& b64, int seq) {
        if (useOpus.load()) return;  // Opus 模式不收旧 PCM/JSON 帧(采样率不同)
        if (!in_voice.load() || b64.empty()) return;
        static thread_local std::vector<uint8_t> raw;
        if (raw.size() < 30000) raw.resize(30000);
        int n = b64_decode(b64, raw.data(), raw.size());
        if (n <= 0) return;
        n = n / 2 * 2;
        if (n <= 0) return;
        std::vector<int16_t> pcm((size_t)n / 2);
        memcpy(pcm.data(), raw.data(), pcm.size() * 2);
        push_pcm(speaker, pcm.data(), pcm.size(), seq);
    }
    // 解析形如 "members": [{"id":1,"nickname":"x"}, ...] 的成员数组
    void parse_members(const std::string& raw, const char* field, std::vector<VMember>& out) {
        std::string arr;
        if (!json_get_raw(raw, field, arr)) return;
        size_t i = 0;
        while (i < arr.size() && arr[i] != '[') i++;
        i++;
        while (i < arr.size()) {
            while (i < arr.size() && (arr[i] == ' ' || arr[i] == ',' || arr[i] == '\n' || arr[i] == '\r' || arr[i] == '\t')) i++;
            if (i >= arr.size() || arr[i] == ']') break;
            if (arr[i] != '{') { i++; continue; }
            size_t start = i; json_skip_value(arr, i);
            std::string obj = arr.substr(start, i - start);
            long long mid = 0; std::string nm;
            if (json_get_int(obj, "id", mid) && json_get_string(obj, "nickname", nm))
                out.push_back({(int)mid, widen(nm)});
        }
    }
    void handle_message(const std::string& raw) {
        // 不再要求服务端 JSON 恰好是 `{"type": "` 前缀(紧凑输出会静默丢全部消息):
        // 统一解析 type 字段后分发, 音频帧仍保持最靠前的高频路径。
        std::string type;
        if (json_get_string(raw, "type", type)) {
            if (type == "audio") {
                long long from = 0, sq = -1; std::string data;
                json_get_int(raw, "seq", sq); // 旧 JSON/base64 帧也可能带序号
                if (json_get_int(raw, "from", from) && json_get_string(raw, "data", data)) on_audio_msg((int)from, data, (int)sq);
                return;
            }
            if (type == "error") {
                std::string content, code;
                json_get_string(raw, "content", content);
                json_get_string(raw, "code", code);
                if (code == "create_password_required" || code == "create_password_wrong") {
                    // 房间不存在/服务器密码错误: 保持连接, 让 UI 弹出服务器密码输入框后重发 join
                    { std::lock_guard<std::mutex> lk(ownerMu); curCreatePwd.clear(); }
                    UiEvent* ev = new UiEvent(); ev->type = UiEvent::CREATE_PWD;
                    ev->flag = (code == "create_password_wrong");
                    post(ev);
                    return;
                }
                UiEvent* ev = new UiEvent(); ev->type = UiEvent::ERROR_MSG; ev->s = widen(content.empty() ? "错误" : content);
                post(ev);
                running = false; wantConnected = false;
                return;
            }
            if (type == "kicked") {
                std::string content; json_get_string(raw, "content", content);
                wantConnected = false; running = false; joined = false; leavingRoom = true;
                UiEvent* ev = new UiEvent(); ev->type = UiEvent::KICKED;
                ev->s = widen(content.empty() ? "你已被房主移出房间" : content);
                post(ev);
                return;
            }
            if (type == "welcome") {
                long long id = 0; json_get_int(raw, "id", id);
                myId = (int)id; joined = true;
                bool bin = false; json_get_bool(raw, "bin", bin);
                useBinary = bin;
                bool opus = false; json_get_bool(raw, "opus", opus);
                useOpus = opus;  // 旧服务端不回 opus 字段 => 语音不可用(同编码互通)
                bool nackSup = false; json_get_bool(raw, "nack", nackSup);
                serverNack = nackSup;
                bool owner = false; json_get_bool(raw, "owner", owner);
                std::string ownerTok; json_get_string(raw, "owner_token", ownerTok);
                std::wstring saveTok;
                {
                    std::lock_guard<std::mutex> lk(ownerMu);
                    isOwner = owner;
                    if (owner && !ownerTok.empty()) curOwnerToken = widen(ownerTok);
                    else if (!owner) curOwnerToken.clear();
                    saveTok = curOwnerToken;
                }
                // 配置改由 UI 线程保存(见 UiEvent::SAVE_CFG): 设备名/托盘偏好只由 UI 线程读写, 避免 ws 线程并发访问 wstring
                {
                    UiEvent* sv = new UiEvent(); sv->type = UiEvent::SAVE_CFG;
                    sv->flag = owner; sv->s = joinRoomPwd; sv->s2 = owner ? saveTok : L"";
                    post(sv);
                }
                if (!everJoined) {
                    everJoined = true;
                    UiEvent* e1 = new UiEvent(); e1->type = UiEvent::SHOW_CHAT; post(e1);
                    UiEvent* e2 = new UiEvent(); e2->type = UiEvent::LOAD_HISTORY; post(e2);
                } else {
                    UiEvent* eo = new UiEvent(); eo->type = UiEvent::OWNER_UI; eo->flag = owner; post(eo);
                    // 重连成功: 播放缓冲/增益/发送序号属于上一个会话, 必须重置后再恢复语音
                    {
                        std::lock_guard<std::mutex> lk(audioMu);
                        for (auto& kv : speakerBufs) if (kv.second) kv.second->reset();
                        for (auto& kv : opusDecs) if (kv.second) opus_decoder_ctl(kv.second, OPUS_RESET_STATE);
                        speakerGain.clear();
                        nackStreams.clear(); rxLastStatsSeq.clear();
                        nsProc.reset(); agcProc.reset(); echoProc.reset(); hpOut.reset();
                        vadHoldUntilMs = 0; vadActive = false;
                    }
                    txSeq.store(0);
                    post_status(L"已重新连接");
                    if (in_voice.load()) enqueue("{\"type\": \"voice_join\"}");
                }
                return;
            }
            if (type == "chat") {
                HistItem it; std::string nick, content; double ts = (double)time(nullptr);
                json_get_string(raw, "nickname", nick);
                json_get_string(raw, "content", content);
                json_get_number(raw, "ts", ts);
                it.nickname = widen(nick); it.content = widen(content); it.ts = ts;
                write_history(joinRoom, it);
                post_append(format_line(it));
                return;
            }
            if (type == "system") {
                std::string content; json_get_string(raw, "content", content);
                post_append(L"[系统] " + widen(content));
                return;
            }
            if (type == "users") {
                long long cnt = 0; json_get_int(raw, "count", cnt);
                std::vector<VMember> members;
                parse_members(raw, "members", members);
                { std::lock_guard<std::mutex> lk(membersMu); roomMembers = std::move(members); }
                wchar_t b[64]; swprintf(b, 64, L"%lld", cnt);
                UiEvent* ev = new UiEvent(); ev->type = UiEvent::STATUS;
                ev->s = L"房间「" + joinRoom + L"」· " + joinNick + (isOwner.load() ? L" · 房主" : L"") + L" · 在线 " + b + L" 人";
                post(ev);
                return;
            }
            if (type == "room_pw_updated") {
                std::string content; json_get_string(raw, "content", content);
                std::wstring newPwd;
                {
                    std::lock_guard<std::mutex> lk(ownerMu);
                    newPwd = pendingRoomPwd; pendingRoomPwd.clear();
                    if (!newPwd.empty()) joinRoomPwd = newPwd;
                }
                if (!newPwd.empty()) {
                    std::wstring tok;
                    { std::lock_guard<std::mutex> lk2(ownerMu); tok = curOwnerToken; }
                    UiEvent* sv = new UiEvent(); sv->type = UiEvent::SAVE_CFG;
                    sv->flag = true; sv->s = newPwd; sv->s2 = tok;
                    post(sv);
                }
                UiEvent* ev = new UiEvent(); ev->type = UiEvent::NOTICE; ev->flag = true;
                ev->s = L"房间密码已修改" + (content.empty() ? L"" : L"，" + widen(content)) + L"（新成员需使用新密码进入）";
                post(ev);
                return;
            }
            if (type == "room_error") {
                std::string content; json_get_string(raw, "content", content);
                { std::lock_guard<std::mutex> lk(ownerMu); pendingRoomPwd.clear(); }
                UiEvent* ev = new UiEvent(); ev->type = UiEvent::NOTICE; ev->flag = false;
                ev->s = widen(content.empty() ? "操作失败" : content);
                post(ev);
                return;
            }
            if (type == "voice") {
                std::vector<VMember> members;
                std::string arr;
                if (json_get_raw(raw, "members", arr)) {
                    size_t i = 0;
                    while (i < arr.size() && arr[i] != '[') i++;
                    i++;
                    while (i < arr.size()) {
                        while (i < arr.size() && (arr[i] == ' ' || arr[i] == ',' || arr[i] == '\n' || arr[i] == '\r' || arr[i] == '\t')) i++;
                        if (i >= arr.size() || arr[i] == ']') break;
                        if (arr[i] != '{') { i++; continue; }
                        size_t start = i; json_skip_value(arr, i);
                        std::string obj = arr.substr(start, i - start);
                        long long mid = 0; std::string nm;
                        if (json_get_int(obj, "id", mid) && json_get_string(obj, "nickname", nm)) members.push_back({(int)mid, widen(nm)});
                    }
                }
                // 清理已离开成员的缓冲/增益
                {
                    std::lock_guard<std::mutex> lk(audioMu);
                    for (auto it = speakerBufs.begin(); it != speakerBufs.end();) {
                        bool found = false; for (auto& m : members) if (m.id == it->first) { found = true; break; }
                        if (!found) it = speakerBufs.erase(it); else ++it;
                    }
                    for (auto it = speakerGain.begin(); it != speakerGain.end();) {
                        bool found = false; for (auto& m : members) if (m.id == it->first) { found = true; break; }
                        if (!found) it = speakerGain.erase(it); else ++it;
                    }
                    for (auto it = opusDecs.begin(); it != opusDecs.end();) {
                        bool found = false; for (auto& m : members) if (m.id == it->first) { found = true; break; }
                        if (!found) { if (it->second) opus_decoder_destroy(it->second); it = opusDecs.erase(it); } else ++it;
                    }
                }
                UiEvent* ev = new UiEvent(); ev->type = UiEvent::VOICE_LIST; ev->members = std::move(members); post(ev);
                return;
            }
        }
    }

    // ---------- 更新事件 UI ----------
    void do_update_done(bool ok, const std::wstring& err, const std::wstring& newFile, UpdateInfo* info) {
        if (!ok) {
            set_update_text(L"更新失败");
            MessageBoxW(hwnd, (L"更新失败\n" + err).c_str(), L"更新失败", MB_OK | MB_ICONERROR);
            return;
        }
        std::wstring ver = widen(info ? info->version : "");
        set_update_text(L"已下载并校验通过，准备重启");
        std::wstring msg = L"v" + ver + L" 已下载并通过 SHA256 校验。\n客户端即将重启完成替换，本机配置与聊天记录会保留。";
        MessageBoxW(hwnd, msg.c_str(), L"更新就绪", MB_OK | MB_ICONINFORMATION);
        std::wstring exe = exe_path();
        wchar_t pidbuf[32]; swprintf(pidbuf, 32, L"%lu", GetCurrentProcessId());
        // 注意 argv 解析: 直接传 --apply-update, 不加引号
        std::wstring args = std::wstring(L"--apply-update ") + pidbuf + L" \"" + newFile + L"\" \"" + exe + L"\"";
        if (!launch_detached(exe, args, true)) {
            MessageBoxW(hwnd, L"更新失败：无法启动安装进程", L"更新失败", MB_OK | MB_ICONERROR);
            return;
        }
        KillTimer(hwnd, TIMER_SILENT_UPDATE);
        if (hVolWnd) { DestroyWindow(hVolWnd); hVolWnd = nullptr; }
        shutdown_net_audio();
        DestroyWindow(hwnd);
    }

    // ---------- UI 事件 ----------
    void handle_event(UiEvent* ev) {
        std::unique_ptr<UiEvent> guard(ev);
        switch (ev->type) {
            case UiEvent::STATUS:
                set_status(ev->s);
                break;
            case UiEvent::APPEND:
                append_line(ev->s);
                break;
            case UiEvent::SHOW_CHAT:
                msgLines.clear();
                SetWindowTextW(hMessages, L"");
                show_chat();
                set_status(L"房间「" + joinRoom + L"」· " + joinNick + (isOwner.load() ? L" · 房主" : L""));
                break;
            case UiEvent::OWNER_UI:
                update_owner_ui();
                break;
            case UiEvent::SAVE_CFG:
                // ws 线程请求保存配置(房间密码/房主凭据变化): 在 UI 线程带上最新设备/托盘偏好写入
                save_config(joinServer, joinNick, joinRoom, joinPwd, ev->s,
                            ev->flag ? ev->s2 : L"", ev->flag ? joinRoom : L"",
                            micDevIndex, spkDevIndex, micDevName, spkDevName, closeToTray);
                break;
            case UiEvent::NOTICE:
                append_line(L"[系统] " + ev->s);
                if (!ev->flag) MessageBoxW(hwnd, ev->s.c_str(), L"房间权限", MB_OK | MB_ICONWARNING);
                break;
            case UiEvent::CREATE_PWD: {
                // 房间不存在(或服务器密码错误): 弹出服务器密码输入框, 验证通过后在同一连接上重发 join 创建房间
                const wchar_t* prompt = ev->flag
                    ? L"服务器密码错误，请重新输入："
                    : L"该房间不存在，创建新房间需要输入服务器密码：";
                std::wstring pwd = prompt_password_modal(L"创建新房间", prompt);
                if (pwd.empty()) { on_exit_room_clicked(); break; }
                { std::lock_guard<std::mutex> lk(ownerMu); curCreatePwd = pwd; }
                set_status(L"正在创建房间...");
                enqueue(build_join_msg());
                break;
            }
            case UiEvent::KICKED:
                MessageBoxW(hwnd, (ev->s + L"\n已返回登录页，可重新进入房间。").c_str(), L"已被移出房间", MB_OK | MB_ICONWARNING);
                on_exit_room_clicked();
                break;
            case UiEvent::LOAD_HISTORY: {
                auto items = read_history(joinRoom);
                if (items.empty()) { append_line(L"[系统] 本机暂无该房间的聊天记录（记录只保存在客户端本机）"); break; }
                wchar_t b[64]; swprintf(b, 64, L"%zu", items.size());
                append_line(std::wstring(L"— 已从本机加载 ") + b + L" 条聊天记录 —");
                for (auto& it : items) append_line(format_line(it));
                break;
            }
            case UiEvent::VOICE_LIST:
                sync_volume_panel(ev->members);
                break;
            case UiEvent::ERROR_MSG: {
                // 房间密码错误/房间已设密码时清空房间密码框, 便于直接重填
                if (ev->s.find(L"房间密码") != std::wstring::npos) SetWindowTextW(hRoomPwd, L"");
                MessageBoxW(hwnd, ev->s.c_str(), L"服务器提示", MB_OK | MB_ICONWARNING);
                break;
            }
            case UiEvent::DISCONNECTED: {
                joined = false;
                isOwner = false;
                { std::lock_guard<std::mutex> lk(ownerMu); curCreatePwd.clear(); pendingRoomPwd.clear(); }
                { std::lock_guard<std::mutex> lk(membersMu); roomMembers.clear(); }
                update_owner_ui();
                stop_audio();
                if (!statusText.empty() && statusText.rfind(L"连接失败", 0) != 0) set_status(L"连接已断开，可重新进入");
                reset_voice_ui();
                show_login();
                // 取消登录后残留的 chat 显示
                msgLines.clear();
                SetWindowTextW(hMessages, L"");
                break;
            }
            case UiEvent::UPDATE_VAR:
                set_update_text(ev->s);
                break;
            case UiEvent::UPDATE_CHECKED: {
                checking = false;
                std::unique_ptr<UpdateInfo> info(ev->upd);
                if (!info) {
                    set_update_text(L"当前版本 v" + widen(CLIENT_VERSION) + L" · 检查失败");
                    if (ev->flag) MessageBoxW(hwnd, (L"无法获取版本信息：" + ev->s).c_str(), L"检查更新", MB_OK | MB_ICONERROR);
                    break;
                }
                if (!info->has_update) {
                    set_update_text(L"当前版本 v" + widen(CLIENT_VERSION) + L" · 已是最新");
                    if (ev->flag) MessageBoxW(hwnd, (L"当前已是最新版本 v" + widen(CLIENT_VERSION)).c_str(), L"检查更新", MB_OK | MB_ICONINFORMATION);
                    break;
                }
                if (!info->min_version_ok) {
                    set_update_text(L"当前版本过低，无法在线升级到 v" + widen(info->version));
                    std::wstring tip = L"当前客户端 v" + widen(CLIENT_VERSION) +
                        L" 低于本次更新要求的最低版本 v" + widen(info->min_version) +
                        L"。\n版本跨度过大，直接替换可能不兼容，请手动下载完整安装包后覆盖。";
                    MessageBoxW(hwnd, tip.c_str(), L"无法在线更新", MB_OK | MB_ICONWARNING);
                    break;
                }
                set_update_text(L"发现新版本 v" + widen(info->version));
                wchar_t sb[64]; swprintf(sb, 64, L"%.1f", (double)info->size / 1048576.0);
                std::wstring text = L"当前版本 v" + widen(CLIENT_VERSION) + L"\n最新版本 v" + widen(info->version) + L"（" + sb + L" MB）\n\n更新说明：\n" + widen(info->notes.empty() ? "无" : info->notes) + L"\n\n安装会保留本机配置与聊天记录，完成后客户端自动重启。\n立即下载并安装？";
                if (MessageBoxW(hwnd, text.c_str(), L"发现新版本", MB_YESNO | MB_ICONQUESTION) != IDYES) {
                    set_update_text(L"发现新版本 v" + widen(info->version) + L"（暂不更新）");
                    break;
                }
                start_download(*info);
                break;
            }
            case UiEvent::UPDATE_PROGRESS:
                set_update_text(ev->s);
                break;
            case UiEvent::UPDATE_DONE: {
                downloading = false;
                activeCancel.reset();
                set_check_button(L"检查更新");
                std::unique_ptr<UpdateInfo> info(ev->upd);
                if (ev->flag) { set_update_text(L"下载已取消"); break; }
                do_update_done(!ev->new_file.empty(), ev->s, ev->new_file, info.get());
                break;
            }
        }
    }

    // ---------- 房主移出成员: 列表框选择成员 ----------
    struct KickState { HWND list; HWND dlg; bool ok; int id; };
    static LRESULT CALLBACK KickWndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        KickState* ks = (KickState*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (msg == WM_CREATE) {
            ks = (KickState*)((CREATESTRUCTW*)l)->lpCreateParams;
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)ks);
            ks->dlg = h;
            return 0;
        }
        if (g_skin.enabled) {
            if (msg == WM_ERASEBKGND) { skin_fill_bg(h, (HDC)w); return 1; }
            if (msg == WM_DRAWITEM) { skin_draw_button((const DRAWITEMSTRUCT*)l); return TRUE; }
            LRESULT res;
            if ((msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX || msg == WM_CTLCOLORBTN) && skin_ctlcolor((HWND)l, msg, w, res)) return res;
        }
        if (msg == WM_COMMAND && ks) {
            int id = LOWORD(w);
            if (id == IDOK) {
                int sel = (int)SendMessageW(ks->list, LB_GETCURSEL, 0, 0);
                if (sel != LB_ERR) {
                    ks->id = (int)SendMessageW(ks->list, LB_GETITEMDATA, sel, 0);
                    ks->ok = ks->id > 0;
                }
                if (ks->ok) DestroyWindow(h);
                return 0;
            }
            if (id == IDCANCEL) { ks->ok = false; DestroyWindow(h); return 0; }
        }
        if (msg == WM_CLOSE) { if (ks) ks->ok = false; DestroyWindow(h); return 0; }
        if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
        return DefWindowProcW(h, msg, w, l);
    }
    int prompt_kick_modal() {
        std::vector<VMember> list;
        {
            std::lock_guard<std::mutex> lk(membersMu);
            for (auto& m : roomMembers) if (m.id != myId) list.push_back(m);
        }
        if (list.empty()) { MessageBoxW(hwnd, L"房间内没有其他成员", L"移出成员", MB_OK | MB_ICONINFORMATION); return 0; }
        static bool cls_reg = false;
        if (!cls_reg) {
            WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.lpfnWndProc = KickWndProc; wc.hInstance = hInst;
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
            wc.lpszClassName = L"LightChatroomKickWnd"; RegisterClassExW(&wc); cls_reg = true;
        }
        KickState ks{}; ks.ok = false; ks.id = 0;
        RECT rc = {0, 0, sc(340), sc(300)};
        AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, 0);
        HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LightChatroomKickWnd", L"移出成员",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | (g_skin.enabled ? WS_CLIPCHILDREN : 0),
            (GetSystemMetrics(SM_CXSCREEN) - (rc.right - rc.left)) / 2,
            (GetSystemMetrics(SM_CYSCREEN) - (rc.bottom - rc.top)) / 2,
            rc.right - rc.left, rc.bottom - rc.top, hwnd, nullptr, hInst, &ks);
        if (!dlg) return 0;
        skin_dark_titlebar(dlg);
        HWND lbl = CreateWindowExW(0, L"STATIC", L"选择要移出房间的成员：", WS_CHILD | WS_VISIBLE, sc(16), sc(12), sc(300), sc(22), dlg, nullptr, hInst, nullptr);
        ks.list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
            sc(16), sc(40), sc(300), sc(186), dlg, (HMENU)(INT_PTR)1001, hInst, nullptr);
        HWND okb = CreateWindowExW(0, L"BUTTON", L"移出", WS_CHILD | WS_VISIBLE | WS_TABSTOP | skin_btn_style(BS_DEFPUSHBUTTON), sc(154), sc(242), sc(80), sc(30), dlg, (HMENU)IDOK, hInst, nullptr);
        HWND cb = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | skin_btn_style(BS_PUSHBUTTON), sc(242), sc(242), sc(74), sc(30), dlg, (HMENU)IDCANCEL, hInst, nullptr);
        skin_track_button(okb);
        skin_track_button(cb);
        if (hFont) {
            SendMessageW(lbl, WM_SETFONT, (WPARAM)hFont, TRUE);
            SendMessageW(ks.list, WM_SETFONT, (WPARAM)hFont, TRUE);
            SendMessageW(okb, WM_SETFONT, (WPARAM)hFont, TRUE);
            SendMessageW(cb, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        for (auto& m : list) {
            int idx = (int)SendMessageW(ks.list, LB_ADDSTRING, 0, (LPARAM)m.name.c_str());
            if (idx != LB_ERR) SendMessageW(ks.list, LB_SETITEMDATA, idx, (LPARAM)m.id);
        }
        EnableWindow(hwnd, FALSE);
        ShowWindow(dlg, SW_SHOW); UpdateWindow(dlg); SetFocus(ks.list);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN) { SendMessageW(dlg, WM_COMMAND, IDOK, 0); continue; }
            if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) { SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0); continue; }
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        EnableWindow(hwnd, TRUE); SetForegroundWindow(hwnd);
        return ks.ok ? ks.id : 0;
    }
    void on_kick_clicked() {
        if (!joined.load() || !isOwner.load()) { MessageBoxW(hwnd, L"只有房主可以移出成员", L"房间权限", MB_OK | MB_ICONINFORMATION); return; }
        int tid = prompt_kick_modal();
        if (tid <= 0) return;
        std::wstring tok;
        { std::lock_guard<std::mutex> lk(ownerMu); tok = curOwnerToken; }
        if (tok.empty()) { MessageBoxW(hwnd, L"缺少房主凭据，请退出房间后重新进入", L"移出成员", MB_OK | MB_ICONWARNING); return; }
        enqueue("{\"type\": \"kick\", \"target_id\": " + std::to_string(tid) +
                ", \"owner_token\": " + json_quote(narrow(tok)) + "}");
    }

    void on_room_pwd_clicked() {
        if (!joined.load() || !isOwner.load()) { MessageBoxW(hwnd, L"只有房主可以修改房间密码", L"房间权限", MB_OK | MB_ICONINFORMATION); return; }
        std::wstring np = prompt_password_modal(L"修改房间密码", L"输入新的房间密码（4~32 位），仅房主可改：");
        if (np.empty()) return;
        if (np.size() < 4 || np.size() > 32) { MessageBoxW(hwnd, L"房间密码需为 4~32 位", L"修改房间密码", MB_OK | MB_ICONWARNING); return; }
        std::wstring tok;
        {
            std::lock_guard<std::mutex> lk(ownerMu);
            tok = curOwnerToken;
            if (!tok.empty()) pendingRoomPwd = np;
        }
        if (tok.empty()) { MessageBoxW(hwnd, L"缺少房主凭据，请退出房间后重新进入", L"修改房间密码", MB_OK | MB_ICONWARNING); return; }
        enqueue("{\"type\": \"set_room_password\", \"password\": " + json_quote(narrow(np)) +
                ", \"owner_token\": " + json_quote(narrow(tok)) + "}");
    }

    void on_exit_room_clicked() {
        if (!everJoined && !running.load() && !joined.load()) { show_login(); return; }
        leavingRoom = true;
        // 断开 WebSocket 并释放语音设备/缓冲; wsThread 在此 join 退出, 不残留后台线程
        shutdown_net_audio();
        myId = 0; everJoined = false; reconnectAttempts = 0; useBinary = false; useOpus = false; serverNack = false; txSeq.store(0);
        muted = false;
        // 主动释放队列/缓冲容量, 避免反复进出房间或语音后常驻内存升高
        { std::lock_guard<std::mutex> lk(sendMu); std::deque<OutMsg>().swap(sendQueue); }
        {
            std::lock_guard<std::mutex> lk(audioMu);
            std::unordered_map<int, std::unique_ptr<SpeakerRing>>().swap(speakerBufs);
            std::unordered_map<int, float>().swap(speakerGain);
        }
        SetWindowTextW(hVStatus, L"语音未开启");
        SetWindowTextW(hVList, L"语音成员：无");
        SetWindowTextW(hVoiceMute, L"静音");
        EnableWindow(hVoiceJoin, TRUE); EnableWindow(hVoiceMute, FALSE); EnableWindow(hVoiceLeave, FALSE);
        reset_volume_panel();
        std::vector<VMember>().swap(voiceMembers);
        // 清空本次会话的消息显示与文本缓冲
        std::deque<std::wstring>().swap(msgLines);
        if (hMessages) {
            SetWindowTextW(hMessages, L"");
            SendMessageW(hMessages, EM_EMPTYUNDOBUFFER, 0, 0);
        }
        // 登录框保留本次输入(与下次启动的回填一致), 方便直接改房间号重新进入
        cfgServer = joinServer; cfgNick = joinNick; cfgRoom = joinRoom; cfgPwd = joinPwd;
        cfgRoomPwd = joinRoomPwd;
        if (isOwner.load()) { std::lock_guard<std::mutex> lk(ownerMu); cfgOwnerToken = curOwnerToken; cfgOwnerRoom = joinRoom; }
        else { cfgOwnerToken.clear(); cfgOwnerRoom.clear(); }
        isOwner = false;
        { std::lock_guard<std::mutex> lk(ownerMu); curCreatePwd.clear(); pendingRoomPwd.clear(); }
        { std::lock_guard<std::mutex> lk(membersMu); roomMembers.clear(); }
        update_owner_ui();
        SetWindowTextW(hServer, cfgServer.c_str());
        SetWindowTextW(hNick, cfgNick.c_str());
        SetWindowTextW(hRoom, cfgRoom.c_str());
        SetWindowTextW(hRoomPwd, cfgRoomPwd.c_str());
        set_status(L"未连接");
        show_login();
        leavingRoom = false;
        // 退出房间后把已释放的堆页与工作集归还系统, 避免反复进出后常驻内存抬升
        trim_process_memory();
    }

    // ---------- 托盘后台运行(1.7.3): 点×最小化到托盘, 语音/聊天连接保持 ----------
    HICON app_icon() {
        HICON ic = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
        return ic ? ic : LoadIconW(nullptr, IDI_APPLICATION);
    }
    void update_tray_tip() {
        if (!trayAdded) return;
        std::wstring tip = L"轻量多人聊天室";
        if (in_voice.load() && joined.load()) tip += L" · 通话中";
        else if (joined.load()) tip += L" · 在线";
        else tip += L" · 未连接";
        wcsncpy(nid.szTip, tip.c_str(), 127);
        nid.szTip[127] = 0;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
    void add_tray_icon() {
        if (trayAdded || !hwnd) return;
        ZeroMemory(&nid, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = WM_TRAYICON;
        nid.hIcon = app_icon();
        wcsncpy(nid.szTip, L"轻量多人聊天室", 127);
        if (Shell_NotifyIconW(NIM_ADD, &nid)) trayAdded = true;
        update_tray_tip();
    }
    void remove_tray_icon() {
        if (!trayAdded) return;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        trayAdded = false;
    }
    void hide_to_tray() {
        if (hVolWnd && IsWindowVisible(hVolWnd)) ShowWindow(hVolWnd, SW_HIDE);
        ShowWindow(hwnd, SW_HIDE);
    }
    void restore_from_tray() {
        ShowWindow(hwnd, SW_SHOW);
        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
    }
    void show_tray_menu() {
        HMENU m = CreatePopupMenu();
        if (!m) return;
        AppendMenuW(m, MF_STRING, IDM_TRAY_RESTORE, L"打开主窗口");
        AppendMenuW(m, MF_STRING | (closeToTray ? MF_CHECKED : 0), IDM_TRAY_CLOSE_TO_TRAY, L"关闭窗口时最小化到后台运行");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_TRAY_EXIT, L"退出程序");
        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(m);
    }
    void on_tray_command(UINT id) {
        if (id == IDM_TRAY_RESTORE) restore_from_tray();
        else if (id == IDM_TRAY_CLOSE_TO_TRAY) { closeToTray = !closeToTray; save_device_prefs(); }
        else if (id == IDM_TRAY_EXIT) { exiting = true; on_close(); }
    }
    // ---------- 音频端点增删监听(IMMNotificationClient, 1.7.3): 热插拔刷新下拉/语音中选中设备被拔自动切默认 ----------
    struct DevNotify : IMMNotificationClient {
        ClientApp* app = nullptr;
        LONG refs = 1;
        explicit DevNotify(ClientApp* a) : app(a) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            // 自带 GUID 常量, 避免链接 uuid 库(IID_IUnknown 等符号)
            static const GUID iidUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
            static const GUID iidNotify = {0x7991eec9, 0x7e89, 0x4d85, {0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}};
            if (IsEqualIID(riid, iidUnknown) || IsEqualIID(riid, iidNotify)) { *ppv = this; AddRef(); return S_OK; }
            *ppv = nullptr; return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
        ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&refs); if (r == 0) delete this; return (ULONG)r; }
        void ping() {
            if (app && app->hwnd && IsWindow(app->hwnd)) PostMessageW(app->hwnd, WM_APP_DEVCHANGE, 0, 0);
        }
        HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { ping(); return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { ping(); return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { ping(); return S_OK; }
        HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
            if (flow == eCapture || flow == eRender) ping();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
    };
    void start_dev_notify() {
        if (devNotify) return;
        const CLSID clsidEnum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
        const IID iidEnum = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
        IMMDeviceEnumerator* en = nullptr;
        if (FAILED(CoCreateInstance(clsidEnum, nullptr, CLSCTX_ALL, iidEnum, (void**)&en)) || !en) return;
        DevNotify* dn = new DevNotify(this);
        if (FAILED(en->RegisterEndpointNotificationCallback(dn))) { dn->Release(); en->Release(); return; }
        dn->AddRef();   // 额外持有一份, 注销后统一释放两次(兼容实现内部引用计数差异)
        devNotify = dn; devEnum = en;
    }
    void stop_dev_notify() {
        if (devEnum) {
            if (devNotify) devEnum->UnregisterEndpointNotificationCallback(devNotify);
            devEnum->Release(); devEnum = nullptr;
        }
        if (devNotify) { DevNotify* dn = devNotify; devNotify = nullptr; dn->Release(); dn->Release(); }
    }

    void shutdown_net_audio() {
        wantConnected = false; running = false; joined = false;
        sendCv.notify_all();
        {
            std::lock_guard<std::mutex> lk(wsHandleMu);
            if (activeWs) WinHttpWebSocketShutdown(activeWs, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        }
        stop_audio();
        if (wsThread.joinable()) wsThread.join();
    }
    void on_close() {
        KillTimer(hwnd, TIMER_SILENT_UPDATE);
        KillTimer(hwnd, TIMER_DEV_REFRESH);
        KillTimer(hwnd, TIMER_STATUS_HINT);
        if (activeCancel) activeCancel->store(true); // 关窗时也中止后台下载, 避免残留 .new
        remove_tray_icon();
        stop_dev_notify();
        if (hVolWnd) { DestroyWindow(hVolWnd); hVolWnd = nullptr; }
        shutdown_net_audio();
        DestroyWindow(hwnd);
    }

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        ClientApp* app = nullptr;
        if (msg == WM_NCCREATE) {
            app = (ClientApp*)((CREATESTRUCTW*)l)->lpCreateParams;
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)app);
            app->hwnd = h;
        } else app = (ClientApp*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (!app) return DefWindowProcW(h, msg, w, l);
        if (g_skin.enabled) {
            if (msg == WM_ERASEBKGND) { skin_fill_bg(h, (HDC)w); return 1; }
            if (msg == WM_DRAWITEM) { skin_draw_button((const DRAWITEMSTRUCT*)l); return TRUE; }
            LRESULT res;
            if ((msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX || msg == WM_CTLCOLORBTN) && skin_ctlcolor((HWND)l, msg, w, res)) return res;
        }
        switch (msg) {
            case WM_COMMAND: {
                int id = LOWORD(w);
                int code = HIWORD(w);
                // 设备下拉: 展开时刷新(支持热插拔, 被拔设备提示并回退默认), 选择变化时保存/语音中热切换
                if (id == IDC_CHAT_MIC || id == IDC_CHAT_SPK) {
                    if (code == CBN_DROPDOWN) { app->on_device_dropdown(); return 0; }
                    if (code == CBN_SELCHANGE) { app->on_device_changed(id == IDC_CHAT_MIC); return 0; }
                }
                if (id == IDM_TRAY_RESTORE || id == IDM_TRAY_CLOSE_TO_TRAY || id == IDM_TRAY_EXIT) {
                    app->on_tray_command((UINT)id);
                    return 0;
                }
                switch (id) {
                    case IDC_BTN_JOIN: app->on_join_clicked(); return 0;
                    case IDC_BTN_CHECK1: case IDC_CHAT_CHECK: app->on_check_clicked(); return 0;
                    case IDC_CHAT_SEND: app->on_send_clicked(); return 0;
                    case IDC_CHAT_EXPORT: app->on_export_clicked(); return 0;
                    case IDC_CHAT_VOICE_JOIN: app->on_voice_join_clicked(); return 0;
                    case IDC_CHAT_MUTE: app->on_voice_mute_clicked(); return 0;
                    case IDC_CHAT_LEAVE: app->on_voice_leave_clicked(); return 0;
                    case IDC_CHAT_VOLUME: app->open_volume_panel(); return 0;
                    case IDC_CHAT_ROOMPWD: app->on_room_pwd_clicked(); return 0;
                    case IDC_CHAT_KICK: app->on_kick_clicked(); return 0;
                    case IDC_CHAT_EXITROOM: app->on_exit_room_clicked(); return 0;
                    case IDC_BTN_SETTINGS: app->open_settings_modal(); return 0;
                }
                return 0;
            }
            case WM_HSCROLL: {   // 兼容保留: 现在 trackbar 的父窗口是独立面板
                HWND track = (HWND)l;
                if (track) app->on_hscroll(track);
                return 0;
            }
            case WM_TIMER:
                if (w == TIMER_SILENT_UPDATE) { KillTimer(h, TIMER_SILENT_UPDATE); app->check_update(false); }
                else if (w == TIMER_TRIM_WS) { KillTimer(h, TIMER_TRIM_WS); trim_process_memory(); }
                else if (w == TIMER_DEV_REFRESH) { KillTimer(h, TIMER_DEV_REFRESH); app->on_devices_changed(); }
                else if (w == TIMER_STATUS_HINT) { KillTimer(h, TIMER_STATUS_HINT); app->restore_status_after_hint(); }
                return 0;
            case WM_APP_EVENT:
                if (l) app->handle_event((UiEvent*)l);
                return 0;
            case WM_APP_BITRATE:
                app->sync_bitrate_ui();   // 自适应码率变化 -> 设置窗口滑块/输入框同步
                return 0;
            case WM_APP_ACTIVATE:
                app->restore_from_tray();
                return 0;
            case WM_APP_DEVCHANGE:
                app->schedule_dev_refresh();
                return 0;
            case WM_DEVICECHANGE:
                app->schedule_dev_refresh();   // 兜底: IMM 注册失败时仍能感知设备变化(与 IMM 合并防抖)
                return TRUE;
            case WM_TRAYICON: {
                UINT ev = (UINT)l;
                if (ev == WM_LBUTTONDBLCLK || ev == WM_LBUTTONUP) app->restore_from_tray();
                else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) app->show_tray_menu();
                return 0;
            }
            case WM_ENDSESSION:
                if (w) { app->exiting = true; app->on_close(); }   // 系统注销/关机: 不走托盘拦截
                return 0;
            case WM_CLOSE:
                if (!app->exiting && app->closeToTray) { app->hide_to_tray(); return 0; }  // 点×: 最小化到托盘后台继续运行
                app->exiting = true;
                app->on_close();
                return 0;
            case WM_DESTROY:
                app->remove_tray_icon();
                app->stop_dev_notify();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(h, msg, w, l);
    }
};

ClientApp* ClientApp::g_self = nullptr;

// 通知同一会话里已有的客户端窗口恢复/置前(按窗口类枚举, 避免 FindWindow 只命中 Z 序第一个窗口).
static BOOL CALLBACK activate_existing_proc(HWND h, LPARAM lp) {
    wchar_t cls[64] = L"";
    if (GetClassNameW(h, cls, 64) > 0 && wcscmp(cls, L"LightChatroomNativeWnd") == 0) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid) AllowSetForegroundWindow(pid);
        PostMessageW(h, WM_APP_ACTIVATE, 0, 0);
        if (lp) *(int*)lp += 1;
    }
    return TRUE;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; i++) {
            if (wcscmp(argv[i], L"--apply-update") == 0) {
                int rc = run_apply_mode(argc, argv);
                LocalFree(argv);
                return rc;
            }
        }
        LocalFree(argv);
    }
    // 单实例: 同一登录会话只允许一个客户端; 再次启动时激活已有窗口(托盘隐藏则恢复显示)后退出.
    // 更新辅助进程 --apply-update 在上面已提前返回, 不受此限制.
    bool allowMulti = false;
    { wchar_t b[8] = L""; if (GetEnvironmentVariableW(L"LIGHTCHAT_ALLOW_MULTI", b, 8) && b[0] == L'1') allowMulti = true; }
    HANDLE singleton = nullptr;
    if (!allowMulti) {
        singleton = CreateMutexW(nullptr, TRUE, SINGLETON_MUTEX);
        if (singleton && GetLastError() == ERROR_ALREADY_EXISTS) {
            int activated = 0;
            for (int i = 0; i < 30; ++i) {
                activated = 0;
                EnumWindows(activate_existing_proc, (LPARAM)&activated);
                if (activated > 0) break;
                Sleep(50);
            }
            CloseHandle(singleton);
            return 0;
        }
    }
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX icc{}; icc.dwSize = sizeof(icc); icc.dwICC = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    (void)hr;
    ClientApp app;
    if (!app.create(hInst)) return 1;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
