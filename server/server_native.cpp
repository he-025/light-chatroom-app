// 轻量聊天室 · 原生 C++ 服务端(零第三方依赖, 单线程 poll 事件循环, 常驻内存约 2~4MB)
// 协议与 server.py 完全一致: HTTP(页面/健康检查/OTA版本清单与安装包) + WebSocket 聊天/语音中继 + 两级房间权限。
// 构建(Linux):   g++ -O2 -std=c++17 -static -s server_native.cpp -o server_native
// 构建(Windows): g++ -O2 -std=c++17 -D_WIN32_WINNT=0x0601 server_native.cpp -o server_native.exe -lws2_32 -lbcrypt
// 自检:          ./server_native --selftest
// 运行:          CHAT_PASSWORD=xxx PORT=8000 ./server_native

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <limits.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <ctime>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// =====================================================================
// 1. 基础工具
// =====================================================================
static double now_mono() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static bool rand_bytes(unsigned char* out, size_t n) {
#ifdef _WIN32
    return BCryptGenRandom(nullptr, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f) return false;
    size_t r = fread(out, 1, n, f);
    fclose(f);
    return r == n;
#endif
}

static std::string lower_str(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
static std::string trim_ws(const std::string& s) {
    size_t a = 0, b = s.size();
    auto sp = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; };
    while (a < b && sp((unsigned char)s[a])) a++;
    while (b > a && sp((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}
static size_t utf8_len(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) if ((c & 0xC0) != 0x80) n++;
    return n;
}
static std::string utf8_truncate(const std::string& s, size_t max_cp) {
    size_t cp = 0, i = 0;
    while (i < s.size()) {
        if (cp >= max_cp) break;
        unsigned char c = (unsigned char)s[i];
        size_t step = 1;
        if (c >= 0xF0) step = 4; else if (c >= 0xE0) step = 3; else if (c >= 0xC0) step = 2;
        i = std::min(s.size(), i + step);
        cp++;
    }
    return s.substr(0, i);
}
static bool ct_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); i++) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

static void log_line(const std::string& s) {
    fputs(s.c_str(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

// =====================================================================
// 2. 哈希与编码(SHA1 / SHA256 / HMAC / PBKDF2 / Base64)
// =====================================================================
struct Sha256 {
    uint32_t s[8];
    uint64_t total;
    uint8_t buf[64];
    size_t n;
    static uint32_t rotr(uint32_t x, int k) { return (x >> k) | (x << (32 - k)); }
    void init() {
        s[0] = 0x6a09e667; s[1] = 0xbb67ae85; s[2] = 0x3c6ef372; s[3] = 0xa54ff53a;
        s[4] = 0x510e527f; s[5] = 0x9b05688c; s[6] = 0x1f83d9ab; s[7] = 0x5be0cd19;
        total = 0; n = 0;
    }
    void block(const uint8_t* p) {
        static const uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) | ((uint32_t)p[i*4+2] << 8) | p[i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = h + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        s[0] += a; s[1] += b; s[2] += c; s[3] += d; s[4] += e; s[5] += f; s[6] += g; s[7] += h;
    }
    void update_raw(const uint8_t* d, size_t len) {
        while (len > 0) {
            size_t take = std::min(len, (size_t)64 - n);
            memcpy(buf + n, d, take);
            n += take; d += take; len -= take;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    void update(const uint8_t* d, size_t len) { total += len; update_raw(d, len); }
    void update(const void* d, size_t len) { update((const uint8_t*)d, len); }
    void update(const std::string& s) { update((const uint8_t*)s.data(), s.size()); }
    void final(uint8_t out[32]) {
        uint64_t bits = total * 8;
        uint8_t pad[72];
        size_t padlen = (n < 56) ? (56 - n) : (120 - n);
        memset(pad, 0, sizeof(pad));
        pad[0] = 0x80;
        uint8_t lenb[8];
        for (int i = 0; i < 8; i++) lenb[7 - i] = (uint8_t)((bits >> (8 * i)) & 0xff);
        update_raw(pad, padlen);
        update_raw(lenb, 8);
        for (int i = 0; i < 8; i++) {
            out[i*4] = (uint8_t)(s[i] >> 24); out[i*4+1] = (uint8_t)(s[i] >> 16);
            out[i*4+2] = (uint8_t)(s[i] >> 8); out[i*4+3] = (uint8_t)s[i];
        }
    }
};
static std::array<uint8_t, 32> sha256_hash(const void* data, size_t len) {
    Sha256 h; h.init(); h.update(data, len);
    std::array<uint8_t, 32> out; h.final(out.data()); return out;
}

struct Sha1 {
    uint32_t s[5]; uint64_t total; uint8_t buf[64]; size_t n;
    static uint32_t rotl(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }
    void init() { s[0]=0x67452301; s[1]=0xEFCDAB89; s[2]=0x98BADCFE; s[3]=0x10325476; s[4]=0xC3D2E1F0; total=0; n=0; }
    void block(const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) | ((uint32_t)p[i*4+2] << 8) | p[i*4+3];
        for (int i = 16; i < 80; i++) w[i] = rotl(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        uint32_t a=s[0], b=s[1], c=s[2], d=s[3], e=s[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t t = rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl(b, 30); b = a; a = t;
        }
        s[0]+=a; s[1]+=b; s[2]+=c; s[3]+=d; s[4]+=e;
    }
    void update_raw(const uint8_t* d, size_t len) {
        while (len > 0) {
            size_t take = std::min(len, (size_t)64 - n);
            memcpy(buf + n, d, take); n += take; d += take; len -= take;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    void update(const void* d, size_t len) { total += len; update_raw((const uint8_t*)d, len); }
    void final(uint8_t out[20]) {
        uint64_t bits = total * 8;
        uint8_t pad[72]; memset(pad, 0, sizeof(pad)); pad[0] = 0x80;
        size_t padlen = (n < 56) ? (56 - n) : (120 - n);
        uint8_t lenb[8];
        for (int i = 0; i < 8; i++) lenb[7 - i] = (uint8_t)((bits >> (8 * i)) & 0xff);
        update_raw(pad, padlen); update_raw(lenb, 8);
        for (int i = 0; i < 5; i++) {
            out[i*4] = (uint8_t)(s[i] >> 24); out[i*4+1] = (uint8_t)(s[i] >> 16);
            out[i*4+2] = (uint8_t)(s[i] >> 8); out[i*4+3] = (uint8_t)s[i];
        }
    }
};
static std::array<uint8_t, 20> sha1_hash(const std::string& s) {
    Sha1 h; h.init(); h.update(s.data(), s.size());
    std::array<uint8_t, 20> out; h.final(out.data()); return out;
}

static void hmac_sha256(const uint8_t* key, size_t klen, const uint8_t* msg, size_t mlen, uint8_t out[32]) {
    uint8_t k[64]; memset(k, 0, 64);
    if (klen > 64) { auto d = sha256_hash(key, klen); memcpy(k, d.data(), 32); }
    else memcpy(k, key, klen);
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    Sha256 inner; inner.init(); inner.update(ipad, 64); inner.update(msg, mlen);
    uint8_t ih[32]; inner.final(ih);
    Sha256 outer; outer.init(); outer.update(opad, 64); outer.update(ih, 32); outer.final(out);
}

// PBKDF2-HMAC-SHA256, 输出 32 字节(单块)
static std::array<uint8_t, 32> pbkdf2_sha256(const std::string& pw, const uint8_t* salt, size_t saltlen, int iters) {
    uint8_t k[64]; memset(k, 0, 64);
    if (pw.size() > 64) { auto d = sha256_hash(pw.data(), pw.size()); memcpy(k, d.data(), 32); }
    else memcpy(k, pw.data(), pw.size());
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    Sha256 inner0; inner0.init(); inner0.update(ipad, 64);
    Sha256 outer0; outer0.init(); outer0.update(opad, 64);
    const uint8_t idx[4] = {0, 0, 0, 1};
    Sha256 in1 = inner0; in1.update(salt, saltlen); in1.update(idx, 4);
    uint8_t ih1[32]; in1.final(ih1);
    uint8_t u[32]; { Sha256 o1 = outer0; o1.update(ih1, 32); o1.final(u); }   // U1 = HMAC(pw, salt||INT(1))
    auto hmac1 = [&](const uint8_t in[32], uint8_t out[32]) {
        Sha256 inH = inner0; inH.update(in, 32); uint8_t ih[32]; inH.final(ih);
        Sha256 outH = outer0; outH.update(ih, 32); outH.final(out);
    };
    uint8_t t[32]; memcpy(t, u, 32);   // T = U1
    for (int i = 1; i < iters; i++) { hmac1(u, u); for (int j = 0; j < 32; j++) t[j] ^= u[j]; }
    std::array<uint8_t, 32> out; memcpy(out.data(), t, 32); return out;
}

static const char* B64_TAB = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static std::string b64_encode(const uint8_t* d, size_t n) {
    std::string out; out.reserve(((n + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= n) {
        uint32_t v = ((uint32_t)d[i] << 16) | ((uint32_t)d[i+1] << 8) | d[i+2];
        out.push_back(B64_TAB[(v >> 18) & 63]); out.push_back(B64_TAB[(v >> 12) & 63]);
        out.push_back(B64_TAB[(v >> 6) & 63]); out.push_back(B64_TAB[v & 63]);
        i += 3;
    }
    if (i + 1 == n) {
        uint32_t v = (uint32_t)d[i] << 16;
        out.push_back(B64_TAB[(v >> 18) & 63]); out.push_back(B64_TAB[(v >> 12) & 63]);
        out.push_back('='); out.push_back('=');
    } else if (i + 2 == n) {
        uint32_t v = ((uint32_t)d[i] << 16) | ((uint32_t)d[i+1] << 8);
        out.push_back(B64_TAB[(v >> 18) & 63]); out.push_back(B64_TAB[(v >> 12) & 63]);
        out.push_back(B64_TAB[(v >> 6) & 63]); out.push_back('=');
    }
    return out;
}
static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static bool b64_decode(const std::string& s, std::string& out) {
    if (s.size() % 4 != 0) return false;
    out.clear(); out.reserve(s.size() / 4 * 3);
    for (size_t i = 0; i < s.size(); i += 4) {
        int a = b64_val((unsigned char)s[i]), b = b64_val((unsigned char)s[i+1]);
        if (a < 0 || b < 0) return false;
        bool p2 = s[i+2] == '=', p3 = s[i+3] == '=';
        int c = p2 ? 0 : b64_val((unsigned char)s[i+2]);
        int d = p3 ? 0 : b64_val((unsigned char)s[i+3]);
        if (c < 0 || d < 0) return false;
        if (p2 && !p3) return false;
        if ((p2 || p3) && i + 4 != s.size()) return false;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        out.push_back((char)((v >> 16) & 0xff));
        if (!p2) out.push_back((char)((v >> 8) & 0xff));
        if (!p3) out.push_back((char)(v & 0xff));
    }
    return true;
}
static std::string b64url_token(size_t nbytes) {
    std::vector<unsigned char> r(nbytes);
    rand_bytes(r.data(), nbytes);
    std::string s = b64_encode(r.data(), nbytes);
    for (auto& c : s) { if (c == '+') c = '-'; else if (c == '/') c = '_'; }
    while (!s.empty() && s.back() == '=') s.pop_back();
    return s;
}
static std::string percent_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int h = hex(s[i+1]), l = hex(s[i+2]);
            if (h >= 0 && l >= 0) { out.push_back((char)(h * 16 + l)); i += 2; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}
static std::string percent_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') out.push_back((char)c);
        else { out.push_back('%'); out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
    }
    return out;
}

// =====================================================================
// 3. 极简 JSON 解析/序列化
// =====================================================================
struct JVal {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;
    const JVal* get(const char* k) const {
        if (type != OBJ) return nullptr;
        for (auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    bool has(const char* k) const { return get(k) != nullptr; }
    std::string get_str(const char* k, const std::string& def = "") const {
        const JVal* v = get(k);
        return (v && v->type == STR) ? v->str : def;
    }
};
static void utf8_append(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) out.push_back((char)cp);
    else if (cp <= 0x7FF) { out.push_back((char)(0xC0 | (cp >> 6))); out.push_back((char)(0x80 | (cp & 63))); }
    else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12))); out.push_back((char)(0x80 | ((cp >> 6) & 63)));
        out.push_back((char)(0x80 | (cp & 63)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18))); out.push_back((char)(0x80 | ((cp >> 12) & 63)));
        out.push_back((char)(0x80 | ((cp >> 6) & 63))); out.push_back((char)(0x80 | (cp & 63)));
    }
}
struct JsonParser {
    const std::string& s; size_t i = 0; int depth = 0;
    explicit JsonParser(const std::string& src) : s(src) {}
    void ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++; }
    bool parse_string(std::string& out) {
        if (i >= s.size() || s[i] != '"') return false;
        i++; out.clear();
        while (i < s.size()) {
            unsigned char c = (unsigned char)s[i++];
            if (c == '"') return true;
            if (c < 0x20) return false;
            if (c != '\\') { out.push_back((char)c); continue; }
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
                    auto hex4 = [&](size_t pos) -> int {
                        int v = 0;
                        for (int k = 0; k < 4; k++) {
                            char h = s[pos + k]; int d;
                            if (h >= '0' && h <= '9') d = h - '0';
                            else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                            else return -1;
                            v = v * 16 + d;
                        }
                        return v;
                    };
                    int cp = hex4(i);
                    if (cp < 0) return false;
                    i += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i+1] == 'u') {
                        int lo = hex4(i + 2);
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            i += 6;
                        }
                    }
                    utf8_append(out, (uint32_t)cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool parse_value(JVal& v) {
        if (++depth > 40) return false;
        ws();
        if (i >= s.size()) return false;
        char c = s[i];
        if (c == '"') { v.type = JVal::STR; if (!parse_string(v.str)) return false; }
        else if (c == '{') {
            v.type = JVal::OBJ; i++; ws();
            if (i < s.size() && s[i] == '}') { i++; depth--; return true; }
            while (true) {
                ws(); std::string k; if (!parse_string(k)) return false;
                ws(); if (i >= s.size() || s[i] != ':') return false; i++;
                JVal val; if (!parse_value(val)) return false;
                v.obj.emplace_back(std::move(k), std::move(val));
                ws(); if (i >= s.size()) return false;
                if (s[i] == ',') { i++; continue; }
                if (s[i] == '}') { i++; break; }
                return false;
            }
        } else if (c == '[') {
            v.type = JVal::ARR; i++; ws();
            if (i < s.size() && s[i] == ']') { i++; depth--; return true; }
            while (true) {
                JVal val; if (!parse_value(val)) return false;
                v.arr.push_back(std::move(val));
                ws(); if (i >= s.size()) return false;
                if (s[i] == ',') { i++; continue; }
                if (s[i] == ']') { i++; break; }
                return false;
            }
        } else if (s.compare(i, 4, "true") == 0) { v.type = JVal::BOOL; v.b = true; i += 4; }
        else if (s.compare(i, 5, "false") == 0) { v.type = JVal::BOOL; v.b = false; i += 5; }
        else if (s.compare(i, 4, "null") == 0) { v.type = JVal::NUL; i += 4; }
        else {
            size_t st = i;
            if (s[i] == '-') i++;
            while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) i++;
            if (i == st) return false;
            v.type = JVal::NUM;
            v.num = strtod(s.substr(st, i - st).c_str(), nullptr);
        }
        depth--;
        return true;
    }
};
static bool json_parse(const std::string& s, JVal& out) {
    JsonParser p(s);
    if (!p.parse_value(out)) return false;
    p.ws();
    return p.i == s.size();
}
static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) { char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf; }
                else out.push_back((char)c);
        }
    }
    return out;
}
static std::string json_quote(const std::string& s) { return "\"" + json_escape(s) + "\""; }
static std::string json_dump(const JVal& v) {
    switch (v.type) {
        case JVal::NUL: return "null";
        case JVal::BOOL: return v.b ? "true" : "false";
        case JVal::NUM: {
            char buf[40];
            if (std::floor(v.num) == v.num && std::fabs(v.num) < 1e15) snprintf(buf, sizeof(buf), "%.0f", v.num);
            else snprintf(buf, sizeof(buf), "%.17g", v.num);
            return buf;
        }
        case JVal::STR: return json_quote(v.str);
        case JVal::ARR: {
            std::string out = "[";
            for (size_t i = 0; i < v.arr.size(); i++) { if (i) out += ","; out += json_dump(v.arr[i]); }
            return out + "]";
        }
        case JVal::OBJ: {
            std::string out = "{";
            for (size_t i = 0; i < v.obj.size(); i++) {
                if (i) out += ",";
                out += json_quote(v.obj[i].first) + ":" + json_dump(v.obj[i].second);
            }
            return out + "}";
        }
    }
    return "null";
}
static bool jval_truthy(const JVal* v) {
    if (!v) return false;
    switch (v->type) {
        case JVal::NUL: return false;
        case JVal::BOOL: return v->b;
        case JVal::NUM: return v->num != 0;
        case JVal::STR: return !v->str.empty();
        case JVal::ARR: return !v->arr.empty();
        case JVal::OBJ: return !v->obj.empty();
    }
    return false;
}

