// 通话质量 DSP(原生客户端): 播放 80Hz 高通 / 频谱降噪 / AGC / 轻量回声消除(NLMS+抑制).
// 纯 C++ 头文件, 不依赖 Win32, 便于单测; 全部在 audioMu 保护下按 20ms 帧调用.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include <deque>
#include <algorithm>

namespace voicedsp {

static const double PI = 3.14159265358979323846;

inline int16_t clamp16(double v) {
    if (v > 32767.0) v = 32767.0;
    if (v < -32768.0) v = -32768.0;
    return (int16_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

// 二阶 biquad(默认 80Hz 高通 Q=0.707)
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;
    void reset() { z1 = z2 = 0; }
    void setHighpass(double freq, double sr, double q = 0.7071067811865476) {
        double w0 = 2.0 * PI * freq / sr;
        double c = std::cos(w0), s = std::sin(w0);
        double alpha = s / (2.0 * q);
        double a0 = 1.0 + alpha;
        b0 = ((1.0 + c) / 2.0) / a0;
        b1 = (-(1.0 + c)) / a0;
        b2 = ((1.0 + c) / 2.0) / a0;
        a1 = (-2.0 * c) / a0;
        a2 = (1.0 - alpha) / a0;
        z1 = z2 = 0;
    }
    inline double process(double x) {
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
    inline void process_i16(int16_t* p, int n) {
        for (int i = 0; i < n; ++i) p[i] = clamp16(process((double)p[i]));
    }
};

// 1024 点 radix-2 FFT(原地)
inline void fft(std::vector<float>& re, std::vector<float>& im, int n, bool inverse) {
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = 2.0 * PI / len * (inverse ? 1.0 : -1.0);
        double wr = std::cos(ang), wi = std::sin(ang);
        for (int i = 0; i < n; i += len) {
            double cr = 1.0, ci = 0.0;
            for (int j = 0; j < len / 2; ++j) {
                int u = i + j, v = i + j + len / 2;
                double tr = re[v] * cr - im[v] * ci;
                double ti = re[v] * ci + im[v] * cr;
                re[v] = re[u] - (float)tr; im[v] = im[u] - (float)ti;
                re[u] += (float)tr; im[u] += (float)ti;
                double ncr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = ncr;
            }
        }
    }
    if (inverse) {
        for (int i = 0; i < n; ++i) { re[i] /= n; im[i] /= n; }
    }
}

// 频谱门降噪: 1024 点 sqrt-Hann 分析/合成窗, 50% 重叠相加, 每 bin 噪声底 EWMA + 软门限增益.
// 输入输出均为 48kHz 单声道 20ms 帧(960 采样), 内部 512 采样块流式处理(延迟约 10.7ms).
class NoiseSuppressor {
public:
    static const int N = 1024;
    static const int HOP = 512;
    NoiseSuppressor() { init(); }
    void reset() {
        std::memset(prev, 0, sizeof(prev));
        std::memset(ola, 0, sizeof(ola));
        std::fill(noise, noise + N / 2 + 1, 0.0f);
        std::fill(gainSm, gainSm + N / 2 + 1, 1.0f);
        inQ.clear();
        outQ.clear();
        for (int i = 0; i < HOP; ++i) outQ.push_back(0.0f);
        frames = 0;
        re.assign(N, 0); im.assign(N, 0);
    }
    void process(const int16_t* in, int16_t* out, int n, float strength) {
        if (strength <= 0.0f) { if (out != in) std::memcpy(out, in, (size_t)n * sizeof(int16_t)); return; }
        if (strength > 1.0f) strength = 1.0f;
        for (int i = 0; i < n; ++i) inQ.push_back((float)in[i]);
        while ((int)inQ.size() >= HOP) {
            float cur[HOP];
            for (int i = 0; i < HOP; ++i) { cur[i] = inQ[i]; }
            inQ.erase(inQ.begin(), inQ.begin() + HOP);
            process_block(cur, strength);
        }
        for (int i = 0; i < n; ++i) {
            float v = 0.0f;
            if (!outQ.empty()) { v = outQ.front(); outQ.pop_front(); }
            out[i] = clamp16(v);
        }
    }
private:
    void init() {
        for (int i = 0; i < N; ++i) {
            double h = 0.5 - 0.5 * std::cos(2.0 * PI * i / N);   // Hann
            win[i] = (float)std::sqrt(std::max(0.0, h));        // sqrt-Hann
        }
        reset();
    }
    void process_block(const float* cur, float strength) {
        for (int i = 0; i < HOP; ++i) {
            re[i] = win[i] * prev[i];
            im[i] = 0.0f;
            re[i + HOP] = win[i + HOP] * cur[i];
            im[i + HOP] = 0.0f;
        }
        fft(re, im, N, false);
        const float alpha = 0.6f + strength * 2.2f;
        for (int k = 0; k <= N / 2; ++k) {
            float mag = std::sqrt(re[k] * re[k] + im[k] * im[k]);
            if (frames < 3) {
                noise[k] = std::max(mag, noise[k] * 0.9f + 1.0f);
            } else if (mag < noise[k] * 1.6f) {
                noise[k] = 0.92f * noise[k] + 0.08f * mag;
            } else {
                noise[k] = 0.998f * noise[k] + 0.002f * mag;
            }
            float g = 1.0f - alpha * noise[k] / (mag + 1e-3f);
            if (g < 0.10f) g = 0.10f;
            if (g > 1.0f) g = 1.0f;
            float sm = gainSm[k];
            sm += (g - sm) * (g < sm ? 0.35f : 0.12f);          // 快速压噪, 慢速恢复
            gainSm[k] = sm;
            re[k] *= sm; im[k] *= sm;
            if (k > 0 && k < N / 2) {
                re[N - k] *= sm; im[N - k] *= sm;
            }
        }
        fft(re, im, N, true);
        for (int i = 0; i < HOP; ++i) {
            float y0 = re[i] * win[i];
            float y1 = re[i + HOP] * win[i + HOP];
            outQ.push_back(ola[i] + y0);
            ola[i] = y1;
        }
        std::memcpy(prev, cur, sizeof(float) * HOP);
        ++frames;
    }
    float win[N]{};
    float prev[HOP]{};
    float ola[HOP]{};
    float noise[N / 2 + 1]{};
    float gainSm[N / 2 + 1]{};
    std::vector<float> inQ;
    std::deque<float> outQ;
    std::vector<float> re, im;
    int frames = 0;
};

// 自动增益控制: 以 20ms 帧 RMS 逼近目标 RMS(限制 0.25x~4x, 慢放快收防抽吸), 静音不放大.
class Agc {
public:
    void reset() { gain = 1.0; }
    void process(int16_t* p, int n, double targetRms) {
        if (n <= 0) return;
        double sum = 0.0;
        for (int i = 0; i < n; ++i) { double v = p[i]; sum += v * v; }
        double rms = std::sqrt(sum / n);
        if (rms < 25.0) return;                 // 静音/极低底噪不抬升
        if (targetRms < 500.0) targetRms = 500.0;
        if (targetRms > 20000.0) targetRms = 20000.0;
        double want = targetRms / rms;
        if (want < 0.25) want = 0.25;
        if (want > 4.0) want = 4.0;
        double a = want < gain ? 0.25 : 0.05;
        gain += (want - gain) * a;
        if (gain < 0.2) gain = 0.2;
        if (gain > 4.0) gain = 4.0;
        for (int i = 0; i < n; ++i) p[i] = clamp16((double)p[i] * gain);
    }
    double current_gain() const { return gain; }
private:
    double gain = 1.0;
};

// 轻量回声消除: 播放输出写入参考环形缓冲; 采集侧 256 阶 NLMS 自适应抵消 + 残留回声抑制.
// 不是全双工高保真 AEC: 代价是 CPU 与双讲时可能压到人声(与设置项说明一致).
class EchoSuppressor {
public:
    static const int REF_N = 4800;   // 100ms 参考
    static const int TAPS = 256;     // 5.3ms 自适应滤波器
    EchoSuppressor() { reset(); }
    void reset() {
        std::memset(ref, 0, sizeof(ref));
        refPos = 0;
        std::memset(w, 0, sizeof(w));
        std::memset(hist, 0, sizeof(hist));
        histPos = 0;
        leak = 0.12;
        supGain = 1.0;
    }
    void write_ref(const int16_t* p, int n) {
        for (int i = 0; i < n; ++i) {
            ref[refPos] = (float)p[i];
            refPos = (refPos + 1) % REF_N;
        }
    }
    void process(int16_t* p, int n) {
        if (n <= 0) return;
        double refSum = 0.0;
        for (int i = 0; i < REF_N; ++i) refSum += (double)ref[i] * ref[i];
        double refRms = std::sqrt(refSum / REF_N);
        double micSum = 0.0;
        for (int i = 0; i < n; ++i) micSum += (double)p[i] * p[i];
        double micRms = std::sqrt(micSum / n);

        // NLMS 块处理: 用参考环形缓冲里对应本帧的采样作为参考
        double errSum = 0.0;
        int base = refPos - n;
        for (int i = 0; i < n; ++i) {
            int idx = base + i;
            while (idx < 0) idx += REF_N;
            float r = ref[idx % REF_N];
            hist[histPos] = r;
            histPos = (histPos + 1) % TAPS;
            // y = dot(w, hist 按时间正序)
            double y = 0.0, energy = 0.0;
            int hp = histPos;
            for (int k = 0; k < TAPS; ++k) {
                int hi = hp - TAPS + k;
                if (hi < 0) hi += TAPS;
                double hv = hist[hi];
                y += w[k] * hv;
                energy += hv * hv;
            }
            double x = (double)p[i];
            double e = x - y;
            if (energy > 1.0) {
                double mu = 0.35 * e / (energy + 20000.0);
                // 限制误差幅度防止发散
                if (e > 20000.0) e = 20000.0;
                if (e < -20000.0) e = -20000.0;
                double step = 0.35 * e / (energy + 20000.0);
                (void)mu;
                hp = histPos;
                for (int k = 0; k < TAPS; ++k) {
                    int hi = hp - TAPS + k;
                    if (hi < 0) hi += TAPS;
                    double nw = w[k] + step * hist[hi];
                    if (nw > 2.0) nw = 2.0;
                    if (nw < -2.0) nw = -2.0;
                    w[k] = (float)nw;
                }
            }
            double outv = x - y;
            errSum += outv * outv;
            p[i] = clamp16(outv);   // 先写回 NLMS 结果, 稍后统一乘抑制增益
        }
        double errRms = std::sqrt(errSum / n);
        // 残留回声抑制(外放时参考能量大且麦克风能量被回声占主导 -> 压低; 双讲/人声高于回声 -> 保持)
        if (refRms > 80.0) {
            double echoGate = refRms * std::max(0.05, leak) * 2.2;
            if (errRms < echoGate) {
                double target = errRms / (echoGate + 1.0);
                if (target < 0.10) target = 0.10;
                supGain += (target - supGain) * 0.25;
            } else {
                double lk = errRms / (refRms + 1.0);
                if (lk > 0.8) lk = 0.8;
                if (lk < 0.02) lk = 0.02;
                leak = 0.995 * leak + 0.005 * lk;
                supGain += (1.0 - supGain) * 0.30;
            }
        } else {
            supGain += (1.0 - supGain) * 0.20;
        }
        if (supGain < 0.08) supGain = 0.08;
        if (supGain > 1.0) supGain = 1.0;
        for (int i = 0; i < n; ++i) p[i] = clamp16((double)p[i] * supGain);
        (void)micRms;
    }
private:
    float ref[REF_N]{};
    int refPos = 0;
    float w[TAPS]{};
    float hist[TAPS]{};
    int histPos = 0;
    double leak = 0.12;
    double supGain = 1.0;
};

} // namespace voicedsp
