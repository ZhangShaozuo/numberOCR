// PP-OCR (det + rec) on HarmonyOS / OpenHarmony with MindSpore Lite NDK
// 用法: ppocr_phone <det.ms> <rec.ms> <dict.txt> <image.jpg> [loops] [threads]
//
// 流程: 读图 -> 检测(DB) -> 取文本框 -> 识别(CRNN/SVTR + CTC) -> 规则匹配手机号
// 不依赖 OpenCV。读图：JPEG 用 libjpeg-turbo（编译时定义 USE_TURBOJPEG，NEON 加速），其他格式和没有 turbo 时用 stb_image。

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // sched_setaffinity / sched_getcpu
#endif
#include <sched.h>
#include <algorithm>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#if defined(__aarch64__) || defined(__ARM_NEON)
#define STBI_NEON          // ARM 上 stb_image 默认不开 NEON，要手动打开（IDCT、颜色转换走 NEON）
#endif
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#include "stb_image.h"
#ifdef OCR_HAP
#include "batch_hooks.h"
#define REPORT OcrReport
#else
#define REPORT printf
#endif
#ifdef USE_TURBOJPEG
extern "C" {
#include <turbojpeg.h>   // third_party/turbo_install/include，build.bat 自动编译
}
#endif
#include "phone_rules.h"   // 号码规则，和服务器 Python 版一致
#include "digit_rank.h"    // "像不像数字"排序特征，和服务器 digit_rank.py 一致

#include <mindspore/context.h>
#include <mindspore/model.h>
#include <mindspore/status.h>
#include <mindspore/tensor.h>
#include <mindspore/types.h>

// ===================== 配置（要和你导出 ONNX 时的设置一致） =====================
// 检测模型输入尺寸（导出 ONNX 时固定的 H, W）
static const int DET_H = 640;
static const int DET_W = 640;
// 识别模型输入尺寸
static const int REC_H = 48;
static const int REC_W = 320;
// 检测预处理：BGR，(x/255 - 0.5) / 0.5，与服务器上 RapidOCR 的设置一致
static const bool DET_INPUT_BGR = true;
static const float DET_MEAN[3] = {0.5f, 0.5f, 0.5f};
static const float DET_STD[3] = {0.5f, 0.5f, 0.5f};
// 识别预处理：(x/255 - 0.5) / 0.5，通道顺序同上
static const bool REC_INPUT_BGR = true;
// DB 后处理参数（与 PaddleOCR 默认一致）
static const float DB_THRESH = 0.3f;
static const float DB_BOX_THRESH = 0.6f;
static const float DB_UNCLIP_RATIO = 1.5f;
static const int DB_MIN_SIZE = 3;
// 二值图先做 2x2 膨胀再找连通域（与 RapidOCR/PaddleOCR 的 use_dilation=True 一致），
// 否则大图缩到 640 后只有 2~3 像素高的细文字行会被 DB_MIN_SIZE 过滤掉
static const bool DB_USE_DILATION = true;
// 字典最后是否追加空格字符（PaddleOCR use_space_char=True 时为 true）
static const bool USE_SPACE_CHAR = true;
// 输入数据排布：0 = 按模型报告的形状自动判断；1 = 强制按 NCHW 填；2 = 强制按 NHWC 填
// （转换后的 .ms 报告输入为 NHWC，但检测结果异常，用这个开关验证模型实际要的排布）
static const int INPUT_LAYOUT = 0;
// CPU 上是否开 FP16（模型修复后开 FP16 结果正常，速度快约 1.6 倍）
static const bool CPU_FP16 = true;
// 编译时打开 USE_NNRT 后，每个模型是否用 NPU（需要用 fixed_npu 目录下转换的模型）
static const bool DET_USE_NPU = true;
static const bool REC_USE_NPU = true;
// NPU 性能档位：3 = HIGH，4 = EXTREME（最高频率）
static const int NPU_PERF_MODE = 3;
// 只识别宽高比 >= 这个值的文字框：11 位手机号的框宽高比一般在 5 以上，
// 单字、短词（"姓名""女""公章"）跳过识别，可以省掉大量识别时间。设为 0 表示全部识别
static const float REC_MIN_ASPECT = 2.5f;
// 调试：第一次运行时保存检测输入图和概率图（BMP），并打印连通域统计
static const bool DEBUG_DUMP = false;
// =========================================================================

using Clock = std::chrono::steady_clock;
// 每次运行的分段耗时（毫秒）：pre = 缩放/填输入，run = 模型推理，post = 取输出/后处理
struct Timing { double det_pre = 0, det_run = 0, det_post = 0, rec_pre = 0, rec_run = 0, rec_post = 0, rank = 0; };
static Timing g_t;
#ifdef OCR_HAP
static bool g_predictFailed = false;
#endif
// 绑核 split 模式：CPU 上的计算在大核上做；调 NPU 时放开到所有核，等 NPU 的线程不和主线程抢大核
static bool g_split = false;
static bool g_auto = false;   // auto：同 split，但候选行多（表单）时识别循环里不再来回切核
static cpu_set_t g_cpu_big, g_cpu_all;
static cpu_set_t g_cpu_wait;   // 等 NPU 时放开到的核：split = 所有核，splitmid = 大核+中核（不去小核）
static double MsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> rgb;  // HWC, RGB
};

struct Box {
    int x0, y0, x1, y1;  // 原图坐标，含边界
    float score;
};

// ------------------------------- 工具函数 -------------------------------

#ifdef USE_TURBOJPEG
// JPEG 用 libjpeg-turbo 直接解到 img.rgb（全尺寸，默认精确 IDCT，不缩小）
static bool LoadJpegTurbo(const std::vector<uint8_t>& buf, Image& img) {
    static tjhandle tj = tjInitDecompress();
    if (!tj) return false;
    int w = 0, h = 0, sub = 0, cs = 0;
    if (tjDecompressHeader3(tj, buf.data(), (unsigned long)buf.size(), &w, &h, &sub, &cs) != 0) return false;
    img.w = w;
    img.h = h;
    img.rgb.resize((size_t)w * h * 3);
    if (tjDecompress2(tj, buf.data(), (unsigned long)buf.size(), img.rgb.data(), w, 0, h, TJPF_RGB, 0) != 0) {
        // 有警告（比如文件尾部截断）时 turbo 也会返回错误，但图像通常已经解出来了
        if (tjGetErrorCode(tj) != TJERR_WARNING) return false;
    }
    return true;
}
#endif

static bool LoadImage(const char* path, Image& img) {
#ifdef USE_TURBOJPEG
    {
        FILE* f = fopen(path, "rb");
        if (!f) return false;
        std::vector<uint8_t> buf;
        fseek(f, 0, SEEK_END);
        const long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0) {
            buf.resize((size_t)n);
            if (fread(buf.data(), 1, (size_t)n, f) != (size_t)n) buf.clear();
        }
        fclose(f);
        if (buf.size() > 2 && buf[0] == 0xFF && buf[1] == 0xD8) {   // JPEG
            if (LoadJpegTurbo(buf, img)) return true;
        }
        int c = 0;   // PNG / BMP，或 turbo 解不了的 JPEG：交给 stb
        unsigned char* data = stbi_load_from_memory(buf.data(), (int)buf.size(), &img.w, &img.h, &c, 3);
        if (!data) return false;
        img.rgb.assign(data, data + (size_t)img.w * img.h * 3);
        stbi_image_free(data);
        return true;
    }
#endif
    int c = 0;
    unsigned char* data = stbi_load(path, &img.w, &img.h, &c, 3);
    if (!data) return false;
    img.rgb.assign(data, data + (size_t)img.w * img.h * 3);
    stbi_image_free(data);
    return true;
}

// 保存 24 位 BMP（Windows 可以直接打开）。rgb 为 HWC RGB；gray 非空时按灰度图保存
static void SaveBMP(const char* path, int w, int h, const uint8_t* rgb, const uint8_t* gray) {
    FILE* f = fopen(path, "wb");
    if (!f) { printf("  save %s failed\n", path); return; }
    int row = (w * 3 + 3) & ~3;
    uint32_t data_size = (uint32_t)row * h, file_size = 54 + data_size;
    uint8_t hdr[54] = {'B', 'M'};
    auto put32 = [&](int off, uint32_t v) { for (int i = 0; i < 4; ++i) hdr[off + i] = (v >> (8 * i)) & 255; };
    put32(2, file_size); put32(10, 54); put32(14, 40); put32(18, (uint32_t)w); put32(22, (uint32_t)h);
    hdr[26] = 1; hdr[28] = 24; put32(34, data_size);
    fwrite(hdr, 1, 54, f);
    std::vector<uint8_t> line(row, 0);
    for (int y = h - 1; y >= 0; --y) {  // BMP 从下往上存
        for (int x = 0; x < w; ++x) {
            size_t i = (size_t)y * w + x;
            uint8_t r = gray ? gray[i] : rgb[i * 3], g = gray ? gray[i] : rgb[i * 3 + 1], b = gray ? gray[i] : rgb[i * 3 + 2];
            line[x * 3] = b; line[x * 3 + 1] = g; line[x * 3 + 2] = r;
        }
        fwrite(line.data(), 1, row, f);
    }
    fclose(f);
    printf("  saved %s (%dx%d)\n", path, w, h);
}