// =====================================================================
// 4. 配置与全局状态
// =====================================================================
static std::string g_password;
static int g_port = 8000;
static std::string g_base_dir = ".";
static std::string g_update_dir;
static size_t g_max_clients = 300;
static size_t g_max_rooms = 2000;
static double g_audio_queue_ms = 160.0;
static std::string g_allowed_origins; // 逗号分隔
static std::string g_index_html;
static volatile sig_atomic_t g_stop = 0;

static const int MAX_NICK_LEN = 20;
static const int MAX_ROOM_LEN = 20;
static const int MAX_CHAT_LEN = 500;
static const size_t MAX_AUDIO_B64_LEN = 60000;
static const size_t MAX_AUDIO_RAW_LEN = 30000;
static const double CHAT_BURST = 8.0, CHAT_RATE = 2.0;
static const double AUDIO_MS_BURST = 1500.0, AUDIO_MS_RATE = 1100.0;
static const double AUDIO_BYTES_BURST = 96 * 1024.0, AUDIO_BYTES_RATE = 48 * 1024.0;
static const size_t MAX_TEXT_QUEUE = 400;
static const int JOIN_FAIL_LIMIT = 10;
static const double JOIN_FAIL_WINDOW = 60.0;
static const int ROOM_PW_MIN = 4, ROOM_PW_MAX = 32;
static const int ROOM_PW_ITERATIONS = 60000;
static const uint64_t UPDATE_MAX_SIZE = 120ull * 1024 * 1024;
static const uint8_t BIN_MAGIC = 0xA1, BIN_MAGIC_OPUS = 0xA2;
static const double OPUS_FRAME_MS = 20.0;
static const double SR_HZ = 8000.0;

static const int EVENT_READ = 1, EVENT_WRITE = 2, EVENT_ERR = 4;

struct Conn;
struct TokenBucket {
    double capacity = 0, rate = 0, tokens = 0, updated = 0;
    void init(double cap, double r) { capacity = cap; rate = r; tokens = cap; updated = now_mono(); }
    bool allow(double cost = 1.0) {
        double now = now_mono();
        tokens = std::min(capacity, tokens + (now - updated) * rate);
        updated = now;
        if (tokens < cost) return false;
        tokens -= cost;
        return true;
    }
};

// /update/<安装包> 下载限流: 按真实客户端 IP 令牌桶(默认 5 次/分钟, 突发 5)
static std::unordered_map<std::string, TokenBucket> g_update_buckets;
static double g_update_rate_per_min = 5.0;
static double g_update_burst = 5.0;
static const size_t UPDATE_BUCKET_MAX = 10000;

