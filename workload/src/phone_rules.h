// 号码提取规则：手机号部分逐条移植自服务器上的 phoneocr/extractor.py（PhoneExtractor，strict=True，min_score=0.3），
// 座机和 400/800 移植自 ppocr_ohos/phone_rules_ext.py（FullExtractor）。结果应与 Python 版一致。只依赖 C++ 标准库。
//
//   PhoneRules::ExtractText("联系电话：138-0013-8000")     -> 单行
//   PhoneRules::ExtractLines(texts, confs)                 -> 多行（按阅读顺序），含跨行拼接
//
// 流程：全角转半角 → 拆开"号码+24小时" → 易错字符纠正（O→0、l→1）→ 匹配（允许分隔符、+86）
// → 排除长数字串的子串 → 号段白名单 → 上下文打分 → 跨行合并；另支持打码号码 138****8000。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <vector>

namespace PhoneRules {

using U32 = std::u32string;

struct Match {
    std::string number;   // 11 位号码；打码号码为 138****8000
    std::string carrier;
    double score = 0;
    int line_index = 0;
    bool masked = false;
    int corrections = 0;
    std::string kind = "mobile";   // mobile / landline / service（400/800）/ idcard / bankcard（银行卡）/ bankacct（对公账号）；银行卡的 carrier = 卡组织 + 银行名
};

// ------------------------------- UTF-8 <-> UTF-32 -------------------------------
inline U32 Decode(const std::string& s) {
    U32 o;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        char32_t cp;
        int n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c >> 5) == 6) { cp = c & 0x1F; n = 2; }
        else if ((c >> 4) == 14) { cp = c & 0x0F; n = 3; }
        else if ((c >> 3) == 30) { cp = c & 0x07; n = 4; }
        else { ++i; continue; }
        if (i + n > s.size()) break;
        for (int k = 1; k < n; ++k) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3F);
        o.push_back(cp);
        i += n;
    }
    return o;
}

inline std::string Encode(const U32& s) {
    std::string o;
    for (char32_t c : s) {
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | (c >> 6)); o += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { o += (char)(0xE0 | (c >> 12)); o += (char)(0x80 | ((c >> 6) & 0x3F)); o += (char)(0x80 | (c & 0x3F)); }
        else { o += (char)(0xF0 | (c >> 18)); o += (char)(0x80 | ((c >> 12) & 0x3F)); o += (char)(0x80 | ((c >> 6) & 0x3F)); o += (char)(0x80 | (c & 0x3F)); }
    }
    return o;
}

// ------------------------------- 字符类 -------------------------------
inline bool IsDigit(char32_t c) { return c >= U'0' && c <= U'9'; }

inline bool IsSpace(char32_t c) {   // 对应 Python re 的 \s（Unicode）
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
           c == 0x205F || c == 0x3000;
}

inline bool IsSep(char32_t c) {     // SEP = [\s\-‐‑–—_.·•/]
    return IsSpace(c) || c == U'-' || c == 0x2010 || c == 0x2011 || c == 0x2013 || c == 0x2014 || c == U'_' ||
           c == U'.' || c == 0x00B7 || c == 0x2022 || c == U'/';
}

inline bool IsMask(char32_t c) { return c == U'*' || c == 0xFF0A || c == U'x' || c == U'X' || c == 0x00D7; }