// 双线性缩放原图的一块区域 [sx0,sx1) x [sy0,sy1) 到 dw x dh，输出 RGB uint8
static void ResizeRegion(const Image& src, int sx0, int sy0, int sw, int sh, int dw, int dh,
                         std::vector<uint8_t>& dst) {
    // 双线性缩放。热点函数：原来每个输出像素都做 floor、clamp 和 6 次浮点乘，
    // 现在列方向的系数只算一次，内层改成 16 位定点整数运算。
    dst.resize((size_t)dw * dh * 3);
    static std::vector<int32_t> xa_, xb_, wx_;
    xa_.resize(dw); xb_.resize(dw); wx_.resize(dw);
    const float scale_x = (float)sw / dw, scale_y = (float)sh / dh;
    for (int x = 0; x < dw; ++x) {
        const float fx = (x + 0.5f) * scale_x - 0.5f;
        const int x0 = (int)std::floor(fx);
        xa_[x] = (std::min(std::max(x0, 0), sw - 1) + sx0) * 3;
        xb_[x] = (std::min(std::max(x0 + 1, 0), sw - 1) + sx0) * 3;
        wx_[x] = (int32_t)std::lround((fx - x0) * 256.f);
    }
    const int32_t* xa = xa_.data();
    const int32_t* xb = xb_.data();
    const int32_t* wx = wx_.data();
    const uint8_t* base = src.rgb.data();
    const size_t stride = (size_t)src.w * 3;
    for (int y = 0; y < dh; ++y) {
        const float fy = (y + 0.5f) * scale_y - 0.5f;
        const int y0 = (int)std::floor(fy);
        const int32_t wy = (int32_t)std::lround((fy - y0) * 256.f), iwy = 256 - wy;
        const uint8_t* ra = base + (size_t)(std::min(std::max(y0, 0), sh - 1) + sy0) * stride;
        const uint8_t* rb = base + (size_t)(std::min(std::max(y0 + 1, 0), sh - 1) + sy0) * stride;
        uint8_t* out = &dst[(size_t)y * dw * 3];
        for (int x = 0; x < dw; ++x) {
            const int32_t w1 = wx[x], w0 = 256 - w1;
            const uint8_t* pa = ra + xa[x];
            const uint8_t* pb = ra + xb[x];
            const uint8_t* pc = rb + xa[x];
            const uint8_t* pd = rb + xb[x];
            for (int c = 0; c < 3; ++c) {
                const int32_t top = pa[c] * w0 + pb[c] * w1;
                const int32_t bot = pc[c] * w0 + pd[c] * w1;
                out[x * 3 + c] = (uint8_t)((top * iwy + bot * wy + 32768) >> 16);
            }
        }
    }
}

// 把 HWC 的 uint8 图（w x h）归一化后写入模型输入张量（自动识别 NCHW / NHWC），
// 区域外（填充部分）填 pad_value
static void FillInput(float* dst, const int64_t* shape, size_t ndim, const std::vector<uint8_t>& hwc,
                      int w, int h, const float mean[3], const float stdv[3], bool bgr, float pad_value) {
    // shape 可能是 [1,3,H,W] 或 [1,H,W,3]；H、W 按形状取，数据排布可由 INPUT_LAYOUT 强制指定
    bool shape_nchw = (ndim == 4 && shape[1] == 3);
    int H = (int)(shape_nchw ? shape[2] : shape[1]);
    int W = (int)(shape_nchw ? shape[3] : shape[2]);
    bool nchw = INPUT_LAYOUT == 1 ? true : INPUT_LAYOUT == 2 ? false : shape_nchw;
    static bool told = false;
    if (!told) { printf("  input layout used: %s (model reports %s)\n", nchw ? "NCHW" : "NHWC", shape_nchw ? "NCHW" : "NHWC"); told = true; }
    for (size_t i = 0; i < (size_t)H * W * 3; ++i) dst[i] = pad_value;
    // 快路径：NHWC 排布 + 三通道用同一组 mean/std（检测和识别都是 0.5/0.5）。
    // 逐像素变成 v = src * k + b，可以用 NEON 一次处理 16 个字节。
    if (!nchw && mean[0] == mean[1] && mean[1] == mean[2] && stdv[0] == stdv[1] && stdv[1] == stdv[2]) {
        const float k = 1.f / (255.f * stdv[0]), bb = -mean[0] / stdv[0];
        for (int y = 0; y < h && y < H; ++y) {
            const uint8_t* src = &hwc[(size_t)y * w * 3];
            float* out = dst + (size_t)y * W * 3;
            const int n = std::min(w, W) * 3;
            int i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
            const float32x4_t vk = vdupq_n_f32(k), vb = vdupq_n_f32(bb);
            for (; i + 16 <= n; i += 16) {
                const uint8x16_t v = vld1q_u8(src + i);
                const uint16x8_t lo = vmovl_u8(vget_low_u8(v)), hi = vmovl_u8(vget_high_u8(v));
                float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(lo)));
                float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(lo)));
                float32x4_t f2 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(hi)));
                float32x4_t f3 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(hi)));
                vst1q_f32(out + i, vfmaq_f32(vb, f0, vk));
                vst1q_f32(out + i + 4, vfmaq_f32(vb, f1, vk));
                vst1q_f32(out + i + 8, vfmaq_f32(vb, f2, vk));
                vst1q_f32(out + i + 12, vfmaq_f32(vb, f3, vk));
            }
#endif
            for (; i < n; ++i) out[i] = src[i] * k + bb;
        }
        if (bgr) {   // 交换 R 和 B 两个通道
            for (int y = 0; y < h && y < H; ++y) {
                float* out = dst + (size_t)y * W * 3;
                for (int x = 0, n = std::min(w, W); x < n; ++x) std::swap(out[x * 3], out[x * 3 + 2]);
            }
        }
        return;
    }
    for (int y = 0; y < h && y < H; ++y) {
        for (int x = 0; x < w && x < W; ++x) {
            for (int c = 0; c < 3; ++c) {
                int sc = bgr ? (2 - c) : c;  // 输出通道 c 取源图的哪个通道
                float v = hwc[((size_t)y * w + x) * 3 + sc] / 255.f;
                v = (v - mean[c]) / stdv[c];
                if (nchw)
                    dst[(size_t)c * H * W + (size_t)y * W + x] = v;
                else
                    dst[((size_t)y * W + x) * 3 + c] = v;
            }
        }
    }
}

static void PrintShape(const char* name, OH_AI_TensorHandle t) {
    size_t n = 0;
    const int64_t* s = OH_AI_TensorGetShape(t, &n);
    printf("  %s %s: [", name, OH_AI_TensorGetName(t));
    for (size_t i = 0; i < n; ++i) printf("%lld%s", (long long)s[i], i + 1 < n ? "," : "");
    printf("] format=%d dtype=%d\n", (int)OH_AI_TensorGetFormat(t), (int)OH_AI_TensorGetDataType(t));
}

// ------------------------------- 模型封装 -------------------------------

struct MsModel {
    OH_AI_ModelHandle model = nullptr;
    OH_AI_ContextHandle ctx = nullptr;

    bool Load(const char* path, int threads, bool use_npu, bool cpu_fp16 = CPU_FP16) {
        // 注意：一个 context 只能给一个模型用，所以每个模型各建一个
        ctx = OH_AI_ContextCreate();
        if (!ctx) return false;
        OH_AI_ContextSetThreadNum(ctx, threads);
        OH_AI_ContextSetThreadAffinityMode(ctx, 1);  // 1 = 大核优先

#ifdef USE_NNRT
        // 用 NPU（NNRt）。注意：这台手机的 NPU 不支持部分算子退回 CPU，整个模型都要 NPU 支持才能加载
        OH_AI_DeviceInfoHandle npu = use_npu ? OH_AI_CreateNNRTDeviceInfoByType(OH_AI_NNRTDEVICE_ACCELERATOR) : nullptr;
        if (!use_npu) {
            printf("  %s: CPU\n", path);
        } else if (npu) {
            OH_AI_DeviceInfoSetPerformanceMode(npu, (OH_AI_PerformanceMode)NPU_PERF_MODE);
            OH_AI_ContextAddDeviceInfo(ctx, npu);
            REPORT("  NNRt(NPU) device added\n");
        } else {
            REPORT("  NNRt(NPU) not available, CPU only\n");
        }
#endif
        OH_AI_DeviceInfoHandle cpu = OH_AI_DeviceInfoCreate(OH_AI_DEVICETYPE_CPU);
        if (!cpu) return false;
        OH_AI_DeviceInfoSetEnableFP16(cpu, cpu_fp16);
        OH_AI_ContextAddDeviceInfo(ctx, cpu);

        model = OH_AI_ModelCreate();
        if (!model) return false;
        int ret = OH_AI_ModelBuildFromFile(model, path, OH_AI_MODELTYPE_MINDIR, ctx);
        if (ret != OH_AI_STATUS_SUCCESS) {
            REPORT("OH_AI_ModelBuildFromFile(%s) failed, ret=%d\n", path, ret);
            return false;
        }
        OH_AI_TensorHandleArray ins = OH_AI_ModelGetInputs(model);
        OH_AI_TensorHandleArray outs = OH_AI_ModelGetOutputs(model);
        printf("Loaded %s\n", path);
        for (size_t i = 0; i < ins.handle_num; ++i) PrintShape("input ", ins.handle_list[i]);
        for (size_t i = 0; i < outs.handle_num; ++i) PrintShape("output", outs.handle_list[i]);
        return true;
    }

    OH_AI_TensorHandle Input() { return OH_AI_ModelGetInputs(model).handle_list[0]; }

    // 返回全部输出（失败时 handle_num = 0）
    OH_AI_TensorHandleArray RunAll() {
        OH_AI_TensorHandleArray ins = OH_AI_ModelGetInputs(model);
        OH_AI_TensorHandleArray outs{};
        if (g_split) sched_setaffinity(0, sizeof(g_cpu_wait), &g_cpu_wait);
        int ret = OH_AI_ModelPredict(model, ins, &outs, nullptr, nullptr);
        if (g_split) sched_setaffinity(0, sizeof(g_cpu_big), &g_cpu_big);
        if (ret != OH_AI_STATUS_SUCCESS) {
#ifdef OCR_HAP
            g_predictFailed = true;
#endif
            REPORT("OH_AI_ModelPredict failed, ret=%d\n", ret);
            outs.handle_num = 0;
        }
        return outs;
    }

    // 返回第一个输出
    OH_AI_TensorHandle Run() {
        OH_AI_TensorHandleArray outs = RunAll();
        return outs.handle_num ? outs.handle_list[0] : nullptr;
    }

    ~MsModel() {
        if (model) OH_AI_ModelDestroy(&model);
        // context 的所有权在 ModelBuild 成功后交给了 model，这里不重复释放
    }
};

// ------------------------------- 检测 -------------------------------

