// 自适应通话码率(默认 0~48kbps 可调上下限): 发送码率在用户设定的 [min,max] 范围内连续自适应,
// 本端仍是 Opus 48kHz 媒体帧; 低码率下 Opus 内部走 SILK 模式.
// 默认从 20kbps 起步(若范围不含 20k 则取最近的边界), 允许 100bps 精度任意值, 由接收方向丢包率驱动:
//   单窗口 >=25%: 立即降 x0.5; 连续 2 窗口 >=10%: 降 x0.85;
//   连续 3 窗口 <=3%: 升 x1.15; 中间抖动保持; 样本 <25 帧忽略.
// 下限填 0 表示不设人为下限, 实际编码最低 6kbps(Opus 在 48k 采样率下的可用下限).
// 纯逻辑、无 Win32 依赖, 便于单元测试; 由客户端 audioMu 保护下调用.
#pragma once

namespace voiceq {

struct Config {
    static const int HARD_MIN_BPS = 6000;   // Opus 48k 可用下限
    static const int DEFAULT_MIN_BPS = 0;   // 用户设置: 0 = 不设下限(实际 6k)
    static const int MAX_BPS = 48000;
    static const int START_BPS = 20000;
    int min_bps = DEFAULT_MIN_BPS;          // 用户设置的下限(语义值 0~48000)
    int max_bps = MAX_BPS;                  // 用户设置的上限(语义值)
    int start_bps = START_BPS;
    int min_frames = 25;        // 单窗口最少样本帧(20ms/帧): 静音/无人说话窗口忽略
    double severe_loss = 0.25;  // 窗口丢包率 >= 25%: 立即降档
    double drop_loss = 0.10;    // 窗口丢包率 >= 10%: 拥塞
    double recover_loss = 0.03; // 窗口丢包率 <= 3%: 稳定
    int bad_windows = 2;        // 连续 2 个拥塞窗口(约 4s) 降一次
    int good_windows = 3;       // 连续 3 个稳定窗口(约 6s) 升一次
    double severe_factor = 0.50;
    double down_factor = 0.85;
    double up_factor = 1.15;
    int round_bps = 100;        // 量化步进(100bps); UI 滑块/输入按 0.1kbps 显示
};

class BitrateController {
public:
    explicit BitrateController(const Config& c = Config()) : cfg_(c) {
        normalize_range();
        bps_ = start_value();
    }
    void reset() { bps_ = start_value(); bad_ = 0; good_ = 0; }
    void reset_to(int bps) { bps_ = clamp_bps(bps); bad_ = 0; good_ = 0; }
    int bitrate() const { return bps_; }

    // 更新用户范围(语义值 kbps 转 bps 后传入): 0 下限按 6k 实际生效, 上限至少等于下限, 最大 48k
    void set_range(int min_bps, int max_bps) {
        cfg_.min_bps = min_bps;
        cfg_.max_bps = max_bps;
        normalize_range();
        bps_ = clamp_bps(bps_);
    }
    int user_min_bps() const { return cfg_.min_bps; }
    int user_max_bps() const { return cfg_.max_bps; }
    int effective_min() const { return eff_min_; }
    int effective_max() const { return eff_max_; }

    // 把任意 bps 夹到实际生效区间并按 round_bps 量化(手动输入/滑块也用它)
    int clamp_bps(int b) const {
        if (b < eff_min_) b = eff_min_;
        if (b > eff_max_) b = eff_max_;
        int r = cfg_.round_bps;
        if (r > 1) b = ((b + r / 2) / r) * r;
        if (b < eff_min_) b = eff_min_;
        if (b > eff_max_) b = eff_max_;
        return b;
    }
    // 输入一个统计窗口(约 2s)的丢包率与样本帧数; 返回已生效码率是否变化
    bool observe(double loss_ratio, int frames) {
        if (frames < cfg_.min_frames) return false;
        const int prev = bps_;
        if (loss_ratio >= cfg_.severe_loss) {
            bps_ = clamp_bps((int)(bps_ * cfg_.severe_factor + 0.5));
            bad_ = 0;
            good_ = 0;
        } else if (loss_ratio >= cfg_.drop_loss) {
            good_ = 0;
            if (++bad_ >= cfg_.bad_windows) { bps_ = clamp_bps((int)(bps_ * cfg_.down_factor + 0.5)); bad_ = 0; }
        } else if (loss_ratio <= cfg_.recover_loss) {
            bad_ = 0;
            if (++good_ >= cfg_.good_windows) { bps_ = clamp_bps((int)(bps_ * cfg_.up_factor + 0.5)); good_ = 0; }
        } else {
            bad_ = 0;   // 中间抖动区: 保持当前码率并清计数
            good_ = 0;
        }
        return bps_ != prev;
    }
private:
    void normalize_range() {
        if (cfg_.min_bps < 0) cfg_.min_bps = 0;
        if (cfg_.min_bps > Config::MAX_BPS) cfg_.min_bps = Config::MAX_BPS;
        if (cfg_.max_bps < 0) cfg_.max_bps = 0;
        if (cfg_.max_bps > Config::MAX_BPS) cfg_.max_bps = Config::MAX_BPS;
        // 下限语义 0 表示不设下限, 实际最低 6k; 其他值至少 6k
        int lo = cfg_.min_bps <= 0 ? Config::HARD_MIN_BPS : (cfg_.min_bps < Config::HARD_MIN_BPS ? Config::HARD_MIN_BPS : cfg_.min_bps);
        int hi = cfg_.max_bps < lo ? lo : cfg_.max_bps;
        if (hi > Config::MAX_BPS) hi = Config::MAX_BPS;
        if (lo > hi) lo = hi;
        eff_min_ = lo;
        eff_max_ = hi;
    }
    int start_value() const {
        int s = cfg_.start_bps;
        if (s < eff_min_) s = eff_min_;
        if (s > eff_max_) s = eff_max_;
        return clamp_bps(s);
    }
    Config cfg_;
    int eff_min_ = Config::HARD_MIN_BPS;
    int eff_max_ = Config::MAX_BPS;
    int bps_ = Config::START_BPS;
    int bad_ = 0;
    int good_ = 0;
};

} // namespace voiceq