struct OutItem {
    std::string data;
    double ms = 0;
    size_t off = 0;
};

struct Conn {
    sock_t fd = SOCK_INVALID;
    std::string ip;
    bool ws = false;
    bool closing = false;   // 响应已排队, 发完即关(不再读)
    bool dead = false;
    std::string httpbuf;
    std::string inbuf;
    int frag_opcode = 0;
    std::string frag;
    std::deque<OutItem> out;
    double queued_audio_ms = 0;
    // WebSocket 业务状态
    bool joined = false;
    int id = 0;
    std::string nickname, room;
    bool cap_bin = false, cap_opus = false, in_voice = false;
    TokenBucket chat_bucket, audio_ms_bucket, audio_bytes_bucket;
    double last_recv = 0, last_ping = 0;
    // 下载流(大文件分块读, 不整包进内存)
    FILE* dl_file = nullptr;
    uint64_t dl_remaining = 0;
};

struct RoomAuth {
    bool has_pw = false;
    std::array<uint8_t, 16> salt{};
    std::array<uint8_t, 32> hash{};
    std::string owner;   // owner_token, 空表示无房主(兼容无密码房间)
};

static std::unordered_map<sock_t, std::unique_ptr<Conn>> g_conns;
static std::unordered_map<std::string, std::unordered_set<Conn*>> g_rooms;
static std::unordered_map<std::string, std::unordered_set<Conn*>> g_voice;
static std::unordered_map<std::string, RoomAuth> g_room_auth;
// NACK 重传缓存: room -> sender id -> 最近 64 帧 Opus(payload)
struct CachedAudio { int seq; std::string payload; std::string codec; };
static std::unordered_map<std::string, std::unordered_map<int, std::deque<CachedAudio>>> g_audio_cache;
static const size_t AUDIO_CACHE_FRAMES = 64;
static std::unordered_map<std::string, std::deque<double>> g_join_fails;
static size_t g_joined_count = 0;
static int g_next_id = 1;
static sock_t g_listen_fd = SOCK_INVALID;

// =====================================================================
// 5. Socket 兼容层(poll/WSAPoll)
// =====================================================================
static int sock_errno() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}
static bool sock_would_block(int e) {
#ifdef _WIN32
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
#else
    return e == EAGAIN || e == EWOULDBLOCK || e == EINTR;
#endif
}
static void sock_close(sock_t s) {
    if (s == SOCK_INVALID) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}
static bool set_nonblocking(sock_t s) {
#ifdef _WIN32
    u_long one = 1;
    return ioctlsocket(s, FIONBIO, &one) == 0;
#else
    int fl = fcntl(s, F_GETFL, 0);
    return fl >= 0 && fcntl(s, F_SETFL, fl | O_NONBLOCK) == 0;
#endif
}
static void set_nodelay(sock_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
}
static bool is_would_block_err() { return sock_would_block(sock_errno()); }

struct WaitFd { sock_t fd; short events; short revents; };
static int wait_sockets(std::vector<WaitFd>& fds, int timeout_ms) {
    if (fds.empty()) return 0;
#ifdef _WIN32
    std::vector<WSAPOLLFD> pf(fds.size());
    for (size_t i = 0; i < fds.size(); i++) {
        pf[i].fd = fds[i].fd;
        pf[i].events = (fds[i].events & EVENT_READ ? POLLRDNORM : 0) | (fds[i].events & EVENT_WRITE ? POLLWRNORM : 0);
        pf[i].revents = 0;
    }
    int r = WSAPoll(pf.data(), (ULONG)pf.size(), timeout_ms);
    for (size_t i = 0; i < fds.size(); i++) {
        short rv = 0;
        if (pf[i].revents & (POLLRDNORM | POLLIN)) rv |= EVENT_READ;
        if (pf[i].revents & (POLLWRNORM | POLLOUT)) rv |= EVENT_WRITE;
        if (pf[i].revents & (POLLERR | POLLHUP | POLLNVAL)) rv |= EVENT_ERR;
        fds[i].revents = rv;
    }
    return r;
#else
    std::vector<struct pollfd> pf(fds.size());
    for (size_t i = 0; i < fds.size(); i++) {
        pf[i].fd = fds[i].fd;
        pf[i].events = (fds[i].events & EVENT_READ ? POLLIN : 0) | (fds[i].events & EVENT_WRITE ? POLLOUT : 0);
        pf[i].revents = 0;
    }
    int r = poll(pf.data(), (nfds_t)pf.size(), timeout_ms);
    for (size_t i = 0; i < fds.size(); i++) {
        short rv = 0;
        if (pf[i].revents & (POLLIN | POLLHUP)) rv |= EVENT_READ;
        if (pf[i].revents & POLLOUT) rv |= EVENT_WRITE;
        if (pf[i].revents & (POLLERR | POLLNVAL)) rv |= EVENT_ERR;
        if ((pf[i].revents & POLLHUP) && !(pf[i].revents & POLLIN)) rv |= EVENT_ERR;
        fds[i].revents = rv;
    }
    return r;
#endif
}

// =====================================================================
// 6. WS 帧与发送队列
// =====================================================================
static std::string ws_frame(uint8_t opcode, const uint8_t* data, size_t len) {
    std::string f;
    f.reserve(len + 10);
    f.push_back((char)(0x80 | (opcode & 0x0F)));
    if (len < 126) f.push_back((char)len);
    else if (len <= 0xFFFF) {
        f.push_back(126);
        f.push_back((char)((len >> 8) & 0xff)); f.push_back((char)(len & 0xff));
    } else {
        f.push_back(127);
        for (int i = 7; i >= 0; i--) f.push_back((char)((len >> (8 * i)) & 0xff));
    }
    f.append((const char*)data, len);
    return f;
}
static std::string ws_frame(uint8_t opcode, const std::string& s) {
    return ws_frame(opcode, (const uint8_t*)s.data(), s.size());
}

static void enqueue_raw(Conn* c, std::string data) {
    if (!c || c->dead) return;
    c->out.push_back(OutItem{std::move(data), 0, 0});
}
static void ws_send_text(Conn* c, const std::string& text) {
    if (!c || c->dead || c->closing) return;
    c->out.push_back(OutItem{ws_frame(0x1, text), 0, 0});
}
static void ws_send_audio(Conn* c, bool binary, std::string payload, double ms) {
    if (!c || c->dead || c->closing) return;
    c->out.push_back(OutItem{std::move(payload), ms, 0});
    c->queued_audio_ms += ms;
    while (c->queued_audio_ms > g_audio_queue_ms) {
        bool dropped = false;
        for (auto it = c->out.begin(); it != c->out.end(); ++it) {
            if (it->ms > 0 && it->off == 0) {
                c->queued_audio_ms -= it->ms;
                c->out.erase(it);
                dropped = true;
                break;
            }
        }
        if (!dropped) break;
    }
}

static void flush_conn(Conn* c) {
    for (;;) {
        if (c->out.empty()) {
            if (c->dl_file && c->dl_remaining > 0) {
                size_t want = (size_t)std::min<uint64_t>(65536, c->dl_remaining);
                std::string chunk(want, '\0');
                size_t got = fread(&chunk[0], 1, want, c->dl_file);
                if (got == 0) {
                    fclose(c->dl_file); c->dl_file = nullptr; c->dl_remaining = 0;
                    break;
                }
                chunk.resize(got);
                c->dl_remaining -= got;
                // 文件内容已全部读入队列: 立即关闭句柄, 避免残留 fd 让连接无法回收/空转
                if (c->dl_remaining == 0) { fclose(c->dl_file); c->dl_file = nullptr; }
                c->out.push_back(OutItem{std::move(chunk), 0, 0});
                continue;
            }
            break;
        }
        OutItem& it = c->out.front();
        size_t rem = it.data.size() - it.off;
        int n = (int)send(c->fd, it.data.data() + it.off, (int)std::min(rem, (size_t)(1 << 20)), 0);
        if (n > 0) {
            it.off += (size_t)n;
            if (it.off >= it.data.size()) {
                if (it.ms > 0) c->queued_audio_ms -= it.ms;
                c->out.pop_front();
            }
        } else if (n < 0 && is_would_block_err()) {
            break;
        } else {
            c->dead = true;
            break;
        }
    }
}

// =====================================================================
// 7. 业务逻辑(与 server.py 对齐)
// =====================================================================
static bool ip_blocked(const std::string& ip) {
    auto it = g_join_fails.find(ip);
    if (it == g_join_fails.end()) return false;
    double now = now_mono();
    auto& q = it->second;
    while (!q.empty() && now - q.front() > JOIN_FAIL_WINDOW) q.pop_front();
    if (q.empty()) { g_join_fails.erase(it); return false; }
    return (int)q.size() >= JOIN_FAIL_LIMIT;
}
static void record_join_fail(const std::string& ip) {
    g_join_fails[ip].push_back(now_mono());
    if (g_join_fails.size() > 10000) {
        size_t n = 0;
        for (auto it = g_join_fails.begin(); it != g_join_fails.end() && n < 1000; ) { it = g_join_fails.erase(it); n++; }
    }
}