static std::vector<Box> Detect(MsModel& det, const Image& img, double& ms) {
    static bool first = true;
    const bool dbg = DEBUG_DUMP && first;
    first = false;

    OH_AI_TensorHandle in = det.Input();
    size_t ndim = 0;
    const int64_t* shape = OH_AI_TensorGetShape(in, &ndim);
    // 以模型实际输入尺寸为准（DET_H/DET_W 只作兜底）
    const int IH = (ndim == 4) ? (int)(shape[1] == 3 ? shape[2] : shape[1]) : DET_H;
    const int IW = (ndim == 4) ? (int)(shape[1] == 3 ? shape[3] : shape[2]) : DET_W;

    auto t_pre = Clock::now();
    // 1. 等比缩放：长边 -> 模型输入尺寸，右下补 0
    float scale = std::min((float)IW / img.w, (float)IH / img.h);
    int rw = std::max(1, std::min(IW, (int)std::round(img.w * scale)));
    int rh = std::max(1, std::min(IH, (int)std::round(img.h * scale)));
    std::vector<uint8_t> resized;
    ResizeRegion(img, 0, 0, img.w, img.h, rw, rh, resized);
    if (dbg) {
        printf("  det input: model %dx%d, image %dx%d -> %dx%d, scale=%.4f\n", IW, IH, img.w, img.h, rw, rh, scale);
        SaveBMP("dbg_det_input.bmp", rw, rh, resized.data(), nullptr);
    }

    // 先填到普通内存，再一次性拷进输入张量（NPU 用的共享内存逐个写很慢）
    static std::vector<float> host_in;
    host_in.resize((size_t)IH * IW * 3);
    FillInput(host_in.data(), shape, ndim, resized, rw, rh, DET_MEAN, DET_STD, DET_INPUT_BGR, 0.f);
    float* in_data = (float*)OH_AI_TensorGetMutableData(in);
    memcpy(in_data, host_in.data(), host_in.size() * sizeof(float));
    if (dbg) {  // 原样保存送进模型的 float 数据，拿到服务器上和 ONNX 对比
        FILE* f = fopen("dbg_det_in.bin", "wb");
        if (f) { fwrite(in_data, sizeof(float), (size_t)IH * IW * 3, f); fclose(f); printf("  saved dbg_det_in.bin\n"); }
    }

    g_t.det_pre += MsSince(t_pre);
    auto t0 = Clock::now();
    OH_AI_TensorHandle out = det.Run();
    ms = MsSince(t0);
    g_t.det_run += ms;
    if (!out) return {};
    auto t_post = Clock::now();

    // 2. 概率图：[1,1,H,W] 或 [1,H,W,1]，内存排布一样
    size_t on = 0;
    const int64_t* os = OH_AI_TensorGetShape(out, &on);
    int PH = (int)(os[1] == 1 ? os[2] : os[1]);
    int PW = (int)(os[1] == 1 ? os[3] : os[2]);
    // 先整体拷到普通内存，后面的连通域会随机访问，直接读共享内存很慢
    static std::vector<float> host_prob;
    host_prob.resize((size_t)PH * PW);
    memcpy(host_prob.data(), OH_AI_TensorGetData(out), host_prob.size() * sizeof(float));
    const float* prob = host_prob.data();

    if (dbg) {
        size_t n = (size_t)PH * PW, nan_cnt = 0, over = 0;
        float mn = 1e9f, mx = -1e9f;
        double s = 0;
        std::vector<uint8_t> gray(n);
        for (size_t i = 0; i < n; ++i) {
            float v = prob[i];
            if (std::isnan(v)) { ++nan_cnt; gray[i] = 0; continue; }
            mn = std::min(mn, v); mx = std::max(mx, v); s += v; over += v > DB_THRESH;
            gray[i] = (uint8_t)(std::min(std::max(v, 0.f), 1.f) * 255.f);
        }
        printf("  det prob: [%d,%d] min=%.4f max=%.4f mean=%.4f nan=%zu over_thresh=%zu\n",
               PH, PW, mn, mx, s / std::max<size_t>(1, n - nan_cnt), nan_cnt, over);
        SaveBMP("dbg_det_prob.bmp", PW, PH, nullptr, gray.data());
        FILE* f = fopen("dbg_det_prob.bin", "wb");
        if (f) { fwrite(prob, sizeof(float), n, f); fclose(f); printf("  saved dbg_det_prob.bin\n"); }
    }

    // 3. 二值化 +（可选）膨胀 + 连通域（8 邻域）
    std::vector<uint8_t> raw((size_t)PH * PW), bin((size_t)PH * PW);
    for (size_t i = 0; i < raw.size(); ++i) raw[i] = prob[i] > DB_THRESH;
    if (DB_USE_DILATION) {
        // 2x2 膨胀：当前像素、左、上、左上 任一为前景即为前景（同 cv2.dilate(kernel=ones(2,2))）
        for (int y = 0; y < PH; ++y)
            for (int x = 0; x < PW; ++x) {
                size_t i = (size_t)y * PW + x;
                bool v = raw[i] || (x > 0 && raw[i - 1]) || (y > 0 && raw[i - PW]) || (x > 0 && y > 0 && raw[i - PW - 1]);
                bin[i] = v;
            }
    } else {
        bin = raw;
    }
    std::vector<int> label((size_t)PH * PW, 0);
    std::vector<int> stack;
    std::vector<Box> boxes;
    int cur = 0, n_small = 0, n_low = 0, n_empty = 0;
    for (int y = 0; y < PH; ++y) {
        for (int x = 0; x < PW; ++x) {
            size_t idx = (size_t)y * PW + x;
            if (!bin[idx] || label[idx]) continue;
            ++cur;
            int x0 = x, x1 = x, y0 = y, y1 = y;
            double sum = 0;
            int cnt = 0;
            stack.clear();
            stack.push_back((int)idx);
            label[idx] = cur;
            while (!stack.empty()) {
                int p = stack.back();
                stack.pop_back();
                int py = p / PW, px = p % PW;
                if (raw[p]) { sum += prob[p]; ++cnt; }  // 分数只用膨胀前的前景像素计算
                x0 = std::min(x0, px); x1 = std::max(x1, px);
                y0 = std::min(y0, py); y1 = std::max(y1, py);
                // 8 邻域
                const int nx[8] = {px - 1, px + 1, px, px, px - 1, px + 1, px - 1, px + 1};
                const int ny[8] = {py, py, py - 1, py + 1, py - 1, py - 1, py + 1, py + 1};
                for (int k = 0; k < 8; ++k) {
                    if (nx[k] < 0 || ny[k] < 0 || nx[k] >= PW || ny[k] >= PH) continue;
                    int q = ny[k] * PW + nx[k];
                    if (bin[q] && !label[q]) { label[q] = cur; stack.push_back(q); }
                }
            }
            int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
            if (std::min(bw, bh) < DB_MIN_SIZE) { ++n_small; continue; }
            float score = cnt ? (float)(sum / cnt) : 0.f;
            if (score < DB_BOX_THRESH) { ++n_low; continue; }
            // unclip：按 DB 的方式向外扩 d = A * r / L
            float d = (float)bw * bh * DB_UNCLIP_RATIO / (2.f * (bw + bh));
            float fx0 = x0 - d, fy0 = y0 - d, fx1 = x1 + d, fy1 = y1 + d;
            // 概率图坐标 -> 原图坐标（概率图和输入同尺寸时比例就是 scale）
            float sx = (float)PW / IW * scale, sy = (float)PH / IH * scale;
            Box b;
            b.x0 = std::max(0, (int)std::floor(fx0 / sx));
            b.y0 = std::max(0, (int)std::floor(fy0 / sy));
            b.x1 = std::min(img.w - 1, (int)std::ceil(fx1 / sx));
            b.y1 = std::min(img.h - 1, (int)std::ceil(fy1 / sy));
            b.score = score;
            if (b.x1 > b.x0 && b.y1 > b.y0) boxes.push_back(b);
            else ++n_empty;
        }
    }
    if (dbg) {
        printf("  components=%d  too_small=%d  low_score=%d  empty_after_map=%d  kept=%zu\n", cur, n_small, n_low,
               n_empty, boxes.size());
        // 把检测框画到缩放后的输入图上（红色），方便核对位置
        std::vector<uint8_t> vis = resized;
        auto put = [&](int x, int y) {
            if (x < 0 || y < 0 || x >= rw || y >= rh) return;
            size_t i = ((size_t)y * rw + x) * 3;
            vis[i] = 255; vis[i + 1] = 0; vis[i + 2] = 0;
        };
        for (const Box& b : boxes) {
            int x0 = (int)(b.x0 * scale), y0 = (int)(b.y0 * scale), x1 = (int)(b.x1 * scale), y1 = (int)(b.y1 * scale);
            for (int x = x0; x <= x1; ++x) { put(x, y0); put(x, y1); }
            for (int y = y0; y <= y1; ++y) { put(x0, y); put(x1, y); }
        }
        SaveBMP("dbg_det_boxes.bmp", rw, rh, vis.data(), nullptr);
    }

    // 先按 y 排序，再把纵向中心接近的框归为同一行，每一行内部按 x 排序
    std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) { return a.y0 < b.y0; });
    for (size_t i = 0; i < boxes.size();) {
        float cy = (boxes[i].y0 + boxes[i].y1) * 0.5f;
        float h = (float)(boxes[i].y1 - boxes[i].y0 + 1);
        size_t j = i + 1;
        while (j < boxes.size() && std::fabs((boxes[j].y0 + boxes[j].y1) * 0.5f - cy) < 0.5f * h) ++j;
        std::sort(boxes.begin() + i, boxes.begin() + j, [](const Box& a, const Box& b) { return a.x0 < b.x0; });
        i = j;
    }
    g_t.det_post += MsSince(t_post);
    return boxes;
}

// ------------------------------- 识别 -------------------------------

static std::vector<std::string> LoadDict(const char* path) {
    std::vector<std::string> d;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        d.push_back(line);
    }
    if (USE_SPACE_CHAR) d.push_back(" ");
    return d;
}

// CTC 贪心解码：idx[t] 为每个时间步的类别（0 = blank），prob[t] 为对应概率
static std::string CtcDecode(const int64_t* idx, const float* prob, int T, const std::vector<std::string>& dict,
                             float& conf) {
    std::string text;
    float sum = 0;
    int n = 0;
    int64_t last = -1;
    for (int t = 0; t < T; ++t) {
        int64_t best = idx[t];
        if (best != 0 && best != last && best - 1 < (int64_t)dict.size()) {
            text += dict[(size_t)(best - 1)];
            sum += prob[t];
            ++n;
        }
        last = best;
    }
    conf = n ? sum / n : 0.f;
    return text;
}