inline bool IsAsciiAlpha(char32_t c) { return (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z'); }

inline char32_t Confusable(char32_t c) {   // 返回 0 表示不是易错字符
    switch (c) {
        case U'O': case U'o': case U'D': case U'Q': case 0x3007: return U'0';
        case U'I': case U'l': case U'|': case U'!': case U'i': return U'1';
        case U'Z': case U'z': return U'2';
        case U'S': case U's': return U'5';
        case U'G': case U'b': return U'6';
        case U'T': return U'7';
        case U'B': return U'8';
        case U'g': case U'q': return U'9';
        default: return 0;
    }
}

inline bool IsDigitish(char32_t c) {   // _DIGITISH 的字符类：[0-9A-Za-z|!〇*＊×+SEP]
    return IsDigit(c) || IsAsciiAlpha(c) || c == U'|' || c == U'!' || c == 0x3007 || c == U'*' || c == 0xFF0A ||
           c == 0x00D7 || c == U'+' || IsSep(c);
}

// ------------------------------- 号段与关键词 -------------------------------
inline const std::unordered_map<std::string, std::string>& PrefixTable() {
    static const std::unordered_map<std::string, std::string> t = [] {
        std::unordered_map<std::string, std::string> m;
        for (const char* p : {"134", "135", "136", "137", "138", "139", "150", "151", "152", "157", "158", "159", "172",
                              "178", "182", "183", "184", "187", "188", "195", "197", "198"}) m[p] = "移动";
        for (const char* p : {"130", "131", "132", "155", "156", "166", "175", "176", "185", "186", "196"}) m[p] = "联通";
        for (const char* p : {"133", "153", "173", "177", "180", "181", "189", "190", "191", "193", "199"}) m[p] = "电信";
        m["192"] = "广电";
        for (const char* p : {"162", "165", "167", "170", "171"}) m[p] = "虚拟运营商";
        for (const char* p : {"145", "146", "147", "148", "149"}) m[p] = "上网卡/物联网";
        m["174"] = "卫星";
        return m;
    }();
    return t;
}

inline const std::vector<U32>& PositiveWords() {
    static const std::vector<U32> w = [] {
        std::vector<U32> v;
        for (const char* s : {"电话", "手机", "联系", "热线", "咨询", "客服", "座机", "来电", "微信", "tel", "Tel", "TEL",
                              "phone", "Phone", "mobile", "Mobile", "☎", "📞", "📱", "致电", "拨打", "订餐", "预约"})
            v.push_back(Decode(s));
        return v;
    }();
    return w;
}

inline const std::vector<U32>& NegativeWords() {
    static const std::vector<U32> w = [] {
        std::vector<U32> v;
        for (const char* s : {"订单", "单号", "身份证", "卡号", "账号", "快递", "运单", "编号", "流水", "条码", "批号",
                              "序列号", "QQ", "qq"})
            v.push_back(Decode(s));
        return v;
    }();
    return w;
}

// ------------------------------- 预处理 -------------------------------
inline U32 ToHalfwidth(const U32& t) {
    U32 o = t;
    for (auto& c : o) {
        if (c == 0x3000) c = 0x20;
        else if (c >= 0xFF01 && c <= 0xFF5E) c -= 0xFEE0;
    }
    return o;
}

// 号码后紧跟"24小时"时 OCR 常吞掉空格（138-0013-800024小时）：前面数字够 11 位就在 24 前补空格
inline U32 SplitTimeSuffix(const U32& t) {
    static const U32 xiaoshi = U"小时";
    auto suffix_at = [&](size_t p) {   // (?=\s*(?:小时|时|[hH](?![a-zA-Z])))
        while (p < t.size() && IsSpace(t[p])) ++p;
        if (p >= t.size()) return false;
        if (t.compare(p, 2, xiaoshi) == 0 || t[p] == U'时') return true;
        if (t[p] == U'h' || t[p] == U'H') return !(p + 1 < t.size() && IsAsciiAlpha(t[p + 1]));
        return false;
    };
    std::vector<size_t> starts;
    for (size_t i = 0; i < t.size();) {
        if (!IsDigit(t[i])) { ++i; continue; }
        size_t len = 0;
        if (i + 1 < t.size() && IsDigit(t[i + 1]) && suffix_at(i + 2)) len = 2;
        else if (suffix_at(i + 1)) len = 1;
        if (len) { starts.push_back(i); i += len; }
        else ++i;
    }
    U32 o;
    size_t last = 0;
    for (size_t st : starts) {
        size_t j = st;
        int digits = 0;
        while (j > 0 && (IsDigit(t[j - 1]) || IsSep(t[j - 1]))) { --j; digits += IsDigit(t[j]); }
        if (digits >= 11) {
            o += t.substr(last, st - last);
            o += U' ';
            last = st;
        }
    }
    o += t.substr(last);
    return o;
}

// 只在数字占多数（≥7 个数字、可疑字母 ≤2 个）的片段里把易错字母换回数字
inline U32 FixConfusables(const U32& t) {
    U32 o = t;
    for (size_t i = 0; i < t.size();) {
        if (!IsDigitish(t[i])) { ++i; continue; }
        size_t j = i;
        while (j < t.size() && IsDigitish(t[j])) ++j;
        if (j - i >= 7) {
            int digits = 0, letters = 0;
            for (size_t k = i; k < j; ++k) { digits += IsDigit(t[k]); letters += Confusable(t[k]) != 0; }
            if (digits >= 7 && letters > 0 && letters <= 2)
                for (size_t k = i; k < j; ++k)
                    if (char32_t r = Confusable(t[k])) o[k] = r;
        }
        i = j;
    }
    return o;
}

// ------------------------------- 匹配 -------------------------------
struct Span {
    size_t start = 0, end = 0;
    std::string number;   // 11 位数字，或打码号码 138****8000
    int runs = 0;         // 匹配片段里有几段连续数字
};

inline size_t SkipSep(const U32& t, size_t p) {
    while (p < t.size() && IsSep(t[p])) ++p;
    return p;
}

// _PHONE_RE：(?<![0-9])(?:(?:\+|00)?86 SEP*)? 1 SEP* [3-9] SEP* \d SEP* (\d SEP*){3}\d SEP* (\d SEP*){3}\d (?![0-9])
inline bool CoreAt(const U32& t, size_t p, Span& m) {
    std::string num;
    for (int k = 0; k < 11; ++k) {
        if (k) p = SkipSep(t, p);
        if (p >= t.size()) return false;
        char32_t c = t[p];
        if (k == 0 && c != U'1') return false;
        if (k == 1 && !(c >= U'3' && c <= U'9')) return false;
        if (!IsDigit(c)) return false;
        num += (char)c;
        ++p;
    }
    if (p < t.size() && IsDigit(t[p])) return false;
    m.end = p;
    m.number = num;
    return true;
}

inline std::vector<Span> FindPhoneSpans(const U32& t) {
    std::vector<Span> out;
    for (size_t s = 0; s < t.size();) {
        if (s > 0 && IsDigit(t[s - 1])) { ++s; continue; }
        Span m;
        m.start = s;
        bool ok = false;
        // 按正则的回溯顺序依次尝试：+86 / 0086 / 86 / 不带前缀
        for (int opt = 0; opt < 4 && !ok; ++opt) {
            size_t p = s;
            if (opt == 0) { if (!(p < t.size() && t[p] == U'+')) continue; ++p; }
            if (opt == 1) { if (!(p + 1 < t.size() && t[p] == U'0' && t[p + 1] == U'0')) continue; p += 2; }
            if (opt <= 2) {
                if (!(p + 1 < t.size() && t[p] == U'8' && t[p + 1] == U'6')) continue;
                p = SkipSep(t, p + 2);
            }
            ok = CoreAt(t, p, m);
        }
        if (!ok) { ++s; continue; }
        bool in = false;
        for (size_t k = m.start; k < m.end; ++k) {
            if (IsDigit(t[k]) && !in) { ++m.runs; in = true; }
            else if (!IsDigit(t[k])) in = false;
        }
        out.push_back(m);
        s = m.end;
    }
    return out;
}

// _MASKED_RE：(?<![0-9])(1[3-9]\d) SEP* (MASK SEP*){4} SEP* (\d{4}) (?![0-9])
inline std::vector<Span> FindMaskedSpans(const U32& t) {
    std::vector<Span> out;
    for (size_t s = 0; s + 2 < t.size();) {
        if ((s > 0 && IsDigit(t[s - 1])) || t[s] != U'1' || !(t[s + 1] >= U'3' && t[s + 1] <= U'9') ||
            !IsDigit(t[s + 2])) { ++s; continue; }
        size_t p = SkipSep(t, s + 3);
        bool ok = true;
        for (int k = 0; k < 4 && ok; ++k) {
            if (p < t.size() && IsMask(t[p])) p = SkipSep(t, p + 1);
            else ok = false;
        }
        std::string tail;
        for (int k = 0; k < 4 && ok; ++k) {
            if (p < t.size() && IsDigit(t[p])) tail += (char)t[p++];
            else ok = false;
        }
        if (ok && p < t.size() && IsDigit(t[p])) ok = false;
        if (!ok) { ++s; continue; }
        Span m;
        m.start = s;
        m.end = p;
        m.number = std::string{(char)t[s], (char)t[s + 1], (char)t[s + 2]} + "****" + tail;
        out.push_back(m);
        s = p;
    }
    return out;
}

// 表单里逐格填写的长编号（3 7 0 2 8 1 1 9 6 ...）：匹配被拆成 5 段以上且隔着分隔符还挨着数字
inline bool InsideLongerDigits(const U32& t, const Span& m) {
    if (m.runs <= 4) return false;
    long i = (long)m.start - 1;
    while (i >= 0 && IsSep(t[(size_t)i])) --i;
    size_t j = m.end;
    while (j < t.size() && IsSep(t[j])) ++j;
    return (i >= 0 && IsDigit(t[(size_t)i]) && i < (long)m.start - 1) ||
           (j < t.size() && IsDigit(t[j]) && j > m.end);
}

// ------------------------------- 打分 -------------------------------
inline bool Contains(const U32& s, const U32& w) { return s.find(w) != U32::npos; }

inline double ContextDelta(const U32& t, size_t start, size_t end) {
    size_t a = start > 20 ? start - 20 : 0;
    U32 window = t.substr(a, start - a) + U" " + t.substr(end, 6);
    double d = 0;
    for (const auto& w : PositiveWords()) if (Contains(window, w)) { d += 0.15; break; }
    for (const auto& w : NegativeWords()) if (Contains(window, w)) { d -= 0.5; break; }
    return d;
}

inline bool Score(const std::string& prefix, int corrections, double conf, double ctx, double& s, std::string& carrier) {
    auto it = PrefixTable().find(prefix);
    if (it == PrefixTable().end()) return false;   // strict 模式：号段不在白名单直接丢弃
    carrier = it->second;
    double base = 0.75;
    if (carrier == "上网卡/物联网" || carrier == "卫星") base -= 0.15;
    s = base + ctx - 0.12 * corrections;
    s *= 0.6 + 0.4 * conf;
    s = std::max(0.0, std::min(1.0, s));
    return true;
}

inline double Round3(double x) {   // 和 Python round(x, 3) 一致：按 x 的精确二进制值四舍五入
    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", x);
    return strtod(buf, nullptr);
}


// ------------------------------- 座机、400/800（照搬服务器 phone_rules_ext.py） -------------------------------
inline bool StartsWith(const U32& t, size_t p, const U32& w) { return p + w.size() <= t.size() && t.compare(p, w.size(), w) == 0; }

// 号码后面的分机号：-8001 / 转8001 / 分机:8001 / ext 8001。返回 true 时 ext、end 有效
inline bool ScanExtension(const U32& t, size_t p, std::string& ext, size_t& end) {
    const size_t n = t.size();
    auto digits_at = [&](size_t q, std::string& d, size_t& e) {
        d.clear();
        while (q < n && IsDigit(t[q]) && d.size() < 6) d += (char)t[q++];
        e = q;
        return d.size() >= 1 && d.size() <= 5 && !(q < n && IsDigit(t[q]));
    };
    std::string d;
    size_t e;
    if (p < n && t[p] == U'-' && digits_at(p + 1, d, e)) { ext = d; end = e; return true; }
    size_t q = p;
    while (q < n && IsSpace(t[q])) ++q;
    static const std::vector<U32> markers = {U"分机", U"转", U"ext.", U"ext", U"EXT.", U"EXT", U"Ext.", U"Ext", U"x", U"X", U"#"};
    for (const auto& mk : markers) {
        if (!StartsWith(t, q, mk)) continue;
        size_t r = q + mk.size();
        while (r < n && (IsSpace(t[r]) || t[r] == U':' || t[r] == 0xFF1A)) ++r;
        if (digits_at(r, d, e)) { ext = d; end = e; return true; }
        break;
    }
    return false;
}

struct OtherHit {
    std::string number;   // 0793-5762000[转8001] 或 400-123-4567[转2]
    std::string kind;
    size_t end = 0;
    double base = 0;
};

// 带区号的座机：0793-5762000、(010)12345678、+86-10-12345678
inline bool ScanLandline(const U32& t, size_t s, OtherHit& h) {
    const size_t n = t.size();
    if (s > 0 && IsDigit(t[s - 1])) return false;
    size_t p = s;
    bool intl = false;
    if (StartsWith(t, p, U"+86")) { p += 3; intl = true; }
    else if (StartsWith(t, p, U"0086")) { p += 4; intl = true; }
    else if (StartsWith(t, p, U"86") && p + 2 < n && (IsSep(t[p + 2]) || t[p + 2] == U'(')) { p += 2; intl = true; }
    if (intl) while (p < n && IsSep(t[p])) ++p;
    bool paren = false;
    if (p < n && t[p] == U'(') { paren = true; ++p; while (p < n && IsSpace(t[p])) ++p; }
    const bool zero = p < n && t[p] == U'0';
    if (zero) ++p;
    else if (!intl) return false;
    size_t blen;
    if (StartsWith(t, p, U"10")) blen = 2;
    else if (p + 1 < n && t[p] == U'2' && IsDigit(t[p + 1])) blen = 2;
    else if (p + 2 < n && t[p] >= U'3' && t[p] <= U'9' && IsDigit(t[p + 1]) && IsDigit(t[p + 2])) blen = 3;
    else return false;
    std::string area = "0";
    for (size_t k = 0; k < blen; ++k) area += (char)t[p + k];
    p += blen;
    if (p < n && IsDigit(t[p]) && paren) return false;   // 括号里的区号必须正好是这么长
    const size_t q0 = p;
    while (p < n && IsSpace(t[p])) ++p;
    bool has_sep = intl || paren;
    if (paren) {
        if (p < n && t[p] == U')') ++p;
        else return false;
    } else if (p < n && t[p] == U')') {   // OCR 漏掉了左括号：0793)5762000
        ++p;
        has_sep = true;
    }
    while (p < n && IsSep(t[p])) ++p;
    has_sep = has_sep || p > q0;
    if (!(p < n && t[p] >= U'2' && t[p] <= U'9')) return false;
    std::vector<size_t> pos;
    std::string digits;
    for (size_t r = p; r < n && digits.size() < 8;) {
        if (IsDigit(t[r])) { digits += (char)t[r]; pos.push_back(r + 1); ++r; }
        else if (IsSep(t[r]) && r + 1 < n && IsDigit(t[r + 1]) && !digits.empty()) ++r;
        else break;
    }
    for (size_t k : {8u, 7u}) {   // 先试 8 位，不行再退回 7 位（多出的可能是分机）
        if (digits.size() < k) continue;
        size_t e = pos[k - 1];
        if (e < n && IsDigit(t[e])) continue;
        std::string ext;
        size_t e2 = e;
        if (!ScanExtension(t, e, ext, e2)) e2 = e;
        h.number = area + "-" + digits.substr(0, k) + (ext.empty() ? "" : "转" + ext);
        h.kind = "landline";
        h.end = e2;
        h.base = has_sep ? 0.6 : 0.5;
        return true;
    }
    return false;
}

// 400/800 号码：400-123-4567
inline bool ScanService(const U32& t, size_t s, OtherHit& h) {
    const size_t n = t.size();
    if ((s > 0 && IsDigit(t[s - 1])) || !(StartsWith(t, s, U"400") || StartsWith(t, s, U"800"))) return false;
    std::string d = {(char)t[s], (char)t[s + 1], (char)t[s + 2]};
    size_t p = s + 3;
    while (d.size() < 10) {
        while (p < n && IsSep(t[p])) ++p;
        if (p < n && IsDigit(t[p])) d += (char)t[p++];
        else return false;
    }
    if (p < n && IsDigit(t[p])) return false;
    std::string ext;
    size_t e = p;
    if (!ScanExtension(t, p, ext, e)) e = p;
    h.number = d.substr(0, 3) + "-" + d.substr(3, 3) + "-" + d.substr(6) + (ext.empty() ? "" : "转" + ext);
    h.kind = "service";
    h.end = e;
    h.base = 0.7;
    return true;
}

// ------------------------------- 身份证号（18 位，最后一位可以是 X） -------------------------------
// 校验三项：省级代码、出生日期、第 18 位校验码（GB 11643）。随便 17 个数字碰巧通过三项的概率约 0.1%。
// 也认打码的号码：110101********1234。15 位老号码（2013 年起停用）不认。
inline bool g_idcard = true;   // false = 不识别身份证号（main.cpp 第 14 个参数）

inline bool IdProvinceOk(int p) {
    static const int ok[] = {11, 12, 13, 14, 15, 21, 22, 23, 31, 32, 33, 34, 35, 36, 37, 41, 42, 43, 44, 45, 46,
                             50, 51, 52, 53, 54, 61, 62, 63, 64, 65, 71, 81, 82, 83, 91};
    for (int v : ok)
        if (v == p) return true;
    return false;
}

inline int ThisYear() {
    std::time_t now = std::time(nullptr);
    std::tm* tm = std::localtime(&now);
    return tm ? tm->tm_year + 1900 : 2026;
}

inline bool IdDateOk(const std::string& d8) {   // YYYYMMDD
    const int y = std::atoi(d8.substr(0, 4).c_str()), m = std::atoi(d8.substr(4, 2).c_str()),
              d = std::atoi(d8.substr(6, 2).c_str());
    if (y < 1900 || y > ThisYear() || m < 1 || m > 12 || d < 1) return false;
    static const int dm[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return d <= dm[m - 1] + (m == 2 && leap ? 1 : 0);
}

inline char IdCheckChar(const std::string& d17) {
    static const int w[17] = {7, 9, 10, 5, 8, 4, 2, 1, 6, 3, 7, 9, 10, 5, 8, 4, 2};
    int s = 0;
    for (int i = 0; i < 17; ++i) s += (d17[i] - '0') * w[i];
    return "10X98765432"[s % 11];
}

// 第 18 位上可能被认成的 X：X、x、×、西里尔字母 Х/х，以及识别网络的"其他"类 □（字表里没有 X 时会输出它）
inline bool IsIdX(char32_t c) {
    return c == U'X' || c == U'x' || c == 0x00D7 || c == 0x0425 || c == 0x0445 || c == 0x25A1;
}

inline bool IsIdSep(char32_t c) { return c == U' ' || c == U'-'; }

struct IdHit {
    std::string number;   // 18 位，最后一位是数字或 X；打码时中间是 *
    size_t start = 0, end = 0;
    bool masked = false;
    bool bad = false;     // 校验码不对（只在 relax 时出现；调用方要求旁边有身份证关键词）
};

// 从 s 开始读一个身份证号：数字之间最多 17 处空格或 -（6-8-4 分组、方格表单逐位空格）。读不出返回 false
// relax=true：省份和出生日期都对、只有校验码不对的也返回（h.bad = true）
inline bool ScanIdCard(const U32& t, size_t s, IdHit& h, bool relax = false) {
    const size_t n = t.size();
    if (s >= n || !IsDigit(t[s]) || (s > 0 && (IsDigit(t[s - 1]) || IsMask(t[s - 1])))) return false;
    std::string body;   // 前 17 位：数字或 *
    size_t p = s;
    int seps = 0, masks = 0;
    while (p < n && body.size() < 17) {
        if (IsDigit(t[p])) { body += (char)t[p]; ++p; continue; }
        if (IsMask(t[p]) && body.size() >= 2) { body += '*'; ++masks; ++p; continue; }
        if (IsIdSep(t[p]) && !body.empty() && seps < 17 && p + 1 < n && (IsDigit(t[p + 1]) || IsMask(t[p + 1]))) {
            ++seps; ++p; continue;
        }
        break;
    }
    if (body.size() != 17) return false;
    if (p < n && IsIdSep(t[p]) && seps < 17 && p + 1 < n && (IsDigit(t[p + 1]) || IsIdX(t[p + 1]))) ++p;
    if (p >= n) return false;
    char last;
    if (IsDigit(t[p])) last = (char)t[p];
    else if (IsIdX(t[p])) last = 'X';
    else if ((t[p] == 0x3002 || t[p] == U'.' || t[p] == U'o' || t[p] == U'O') && masks == 0 && IdCheckChar(body) == '0')
        last = '0';   // 末位 0 被认成句号或字母 o：只有按前 17 位算出的校验码正好是 0 才这样认
    else return false;
    ++p;
    if (p < n && (IsDigit(t[p]) || IsMask(t[p]) || (t[p] != 0x25A1 && IsAsciiAlpha(t[p])))) return false;   // 后面还连着数字或字母
    if (!IdProvinceOk((body[0] - '0') * 10 + (body[1] - '0'))) return false;
    if (masks == 0) {
        if (!IdDateOk(body.substr(6, 8))) return false;
        if (IdCheckChar(body) != last) {   // 校验码不对（含 □ 但应为数字的情况）
            if (!relax) return false;
            h.bad = true;
        }
    } else {
        if (masks < 4) return false;                   // 打码至少 4 位，防止把认错的字当成打码
        const size_t first = body.find('*'), lastm = body.rfind('*');
        if (body.find_first_not_of('*', first) <= lastm) return false;   // * 必须连成一段
        if (t[p - 1] == 0x25A1) return false;
    }
    h.number = body + last;
    h.start = s;
    h.end = p;
    h.masked = masks > 0;
    return true;
}

inline std::vector<IdHit> FindIdCards(const U32& t, bool relax = false) {
    std::vector<IdHit> out;
    for (size_t s = 0; s < t.size();) {
        IdHit h;
        if (ScanIdCard(t, s, h, relax)) { out.push_back(h); s = h.end; }
        else ++s;
    }
    return out;
}

// * 个数不标准的打码号码（371229*******9470）：前 2~6 位数字 + 4~14 个 * + 后 1~4 位（末位可为 X），
// 总长 15~21 且不等于 18，补齐成 18 位。调用方还要求旁边有身份证关键词。等价于 Python 的
// (?<![0-9*＊])(\d{2,6})([*＊]{4,14})(\d{0,3}[0-9Xx×])(?![0-9A-Za-z*＊])
inline std::vector<IdHit> FindMaskedIds(const U32& t) {
    std::vector<IdHit> out;
    const size_t n = t.size();
    auto star = [](char32_t c) { return c == U'*' || c == 0xFF0A; };
    for (size_t s = 0; s < n;) {
        if (!IsDigit(t[s]) || (s > 0 && (IsDigit(t[s - 1]) || star(t[s - 1])))) { ++s; continue; }
        size_t p = s;
        while (p < n && IsDigit(t[p])) ++p;
        const size_t na = p - s, s1 = p;
        while (p < n && star(t[p])) ++p;
        const size_t ns = p - s1, s2 = p;
        while (p < n && IsDigit(t[p])) ++p;
        size_t nb = p - s2;
        bool x_end = false;
        if (nb <= 3 && p < n && (t[p] == U'X' || t[p] == U'x' || t[p] == 0x00D7)) { x_end = true; ++p; }
        const size_t L = na + ns + nb + (x_end ? 1 : 0);
        const bool tail_ok = p >= n || !(IsDigit(t[p]) || IsAsciiAlpha(t[p]) || star(t[p]));
        const size_t last_len = nb + (x_end ? 1 : 0);
        if (na < 2 || na > 6 || ns < 4 || ns > 14 || last_len < 1 || nb > 4 || !tail_ok || L == 18 || L < 15 || L > 21 ||
            18 - na - last_len < 4 || !IdProvinceOk((t[s] - U'0') * 10 + (t[s + 1] - U'0'))) { ++s; continue; }
        IdHit h;
        for (size_t k = s; k < s1; ++k) h.number += (char)t[k];
        h.number += std::string(18 - na - last_len, '*');
        for (size_t k = s2; k < s2 + nb; ++k) h.number += (char)t[k];
        if (x_end) h.number += 'X';
        h.start = s; h.end = p; h.masked = true;
        out.push_back(h);
        s = p;
    }
    return out;
}

inline double IdContextDelta(const U32& t, size_t start, size_t end) {
    static const std::vector<U32> w = [] {
        std::vector<U32> v;
        for (const char* x : {"身份证", "身份号码", "证件号", "证号", "公民身份", "ID", "id"}) v.push_back(Decode(x));
        return v;
    }();
    const size_t a = start > 12 ? start - 12 : 0, b = std::min(t.size(), end + 4);
    const U32 win = t.substr(a, b - a);
    for (const U32& x : w)
        if (win.find(x) != U32::npos) return 0.1;
    return 0.0;
}

// ------------------------------- 银行卡号 / 对公账号（和 phone_rules_ext.py 的 find_bank 逐行对应） -------------------------------
// 个人银行卡：15~19 位，前缀属于卡组织（62/60 银联、4 Visa、51-55/2221-2720 万事达、3528-3589 JCB、34/37 运通），
//   最后一位是 Luhn 校验位。Luhn 通过 = 认；不通过只在旁边有"卡号/银行"等词、且是银联时才认（部分老银联卡不符合 Luhn）。
//   也认打码卡号 6222 **** **** 1234（前面至少 4 位、后面至少 4 位数字，中间至少 4 个 *，旁边要有关键词）。
// 对公账号：各银行规则不同、没有统一校验位，12~25 位，只在旁边有"账号/开户/银行名"时才认（kind = bankacct）。
inline bool g_bankcard = true;   // false = 不识别银行卡号（main.cpp 第 15 个参数）

inline bool LuhnOk(const std::string& d) {
    int tot = 0;
    for (size_t i = 0; i < d.size(); ++i) {
        int k = d[d.size() - 1 - i] - '0';
        if (i % 2 == 1) { k *= 2; if (k > 9) k -= 9; }
        tot += k;
    }
    return tot % 10 == 0;
}

inline std::string CardNetwork(const std::string& d) {   // 认不出返回空串
    const size_t n = d.size();
    const int p2 = std::atoi(d.substr(0, 2).c_str()), p4 = std::atoi(d.substr(0, 4).c_str());
    if ((p2 == 62 || p2 == 60) && n >= 16 && n <= 19) return "银联";
    if (d[0] == '4' && (n == 16 || n == 19)) return "Visa";
    if (((p2 >= 51 && p2 <= 55) || (p4 >= 2221 && p4 <= 2720)) && n == 16) return "万事达";
    if (p4 >= 3528 && p4 <= 3589 && n >= 16 && n <= 19) return "JCB";
    if ((p2 == 34 || p2 == 37) && n == 15) return "运通";
    return "";
}

inline std::vector<U32> MakeWords(std::initializer_list<const char*> xs) {
    std::vector<U32> v;
    for (const char* x : xs) v.push_back(Decode(x));
    return v;
}

inline const std::vector<U32>& WordList(int which) {
    static const std::vector<U32> lists[3] = {
        MakeWords({"卡号", "银行卡", "借记卡", "信用卡", "储蓄卡", "账号", "帐号", "账户", "帐户", "开户", "银行", "收款",
                   "转账", "汇款", "银联", "card", "Card", "CARD"}),
        MakeWords({"账号", "帐号", "账户", "帐户", "开户", "对公", "收款"}),
        MakeWords({"工商银行", "农业银行", "中国银行", "建设银行", "交通银行", "邮政储蓄", "邮储银行", "招商银行", "浦发银行",
                   "中信银行", "光大银行", "华夏银行", "民生银行", "广发银行", "平安银行", "兴业银行", "浙商银行", "渤海银行",
                   "恒丰银行", "北京银行", "上海银行", "江苏银行", "宁波银行", "南京银行", "农商银行", "农村商业银行",
                   "农村信用", "信用社", "村镇银行", "工行", "农行", "中行", "建行", "交行", "邮储", "招行"}),
    };
    return lists[which];
}
enum { kBankWords = 0, kAcctWords = 1, kBankNames = 2 };

inline bool WordsNear(const U32& t, size_t start, size_t end, int which) {
    const size_t a = start > 15 ? start - 15 : 0, b = std::min(t.size(), end + 4);
    U32 win;
    for (size_t k = a; k < b; ++k) if (t[k] != U' ') win += t[k];   // 去掉空格再找："账    号" 也算"账号"
    for (const U32& x : WordList(which))
        if (win.find(x) != U32::npos) return true;
    return false;
}

inline std::string BankNameIn(const U32& t) {
    for (const U32& x : WordList(kBankNames))
        if (t.find(x) != U32::npos) return Encode(x);
    return "";
}

inline bool IsBankMask(char32_t c) { return c == U'*' || c == 0xFF0A; }

struct BankHit {
    std::string number, kind, network;   // number：纯数字，打码时中间是 *
    size_t start = 0, end = 0;
    double base = 0;
    bool masked = false;
};

// 从 s 读一串数字（中间最多 6 处空格或 -，可含一段 *）
inline bool ScanBank(const U32& t, size_t s, std::string& body, size_t& end, bool& masked) {
    const size_t n = t.size();
    if (s >= n || !IsDigit(t[s]) || (s > 0 && (IsDigit(t[s - 1]) || IsBankMask(t[s - 1])))) return false;
    body.clear();
    size_t p = s;
    int seps = 0;
    while (p < n && body.size() < 26) {
        const char32_t c = t[p];
        if (IsDigit(c)) body += (char)c;
        else if (IsBankMask(c) && body.size() >= 4) body += '*';
        else if ((c == U' ' || c == U'-') && seps < 6 && p + 1 < n && (IsDigit(t[p + 1]) || IsBankMask(t[p + 1]))) ++seps;
        else break;
        ++p;
    }
    if (body.empty() || body.back() == '*' || body.size() < 12) return false;
    if (p < n && IsAsciiAlpha(t[p])) return false;   // 后面还连着字母：多半是编号
    masked = body.find('*') != std::string::npos;
    if (masked) {
        const size_t a = body.find('*'), b = body.rfind('*');
        for (size_t k = a; k <= b; ++k) if (body[k] != '*') return false;   // * 必须连成一段
        if (b - a + 1 < 4 || body.size() - b - 1 < 4) return false;
    }
    end = p;
    return true;
}

inline std::vector<BankHit> FindBank(const U32& t) {
    std::vector<BankHit> out;
    const bool has_name = !BankNameIn(t).empty();
    for (size_t s = 0; s < t.size();) {
        std::string num;
        size_t e = 0;
        bool masked = false;
        if (!ScanBank(t, s, num, e, masked)) { ++s; continue; }
        const size_t L = num.size();
        const bool kw = WordsNear(t, s, e, kBankWords) || has_name;
        const std::string lead = num.substr(0, num.find('*'));
        const std::string net = lead.size() >= 4 ? CardNetwork(lead + std::string(L - lead.size(), '0')) : "";
        BankHit h;
        h.number = num; h.start = s; h.end = e; h.masked = masked; h.network = net; h.kind = "bankcard";
        bool ok = false;
        if (masked) { if (L >= 15 && L <= 19 && !net.empty() && kw) { h.base = 0.6; ok = true; } }
        else if (L >= 15 && L <= 19 && !net.empty() && LuhnOk(num)) { h.base = 0.75 + (kw ? 0.15 : 0.0); ok = true; }
        else if (L >= 15 && L <= 19 && net == "银联" && kw) { h.base = 0.5; ok = true; }
        else if (L >= 12 && L <= 25 && (WordsNear(t, s, e, kAcctWords) || has_name) && kw) {
            h.base = 0.5; h.kind = "bankacct"; h.network.clear(); ok = true;
        }
        if (ok) out.push_back(h);
        s = e;
    }
    return out;
}

// ------------------------------- 对外接口 -------------------------------
inline std::vector<Match> ExtractText(const std::string& text, int line_index = 0, float conf = 1.f) {
    const double kMinScore = 0.3;
    U32 norm = SplitTimeSuffix(ToHalfwidth(Decode(text)));
    U32 fixed = FixConfusables(norm);
    std::vector<Match> res;
    for (const Span& m : FindPhoneSpans(fixed)) {
        if (m.number.size() != 11 || InsideLongerDigits(fixed, m)) continue;
        int corr = 0;
        for (size_t k = m.start; k < m.end; ++k) corr += norm[k] != fixed[k];
        double s;
        std::string carrier;
        if (!Score(m.number.substr(0, 3), corr, conf, ContextDelta(fixed, m.start, m.end), s, carrier)) continue;
        if (s < kMinScore) continue;
        res.push_back({m.number, carrier, Round3(s), line_index, false, corr});
    }
    for (const Span& m : FindMaskedSpans(fixed)) {
        double s;
        std::string carrier;
        if (!Score(m.number.substr(0, 3), 0, conf, ContextDelta(fixed, m.start, m.end), s, carrier)) continue;
        res.push_back({m.number, carrier, Round3(s * 0.8), line_index, true, 0});
    }
    // 座机、400/800
    for (size_t st = 0; st < fixed.size();) {
        OtherHit h;
        if (!ScanLandline(fixed, st, h) && !ScanService(fixed, st, h)) { ++st; continue; }
        int corr = 0;
        for (size_t k = st; k < h.end; ++k) corr += norm[k] != fixed[k];
        double s = h.base + ContextDelta(fixed, st, h.end) - 0.12 * corr;
        s *= 0.6 + 0.4 * conf;
        s = std::max(0.0, std::min(1.0, s));
        if (s >= kMinScore) {
            Match m;
            m.number = h.number;
            m.score = Round3(s);
            m.line_index = line_index;
            m.corrections = corr;
            m.kind = h.kind;
            res.push_back(m);
        }
        st = h.end;
    }
    // 身份证号：先找出来，再去掉落在身份证号里面的手机号、座机（例如 19900307123 是身份证中段）
    // 一行里数字和 * 加起来不到 12 个，不可能有身份证号/银行卡号，直接跳过（绝大多数行走这里，省时间）
    int n_numish = 0;
    for (char32_t c : fixed) n_numish += IsDigit(c) || IsMask(c) || c == 0xFF0A;
    const bool long_digits = n_numish >= 12;
    if (g_idcard && long_digits) {
        // 校验码不对的号码，只在旁边有"身份证/公民身份号码"等关键词时才采用
        std::vector<IdHit> ids;
        for (const IdHit& h : FindIdCards(fixed, true))
            if (!h.bad || IdContextDelta(fixed, h.start, h.end) > 0) ids.push_back(h);
        if (!ids.empty()) {
            auto digits = [](const std::string& x) { std::string d; for (char c : x) if (c >= '0' && c <= '9') d += c; return d; };
            res.erase(std::remove_if(res.begin(), res.end(), [&](const Match& m) {
                const std::string d = digits(m.number);
                for (const IdHit& h : ids)
                    if (!h.masked && d.size() >= 7 && h.number.find(d) != std::string::npos) return true;
                return false;
            }), res.end());
        }
        for (const IdHit& mh : FindMaskedIds(fixed)) {   // * 个数不标准的打码号码
            bool overlap = false;
            for (const IdHit& h : ids) overlap |= mh.start < h.end && h.start < mh.end;
            if (!overlap && IdContextDelta(fixed, mh.start, mh.end) > 0) ids.push_back(mh);
        }
        for (const IdHit& h : ids) {
            int corr = 0;
            for (size_t k = h.start; k < h.end; ++k) corr += norm[k] != fixed[k];
            double s = 0.85 + IdContextDelta(fixed, h.start, h.end) - 0.12 * corr;
            if (h.masked) s *= 0.8;
            if (h.bad) s *= 0.6;   // 校验码不对：置信度打折
            s *= 0.6 + 0.4 * conf;
            s = std::max(0.0, std::min(1.0, s));
            if (s < kMinScore) continue;
            Match m;
            m.number = h.number;
            m.score = Round3(s);
            m.line_index = line_index;
            m.masked = h.masked;
            m.corrections = corr;
            m.kind = "idcard";
            res.push_back(m);
        }
    }
    // 银行卡号：和合法身份证号重叠时默认让给身份证号；只有"卡组织前缀 + Luhn 通过 + 旁边有银行词、没有身份证词"才算银行卡
    if (g_bankcard && long_digits) {
        const std::vector<IdHit> ids = FindIdCards(fixed);
        std::vector<BankHit> banks;
        for (const BankHit& b : FindBank(fixed)) {
            bool overlap = false;
            for (const IdHit& h : ids) overlap |= !h.masked && b.start < h.end && h.start < b.end;
            if (overlap && !(b.kind == "bankcard" && b.base >= 0.75 && WordsNear(fixed, b.start, b.end, kBankWords) &&
                             IdContextDelta(fixed, b.start, b.end) == 0.0)) continue;
            banks.push_back(b);
        }
        auto digits = [](const std::string& x) { std::string d; for (char c : x) if (c >= '0' && c <= '9') d += c; return d; };
        res.erase(std::remove_if(res.begin(), res.end(), [&](const Match& m) {   // 去掉落在卡号里面的手机号、座机、身份证号
            const std::string d = digits(m.number);
            for (const BankHit& b : banks)
                if (!b.masked && d.size() >= 7 && b.number.find(d) != std::string::npos) return true;
            return false;
        }), res.end());
        const std::string name = BankNameIn(fixed);
        for (const BankHit& b : banks) {
            int corr = 0;
            for (size_t k = b.start; k < b.end; ++k) corr += norm[k] != fixed[k];
            double s = (b.base - 0.12 * corr) * (0.6 + 0.4 * conf);
            s = std::max(0.0, std::min(1.0, s));
            if (s < kMinScore) continue;
            Match m;
            m.number = b.number;
            m.carrier = b.network.empty() ? name : (name.empty() ? b.network : b.network + " " + name);
            m.score = Round3(s);
            m.line_index = line_index;
            m.masked = b.masked;
            m.corrections = corr;
            m.kind = b.kind;
            res.push_back(m);
        }
    }
    return res;
}

// 找到即停用：这一行里有没有要找的号码（手机、座机、400/800；g_idcard / g_bankcard 打开时也包括身份证号、银行卡号）
inline bool HasPhone(const std::string& text) { return !ExtractText(text).empty(); }

// 多行（按阅读顺序）：逐行提取，再把"上一行以数字结尾、下一行以数字开头"的两行拼起来再试
inline std::vector<Match> ExtractLines(const std::vector<std::string>& texts, const std::vector<float>& confs) {
    std::vector<Match> found;   // 保持插入顺序，和 Python 的 dict 一致
    auto add = [&](const Match& m) {
        for (auto& o : found)
            if (o.number == m.number) { if (m.score > o.score) o = m; return; }
        found.push_back(m);
    };
    auto conf_of = [&](size_t i) { return i < confs.size() && confs[i] > 0 ? confs[i] : 1.f; };
    for (size_t i = 0; i < texts.size(); ++i)
        for (auto& m : ExtractText(texts[i], (int)i, conf_of(i))) add(m);
    for (size_t i = 0; i + 1 < texts.size(); ++i) {
        U32 a = ToHalfwidth(Decode(texts[i])), b = ToHalfwidth(Decode(texts[i + 1]));
        size_t ta = a.size();
        while (ta > 0 && (IsDigit(a[ta - 1]) || IsSep(a[ta - 1]))) --ta;
        size_t hb = 0;
        while (hb < b.size() && (IsDigit(b[hb]) || IsSep(b[hb]))) ++hb;
        if (ta == a.size() || hb == 0) continue;
        int dt = 0, dh = 0;
        for (size_t k = ta; k < a.size(); ++k) dt += IsDigit(a[k]);
        for (size_t k = 0; k < hb; ++k) dh += IsDigit(b[k]);
        if (dt >= 11 || dh >= 11) continue;
        for (auto m : ExtractText(Encode(a + b), (int)i, std::min(conf_of(i), conf_of(i + 1)))) {
            bool exists = false;
            for (auto& o : found) exists |= o.number == m.number;
            if (exists) continue;
            m.score = Round3(m.score * 0.85);
            add(m);
        }
    }
    std::stable_sort(found.begin(), found.end(), [](const Match& x, const Match& y) { return x.score > y.score; });
    return found;
}

}  // namespace PhoneRules