static void push_users(const std::string& room) {
    auto it = g_rooms.find(room);
    std::string users, members;
    size_t count = 0;
    if (it != g_rooms.end()) {
        for (Conn* c : it->second) {
            if (!c->joined) continue;
            if (count) { users += ","; members += ","; }
            users += json_quote(c->nickname);
            members += "{\"id\":" + std::to_string(c->id) + ",\"nickname\":" + json_quote(c->nickname) + "}";
            count++;
        }
    }
    std::string msg = "{\"type\":\"users\",\"count\":" + std::to_string(count) +
                      ",\"users\":[" + users + "],\"members\":[" + members + "]}";
    if (it != g_rooms.end())
        for (Conn* c : it->second) if (c->joined) ws_send_text(c, msg);
}
static void push_voice(const std::string& room) {
    auto it = g_voice.find(room);
    std::string members;
    bool first = true;
    if (it != g_voice.end()) {
        for (Conn* c : it->second) {
            if (!c->joined) continue;
            if (!first) members += ",";
            first = false;
            members += "{\"id\":" + std::to_string(c->id) + ",\"nickname\":" + json_quote(c->nickname) + "}";
        }
    }
    std::string msg = "{\"type\":\"voice\",\"members\":[" + members + "]}";
    auto rit = g_rooms.find(room);
    if (rit != g_rooms.end())
        for (Conn* c : rit->second) if (c->joined) ws_send_text(c, msg);
}
static void broadcast_msg(const std::string& room, const std::string& msg, Conn* exclude = nullptr) {
    auto it = g_rooms.find(room);
    if (it == g_rooms.end()) return;
    for (Conn* c : it->second) if (c != exclude && c->joined) ws_send_text(c, msg);
}

static std::array<uint8_t, 32> room_pw_hash(const std::string& pw, const std::array<uint8_t, 16>& salt) {
    return pbkdf2_sha256(pw, salt.data(), salt.size(), ROOM_PW_ITERATIONS);
}
static bool verify_room_pw(const std::string& pw, const RoomAuth& m) {
    if (!m.has_pw) return false;
    auto h = room_pw_hash(pw, m.salt);
    unsigned char diff = 0;
    for (int i = 0; i < 32; i++) diff |= (unsigned char)(h[i] ^ m.hash[i]);
    return diff == 0;
}

struct RoomAccess {
    bool ok = false;
    std::string owner_token;   // 非空表示房主
    std::string code;          // 错误码(供客户端识别并弹相应输入框)
    std::string err;
};

// 房间权限校验:
//   - action=join: 房间必须已存在, 只校验房间密码
//   - action=create: 房间必须不存在, 先校验服务器密码(g_password), 再设置 4~32 位房间密码
//   - 无 action(auto): 房间存在按加入处理; 不存在按创建处理(需要 create_password)
static RoomAccess check_room_access(const std::string& room, const JVal& msg) {
    RoomAccess r;
    auto it = g_room_auth.find(room);
    bool exists = (it != g_room_auth.end());
    std::string action = msg.get_str("action", "auto");
    if (action != "create" && action != "join") action = "auto";
    if (action == "join" && !exists) {
        r.code = "room_not_found"; r.err = "房间不存在, 请先创建房间";
        return r;
    }
    if (action == "create" && exists) {
        r.code = "room_exists"; r.err = "房间已存在, 请直接加入";
        return r;
    }
    bool has_field = msg.has("room_password");
    const JVal* rpv = msg.get("room_password");
    bool rp_is_str = rpv && rpv->type == JVal::STR;
    std::string rp = rp_is_str ? rpv->str : "";
    if (!exists) {
        // 创建新房间: 必须先通过服务器密码验证, 防止公网被刷出大量房间
        const JVal* cpv = msg.get("create_password");
        std::string cp = (cpv && cpv->type == JVal::STR) ? cpv->str : "";
        if (cp.empty()) { r.code = "create_password_required"; r.err = "创建新房间需要输入服务器密码"; return r; }
        if (!ct_equal(cp, g_password)) { r.code = "create_password_wrong"; r.err = "服务器密码错误, 无法创建房间"; return r; }
        if (g_room_auth.size() >= g_max_rooms) { r.code = "too_many_rooms"; r.err = "房间数量已达上限, 请稍后再试"; return r; }
        size_t len = utf8_len(rp);
        if (!has_field || !rp_is_str || rp.empty() || (int)len < ROOM_PW_MIN || (int)len > ROOM_PW_MAX) {
            r.code = "bad_room_password"; r.err = "创建房间需设置 4~32 位房间密码";
            return r;
        }
        RoomAuth m;
        m.has_pw = true;
        rand_bytes(m.salt.data(), m.salt.size());
        m.hash = room_pw_hash(rp, m.salt);
        m.owner = b64url_token(24);
        g_room_auth[room] = m;
        r.ok = true; r.owner_token = m.owner;
        return r;
    }
    RoomAuth& m = it->second;
    if (!m.has_pw) { r.ok = true; return r; }
    if (!has_field) { r.code = "legacy_blocked"; r.err = "该房间已设置房间密码, 请使用新版网页端进入"; return r; }
    if (!rp_is_str || !verify_room_pw(rp, m)) { r.code = "room_password_wrong"; r.err = "房间密码错误, 无法进入"; return r; }
    const JVal* tok = msg.get("owner_token");
    if (!m.owner.empty() && tok && tok->type == JVal::STR && ct_equal(tok->str, m.owner))
        r.owner_token = m.owner;
    r.ok = true;
    return r;
}

static double audio_ms_for(size_t raw_len) {
    return (double)raw_len / 2.0 / SR_HZ * 1000.0;
}
static void send_audio_frame(Conn* p, int sender_id, int seq, const std::string& payload, const std::string& codec) {
    double ms = (codec == "opus") ? OPUS_FRAME_MS : audio_ms_for(payload.size());
    uint8_t magic = (codec == "opus") ? BIN_MAGIC_OPUS : BIN_MAGIC;
    if (p->cap_bin) {
        std::string frame(7 + payload.size(), '\0');
        frame[0] = (char)magic;
        uint32_t fid = (uint32_t)sender_id;
        frame[1] = (char)(fid >> 24); frame[2] = (char)(fid >> 16); frame[3] = (char)(fid >> 8); frame[4] = (char)fid;
        frame[5] = (char)((seq >> 8) & 0xff); frame[6] = (char)(seq & 0xff);
        memcpy(&frame[7], payload.data(), payload.size());
        ws_send_audio(p, true, ws_frame(0x2, frame), ms);
    } else {
        std::string b64 = b64_encode((const uint8_t*)payload.data(), payload.size());
        std::string j = "{\"type\":\"audio\",\"from\":" + std::to_string(sender_id) +
                        ",\"seq\":" + std::to_string(seq) + ",\"data\":\"" + b64 + "\"}";
        ws_send_audio(p, false, ws_frame(0x1, j), ms);
    }
}
static void relay_audio(const std::string& room, Conn* sender, const std::string& payload,
                        int seq, const std::string& codec) {
    if (codec == "opus") {
        auto& dq = g_audio_cache[room][sender->id];
        dq.push_back(CachedAudio{seq & 0xFFFF, payload, codec});
        while (dq.size() > AUDIO_CACHE_FRAMES) dq.pop_front();
    }
    auto vit = g_voice.find(room);
    if (vit == g_voice.end()) return;
    for (Conn* p : vit->second) {
        if (p == sender || !p->joined) continue;
        if (p->cap_opus != (codec == "opus")) continue;
        send_audio_frame(p, sender->id, seq, payload, codec);
    }
}

static void ws_error_code(Conn* c, const std::string& code, const std::string& content) {
    std::string m = "{\"type\":\"error\",\"content\":" + json_quote(content);
    if (!code.empty()) m += ",\"code\":" + json_quote(code);
    m += "}";
    ws_send_text(c, m);
}
static void ws_error(Conn* c, const std::string& content) { ws_error_code(c, "", content); }

static void handle_join(Conn* c, const JVal& msg) {
    if (c->joined) return;
    if (ip_blocked(c->ip)) { ws_error(c, "尝试次数过多, 请稍后再试"); return; }
    // 服务器密码已取消(只部署一个服务器): 直接凭 房间名 + 房间密码 创建/进入房间;
    // 房间密码错误仍按 IP 限流(60 秒 10 次)。旧客户端携带的 password 字段忽略。
    std::string nickname = utf8_truncate(trim_ws(msg.get_str("nickname", "")), MAX_NICK_LEN);
    if (nickname.empty()) nickname = "匿名";
    std::string room = utf8_truncate(trim_ws(msg.get_str("room", "")), MAX_ROOM_LEN);
    if (room.empty()) room = "大厅";
    RoomAccess ar = check_room_access(room, msg);
    if (!ar.ok) {
        if (ar.code == "room_password_wrong" || ar.code == "create_password_wrong")
            record_join_fail(c->ip);
        ws_error_code(c, ar.code, ar.err);
        return;
    }
    std::string owner_token = ar.owner_token;
    g_join_fails.erase(c->ip);
    const JVal* cap = msg.get("cap");
    bool supports_bin = cap && cap->type == JVal::OBJ && jval_truthy(cap->get("bin"));
    bool supports_opus = cap && cap->type == JVal::OBJ && jval_truthy(cap->get("opus"));
    c->id = g_next_id++;
    c->nickname = nickname;
    c->room = room;
    c->cap_bin = supports_bin;
    c->cap_opus = supports_opus;
    c->joined = true;
    c->in_voice = false;
    g_joined_count++;
    g_rooms[room].insert(c);
    bool is_owner = !owner_token.empty();
    bool has_pw = g_room_auth.count(room) && g_room_auth[room].has_pw;
    std::string welcome = "{\"type\":\"welcome\",\"id\":" + std::to_string(c->id) +
        ",\"bin\":" + (supports_bin ? "true" : "false") +
        ",\"opus\":" + (supports_opus ? "true" : "false") +
        ",\"nack\":true" +
        ",\"owner\":" + (is_owner ? "true" : "false") +
        ",\"has_room_password\":" + (has_pw ? "true" : "false");
    if (is_owner) welcome += ",\"owner_token\":" + json_quote(owner_token);
    welcome += "}";
    ws_send_text(c, welcome);
    broadcast_msg(room, "{\"type\":\"system\",\"content\":" + json_quote(nickname + " 加入了房间") +
                       ",\"ts\":" + std::to_string((double)time(nullptr)) + "}", c);
    push_users(room);
    log_line("[加入] " + nickname + " -> 房间「" + room + "」" +
             (supports_opus ? " [opus]" : (supports_bin ? " [bin]" : "")));
}

