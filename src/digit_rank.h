// "像不像数字"排序特征：在一个文字框里找"最长一串连续的窄字"（数字窄、汉字方）。
// 逐条移植自服务器上的 digit_rank.py（glyph_runs / digit_priority），结果应与 Python 版一致。
// 只依赖 C++ 标准库。
#pragma once

#include <cfenv>
#include <cmath>
#include <cstdint>
#include <vector>

namespace DigitRank {

// OpenCV 的 Otsu 阈值（cv2.threshold(..., THRESH_OTSU) 的同一算法）
inline int OtsuThreshold(const std::vector<uint8_t>& g) {
    double hist[256] = {0};
    for (uint8_t v : g) hist[v] += 1;
    const double N = (double)g.size();
    double mu = 0;
    for (int i = 0; i < 256; ++i) { hist[i] /= N; mu += i * hist[i]; }
    double q1 = 0, mu1 = 0, max_sigma = 0;
    int max_val = 0;
    const double eps = 1.1920928955078125e-07;   // FLT_EPSILON
    for (int i = 0; i < 256; ++i) {
        double p_i = hist[i], q2, mu2, sigma;
        mu1 *= q1;
        q1 += p_i;
        q2 = 1. - q1;
        if (std::min(q1, q2) < eps || std::max(q1, q2) > 1. - eps) continue;
        mu1 = (mu1 + i * p_i) / q1;
        mu2 = (mu - q1 * mu1) / q2;
        sigma = q1 * q2 * (mu1 - mu2) * (mu1 - mu2);
        if (sigma > max_sigma) { max_sigma = sigma; max_val = i; }
    }
    return max_val;
}

// 框比 scale_h 高 2 倍以上时，按整数倍 f = h / scale_h 做块平均缩小（和 Python digit_rank.downsample 一致）
inline void Downsample(std::vector<uint8_t>& g, int& w, int& h, int scale_h) {
    const int f = scale_h > 0 ? h / scale_h : 1;
    if (f < 2) return;
    const int nh = h / f, nw = w / f, ff = f * f;
    std::vector<uint8_t> o((size_t)nh * nw);
    for (int y = 0; y < nh; ++y)
        for (int x = 0; x < nw; ++x) {
            int s = 0;
            for (int dy = 0; dy < f; ++dy) {
                const uint8_t* p = g.data() + (size_t)(y * f + dy) * w + x * f;
                for (int dx = 0; dx < f; ++dx) s += p[dx];
            }
            o[(size_t)y * nw + x] = (uint8_t)((s + ff / 2) / ff);
        }
    g.swap(o);
    w = nw;
    h = nh;
}

// gray：框内的灰度图（w×h，行优先）。返回最长一串连续窄字的个数。
inline int GlyphRun(const std::vector<uint8_t>& gray, int w, int h) {
    if (w < 5 || h < 5) return 0;   // 对应 Python 里 x1 - x0 < 4 或 y1 - y0 < 4（含边界）
    const int t = OtsuThreshold(gray);
    std::vector<uint8_t> ink(gray.size());
    size_t n_ink = 0;
    for (size_t i = 0; i < gray.size(); ++i) { ink[i] = gray[i] <= t; n_ink += ink[i]; }
    if ((double)n_ink / gray.size() > 0.5)   // 字比背景多 → 极性反了（浅色字、深色底）
        for (auto& v : ink) v = !v;
    // 字的实际高度：用有墨迹的行估计
    const double row_min = std::max(1.0, 0.02 * w);
    int r0 = -1, r1 = -1, n_on = 0;
    for (int y = 0; y < h; ++y) {
        int s = 0;
        for (int x = 0; x < w; ++x) s += ink[(size_t)y * w + x];
        if (s > row_min) { if (r0 < 0) r0 = y; r1 = y; ++n_on; }
    }
    if (n_on < 3) return 0;
    const int th = r1 - r0 + 1;
    // 竖直投影切字块
    std::vector<uint8_t> col(w, 0);
    for (int y = r0; y <= r1; ++y)
        for (int x = 0; x < w; ++x) col[x] |= ink[(size_t)y * w + x];
    int run = 0, best = 0, last_end = -1;
    for (int x = 0; x <= w;) {
        if (x == w || !col[x]) { ++x; continue; }
        const int s = x;
        while (x < w && col[x]) ++x;
        const int e = x;
        int top = -1, bot = -1;   // 字块的竖直范围
        for (int y = r0; y <= r1; ++y) {
            bool any = false;
            for (int xx = s; xx < e && !any; ++xx) any = ink[(size_t)y * w + xx];
            if (any) { if (top < 0) top = y; bot = y; }
        }
        const int bh = top < 0 ? 0 : bot - top + 1;
        const double w_r = (double)(e - s) / th, h_r = (double)bh / th;
        if (h_r < 0.35) continue;   // 很矮的字块（横杠、点）：当分隔符，不计数也不打断
        const double gap = last_end >= 0 ? (double)(s - last_end) / th : 0.0;
        const bool narrow = w_r >= 0.12 && w_r <= 0.75;
        if (narrow && (run == 0 || gap < 0.9)) run += 1;
        else if (narrow) run = 1;
        else if (w_r >= 1.1) {   // 很宽的字块可能是几个粘在一起的数字
            const int k = (int)std::nearbyint(w_r / 0.55);   // 和 Python round 一样，0.5 时取偶数
            run = (run && gap < 0.9) ? run + k : k;
        } else run = 0;
        best = std::max(best, run);
        last_end = e;
    }
    return best;
}

// 连续窄字数越接近 11 越先识别；数越小越先
inline double Priority(int run) {
    if (run >= 9 && run <= 14) return std::abs(run - 11) * 0.1;
    if (run >= 15) return 1 + (run - 14) * 0.05;
    if (run >= 6) return 2 + (9 - run) * 0.1;
    return 3 + (6 - run) * 0.1;
}

}  // namespace DigitRank