// 批量识别：模型输入的第 0 维是 batch（B 行一起送进模型；B=1 就是逐行识别）。
// 支持两种模型输出：① idx [B,T] + maxprob [B,T]（rec_argmax / rec_bN，推荐）；② prob [B,T,C]
// ------------------------------- 长行切块 -------------------------------
// 识别输入固定 48x320，宽度超出就横向硬压。印刷体压一压还认得出，手写长行压扁 3~5 倍后数字最先糊掉
// （CASIA 真人手写 879 行：原版 PP-OCRv5 全压扁 7.2%，切块 52.8%；digit_rec 0.8% -> 8.8%）。
// 规则（离线扫过参数）：宽高比 > g_chunk_gate 的行才切；按比例缩到 48 高，只在"整列没有笔画、连续空白
// >= g_chunk_gap 列"的地方下刀，在 [RW/2, RW] 里取最宽那段空白的中点；找不到就把剩下的部分照旧压到 RW。
// 印刷体数字间距只有 1~2 列，不会被切开（synth 99.2% -> 99.1%，synth_hw 不变）。
static float g_chunk_gate = 10.f;   // 0 = 关闭切块
static int g_chunk_gap = 4;
static long g_chunk_lines = 0, g_chunk_pieces = 0;

struct RecUnit {
    int owner;                 // 属于第几个框
    int w;                     // 宽（高固定 RH）
    std::vector<uint8_t> px;   // RH x w x 3，RGB
};