static void handle_text_message(Conn* c, const std::string& text) {
    JVal msg;
    if (!json_parse(text, msg) || msg.type != JVal::OBJ) return;
    const JVal* tv = msg.get("type");
    if (!tv || tv->type != JVal::STR) return;
    const std::string& mtype = tv->str;

    if (mtype == "join") { handle_join(c, msg); return; }
    if (!c->joined) return;

    if (mtype == "chat") {
        const JVal* cv = msg.get("content");
        if (!cv || cv->type != JVal::STR) return;
        std::string content = utf8_truncate(trim_ws(cv->str), MAX_CHAT_LEN);
        if (content.empty() || !c->chat_bucket.allow()) return;
        char ts[40]; snprintf(ts, sizeof(ts), "%.3f", (double)time(nullptr));
        std::string out = "{\"type\":\"chat\",\"nickname\":" + json_quote(c->nickname) +
                          ",\"content\":" + json_quote(content) + ",\"ts\":" + ts + "}";
        broadcast_msg(c->room, out);
    } else if (mtype == "voice_join") {
        g_voice[c->room].insert(c);
        c->in_voice = true;
        push_voice(c->room);
    } else if (mtype == "voice_leave") {
        auto it = g_voice.find(c->room);
        if (it != g_voice.end()) it->second.erase(c);
        c->in_voice = false;
        push_voice(c->room);
    } else if (mtype == "nack") {
        // 按请求补发缓存里的 Opus 帧(仅发给请求者, 不占限流桶)
        const JVal* tv2 = msg.get("target");
        const JVal* sv2 = msg.get("seqs");
        if (!tv2 || !sv2 || sv2->type != JVal::ARR) return;
        int target = -1;
        if (tv2->type == JVal::NUM) target = (int)tv2->num;
        else if (tv2->type == JVal::STR) target = atoi(tv2->str.c_str());
        if (target < 0) return;
        auto rit = g_audio_cache.find(c->room);
        if (rit == g_audio_cache.end()) return;
        auto dit = rit->second.find(target);
        if (dit == rit->second.end()) return;
        int sent = 0;
        for (const JVal& sq : sv2->arr) {
            if (sent >= 8) break;
            if (sq.type != JVal::NUM) continue;
            int want = ((int)sq.num) & 0xFFFF;
            for (const CachedAudio& ca : dit->second) {
                if (ca.seq == want) {
                    send_audio_frame(c, target, ca.seq, ca.payload, ca.codec);
                    sent++;
                    break;
                }
            }
        }
    } else if (mtype == "audio") {
        auto vit = g_voice.find(c->room);
        if (vit == g_voice.end() || !vit->second.count(c)) return;
        const JVal* dv = msg.get("data");
        if (!dv || dv->type != JVal::STR || dv->str.size() > MAX_AUDIO_B64_LEN) return;
        std::string pcm;
        if (!b64_decode(dv->str, pcm)) return;
        if (pcm.empty() || pcm.size() > MAX_AUDIO_RAW_LEN || (pcm.size() % 2) != 0) return;
        double ms = audio_ms_for(pcm.size());
        if (!(c->audio_ms_bucket.allow(ms) && c->audio_bytes_bucket.allow((double)dv->str.size()))) return;
        int seq = 0;
        const JVal* sv = msg.get("seq");
        if (sv && sv->type == JVal::NUM && sv->num >= 0) seq = (int)sv->num;
        relay_audio(c->room, c, pcm, seq, "pcm");
    } else if (mtype == "set_room_password") {
        auto it = g_room_auth.find(c->room);
        std::string tok = msg.get_str("owner_token", "");
        const JVal* pv = msg.get("password");
        if (it == g_room_auth.end() || it->second.owner.empty() || !ct_equal(tok, it->second.owner)) {
            ws_send_text(c, "{\"type\":\"room_error\",\"content\":\"只有房主可以修改房间密码\"}");
        } else if (!pv || pv->type != JVal::STR ||
                   (int)utf8_len(pv->str) < ROOM_PW_MIN || (int)utf8_len(pv->str) > ROOM_PW_MAX) {
            ws_send_text(c, "{\"type\":\"room_error\",\"content\":\"房间密码需为 4~32 位\"}");
        } else {
            RoomAuth& m = it->second;
            rand_bytes(m.salt.data(), m.salt.size());
            m.hash = room_pw_hash(pv->str, m.salt);
            ws_send_text(c, "{\"type\":\"room_pw_updated\",\"content\":\"房间密码已修改, 新成员需使用新密码进入\"}");
            log_line("[改房间密码] 房间「" + c->room + "」");
        }
    } else if (mtype == "kick") {
        // 仅房主可移出本房间成员
        auto it = g_room_auth.find(c->room);
        std::string tok = msg.get_str("owner_token", "");
        if (it == g_room_auth.end() || it->second.owner.empty() || !ct_equal(tok, it->second.owner)) {
            ws_send_text(c, "{\"type\":\"room_error\",\"content\":\"只有房主可以移出成员\"}");
            return;
        }
        const JVal* tv = msg.get("target_id");
        int tid = -1;
        if (tv && tv->type == JVal::NUM) tid = (int)tv->num;
        else if (tv && tv->type == JVal::STR) tid = atoi(tv->str.c_str());
        Conn* target = nullptr;
        auto rit = g_rooms.find(c->room);
        if (rit != g_rooms.end())
            for (Conn* p : rit->second) if (p->id == tid) { target = p; break; }
        if (!target) {
            ws_send_text(c, "{\"type\":\"room_error\",\"content\":\"该成员已不在房间\"}");
        } else if (target == c) {
            ws_send_text(c, "{\"type\":\"room_error\",\"content\":\"不能移出自己\"}");
        } else {
            std::string tnick = target->nickname;
            // 先发通知再标记关闭(ws_send_text 对 closing 连接直接跳过)
            ws_send_text(target, "{\"type\":\"kicked\",\"content\":\"你已被房主移出房间\"}");
            target->closing = true;
            target->joined = false;
            auto vit = g_voice.find(c->room);
            bool was_voice = false;
            if (vit != g_voice.end()) {
                was_voice = vit->second.erase(target) > 0;
                if (vit->second.empty()) g_voice.erase(vit);
            }
            {
                auto cit = g_audio_cache.find(c->room);
                if (cit != g_audio_cache.end()) {
                    cit->second.erase(target->id);
                    if (cit->second.empty()) g_audio_cache.erase(cit);
                }
            }
            if (rit != g_rooms.end()) rit->second.erase(target);
            if (g_joined_count > 0) g_joined_count--;
            broadcast_msg(c->room, "{\"type\":\"system\",\"content\":" +
                          json_quote(tnick + " 已被房主移出房间") +
                          ",\"ts\":" + std::to_string((double)time(nullptr)) + "}");
            if (was_voice) push_voice(c->room);
            push_users(c->room);
            log_line("[移出] " + tnick + " <- 房间「" + c->room + "」(房主 " + c->nickname + ")");
        }
    } else if (mtype == "signal") {
        const JVal* tgt = msg.get("target");
        const JVal* data = msg.get("data");
        if (!tgt || !data || (data->type != JVal::OBJ && data->type != JVal::STR)) return;
        for (auto& kv : g_conns) {
            Conn* peer = kv.second.get();
            if (!peer->joined || peer->room != c->room) continue;
            if ((tgt->type == JVal::NUM && (double)peer->id == tgt->num) ||
                (tgt->type == JVal::STR && tgt->str == std::to_string(peer->id))) {
                ws_send_text(peer, "{\"type\":\"signal\",\"from\":" + std::to_string(c->id) +
                                   ",\"data\":" + json_dump(*data) + "}");
                break;
            }
        }
    }
}

static void handle_binary_message(Conn* c, const std::string& raw) {
    if (!c->joined || raw.size() < 4) return;
    auto vit = g_voice.find(c->room);
    if (vit == g_voice.end() || !vit->second.count(c)) return;
    uint8_t magic = (uint8_t)raw[0];
    if (magic != BIN_MAGIC && magic != BIN_MAGIC_OPUS) return;
    std::string codec = (magic == BIN_MAGIC_OPUS) ? "opus" : "pcm";
    std::string payload = raw.substr(3);
    if (payload.empty() || payload.size() > MAX_AUDIO_RAW_LEN) return;
    if (codec == "pcm" && (payload.size() % 2) != 0) return;
    double ms = (codec == "opus") ? OPUS_FRAME_MS : audio_ms_for(payload.size());
    if (!(c->audio_ms_bucket.allow(ms) && c->audio_bytes_bucket.allow((double)payload.size()))) return;
    int seq = ((unsigned char)raw[1] << 8) | (unsigned char)raw[2];
    relay_audio(c->room, c, payload, seq, codec);
}

// =====================================================================
// 8. HTTP / WebSocket 握手 / 文件下发
// =====================================================================
static const char* status_text(int code) {
    switch (code) {
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 206: return "Partial Content";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 416: return "Range Not Satisfiable";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
    }
    return "OK";
}

#ifdef _WIN32
// Windows 窄字符接口使用 ACP(中文系统 GBK), 统一把内部 UTF-8 路径转宽字符后再调用宽接口
static std::wstring utf8_to_wide_path(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
    return out;
}
static std::string wide_to_utf8_path(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}
#endif
static FILE* open_file_utf8(const std::string& path, const char* mode) {
#ifdef _WIN32
    std::wstring wmode; for (const char* p = mode; *p; p++) wmode.push_back((wchar_t)*p);
    return _wfopen(utf8_to_wide_path(path).c_str(), wmode.c_str());
#else
    return fopen(path.c_str(), mode);
#endif
}
static std::string read_file_str(const std::string& path, bool* ok = nullptr) {
    FILE* f = open_file_utf8(path, "rb");
    if (!f) { if (ok) *ok = false; return ""; }
    std::string data;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
    fclose(f);
    if (ok) *ok = true;
    return data;
}

struct HttpReq {
    std::string method, target, path, version;
    std::map<std::string, std::string> headers;
    std::string header(const std::string& k) const {
        auto it = headers.find(k); return it == headers.end() ? "" : it->second;
    }
};
static bool parse_http_request(const std::string& raw, HttpReq& req) {
    size_t end = raw.find("\r\n\r\n");
    if (end == std::string::npos) return false;
    std::string head = raw.substr(0, end);
    size_t pos = 0;
    size_t line_end = head.find("\r\n");
    std::string line = line_end == std::string::npos ? head : head.substr(0, line_end);
    size_t sp1 = line.find(' '), sp2 = line.find(' ', sp1 == std::string::npos ? 0 : sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    req.method = line.substr(0, sp1);
    req.target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    req.version = line.substr(sp2 + 1);
    size_t q = req.target.find('?');
    req.path = q == std::string::npos ? req.target : req.target.substr(0, q);
    pos = (line_end == std::string::npos) ? head.size() : line_end + 2;
    while (pos < head.size()) {
        size_t e = head.find("\r\n", pos);
        if (e == std::string::npos) e = head.size();
        std::string l = head.substr(pos, e - pos);
        size_t c = l.find(':');
        if (c != std::string::npos) {
            std::string k = lower_str(trim_ws(l.substr(0, c)));
            std::string v = trim_ws(l.substr(c + 1));
            req.headers[k] = v;
        }
        pos = e + 2;
    }
    return true;
}

static void queue_http_simple(Conn* c, int code, const std::string& ctype, const std::string& body,
                              const std::vector<std::pair<std::string, std::string>>& extra = {}) {
    std::string h = "HTTP/1.1 " + std::to_string(code) + " " + status_text(code) + "\r\n";
    if (!ctype.empty()) h += "Content-Type: " + ctype + "\r\n";
    h += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    for (auto& kv : extra) h += kv.first + ": " + kv.second + "\r\n";
    h += "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
    c->out.push_back(OutItem{std::move(h) + body, 0, 0});
    c->closing = true;
}

static bool origin_allowed(const HttpReq& req) {
    auto it = req.headers.find("origin");
    if (it == req.headers.end() || it->second.empty()) return true;
    std::string origin = it->second;
    while (!origin.empty() && origin.back() == '/') origin.pop_back();
    // 额外白名单
    size_t p = 0;
    while (p <= g_allowed_origins.size()) {
        size_t e = g_allowed_origins.find(',', p);
        std::string item = trim_ws(g_allowed_origins.substr(p, e == std::string::npos ? std::string::npos : e - p));
        while (!item.empty() && item.back() == '/') item.pop_back();
        if (!item.empty() && item == origin) return true;
        if (e == std::string::npos) break;
        p = e + 1;
    }
    size_t sch = origin.find("://");
    if (sch == std::string::npos) return false;
    std::string scheme = lower_str(origin.substr(0, sch));
    if (scheme != "http" && scheme != "https") return false;
    std::string netloc = lower_str(origin.substr(sch + 3));
    size_t slash = netloc.find('/');
    if (slash != std::string::npos) netloc = netloc.substr(0, slash);
    return netloc == lower_str(req.header("host"));
}

static bool file_stat(const std::string& path, uint64_t& size) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(utf8_to_wide_path(path).c_str(), GetFileExInfoStandard, &d)) return false;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    size = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    return true;
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    size = (uint64_t)st.st_size;
    return true;
#endif
}

// ---------- 下载限流辅助 ----------
static bool valid_ip_literal(const std::string& s) {
    if (s.size() < 2 || s.size() > 45) return false;
    bool has_sep = false;
    for (char ch : s) {
        if (ch == '.' || ch == ':') { has_sep = true; continue; }
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'))) return false;
    }
    return has_sep;
}
static bool ip_is_private(const std::string& ip) {
    if (ip.rfind("127.", 0) == 0 || ip.rfind("10.", 0) == 0 || ip.rfind("192.168.", 0) == 0) return true;
    if (ip.rfind("172.", 0) == 0) {
        size_t dot = ip.find('.', 4);
        if (dot != std::string::npos) {
            int b = atoi(ip.substr(4, dot - 4).c_str());
            if (b >= 16 && b <= 31) return true;
        }
    }
    if (ip.rfind("100.", 0) == 0) {   // 100.64.0.0/10 CGNAT(云内网常分配)
        size_t d1 = ip.find('.'); size_t d2 = ip.find('.', d1 + 1);
        if (d1 != std::string::npos && d2 != std::string::npos) {
            int b = atoi(ip.substr(d1 + 1, d2 - d1 - 1).c_str());
            if (b >= 64 && b <= 127) return true;
        }
    }
    if (ip == "::1" || ip.rfind("fc", 0) == 0 || ip.rfind("fd", 0) == 0 || ip.rfind("fe80:", 0) == 0) return true;
    if (ip.rfind("::ffff:127.", 0) == 0 || ip.rfind("::ffff:10.", 0) == 0 || ip.rfind("::ffff:192.168.", 0) == 0) return true;
    return false;
}
static std::string header_ip_token(const std::string& v, bool rightmost, bool skip_private) {
    std::vector<std::string> parts;
    size_t p = 0;
    while (p <= v.size()) {
        size_t e = v.find(',', p);
        std::string t = trim_ws(v.substr(p, e == std::string::npos ? std::string::npos : e - p));
        if (valid_ip_literal(t)) parts.push_back(t);
        if (e == std::string::npos) break;
        p = e + 1;
    }
    if (parts.empty()) return "";
    if (skip_private) {
        for (size_t i = parts.size(); i-- > 0;) if (!ip_is_private(parts[i])) return parts[i];
        return "";
    }
    return rightmost ? parts.back() : parts.front();
}
// 线上在 Sealos 网关之后: peer 为内网/回环时优先取网关写入的真实客户端 IP 头
static std::string update_client_ip(const Conn* c, const HttpReq& req) {
    std::string peer = c ? c->ip : std::string("?");
    if (!ip_is_private(peer)) return peer;
    for (const char* h : {"x-envoy-external-address", "x-real-ip"}) {
        std::string v = req.header(h);
        if (!v.empty()) {
            std::string ip = header_ip_token(v, false, false);
            if (!ip.empty()) return ip;
        }
    }
    std::string xff = req.header("x-forwarded-for");
    if (!xff.empty()) {
        // 代理通常追加地址: 取最右侧公网 IP(减少客户端伪造最左项绕过); 若全是内网取最左
        std::string ip = header_ip_token(xff, true, true);
        if (!ip.empty()) return ip;
        ip = header_ip_token(xff, false, false);
        if (!ip.empty()) return ip;
    }
    return peer;
}
static bool update_rate_allow(const Conn* c, const HttpReq& req, int& retry_after) {
    if (g_update_rate_per_min <= 0 || g_update_burst <= 0) return true;
    double rate = g_update_rate_per_min / 60.0;
    std::string ip = update_client_ip(c, req);
    double now = now_mono();
    auto it = g_update_buckets.find(ip);
    if (it == g_update_buckets.end()) {
        if (g_update_buckets.size() >= UPDATE_BUCKET_MAX) {
            for (auto jt = g_update_buckets.begin(); jt != g_update_buckets.end();) {
                if (now - jt->second.updated > 600.0) jt = g_update_buckets.erase(jt); else ++jt;
            }
            if (g_update_buckets.size() >= UPDATE_BUCKET_MAX) g_update_buckets.clear();
        }
        TokenBucket tb; tb.init(g_update_burst, rate);
        it = g_update_buckets.emplace(ip, tb).first;
    }
    if (it->second.allow(1.0)) return true;
    double need = 1.0 - it->second.tokens;
    double wait = need > 0 && rate > 0 ? need / rate : 60.0;
    if (wait < 1.0) wait = 1.0;
    retry_after = (int)(wait + 0.999);
    return false;
}

static bool serve_update_file(Conn* c, const std::string& name, const HttpReq& req) {
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
        return false;
    bool ok = false;
    std::string manifest_text = read_file_str(g_update_dir + "/version.json", &ok);
    if (!ok) return false;
    JVal manifest;
    if (!json_parse(manifest_text, manifest) || manifest.type != JVal::OBJ) return false;
    std::string allowed_file = manifest.get_str("file", ""), allowed_inst = manifest.get_str("installer", "");
    if (name != allowed_file && name != allowed_inst) return false;
    std::string path = g_update_dir + "/" + name;
    uint64_t fsize = 0;
    if (!file_stat(path, fsize) || fsize == 0 || fsize > UPDATE_MAX_SIZE) return false;

    uint64_t start = 0, end = fsize - 1;
    bool partial = false;
    std::string range = req.header("range");
    if (!range.empty() && range.rfind("bytes=", 0) == 0) {
        std::string spec = range.substr(6);
        size_t comma = spec.find(',');
        if (comma != std::string::npos) spec = spec.substr(0, comma);
        size_t dash = spec.find('-');
        if (dash != std::string::npos) {
            std::string a = trim_ws(spec.substr(0, dash)), b = trim_ws(spec.substr(dash + 1));
            bool valid = true;
            if (a.empty()) {
                // 后缀范围 bytes=-N
                if (b.empty()) valid = false;
                else {
                    uint64_t suffix = strtoull(b.c_str(), nullptr, 10);
                    if (suffix == 0) valid = false;
                    start = suffix >= fsize ? 0 : fsize - suffix;
                }
            } else {
                start = strtoull(a.c_str(), nullptr, 10);
                if (!b.empty()) end = std::min<uint64_t>(fsize - 1, strtoull(b.c_str(), nullptr, 10));
            }
            if (!valid || start >= fsize || end < start) {
                queue_http_simple(c, 416, "text/plain", "range not satisfiable",
                                  {{"Content-Range", "bytes */" + std::to_string(fsize)}});
                return true;
            }
            partial = true;
        }
    }
    FILE* f = open_file_utf8(path, "rb");
    if (!f) return false;
    if (start > 0) {
#ifdef _WIN32
        _fseeki64(f, (long long)start, SEEK_SET);
#else
        fseeko(f, (off_t)start, SEEK_SET);
#endif
    }
    uint64_t send_len = end - start + 1;
    int code = partial ? 206 : 200;
    std::string h = "HTTP/1.1 " + std::to_string(code) + " " + status_text(code) + "\r\n";
    h += "Content-Type: application/octet-stream\r\n";
    h += "Content-Length: " + std::to_string(send_len) + "\r\n";
    h += "Content-Disposition: attachment; filename*=UTF-8''" + percent_encode(name) + "\r\n";
    h += "Accept-Ranges: bytes\r\n";
    if (partial) h += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(fsize) + "\r\n";
    h += "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
    c->out.push_back(OutItem{std::move(h), 0, 0});
    c->dl_file = f;
    c->dl_remaining = send_len;
    c->closing = true;
    return true;
}