static void AddUnitsForBox(const Image& img, const Box& b, int owner, int RH, int RW, std::vector<RecUnit>& units) {
    const int bw = b.x1 - b.x0 + 1, bh = b.y1 - b.y0 + 1;
    if (!(g_chunk_gate > 0 && (float)bw / bh > g_chunk_gate)) {        // 普通行：和原来一样
        RecUnit u{owner, std::min(RW, std::max(1, (int)std::ceil(RH * (float)bw / bh))), {}};
        ResizeRegion(img, b.x0, b.y0, bw, bh, u.w, RH, u.px);
        units.push_back(std::move(u));
        return;
    }
    Image line;
    line.h = RH;
    line.w = std::max(1, (int)std::lround((double)bw * RH / bh));
    ResizeRegion(img, b.x0, b.y0, bw, bh, line.w, RH, line.rgb);
    const int nw = line.w;
    std::vector<uint8_t> blank(nw, 1);
    for (int y = 0; y < RH; ++y) {
        const uint8_t* p = &line.rgb[(size_t)y * nw * 3];
        for (int x = 0; x < nw; ++x, p += 3)
            if (((77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8) < 160) blank[x] = 0;
    }
    auto push_cols = [&](int x0, int x1) {          // 原样取 [x0, x1) 这几列
        RecUnit u{owner, x1 - x0, {}};
        u.px.resize((size_t)RH * u.w * 3);
        for (int y = 0; y < RH; ++y)
            memcpy(&u.px[(size_t)y * u.w * 3], &line.rgb[((size_t)y * nw + x0) * 3], (size_t)u.w * 3);
        units.push_back(std::move(u));
    };
    ++g_chunk_lines;
    int x = 0;
    while (x < nw) {
        if (nw - x <= RW) { push_cols(x, nw); break; }
        const int lo = x + RW / 2, hi = x + RW;
        int best = -1, bl = 0;
        for (int i = lo; i < hi;) {
            if (blank[i]) {
                int j = i;
                while (j < hi && blank[j]) ++j;
                if (j - i >= g_chunk_gap && j - i >= bl) { best = (i + j) / 2; bl = j - i; }
                i = j;
            } else {
                ++i;
            }
        }
        if (best < 0) {                              // 没有够宽的空白：剩下的压到 RW
            RecUnit u{owner, RW, {}};
            ResizeRegion(line, x, 0, nw - x, RH, RW, RH, u.px);
            units.push_back(std::move(u));
            break;
        }
        push_cols(x, best);
        x = best;
    }
}

static void RecognizeBatch(MsModel& rec, const Image& img, const std::vector<Box>& boxes,
                           const std::vector<std::string>& dict, std::vector<std::string>& texts,
                           std::vector<float>& confs, double& ms) {
    texts.assign(boxes.size(), "");
    confs.assign(boxes.size(), 0.f);
    ms = 0;
    if (boxes.empty()) return;
    OH_AI_TensorHandle in = rec.Input();
    size_t ndim = 0;
    const int64_t* shape = OH_AI_TensorGetShape(in, &ndim);
    const int B = (ndim == 4) ? std::max(1, (int)shape[0]) : 1;
    const int RH = (ndim == 4) ? (int)(shape[1] == 3 ? shape[2] : shape[1]) : REC_H;
    const int RW = (ndim == 4) ? (int)(shape[1] == 3 ? shape[3] : shape[2]) : REC_W;
    const size_t per = (size_t)RH * RW * 3;
    const float mean[3] = {0.5f, 0.5f, 0.5f}, stdv[3] = {0.5f, 0.5f, 0.5f};
    static std::vector<float> host_in;
    host_in.resize(per * B);

    // 每个框展开成 1 个（普通行）或几个（切块的长行）识别单元
    auto t_units = Clock::now();
    std::vector<RecUnit> units;
    for (size_t i = 0; i < boxes.size(); ++i) {
        const size_t before = units.size();
        AddUnitsForBox(img, boxes[i], (int)i, RH, RW, units);
        if (units.size() - before > 1) g_chunk_pieces += (long)(units.size() - before);
    }
    g_t.rec_pre += MsSince(t_units);
    std::vector<std::string> utexts(units.size());
    std::vector<float> uconfs(units.size(), 0.f);
    struct MergeAtExit {                 // 不管从哪里返回，都把各块文字按顺序拼回所属的框
        const std::vector<RecUnit>& u; const std::vector<std::string>& t; const std::vector<float>& c;
        std::vector<std::string>& texts; std::vector<float>& confs;
        ~MergeAtExit() {
            std::vector<int> cnt(texts.size(), 0);
            for (size_t i = 0; i < u.size(); ++i) {
                const int o = u[i].owner;
                texts[o] += t[i];
                confs[o] = cnt[o]++ ? std::min(confs[o], c[i]) : c[i];
            }
        }
    } merge_at_exit{units, utexts, uconfs, texts, confs};

    for (size_t s = 0; s < units.size(); s += B) {
        const size_t nb = std::min((size_t)B, units.size() - s);
        auto t_pre = Clock::now();
        for (size_t k = 0; k < (size_t)B; ++k) {
            float* dst = host_in.data() + k * per;
            if (k >= nb) { std::fill(dst, dst + per, 0.f); continue; }   // 空位补 0
            const RecUnit& u = units[s + k];
            FillInput(dst, shape, ndim, u.px, u.w, RH, mean, stdv, REC_INPUT_BGR, 0.f);
        }
        memcpy(OH_AI_TensorGetMutableData(in), host_in.data(), host_in.size() * sizeof(float));
        g_t.rec_pre += MsSince(t_pre);

        auto t0 = Clock::now();
        OH_AI_TensorHandleArray outs = rec.RunAll();
        double run_ms = MsSince(t0);
        ms += run_ms;
        g_t.rec_run += run_ms;
        if (!outs.handle_num) return;

        auto t_post = Clock::now();
        OH_AI_DataType dt0 = OH_AI_TensorGetDataType(outs.handle_list[0]);
        const bool idx_only = outs.handle_num == 1 &&
                              (dt0 == OH_AI_DATATYPE_NUMBERTYPE_INT32 || dt0 == OH_AI_DATATYPE_NUMBERTYPE_INT64);
        if (idx_only) {
            // 只输出 idx [B,T] 的模型（rec_idx.ms）：没有概率，conf 记为 1
            OH_AI_TensorHandle t_idx = outs.handle_list[0];
            const int T = (int)(OH_AI_TensorGetElementNum(t_idx) / B);
            const bool i64 = dt0 == OH_AI_DATATYPE_NUMBERTYPE_INT64;
            std::vector<int64_t> idx((size_t)B * T);
            std::vector<float> ones((size_t)T, 1.f);
            const void* pi = OH_AI_TensorGetData(t_idx);
            for (size_t i = 0; i < idx.size(); ++i) idx[i] = i64 ? ((const int64_t*)pi)[i] : ((const int32_t*)pi)[i];
            for (size_t k = 0; k < nb; ++k)
                utexts[s + k] = CtcDecode(idx.data() + k * T, ones.data(), T, dict, uconfs[s + k]);
        } else if (outs.handle_num >= 2) {
            OH_AI_TensorHandle t_idx = nullptr, t_prob = nullptr;
            for (size_t i = 0; i < outs.handle_num; ++i) {
                OH_AI_DataType dt = OH_AI_TensorGetDataType(outs.handle_list[i]);
                if (dt == OH_AI_DATATYPE_NUMBERTYPE_INT32 || dt == OH_AI_DATATYPE_NUMBERTYPE_INT64) t_idx = outs.handle_list[i];
                else t_prob = outs.handle_list[i];
            }
            if (!t_idx || !t_prob) { printf("WARN: rec 双输出模型的输出类型不对\n"); return; }
            const int T = (int)(OH_AI_TensorGetElementNum(t_idx) / B);
            const bool i64 = OH_AI_TensorGetDataType(t_idx) == OH_AI_DATATYPE_NUMBERTYPE_INT64;
            std::vector<int64_t> idx((size_t)B * T);
            std::vector<float> mp((size_t)B * T);
            const void* pi = OH_AI_TensorGetData(t_idx);
            for (size_t i = 0; i < idx.size(); ++i) idx[i] = i64 ? ((const int64_t*)pi)[i] : ((const int32_t*)pi)[i];
            memcpy(mp.data(), OH_AI_TensorGetData(t_prob), mp.size() * sizeof(float));
            for (size_t k = 0; k < nb; ++k)
                utexts[s + k] = CtcDecode(idx.data() + k * T, mp.data() + k * T, T, dict, uconfs[s + k]);
        } else {
            OH_AI_TensorHandle out = outs.handle_list[0];
            size_t on = 0;
            const int64_t* os = OH_AI_TensorGetShape(out, &on);
            const int T = (int)os[on - 2], C = (int)os[on - 1];
            if ((size_t)C != dict.size() + 1) {
                static bool warned = false;
                if (!warned) {
                    printf("WARN: rec 输出类别数 %d != 字典字符数 %zu + 1(blank)，检查字典文件/USE_SPACE_CHAR\n", C,
                           dict.size());
                    warned = true;
                }
            }
            static std::vector<float> host_out;
            host_out.resize((size_t)B * T * C);
            memcpy(host_out.data(), OH_AI_TensorGetData(out), host_out.size() * sizeof(float));
            std::vector<int64_t> idx(T);
            std::vector<float> mp(T);
            for (size_t k = 0; k < nb; ++k) {
                for (int t = 0; t < T; ++t) {
                    const float* row = host_out.data() + ((size_t)k * T + t) * C;
                    idx[t] = std::max_element(row, row + C) - row;
                    mp[t] = row[idx[t]];
                }
                utexts[s + k] = CtcDecode(idx.data(), mp.data(), T, dict, uconfs[s + k]);
            }
        }
        g_t.rec_post += MsSince(t_post);
    }
}

// ------------------------------- 手机号规则 -------------------------------
// 占位实现：把你自己的规则替换到这里。

// ------------------------------- main -------------------------------

// 识别一张图：检测 → 跳过太短的框 → 识别。
// stop_first=false：识别全部候选框（按阅读顺序）；
// stop_first=true ：按"像不像号码行"排序，逐行识别，找到第一个手机号就停。
// 面积平均缩放（等价 cv2.INTER_AREA）：每个输出像素取源图对应整块的均值。
// 双线性在大幅缩小时只采样 2x2 个点，细笔画会丢失，检测器训练时用的是面积平均，必须对上。
// 只在源图两边都不小于目标尺寸时可用（纯缩小）；否则回退双线性。
static void ResizeArea(const Image& src, int dw, int dh, std::vector<uint8_t>& dst) {
    static std::vector<uint32_t> acc, cnt;
    acc.assign((size_t)dw * dh * 3, 0);
    cnt.assign((size_t)dw * dh, 0);
    for (int y = 0; y < src.h; ++y) {
        const int dy = (int)((int64_t)y * dh / src.h);
        const uint8_t* row = &src.rgb[(size_t)y * src.w * 3];
        uint32_t* arow = &acc[(size_t)dy * dw * 3];
        uint32_t* crow = &cnt[(size_t)dy * dw];
        for (int x = 0; x < src.w; ++x) {
            const int dx = (int)((int64_t)x * dw / src.w);
            arow[dx * 3] += row[x * 3];
            arow[dx * 3 + 1] += row[x * 3 + 1];
            arow[dx * 3 + 2] += row[x * 3 + 2];
            ++crow[dx];
        }
    }
    dst.resize((size_t)dw * dh * 3);
    for (size_t i = 0; i < cnt.size(); ++i) {
        const uint32_t c = cnt[i] ? cnt[i] : 1;
        dst[i * 3] = (uint8_t)(acc[i * 3] / c);
        dst[i * 3 + 1] = (uint8_t)(acc[i * 3 + 1] / c);
        dst[i * 3 + 2] = (uint8_t)(acc[i * 3 + 2] / c);
    }
}

// ------------------------------- 号码行检测器（可选，det_num） -------------------------------
// 一次调用同时给出"号码行"和"任意文字行"两张概率图，用来取代 DBNet + 号码行分类器两步。
// 训练时整图是直接拉伸到 S×S（不保比例），目标框上下各收缩 25%，所以这里的预处理和还原要对上。
static MsModel* g_ndet = nullptr;
static float g_ndet_t = 0.3f;        // 概率阈值
static bool g_ndet_fallback = true;  // 号码通道没框时，退回文字通道
static const float NDET_SHRINK = 0.25f;

// 概率图 -> 原图坐标的框；fx/fy 是"一个输出格子"对应原图多少像素
static void ProbToBoxes(const float* prob, int PH, int PW, int stride, float thr, float fx, float fy,
                        int iw, int ih, std::vector<Box>& out) {
    std::vector<uint8_t> bin((size_t)PH * PW);
    for (size_t i = 0; i < bin.size(); ++i) bin[i] = prob[i] >= thr;
    std::vector<int> label((size_t)PH * PW, 0);
    std::vector<int> stack;
    int cur = 0;
    for (int y = 0; y < PH; ++y) {
        for (int x = 0; x < PW; ++x) {
            size_t idx = (size_t)y * PW + x;
            if (!bin[idx] || label[idx]) continue;
            ++cur;
            int x0 = x, x1 = x, y0 = y, y1 = y, cnt = 0;
            double sum = 0;
            stack.clear();
            stack.push_back((int)idx);
            label[idx] = cur;
            while (!stack.empty()) {
                int q = stack.back();
                stack.pop_back();
                const int py = q / PW, px = q % PW;
                sum += prob[q];
                ++cnt;
                x0 = std::min(x0, px); x1 = std::max(x1, px);
                y0 = std::min(y0, py); y1 = std::max(y1, py);
                const int nx[4] = {px - 1, px + 1, px, px};
                const int ny[4] = {py, py, py - 1, py + 1};
                for (int k = 0; k < 4; ++k) {
                    if (nx[k] < 0 || ny[k] < 0 || nx[k] >= PW || ny[k] >= PH) continue;
                    int t = ny[k] * PW + nx[k];
                    if (bin[t] && !label[t]) { label[t] = cur; stack.push_back(t); }
                }
            }
            const int bh = y1 - y0 + 1;
            if (bh < 2 || cnt < 4) continue;
            const float ey = bh * NDET_SHRINK / (1.f - 2.f * NDET_SHRINK);   // 把训练时收缩掉的上下补回来
            Box b;
            b.x0 = std::max(0, (int)std::floor(x0 * fx));
            b.y0 = std::max(0, (int)std::floor((y0 - ey) * fy));
            b.x1 = std::min(iw - 1, (int)std::ceil((x1 + 1) * fx));
            b.y1 = std::min(ih - 1, (int)std::ceil((y1 + 1 + ey) * fy));
            b.score = (float)(sum / cnt);
            if (b.x1 > b.x0 && b.y1 > b.y0) out.push_back(b);
        }
    }
    (void)stride;
    std::stable_sort(out.begin(), out.end(), [](const Box& a, const Box& c) { return a.score > c.score; });
}

// 返回号码行框（按分数从高到低）和文字行框
static void DetectNum(MsModel& m, const Image& img, std::vector<Box>& num, std::vector<Box>& text, double& ms) {
    OH_AI_TensorHandle in = m.Input();
    size_t ndim = 0;
    const int64_t* shape = OH_AI_TensorGetShape(in, &ndim);
    const bool nchw = (ndim == 4 && shape[1] == 3);
    const int IH = (int)(nchw ? shape[2] : shape[1]);
    const int IW = (int)(nchw ? shape[3] : shape[2]);

    auto t_pre = Clock::now();
    static std::vector<uint8_t> resized;
    // 整图直接拉伸到 IW×IH，和训练一致；缩小时用面积平均（等价 INTER_AREA），放大时用双线性
    const bool area = img.w >= IW && img.h >= IH;
    if (area) ResizeArea(img, IW, IH, resized);
    else ResizeRegion(img, 0, 0, img.w, img.h, IW, IH, resized);
    const double t_rs = MsSince(t_pre);
    auto t_fill = Clock::now();
    static std::vector<float> host_in;
    host_in.resize((size_t)IH * IW * 3);
    FillInput(host_in.data(), shape, ndim, resized, IW, IH, DET_MEAN, DET_STD, DET_INPUT_BGR, 0.f);
    const double t_fl = MsSince(t_fill);
    auto t_cp = Clock::now();
    memcpy(OH_AI_TensorGetMutableData(in), host_in.data(), host_in.size() * sizeof(float));
    const double t_mc = MsSince(t_cp);
    g_t.det_pre += MsSince(t_pre);
    static int dbg_n = 0;
    const bool dump = dbg_n == 0;
    if (dbg_n < 3) {
        ++dbg_n;
        printf("  ndet pre: image %dx%d -> %dx%d (%s)  resize %.2f ms  normalize %.2f ms  copy %.2f ms\n",
               img.w, img.h, IW, IH, area ? "area" : "bilinear", t_rs, t_fl, t_mc);
        fflush(stdout);
    }
    if (dump) {   // 第一张图：把缩放后的图存下来，拿到服务器上和 Python 端逐像素对比
        FILE* f = fopen("ndet_resized.bin", "wb");
        if (f) { fwrite(resized.data(), 1, resized.size(), f); fclose(f); }
        printf("  saved ndet_resized.bin (%dx%d RGB uint8)\n", IW, IH);
    }

    auto t0 = Clock::now();
    OH_AI_TensorHandle out = m.Run();
    ms = MsSince(t0);
    g_t.det_run += ms;
    if (!out) return;

    auto t_post = Clock::now();
    size_t on = 0;
    const int64_t* os = OH_AI_TensorGetShape(out, &on);
    // [1,2,H,W] 或 [1,H,W,2]
    const bool och = (on == 4 && os[1] == 2);
    const int PH = (int)(och ? os[2] : os[1]);
    const int PW = (int)(och ? os[3] : os[2]);
    static std::vector<float> host;
    host.resize((size_t)PH * PW * 2);
    memcpy(host.data(), OH_AI_TensorGetData(out), host.size() * sizeof(float));
    static std::vector<float> c0, c1;
    c0.resize((size_t)PH * PW);
    c1.resize((size_t)PH * PW);
    if (och) {
        memcpy(c0.data(), host.data(), c0.size() * sizeof(float));
        memcpy(c1.data(), host.data() + c0.size(), c1.size() * sizeof(float));
    } else {
        for (size_t i = 0; i < c0.size(); ++i) { c0[i] = host[i * 2]; c1[i] = host[i * 2 + 1]; }
    }
    if (dump) {
        FILE* f = fopen("ndet_prob.bin", "wb");
        if (f) { fwrite(host.data(), sizeof(float), host.size(), f); fclose(f); }
        double s0 = 0, s1 = 0;
        float m0 = 0, m1 = 0;
        for (size_t i = 0; i < c0.size(); ++i) { s0 += c0[i]; m0 = std::max(m0, c0[i]); }
        for (size_t i = 0; i < c1.size(); ++i) { s1 += c1[i]; m1 = std::max(m1, c1[i]); }
        printf("  saved ndet_prob.bin  shape [%d,%d,2] %s  号码通道 均值 %.4f 最大 %.4f  文字通道 均值 %.4f 最大 %.4f\n",
               PH, PW, och ? "NCHW" : "NHWC", s0 / c0.size(), m0, s1 / c1.size(), m1);
        fflush(stdout);
    }
    const float fx = (float)img.w / PW, fy = (float)img.h / PH;
    ProbToBoxes(c0.data(), PH, PW, 4, g_ndet_t, fx, fy, img.w, img.h, num);
    if (g_ndet_fallback) ProbToBoxes(c1.data(), PH, PW, 4, g_ndet_t, fx, fy, img.w, img.h, text);
    g_t.det_post += MsSince(t_post);
}

// ------------------------------- 号码行分类器（可选） -------------------------------
// 给每个候选框打"含号码"的概率（line_cls/export.py 导出的 line_cls_bN.ms）。有它时 first 模式按分数排序，
// 低于 g_cls_t 的行不识别；没有时用原来的"连续窄字数"排序 + 表单门槛。
static MsModel* g_cls = nullptr;
static float g_cls_t = 0.05f;

// 输入 [B,32,256,1]（或 [B,1,32,256]），灰度，(g/255-0.5)/0.5，右侧补灰 128；和 line_cls/prepare.py 的 crop_line 一致
static std::vector<float> ClassifyLines(MsModel& cls, const Image& img, const std::vector<Box>& boxes) {
    std::vector<float> score(boxes.size(), 0.f);
    if (boxes.empty()) return score;
    OH_AI_TensorHandle in = cls.Input();
    size_t ndim = 0;
    const int64_t* shape = OH_AI_TensorGetShape(in, &ndim);
    const int B = ndim >= 1 ? std::max(1, (int)shape[0]) : 1;
    const bool nchw = (ndim == 4 && shape[1] == 1);
    const int CH = ndim == 4 ? (int)(nchw ? shape[2] : shape[1]) : 32;
    const int CW = ndim == 4 ? (int)(nchw ? shape[3] : shape[2]) : 256;
    const float pad = (128.f / 255.f - 0.5f) / 0.5f;
    static std::vector<float> buf;
    buf.resize((size_t)B * CH * CW);
    std::vector<uint8_t> crop;
    for (size_t s0 = 0; s0 < boxes.size(); s0 += B) {
        const size_t nb = std::min((size_t)B, boxes.size() - s0);
        std::fill(buf.begin(), buf.end(), pad);
        for (size_t k = 0; k < nb; ++k) {
            const Box& b = boxes[s0 + k];
            const int x0 = std::max(0, b.x0), y0 = std::max(0, b.y0);
            const int x1 = std::min(img.w - 1, b.x1), y1 = std::min(img.h - 1, b.y1);
            const int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
            if (bw < 3 || bh < 3) continue;
            const int tw = std::min(CW, std::max(1, (int)std::ceil(CH * (float)bw / bh)));
            ResizeRegion(img, x0, y0, bw, bh, tw, CH, crop);
            float* dst = buf.data() + k * (size_t)CH * CW;
            for (int y = 0; y < CH; ++y)
                for (int x = 0; x < tw; ++x) {
                    const uint8_t* q = &crop[((size_t)y * tw + x) * 3];
                    const float g = std::round(0.299f * q[0] + 0.587f * q[1] + 0.114f * q[2]);
                    dst[(size_t)y * CW + x] = (g / 255.f - 0.5f) / 0.5f;
                }
        }
        memcpy(OH_AI_TensorGetMutableData(in), buf.data(), buf.size() * sizeof(float));
        OH_AI_TensorHandle out = cls.Run();
        if (!out) break;
        const float* p = (const float*)OH_AI_TensorGetData(out);
        for (size_t k = 0; k < nb; ++k) score[s0 + k] = std::isfinite(p[k]) ? p[k] : 1.f;   // 算出 NaN/inf 时保守当成"可能有号码"
    }
    return score;
}

struct OcrResult {
    std::vector<Box> boxes;          // 实际识别过的框（顺序 = 识别顺序）
    std::vector<std::string> texts;
    std::vector<float> confs;
    std::vector<int> order;          // 每个识别过的框在候选框（阅读顺序）里的序号
    std::vector<int> runs;           // 每个识别过的框的连续窄字数（只有 first 模式会算）
    std::vector<float> cls;          // 每个识别过的框的分类器分数（有分类器时）
    int n_det = 0, n_cand = 0;       // 检测出的框数、通过宽高比过滤的候选框数
    bool stopped = false;            // 是否因为找到号码提前停止
    double det_ms = 0, rec_ms = 0, total_ms = 0;
};

// 号码行优先级：数越小越先识别。
// 11 位数字的一行，宽高比大约在 4 以上；带"手机："等前缀会更长；太长的行（>25）被压到 320 宽后容易认错，往后放。
static double PhonePriority(const Box& b) {
    double a = (double)(b.x1 - b.x0 + 1) / (double)(b.y1 - b.y0 + 1);
    if (a >= 4.0 && a <= 25.0) return std::fabs(std::log(a / 9.0));   // 0 ~ 1：越接近 9 越优先
    if (a > 25.0) return 2.0 + a / 100.0;
    return 4.0 + (4.0 - a);                                              // 2.5 ~ 4：最后
}

// 表单类图（候选行很多）用：号码常单独填在格子里，只有 11 位数字，宽高比约为 5。
// 在 469 张测试图上模拟：候选 > 15 行时切换，XFUND 平均识别行数 22.5 → 16.7，准确率不变，synth 不受影响。
static const int FORM_LINES = 15;
// 表单模式下只识别连续窄字数 ≥ FORM_GATE_K 的行（form_gate.py 模拟：k=5 手机号一张不漏，没号码的表单平均 789 → 610 ms）
static const int FORM_GATE_K = 5;
static double PhonePriorityForm(const Box& b) {
    double a = (double)(b.x1 - b.x0 + 1) / (double)(b.y1 - b.y0 + 1);
    return std::fabs(std::log(a / 5.0)) + ((a >= 3.0 && a <= 30.0) ? 0.0 : 10.0);
}

// 框内"最长一串连续窄字"的个数（"像不像数字"），用于排序。灰度按 0.299R + 0.587G + 0.114B。
static const int RANK_H = 48;   // 算特征前把框缩小到约这个高度（0 = 用原图分辨率）；32、40 在 XFUND 上会多丢 1 张图，48 不丢
static int DigitRun(const Image& img, const Box& b) {
    const int x0 = std::max(0, b.x0), y0 = std::max(0, b.y0);
    const int x1 = std::min(img.w - 1, b.x1), y1 = std::min(img.h - 1, b.y1);
    const int w = x1 - x0 + 1, h = y1 - y0 + 1;
    if (w < 5 || h < 5) return 0;
    // 转灰度和缩小合成一遍完成（结果等于先逐像素转灰度、再按 f×f 块平均），大图上的框只扫一遍原图像素
    const int f = std::max(1, RANK_H > 0 ? h / RANK_H : 1);
    const int sh = h / f, sw = w / f, ff = f * f;
    if (sw < 5 || sh < 5) return 0;
    std::vector<uint8_t> g((size_t)sw * sh);
    for (int y = 0; y < sh; ++y)
        for (int x = 0; x < sw; ++x) {
            int s = 0;
            for (int dy = 0; dy < f; ++dy) {
                const uint8_t* p = img.rgb.data() + ((size_t)(y0 + y * f + dy) * img.w + x0 + x * f) * 3;
                for (int dx = 0; dx < f; ++dx, p += 3) s += (p[0] * 299 + p[1] * 587 + p[2] * 114 + 500) / 1000;
            }
            g[(size_t)y * sw + x] = (uint8_t)(f == 1 ? s : (s + ff / 2) / ff);
        }
    return DigitRank::GlyphRun(g, sw, sh);
}

static OcrResult RunOcr(MsModel& det, MsModel& rec, const Image& img, const std::vector<std::string>& dict,
                        bool stop_first = false) {
    OcrResult r;
    auto t_all = Clock::now();
    g_t = Timing();
    auto keep = [](const Box& b) {   // 太短的框不可能是完整的手机号，跳过识别
        return (float)(b.x1 - b.x0 + 1) / (float)(b.y1 - b.y0 + 1) >= REC_MIN_ASPECT;
    };
    std::vector<Box> cand;
    bool pre_ranked = false;         // 号码行检测器给的框已经按分数排好，不用再排序
    if (g_ndet) {
        std::vector<Box> nb, tb;
        DetectNum(*g_ndet, img, nb, tb, r.det_ms);
        r.n_det = (int)(nb.size() + tb.size());
        // 检测器已经判断过"这是不是号码行"，不再按宽高比过滤：补回上下收缩量后宽高比会减半，容易误杀
        for (const Box& b : nb) cand.push_back(b);
        const size_t n_num = cand.size();
        for (const Box& b : tb) {    // 兜底：号码通道没覆盖到的文字行排在后面
            if (!keep(b)) continue;
            const int cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2;
            bool dup = false;
            for (size_t i = 0; i < n_num && !dup; ++i)
                dup = cx >= cand[i].x0 && cx <= cand[i].x1 && cy >= cand[i].y0 && cy <= cand[i].y1;
            if (!dup) cand.push_back(b);
        }
        pre_ranked = true;
    } else {
        std::vector<Box> boxes = Detect(det, img, r.det_ms);
        r.n_det = (int)boxes.size();
        for (const Box& b : boxes) if (keep(b)) cand.push_back(b);
    }
    r.n_cand = (int)cand.size();
    if (!stop_first) {
        r.boxes = cand;
        RecognizeBatch(rec, img, r.boxes, dict, r.texts, r.confs, r.rec_ms);
        for (int i = 0; i < (int)cand.size(); ++i) r.order.push_back(i);
    } else {
        std::vector<int> idx(cand.size());
        for (int i = 0; i < (int)idx.size(); ++i) idx[i] = i;
        // 排序：先按"连续窄字数离 11 有多近"，相同时按框的形状（候选行多 → 按表单排序）
        auto t_rank = Clock::now();
        std::vector<int> runs(cand.size(), -1);
        std::vector<float> score;
        const bool form = (int)cand.size() > FORM_LINES;
        if (pre_ranked) {
            // 检测器已按"是号码行"的概率排好序，号码框在前、兜底的文字框在后
        } else if (g_cls) {
            // 分类器：按"含号码"概率从高到低识别，低于阈值的行不识别（至少认 1 行）
            score = ClassifyLines(*g_cls, img, cand);
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return score[a] > score[b]; });
            const size_t keep = std::max<size_t>(1, std::count_if(score.begin(), score.end(), [](float v) { return v >= g_cls_t; }));
            if (idx.size() > keep) idx.resize(keep);
        } else {
            for (size_t i = 0; i < cand.size(); ++i) runs[i] = DigitRun(img, cand[i]);
            auto pri = [&](int i) { return form ? PhonePriorityForm(cand[i]) : PhonePriority(cand[i]); };
            std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
                const double da = DigitRank::Priority(runs[a]), db = DigitRank::Priority(runs[b]);
                if (da != db) return da < db;
                return pri(a) < pri(b);
            });
            if (form && FORM_GATE_K > 0)   // 表单：连续窄字太少的行不可能是号码，直接跳过
                idx.erase(std::remove_if(idx.begin(), idx.end(), [&](int i) { return runs[i] < FORM_GATE_K; }), idx.end());
        }
        g_t.rank = MsSince(t_rank);   // 排序耗时（有分类器时 = 分类器裁图 + 打分）
        // auto + 表单：要识别很多行，每行来回切核的开销会抵消绑大核的好处 → 识别期间整段放开到所有核
        const bool free_rec = g_auto && g_split && form;
        if (free_rec) { sched_setaffinity(0, sizeof(g_cpu_all), &g_cpu_all); g_split = false; }
        std::vector<Box> one(1);
        std::vector<std::string> t;
        std::vector<float> c;
        for (int i : idx) {
            one[0] = cand[i];
            double ms = 0;
            RecognizeBatch(rec, img, one, dict, t, c, ms);
            r.rec_ms += ms;
            r.boxes.push_back(cand[i]);
            r.texts.push_back(t[0]);
            r.confs.push_back(c[0]);
            r.order.push_back(i);
            r.runs.push_back(runs[i]);
            if (!score.empty()) r.cls.push_back(score[i]);
            if (PhoneRules::HasPhone(t[0])) { r.stopped = true; break; }   // 找到号码就停（手机、座机、400/800、身份证号都算）
        }
        if (free_rec) { g_split = true; sched_setaffinity(0, sizeof(g_cpu_big), &g_cpu_big); }
    }
    r.total_ms = MsSince(t_all);
    return r;
}