static void handle_http(Conn* c, const std::string& header_block) {
    HttpReq req;
    if (!parse_http_request(header_block, req)) {
        queue_http_simple(c, 400, "text/plain", "bad request");
        return;
    }
    if (req.method != "GET") {
        queue_http_simple(c, 405, "text/plain", "method not allowed");
        return;
    }
    const std::string& path = req.path;

    // ---------- WebSocket 升级 ----------
    if (path == "/ws") {
        std::string upgrade = lower_str(req.header("upgrade"));
        std::string key = req.header("sec-websocket-key");
        if (upgrade != "websocket" || key.empty()) {
            queue_http_simple(c, 400, "text/plain", "bad request");
            return;
        }
        if (!origin_allowed(req)) {
            queue_http_simple(c, 403, "text/plain", "forbidden origin");
            return;
        }
        if (g_joined_count >= g_max_clients) {
            queue_http_simple(c, 503, "text/plain", "server busy");
            return;
        }
        std::array<uint8_t, 20> digest = sha1_hash(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
        std::string accept = b64_encode(digest.data(), digest.size());
        std::string resp = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        c->httpbuf.clear();
        c->ws = true;
        c->last_recv = now_mono();
        c->last_ping = c->last_recv;
        c->chat_bucket.init(CHAT_BURST, CHAT_RATE);
        c->audio_ms_bucket.init(AUDIO_MS_BURST, AUDIO_MS_RATE);
        c->audio_bytes_bucket.init(AUDIO_BYTES_BURST, AUDIO_BYTES_RATE);
        enqueue_raw(c, std::move(resp));
        return;
    }

    if (path == "/" || path == "/index.html") {
        queue_http_simple(c, 200, "text/html; charset=utf-8", g_index_html);
        return;
    }
    if (path == "/health") {
        queue_http_simple(c, 200, "text/plain", "ok");
        return;
    }
    if (path == "/update/version.json") {
        bool ok = false;
        std::string manifest = read_file_str(g_update_dir + "/version.json", &ok);
        JVal parsed;
        if (!ok || !json_parse(manifest, parsed) || parsed.type != JVal::OBJ) {
            queue_http_simple(c, 404, "application/json; charset=utf-8", "{\"error\": \"no update published\"}");
        } else {
            queue_http_simple(c, 200, "application/json; charset=utf-8", manifest);
        }
        return;
    }
    if (path.rfind("/update/", 0) == 0) {
        int retry_after = 0;
        if (!update_rate_allow(c, req, retry_after)) {
            queue_http_simple(c, 429, "text/plain; charset=utf-8", "请求过于频繁，请稍后再试",
                              {{"Retry-After", std::to_string(retry_after)}});
            return;
        }
        std::string name = percent_decode(path.substr(8));
        if (!serve_update_file(c, name, req)) queue_http_simple(c, 404, "text/plain", "not found");
        return;
    }
    queue_http_simple(c, 404, "text/plain", "not found");
}

// 解析并处理 ws 输入缓冲区中的完整帧
static void process_ws_frames(Conn* c) {
    for (;;) {
        if (c->dead || c->closing) return;
        if (c->inbuf.size() < 2) return;
        const uint8_t* p = (const uint8_t*)c->inbuf.data();
        bool fin = (p[0] & 0x80) != 0;
        uint8_t opcode = p[0] & 0x0F;
        bool masked = (p[1] & 0x80) != 0;
        uint64_t len = p[1] & 0x7F;
        size_t pos = 2;
        if (!masked) { c->closing = true; c->out.push_back(OutItem{ws_frame(0x8, (const uint8_t*)"\x03\xea", 2), 0, 0}); return; } // 1002
        if (len == 126) {
            if (c->inbuf.size() < pos + 2) return;
            len = ((uint64_t)p[pos] << 8) | p[pos + 1]; pos += 2;
        } else if (len == 127) {
            if (c->inbuf.size() < pos + 8) return;
            len = 0;
            for (int i = 0; i < 8; i++) len = (len << 8) | p[pos + i];
            pos += 8;
        }
        if (len > 1024 * 1024) { c->dead = true; return; }
        if (c->inbuf.size() < pos + 4 + len) return;
        uint8_t mask[4] = {p[pos], p[pos+1], p[pos+2], p[pos+3]};
        pos += 4;
        std::string payload(len, '\0');
        for (uint64_t i = 0; i < len; i++) payload[(size_t)i] = (char)(p[pos + i] ^ mask[i & 3]);
        c->inbuf.erase(0, pos + (size_t)len);

        if (opcode == 0x8) { // close
            std::string reply = ws_frame(0x8, payload.substr(0, std::min<size_t>(payload.size(), 125)));
            c->out.push_back(OutItem{std::move(reply), 0, 0});
            c->closing = true;
            return;
        } else if (opcode == 0x9) { // ping -> pong
            c->out.push_back(OutItem{ws_frame(0xA, payload), 0, 0});
        } else if (opcode == 0xA) { // pong
            // ignore
        } else if (opcode == 0x1 || opcode == 0x2) {
            if (fin) {
                if (opcode == 0x1) handle_text_message(c, payload);
                else handle_binary_message(c, payload);
            } else {
                c->frag_opcode = opcode;
                c->frag = std::move(payload);
            }
        } else if (opcode == 0x0) {
            if (c->frag_opcode == 0) continue;
            if (c->frag.size() + payload.size() > 1024 * 1024) { c->dead = true; return; }
            c->frag += payload;
            if (fin) {
                std::string full = std::move(c->frag);
                int op = c->frag_opcode;
                c->frag.clear(); c->frag_opcode = 0;
                if (op == 0x1) handle_text_message(c, full);
                else handle_binary_message(c, full);
            }
        }
    }
}

static void on_readable(Conn* c) {
    char buf[65536];
    for (;;) {
        int n = (int)recv(c->fd, buf, sizeof(buf), 0);
        if (n > 0) {
            c->last_recv = now_mono();
            if (c->ws) {
                c->inbuf.append(buf, (size_t)n);
                process_ws_frames(c);
            } else if (!c->closing) {
                c->httpbuf.append(buf, (size_t)n);
                size_t end = c->httpbuf.find("\r\n\r\n");
                if (end != std::string::npos) {
                    std::string head = c->httpbuf.substr(0, end + 4);
                    std::string rest = c->httpbuf.substr(end + 4);
                    c->httpbuf.clear();
                    handle_http(c, head);
                    if (c->ws && !rest.empty()) { c->inbuf.append(rest); process_ws_frames(c); }
                } else if (c->httpbuf.size() > 32768) {
                    c->dead = true;
                    break;
                }
            }
            if (c->dead || c->closing) break;
        } else if (n == 0) {
            c->dead = true;
            break;
        } else {
            if (is_would_block_err()) break;
            c->dead = true;
            break;
        }
    }
}

static void accept_clients() {
    for (;;) {
        sockaddr_storage ss;
        socklen_t slen = sizeof(ss);
        sock_t fd = accept(g_listen_fd, (sockaddr*)&ss, &slen);
        if (fd == SOCK_INVALID) break;
        if (!set_nonblocking(fd)) { sock_close(fd); continue; }
        set_nodelay(fd);
        char ipbuf[128] = "?";
        if (ss.ss_family == AF_INET)
            inet_ntop(AF_INET, &((sockaddr_in*)&ss)->sin_addr, ipbuf, sizeof(ipbuf));
#ifndef _WIN32
        else if (ss.ss_family == AF_INET6)
            inet_ntop(AF_INET6, &((sockaddr_in6*)&ss)->sin6_addr, ipbuf, sizeof(ipbuf));
#endif
        auto c = std::unique_ptr<Conn>(new Conn());
        c->fd = fd;
        c->ip = ipbuf;
        c->last_recv = now_mono();
        g_conns[fd] = std::move(c);
    }
}

static void cleanup_conn(Conn* c) {
    if (c->joined) {
        std::string room = c->room, nickname = c->nickname;
        bool was_voice = false;
        auto vit = g_voice.find(room);
        if (vit != g_voice.end()) {
            was_voice = vit->second.erase(c) > 0;
            if (vit->second.empty()) g_voice.erase(vit);
        }
        auto rit = g_rooms.find(room);
        bool room_now_empty = false;
        if (rit != g_rooms.end()) {
            rit->second.erase(c);
            if (rit->second.empty()) { g_rooms.erase(rit); room_now_empty = true; }
        }
        {
            auto cit = g_audio_cache.find(room);
            if (cit != g_audio_cache.end()) {
                cit->second.erase(c->id);
                if (cit->second.empty() || room_now_empty) g_audio_cache.erase(cit);
            }
        }
        if (room_now_empty) {
            // 房间内所有人都离开了: 清除房间密码与房主凭据, 下次进入按新房间重新创建
            g_room_auth.erase(room);
            log_line("[清空] 房间「" + room + "」已无人, 已清除房间密码");
        }
        c->joined = false;
        if (g_joined_count > 0) g_joined_count--;
        if (was_voice) push_voice(room);
        broadcast_msg(room, "{\"type\":\"system\",\"content\":" + json_quote(nickname + " 离开了房间") +
                           ",\"ts\":" + std::to_string((double)time(nullptr)) + "}");
        push_users(room);
        log_line("[离开] " + nickname + " <- 房间「" + room + "」");
    }
    if (c->dl_file) { fclose(c->dl_file); c->dl_file = nullptr; }
    sock_close(c->fd);
    c->fd = SOCK_INVALID;
}

// =====================================================================
// 9. 启动 / 环境变量 / 自检
// =====================================================================
static std::string get_env(const char* k, const std::string& def = "") {
#ifdef _WIN32
    std::wstring wk; for (const char* p = k; *p; p++) wk.push_back((wchar_t)(unsigned char)*p);
    wchar_t buf[4096];
    DWORD n = GetEnvironmentVariableW(wk.c_str(), buf, 4096);
    if (n == 0 || n >= 4096) return def;
    return wide_to_utf8_path(std::wstring(buf, n));
#else
    const char* v = getenv(k);
    return v ? std::string(v) : def;
#endif
}
static int get_env_int(const char* k, int def) {
    const char* v = getenv(k);
    if (!v || !*v) return def;
    return atoi(v);
}

static std::string exe_dir() {
#ifdef _WIN32
    wchar_t wbuf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, wbuf, MAX_PATH);
    std::string p = wide_to_utf8_path(wbuf);
#else
    char buf[PATH_MAX] = {};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = 0;
    std::string p = buf;
#endif
    size_t pos = p.find_last_of("/\\");
    return pos == std::string::npos ? "." : p.substr(0, pos);
}