// 绑核：big / mid / little / bigmid（按各核最高频率自动分组），none = 不绑（系统自己调度），
// split = CPU 计算绑大核、调 NPU 时放开到所有核；auto = split，但候选行 > 15 的图识别期间整段放开
static void PinCpus(const char* which) {
    if (!which || !strcmp(which, "none")) { REPORT("cpu: not pinned\n"); return; }
    std::vector<std::pair<int, long>> cores;   // (编号, 最高频率 kHz)
    for (int c = 0; c < 64; ++c) {
        char path[96];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        long khz = 0;
        if (fscanf(f, "%ld", &khz) == 1) cores.push_back({c, khz});
        fclose(f);
    }
    if (cores.empty()) { REPORT("cpu: cannot read core frequencies, not pinned\n"); return; }
    long lo = cores[0].second, hi = cores[0].second;
    for (auto& c : cores) { lo = std::min(lo, c.second); hi = std::max(hi, c.second); }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_ZERO(&g_cpu_all);
    CPU_ZERO(&g_cpu_wait);
    std::string picked;
    g_auto = !strcmp(which, "auto");             // auto = split + 表单图识别期间不切核
    const bool splitmid = !strcmp(which, "splitmid");   // splitmid：同 split，但等 NPU 时只放开到大核+中核
    const bool split = g_auto || splitmid || !strcmp(which, "split");   // split：CPU 计算用大核，调 NPU 时放开到所有核
    for (auto& c : cores) {
        CPU_SET(c.first, &g_cpu_all);
        if (!splitmid || c.second != lo) CPU_SET(c.first, &g_cpu_wait);
        const bool big = c.second == hi, little = c.second == lo, mid = !big && !little;
        const bool take = (!strcmp(which, "big") && big) || (split && big) || (!strcmp(which, "mid") && mid) ||
                          (!strcmp(which, "little") && little) || (!strcmp(which, "bigmid") && !little);
        if (take) { CPU_SET(c.first, &set); picked += std::to_string(c.first) + " "; }
    }
    if (picked.empty()) { REPORT("cpu: no core matches '%s', not pinned\n", which); return; }
    const int rc = sched_setaffinity(0, sizeof(set), &set);
    if (split && rc == 0) { g_cpu_big = set; g_split = true; }
    REPORT("cpu: pin %s -> cores [ %s] %s%s\n", which, picked.c_str(), rc == 0 ? "ok" : strerror(errno),
           splitmid ? "  (big+mid cores while waiting for NPU)"
           : g_auto ? "  (all cores while waiting for NPU; forms: all cores during recognition)"
                  : split ? "  (all cores while waiting for NPU)" : "");
}

// 把识别过的行按阅读顺序排好，用完整规则提取号码（含跨行拼接）
static std::vector<PhoneRules::Match> FinalPhones(const OcrResult& r) {
    std::vector<int> k(r.order.size());
    for (int i = 0; i < (int)k.size(); ++i) k[i] = i;
    std::sort(k.begin(), k.end(), [&](int a, int b) { return r.order[a] < r.order[b]; });
    std::vector<std::string> texts;
    std::vector<float> confs;
    for (int i : k) { texts.push_back(r.texts[i]); confs.push_back(r.confs[i]); }
    return PhoneRules::ExtractLines(texts, confs);
}

static std::string JsonStr(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o + "\"";
}

static bool EndsWith(const std::string& s, const char* suf) {
    size_t n = strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

// 批量模式：list.txt 每行一个图片路径（相对 list.txt 所在目录），结果逐张写成 jsonl
static int RunBatch(MsModel& det, MsModel& rec, const std::vector<std::string>& dict, const std::string& list_path,
                    const std::string& out_path, bool stop_first) {
    std::string base = list_path.substr(0, list_path.find_last_of('/') + 1);
    std::ifstream fin(list_path);
    std::vector<std::string> names;
    for (std::string line; std::getline(fin, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) names.push_back(line);
    }
#ifdef OCR_HAP
    if (names.empty()) { REPORT("empty list\n"); return 1; }
#endif
    FILE* fo = fopen(out_path.c_str(), "w");
    if (!fo) { printf("cannot write %s\n", out_path.c_str()); return 1; }
    printf("batch: %zu images -> %s  mode=%s\n", names.size(), out_path.c_str(),
           stop_first ? "first (stop at first phone)" : "all");

    // 预热：第一张图跑 3 次，不计时
    if (!names.empty()) {
        Image w;
        if (LoadImage((base + names[0]).c_str(), w))
            for (int i = 0; i < 3; ++i) {
#ifdef OCR_HAP
                if (OcrCancelled()) { fclose(fo); return 2; }
#endif
                RunOcr(det, rec, w, dict, stop_first);
            }
    }
    double sum_total = 0, sum_det = 0, sum_rec = 0, sum_load = 0, sum_find = 0, sum_lines = 0;
    int ok = 0, fail = 0;
    for (size_t k = 0; k < names.size(); ++k) {
#ifdef OCR_HAP
        if (OcrCancelled()) { fclose(fo); return 2; }
#endif
        Image img;
        auto t_load = Clock::now();
        const bool loaded = LoadImage((base + names[k]).c_str(), img);
        const double load_ms = MsSince(t_load);   // 读文件 + 解码
        if (!loaded) {
            fprintf(fo, "{\"image\":%s,\"error\":\"load failed\"}\n", JsonStr(names[k]).c_str());
            ++fail;
            continue;
        }
        OcrResult r = RunOcr(det, rec, img, dict, stop_first);
#ifdef OCR_HAP
        if (g_predictFailed) { fclose(fo); return 1; }
#endif
        auto t_find = Clock::now();
        std::vector<PhoneRules::Match> phones = FinalPhones(r);
        const double find_ms = MsSince(t_find);   // 从文字里找号码（完整规则）
        sum_lines += (double)r.boxes.size();
        sum_total += r.total_ms; sum_det += r.det_ms; sum_rec += r.rec_ms; ++ok;
        sum_load += load_ms; sum_find += find_ms;
        fprintf(fo, "{\"image\":%s,\"w\":%d,\"h\":%d,\"n_det\":%d,\"total_ms\":%.1f,\"det_ms\":%.1f,\"rec_ms\":%.1f,"
                    "\"det_pre\":%.1f,\"det_post\":%.1f,\"rec_pre\":%.1f,\"rank_ms\":%.2f,\"cpu\":%d,\"load_ms\":%.2f,\"find_ms\":%.4f,\"n_phones\":%zu,"
                    "\"n_cand\":%d,\"n_rec\":%zu,\"stopped\":%s,\"mode\":\"%s\",\"lines\":[",
                JsonStr(names[k]).c_str(), img.w, img.h, r.n_det, r.total_ms, r.det_ms, r.rec_ms, g_t.det_pre,
                g_t.det_post, g_t.rec_pre, g_t.rank, sched_getcpu(), load_ms, find_ms, phones.size(), r.n_cand, r.boxes.size(),
                r.stopped ? "true" : "false", stop_first ? "first" : "all");
        for (size_t i = 0; i < r.boxes.size(); ++i) {
            const Box& b = r.boxes[i];
            fprintf(fo, "%s{\"text\":%s,\"conf\":%.4f,\"box\":[%d,%d,%d,%d],\"run\":%d,\"cls\":%.4f}", i ? "," : "",
                    JsonStr(r.texts[i]).c_str(), r.confs[i], b.x0, b.y0, b.x1, b.y1,
                    i < r.runs.size() ? r.runs[i] : -1, i < r.cls.size() ? r.cls[i] : -1.f);
        }
        fprintf(fo, "],\"phones\":[");
        for (size_t i = 0; i < phones.size(); ++i)
            fprintf(fo, "%s{\"n\":%s,\"k\":\"%s\"}", i ? "," : "", JsonStr(phones[i].number).c_str(),
                    phones[i].kind.c_str());
        fprintf(fo, "]}\n");
        fflush(fo);
        if ((k + 1) % 20 == 0 || k + 1 == names.size())
            REPORT("[%zu/%zu] avg total=%.1fms det=%.1fms rec=%.1fms lines=%.1f load=%.1fms find=%.3fms\n", k + 1,
                   names.size(), sum_total / ok, sum_det / ok, sum_rec / ok, sum_lines / ok, sum_load / ok,
                   sum_find / ok);
    }
    const bool writeError = ferror(fo) != 0;
    if (fclose(fo) != 0 || writeError) return 1;
    REPORT("done: %d ok, %d failed, avg total=%.1fms load=%.1fms find=%.3fms\n", ok, fail, ok ? sum_total / ok : 0.0,
           ok ? sum_load / ok : 0.0, ok ? sum_find / ok : 0.0);
#ifdef OCR_HAP
    if (!ok) return 1;
#endif
    if (g_chunk_lines) REPORT("long-line chunking: %ld lines split into %ld pieces\n", g_chunk_lines, g_chunk_pieces);
    return 0;
}

// 分类器先试 NPU，NPU 加载失败（有不支持的算子）再用 CPU
// 路径末尾加 "@cpu"（如 line_cls.ms@cpu）表示只用 CPU，用来和 NPU 对比结果
static bool LoadCls(MsModel& cls, const char* path_arg, int threads) {
    std::string path = path_arg;
    if (EndsWith(path, "@cpu")) {
        path.resize(path.size() - 4);
        REPORT("  line classifier: CPU only, fp32\n");
        return cls.Load(path.c_str(), threads, false, false);
    }
    if (cls.Load(path.c_str(), threads, true)) return true;
    REPORT("  line classifier: NPU failed, try CPU\n");
    if (cls.model) OH_AI_ModelDestroy(&cls.model);
    cls.model = nullptr;
    cls.ctx = nullptr;
    return cls.Load(path.c_str(), threads, false, false);
}

#ifdef OCR_HAP
int OcrMain(int argc, char** argv) {
    // CLI starts a fresh process. The HAP re-enters on a single native worker.
    g_predictFailed = false;
    g_cls = g_ndet = nullptr;
    g_t = {};
    g_split = g_auto = false;
    g_chunk_lines = g_chunk_pieces = 0;
#else
int main(int argc, char** argv) {
#endif
    if (argc < 5) {
        printf("usage: %s <det.ms> <rec.ms> <dict.txt> <image> [loops=1] [threads=2]\n", argv[0]);
        printf("       %s <det.ms> <rec.ms> <dict.txt> <list.txt> <out.jsonl> [threads=2] [all|first] [split|splitmid|auto|none|big|mid|little|bigmid] [line_cls.ms|-] [threshold=0.05] [num_det.ms|-] [ndet_threshold=0.3] [chunk_gate=10, 0=off]   (batch, default splitmid)\n", argv[0]);
        printf("  all = recognize every candidate line; first = rank lines, stop at the first phone number\n");
        return 1;
    }
    const bool batch = EndsWith(argv[4], ".txt");
    std::vector<std::string> dict = LoadDict(argv[3]);
    printf("dict size %zu\n", dict.size());

    if (batch) {
        if (argc < 6) { printf("batch mode needs <out.jsonl>\n"); return 1; }
        int threads = argc > 6 ? std::max(1, atoi(argv[6])) : 2;
        MsModel det, rec;
        if (!det.Load(argv[1], threads, DET_USE_NPU) || !rec.Load(argv[2], threads, REC_USE_NPU)) return 1;
        const bool stop_first = argc > 7 && strcmp(argv[7], "first") == 0;
        MsModel cls, ndet;
        if (argc > 9 && strcmp(argv[9], "-") != 0 && LoadCls(cls, argv[9], threads)) g_cls = &cls;
#ifdef OCR_HAP
        if (!g_cls) { REPORT("line classifier unavailable\n"); return 1; }
#endif
        if (argc > 10) g_cls_t = (float)atof(argv[10]);
        if (g_cls) printf("line classifier: %s  threshold=%.3f\n", argv[9], g_cls_t);
        if (argc > 11 && strcmp(argv[11], "-") != 0 && LoadCls(ndet, argv[11], threads)) g_ndet = &ndet;
        if (argc > 12) g_ndet_t = (float)atof(argv[12]);
        if (g_ndet) printf("number-line detector: %s  threshold=%.3f  (replaces det + classifier)\n", argv[11], g_ndet_t);
        if (argc > 13) g_chunk_gate = (float)atof(argv[13]);
        printf("long-line chunking: %s (aspect > %.1f, gap >= %d px)\n", g_chunk_gate > 0 ? "on" : "off", g_chunk_gate, g_chunk_gap);
        if (argc > 14) PhoneRules::g_idcard = atoi(argv[14]) != 0;
        printf("ID card numbers: %s\n", PhoneRules::g_idcard ? "on" : "off");
        if (argc > 15) PhoneRules::g_bankcard = atoi(argv[15]) != 0;
        printf("Bank card numbers: %s\n", PhoneRules::g_bankcard ? "on" : "off");
        PinCpus(argc > 8 ? argv[8] : "splitmid");   // 默认 splitmid：469 张实测 检测+识别平均 122 ms（split 129，不绑核 140）
        return RunBatch(det, rec, dict, argv[4], argv[5], stop_first);
    }

    int loops = argc > 5 ? std::max(1, atoi(argv[5])) : 1;
    int threads = argc > 6 ? std::max(1, atoi(argv[6])) : 2;
    const bool stop_first = argc > 7 && strcmp(argv[7], "first") == 0;
    printf("mode=%s\n", stop_first ? "first" : "all");
    PinCpus(argc > 8 ? argv[8] : "splitmid");   // 默认 splitmid：469 张实测 检测+识别平均 122 ms（split 129，不绑核 140）
    Image img;
    auto t_load = Clock::now();
    if (!LoadImage(argv[4], img)) {
        printf("load image failed: %s\n", argv[4]);
        return 1;
    }
    printf("image %s: %dx%d  load+decode=%.1fms\n", argv[4], img.w, img.h, MsSince(t_load));

    MsModel det, rec, cls, ndet;
    if (!det.Load(argv[1], threads, DET_USE_NPU) || !rec.Load(argv[2], threads, REC_USE_NPU)) return 1;
    if (argc > 9 && strcmp(argv[9], "-") != 0 && LoadCls(cls, argv[9], threads)) g_cls = &cls;
    if (argc > 10) g_cls_t = (float)atof(argv[10]);
    if (g_cls) printf("line classifier: %s  threshold=%.3f\n", argv[9], g_cls_t);
    if (argc > 11 && strcmp(argv[11], "-") != 0 && LoadCls(ndet, argv[11], threads)) g_ndet = &ndet;
    if (argc > 12) g_ndet_t = (float)atof(argv[12]);
    if (g_ndet) printf("number-line detector: %s  threshold=%.3f  (replaces det + classifier)\n", argv[11], g_ndet_t);
    if (argc > 13) g_chunk_gate = (float)atof(argv[13]);
    printf("long-line chunking: %s (aspect > %.1f, gap >= %d px)\n", g_chunk_gate > 0 ? "on" : "off", g_chunk_gate, g_chunk_gap);
    if (argc > 14) PhoneRules::g_idcard = atoi(argv[14]) != 0;
    printf("ID card numbers: %s\n", PhoneRules::g_idcard ? "on" : "off");
    if (argc > 15) PhoneRules::g_bankcard = atoi(argv[15]) != 0;
    printf("Bank card numbers: %s\n", PhoneRules::g_bankcard ? "on" : "off");

    for (int it = 0; it < loops; ++it) {
        OcrResult r = RunOcr(det, rec, img, dict, stop_first);
        const bool verbose = (it == loops - 1);
        auto t_find = Clock::now();
        std::vector<PhoneRules::Match> phones = FinalPhones(r);
        const double find_ms = MsSince(t_find);
        if (verbose)
            for (size_t i = 0; i < r.boxes.size(); ++i) {
                const Box& b = r.boxes[i];
                printf("  box[%d,%d,%d,%d] %.2f  \"%s\"  conf=%.3f\n", b.x0, b.y0, b.x1, b.y1, b.score,
                       r.texts[i].c_str(), r.confs[i]);
            }
        int skipped = r.n_det - r.n_cand;
        printf("[run %d] boxes=%d (cand %d, rec %zu, skip %d%s)  det=%.1fms  rec=%.1fms  total=%.1fms\n", it + 1,
               r.n_det, r.n_cand, r.boxes.size(), skipped, r.stopped ? ", stopped early" : "", r.det_ms, r.rec_ms,
               r.total_ms);
        printf("        det pre/run/post = %.1f / %.1f / %.1f ms   rec pre/run/post = %.1f / %.1f / %.1f ms   rank=%.2fms   find=%.3fms\n",
               g_t.det_pre, g_t.det_run, g_t.det_post, g_t.rec_pre, g_t.rec_run, g_t.rec_post, g_t.rank, find_ms);
        if (verbose) {
            printf("phones:");
            if (phones.empty()) printf(" (none)");
            for (auto& p : phones)
                printf(" %s(%s%s%s, %.2f)", p.number.c_str(), p.kind.c_str(), p.carrier.empty() ? "" : " ",
                       p.carrier.c_str(), p.score);
            printf("\n");
        }
    }
    return 0;
}