static int run_selftest() {
    auto h256 = sha256_hash("abc", 3);
    std::string hex256;
    for (uint8_t b : h256) { char t[3]; snprintf(t, sizeof(t), "%02x", b); hex256 += t; }
    if (hex256 != "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") { printf("SHA256 FAIL %s\n", hex256.c_str()); return 1; }
    auto h1 = sha1_hash("abc");
    std::string hex1;
    for (uint8_t b : h1) { char t[3]; snprintf(t, sizeof(t), "%02x", b); hex1 += t; }
    if (hex1 != "a9993e364706816aba3e25717850c26c9cd0d89d") { printf("SHA1 FAIL %s\n", hex1.c_str()); return 1; }
    uint8_t hm[32];
    hmac_sha256((const uint8_t*)"key", 3, (const uint8_t*)"The quick brown fox jumps over the lazy dog", 43, hm);
    std::string hhex; for (int i = 0; i < 32; i++) { char t[3]; snprintf(t, sizeof(t), "%02x", hm[i]); hhex += t; }
    if (hhex != "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8") { printf("HMAC FAIL %s\n", hhex.c_str()); return 1; }
    auto pk = pbkdf2_sha256("password", (const uint8_t*)"salt", 4, 1);
    std::string phex; for (int i = 0; i < 32; i++) { char t[3]; snprintf(t, sizeof(t), "%02x", pk[i]); phex += t; }
    if (phex != "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b") { printf("PBKDF2 FAIL %s\n", phex.c_str()); return 1; }
    auto pk2 = pbkdf2_sha256("password", (const uint8_t*)"salt", 4, 2);
    std::string p2; for (int i = 0; i < 32; i++) { char t[3]; snprintf(t, sizeof(t), "%02x", pk2[i]); p2 += t; }
    if (p2 != "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43") { printf("PBKDF2-2 FAIL %s\n", p2.c_str()); return 1; }
    std::string enc = b64_encode((const uint8_t*)"hello", 5);
    std::string dec;
    if (enc != "aGVsbG8=" || !b64_decode(enc, dec) || dec != "hello") { printf("B64 FAIL\n"); return 1; }
    JVal v;
    if (!json_parse("{\"a\":\"x\\u4e2d\\n\",\"b\":[1,2,true],\"cap\":{\"bin\":1}}", v) ||
        v.get_str("a") != "x中\n" || !jval_truthy(v.get("cap") ? v.get("cap")->get("bin") : nullptr)) { printf("JSON FAIL\n"); return 1; }
    printf("selftest OK\n");
    return 0;
}

static void on_signal(int) { g_stop = 1; }

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--selftest") return run_selftest();
    }
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { fprintf(stderr, "WSAStartup failed\n"); return 1; }
#else
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#endif
    // 创建新房间的服务器密码(加入已有房间不需要), 必须通过环境变量 CHAT_PASSWORD 设置
    g_password = get_env("CHAT_PASSWORD", "");
    if (g_password.empty()) { fprintf(stderr, "CHAT_PASSWORD not set\n"); return 1; }
    g_port = get_env_int("PORT", 8000);
    int maxc = get_env_int("MAX_CLIENTS", 300); if (maxc > 0) g_max_clients = (size_t)maxc;
    int maxr = get_env_int("MAX_ROOMS", 2000); if (maxr > 0) g_max_rooms = (size_t)maxr;
    const char* aqm = getenv("AUDIO_QUEUE_MS");
    if (aqm && *aqm) g_audio_queue_ms = atof(aqm);
    g_allowed_origins = get_env("ALLOWED_ORIGINS");
    {
        // 下载限流配置: UPDATE_RATE_LIMIT=每分钟每 IP 次数(默认 5), UPDATE_BURST=突发容量(默认同每分钟次数)
        int rl = get_env_int("UPDATE_RATE_LIMIT", 5);
        if (rl <= 0) rl = 5;
        const char* ub = getenv("UPDATE_BURST");
        int burst = (ub && *ub) ? atoi(ub) : rl;
        if (burst < 1) burst = 1;
        g_update_rate_per_min = (double)rl;
        g_update_burst = (double)burst;
    }
    g_base_dir = exe_dir();
    g_update_dir = get_env("UPDATE_DIR", g_base_dir + "/update");
    g_index_html = read_file_str(g_base_dir + "/index.html");
    if (g_index_html.empty()) g_index_html = read_file_str("index.html");
    if (g_index_html.empty()) { fprintf(stderr, "找不到 index.html\n"); return 1; }

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd == SOCK_INVALID) { fprintf(stderr, "socket() failed\n"); return 1; }
    int one = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)g_port);
    if (bind(g_listen_fd, (sockaddr*)&addr, sizeof(addr)) != 0) { fprintf(stderr, "bind :%d failed\n", g_port); return 1; }
    if (listen(g_listen_fd, 128) != 0) { fprintf(stderr, "listen failed\n"); return 1; }
    if (!set_nonblocking(g_listen_fd)) { fprintf(stderr, "set nonblocking failed\n"); return 1; }

    log_line("聊天室已启动(C++ 原生版), 监听 0.0.0.0:" + std::to_string(g_port));
    log_line("  本机打开 http://localhost:" + std::to_string(g_port));

    double last_sweep = now_mono();
    while (!g_stop) {
        std::vector<WaitFd> pfds;
        pfds.push_back(WaitFd{g_listen_fd, EVENT_READ, 0});
        for (auto& kv : g_conns) {
            Conn* c = kv.second.get();
            if (c->dead) continue;
            short ev = 0;
            if (!c->closing) ev |= EVENT_READ;
            if (!c->out.empty() || c->dl_file) ev |= EVENT_WRITE;
            if (ev) pfds.push_back(WaitFd{c->fd, ev, 0});
        }
        int r = wait_sockets(pfds, 200);
        if (r > 0) {
            if (pfds[0].revents & EVENT_READ) accept_clients();
            for (size_t i = 1; i < pfds.size(); i++) {
                auto it = g_conns.find(pfds[i].fd);
                if (it == g_conns.end()) continue;
                Conn* c = it->second.get();
                short rv = pfds[i].revents;
                if (rv & EVENT_ERR) {
                    if ((rv & EVENT_READ) && c->ws == false && !c->closing) on_readable(c); // 读完剩余再关
                    if (!c->ws) c->dead = true;
                }
                if (!c->dead && (rv & EVENT_WRITE)) flush_conn(c);
                if (!c->dead && (rv & EVENT_READ)) on_readable(c);
            }
        }

        double now = now_mono();
        // 心跳: 每 15 秒向 WS 客户端发 ping; 75 秒无任何收包判定掉线
        for (auto& kv : g_conns) {
            Conn* c = kv.second.get();
            if (c->dead) continue;
            if (c->ws && !c->closing && now - c->last_ping >= 15.0) {
                c->last_ping = now;
                c->out.push_back(OutItem{ws_frame(0x9, std::string()), 0, 0});
            }
            if (c->ws && now - c->last_recv > 75.0) c->dead = true;
        }
        // 清理已关闭/已发送完的连接
        std::vector<sock_t> to_remove;
        for (auto& kv : g_conns) {
            Conn* c = kv.second.get();
            if (c->dead || (c->closing && c->out.empty() && !c->dl_file)) to_remove.push_back(kv.first);
        }
        if (!to_remove.empty()) {
            for (sock_t fd : to_remove) {
                auto it = g_conns.find(fd);
                if (it == g_conns.end()) continue;
                cleanup_conn(it->second.get());
                g_conns.erase(it);
            }
        }
        // 定期清理过期的登录失败记录
        if (now - last_sweep > 30.0) {
            last_sweep = now;
            for (auto it = g_join_fails.begin(); it != g_join_fails.end(); ) {
                auto& q = it->second;
                while (!q.empty() && now - q.front() > JOIN_FAIL_WINDOW) q.pop_front();
                if (q.empty()) it = g_join_fails.erase(it); else ++it;
            }
            for (auto it = g_update_buckets.begin(); it != g_update_buckets.end(); ) {
                if (now - it->second.updated > 600.0) it = g_update_buckets.erase(it); else ++it;
            }
        }
    }
    for (auto& kv : g_conns) cleanup_conn(kv.second.get());
    g_conns.clear();
    sock_close(g_listen_fd);
#ifdef _WIN32
    WSACleanup();
#endif
    log_line("已停止(服务端不保存聊天记录, 记录在各客户端本机)");
    return 0;
}
