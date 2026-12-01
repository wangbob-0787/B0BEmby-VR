/*
 * B0BEmby VR —— OpenXR 会话与立体渲染（2026-10-05 起）
 *
 * 背景：父亲要把播放界面做成 VR 原生（PICO 影院模式）。原来的「2D 面板模式」下
 * PICO 会把应用放进一块虚拟屏，只给光点与扳机；要拿⭕键、A/B 键、摇杆原始值、
 * 以及把视频/字幕/弹幕/控制条各画成独立图层，必须自己接 VR 运行时。
 *
 * 路线：官方 OpenXR（Khronos loader，PICO OS ≥ 5.9 支持；本机 5.13.7）。
 * 参考实现：PICO 官方 OpenXR_VideoPlayer_Demo 的会话骨架。
 *
 * 这一步（第一步）只做「能出画面」：
 *   黑底 + 正前方 3.2m 一块 16:9 平面（纯色），双眼立体渲染。
 * 出画面后再做：把面板纹理（现有 Compose 界面）贴上去 → 接手柄输入（第二步）。
 */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <cstdlib>
#include <cstdio>
#include <sys/stat.h>
#include <cstring>
#include <string>
#include <cstring>
#include <thread>
#include <vector>

#include <android/log.h>
#include <jni.h>
#include <dlfcn.h>

/*
 * 头文件顺序有讲究（run 91 实测踩坑）：
 * OpenXR 的 openxr_platform.h 依赖 GLES 的类型定义，必须在 GLES 头**之后**；
 * 但 NDK 的 GLES2/gl2ext.h 又要求 gl2.h 先定义 GL_APIENTRYP 等宏，
 * 单独先引 gl2ext.h 会报「expected ')' / unknown type name 'GLenum'」。
 * 因此：GLES3/gl3.h（它自己引 gl2.h）→ GLES2/gl2ext.h → openxr 头。
 */
#include <EGL/egl.h>

// 深度零拷贝 S1：渲染上下文内的 LiteRT 环境（实现在 depth_litert_gl.cpp）
extern "C" bool depthGlPipeWarmupIfPending();
extern "C" void depthGlPipeTick();
extern "C" void depthGlPipeStartShared();
extern "C" bool depthGlPipeGlEnsure();
extern "C" void depthGlPipeScaleFrame(unsigned int srcTex);
extern "C" void depthGlPipeDepthToTexture(unsigned int dstTex, int dstW, int dstH, int invert);
extern "C" int depthGlPipeMode();
extern "C" void depthGlPipeNotifyFrame();
extern "C" void depthGlPipeProbeDepthTexture(unsigned int tex, int w, int h);
extern "C" void depthGlPipeDumpTexture(unsigned int tex, int w, int h);
extern "C" int depthGlPipeReadOutput(float* dst, int maxCount);
extern "C" int depthGlPipeOutSeq();
extern "C" void depthGlPipeNormDepth(unsigned int dstTex, unsigned int prevTex, float lo, float hi, float smooth, int invert, int first);
extern "C" void depthGlPipeProbeTexture(unsigned int tex, const char* tag);
extern "C" void depthGlPipeGetSpan(float* lo, float* hi);
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

/*
 * 平台扩展类型（XrInstanceCreateInfoAndroidKHR / XrGraphicsBindingOpenGLESAndroidKHR /
 * XrSwapchainImageOpenGLESKHR …）都被 openxr_platform.h 用宏开关包着，
 * 不定义这两个宏整段就被跳过 —— run 92 报「unknown type name
 * XrInstanceCreateInfoAndroidKHR」就是这个原因。必须在包含前定义。
 */
#define XR_USE_PLATFORM_ANDROID 1
#define XR_USE_GRAPHICS_API_OPENGL_ES 1

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

/*
 * PICO 专有扩展（2026-10-14）：合成层增强 / 固定注视点渲染 / 自适应分辨率。
 * 定义逐字抄在 pico_ext.h 里（PICO Native XR SDK 3.0.0，见该文件头注释）。
 */
#include "pico_ext.h"

#define TAG "B0BEmbyVR-Native"
#define LOGI_RAW(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

/* 当前正在显示的这一帧的片源时间（纳秒）。
 * 说明：渲染层主结构 g 定义在文件后部，而参数对账代码在文件前部，
 * 所以这里用一个文件级全局来承载，避免前部代码引用后部结构。 */
static std::atomic<long long> gVideoFramePtsNs{-1};

/*
 * 杜比逐帧参数：内核（libavcodec 里的 mediacodec 补丁）把每帧的还原参数写进
 * 默认可见性的全局符号，这里按需取地址。取不到（还没起播 / 内核没打补丁）
 * 就保持空指针，原有画面逻辑不受影响。
 *
 * 为什么不用 JNI：解码线程里 FindClass 拿不到应用的类加载器，取到的会是空。
 */
static volatile float *g_doviFlat = nullptr;
static volatile int   *g_doviReady = nullptr;
static volatile int   *g_doviSeq = nullptr;
static int g_doviLastSeq = -1;
/* 是否由渲染层做杜比还原（2026-11-13）。默认关：内核还原是已验证的路。 */
static std::atomic<int> gDvRendererReshape{0};
/*
 * 本次播放是不是杜比 P5（2026-11-16 父亲定：非 P5 的片子一律不许走新路径）。
 *
 * 由应用在起播时置 0、在自管解码真的从码流里解出 RPU 之后置 1。
 * 不能拿「参数文件在不在」当判据：换片时那份文件可能还留着，上一部 P5 的参数
 * 就会被套到普通片子上，整幅画面变成色块。
 */
static std::atomic<int> gDvStreamActive{0};
/* 画面直出（定位用，2026-11-16）：跳过全部颜色处理与输出转换，直接吐取样值。 */
std::atomic<int> gRawVideo{0};
/* HDR10 高光压缩的可调项（调参 hdr10_knee / hdr10_peak）：改文件即生效，不用重编 */
std::atomic<float> gHdr10Knee{200.f};   // 从多少尼特开始压高光
std::atomic<float> gHdr10Peak{52.f};    // 压到多少尼特（屏幕目标峰值）
/* 曝光与显示曲线：压 knee 会连中间调一起去饱和（海水发灰），整体压暗必须单独用曝光 */
std::atomic<float> gHdr10Exposure{0.21f};
std::atomic<float> gHdr10Gamma{0.74f};
/* 杜比 P5 亮度曲线三项（调参 dovi_white / dovi_knee / dovi_gamma） */
std::atomic<float> gDoviWhite{200.f};
std::atomic<float> gDoviKnee{0.75f};
std::atomic<float> gDoviGamma{2.2f};
/* 取样导出：调参 dump_raw=1 时，视频层画完回读中心点与网格均值，写一行日志 */
static std::atomic<int> gDumpRaw{0};
static std::atomic<int> gDumpRawDone{0};
/* 跳转后"抽干"请求：解码器交帧阻塞时，由渲染线程连续取帧把队列腾空 */
std::atomic<int> gVideoDrainReq{0};
static bool g_doviLogged = false;

/*
 * 从内核写的参数文件读进来（路径由应用启动时通过环境变量 B0B_DOVI_PATH 给它）。
 * 只在文件变化时读一次；读失败就保持空，着色器继续走原路。
 */
static float gDvFileBuf[128];
static volatile float *g_doviFlatFile = nullptr;
static long long gDvFileStamp = -1;   /* 秒+纳秒合成，秒级时间戳抓不到同秒内的更新 */
/*
 * 参数文件此刻是否代表「正在播的这部片」（2026-11-16）。
 *
 * 文件只在播杜比片源时存在（自管解码起播会先删旧文件），所以文件不在就等于
 * 当前不是杜比片源。必须用它来否决还原：内存里那 128 个浮点是上一部片的，
 * 留下继续套用会让普通片源也走杜比链路，画面完全不对。
 */
static bool gDvFileValid = false;

/*
 * 按帧参数表（2026-11-21）：Kotlin 解出来的参数带着「这一帧的片源时间」直传过来，
 * 渲染时用**当前显示帧的时间**查"不超过它的最近一项"。
 *
 * 为什么不走文件：参数按场景变，写盘再按 mtime 重读，写入时刻与显示时刻差好几帧
 * （显示侧有 187ms 环形缓冲），切场景那一瞬就是"新画面用旧参数"，颜色跳一下。
 * 单写（解码线程）单读（渲染线程），用一把短锁保护。
 */
struct DvPtEntry {
    long long ptsNs;
    int count;
    float data[128];
};
static const int DV_PTS_CAP = 64;
static DvPtEntry gDvPtsRing[DV_PTS_CAP];
/* 按帧取到的参数副本（g_doviFlat 指向它，渲染时直接用） */
static float gDvPtsActive[128];
static int gDvPtsCount = 0;
static pthread_mutex_t gDvPtsLock = PTHREAD_MUTEX_INITIALIZER;
static long long gDvGen = 0;          /* 只接受 >= 这个代次的推送 */
static long long gDvLastPushPtsNs = -1;
static long long gDvLastLookupPtsNs = -1;
/*
 * 当前显示的这一帧是否取到了参数（1 = 取到）。
 * Kotlin 侧用它在"收黑幕"和"放声音"两个闸门上问同一句话，
 * 保证用户第一眼看到的就是正确颜色（父亲 2026-11-21）。
 */
static std::atomic<int> gDvFrameReady{0};
/* 本帧用的是否是"时间接近的新鲜参数"（收黑幕用这一问；放行用上面那一问） */
static std::atomic<int> gDvFrameFresh{0};

/*
 * 最后一套**真正用过的**有效参数（豆豆 2026-11-21）。
 *
 * 为什么需要：跳转开始时清表 + 删文件，渲染层立刻"取不到参数"→ 关还原；
 * 但 VR 渲染每帧都在重画同一张纹理（冻结期也一样），于是那张旧画面当场变紫。
 * 清表/删文件都不动这里，所以冻结期沿用的还是它原来那套 → 颜色不变。
 * 新帧解冻时走"表命中 / 文件有效"第 1、2 档，不会用到上一段的参数。
 */
static float gDvLastGood[128];
static std::atomic<int> gDvHasLastGood{0};

/*
 * 冻结期（2026-11-21）：跳转已经认领、新画面还没放行。
 * 这段时间里屏幕上是**上一帧**（VR 每帧重画同一张纹理），所以参数必须沿用它原来那套，
 * 不能被"新片刚写进来的参数"覆盖 —— 否则冻住的旧画面会被套上新场景的颜色（偏紫）。
 */

/*
 * 保持期（2026-11-21，取代"冻结 + 最后一套"的组合）：
 * 跳转已经认领、新画面还没放行 —— 这段时间**根本不取参**，
 * 直接沿用 g_doviFlat 里上一次上色用的那套。屏幕上是上一帧，颜色自然不变。
 * 少一个状态，就没有"冻结算不算就绪"这种语义污染（豆豆的建议）。
 */
static std::atomic<int> gDvHold{0};


/**
 * 用当前显示帧的时间查参数（不超过它的最近一项）。
 * 返回 false = 没命中，调用方退回文件里的兜底参数。
 */
static bool dvPickByPts(long long ptsNs, float *out, int cap)
{
    if (ptsNs <= 0) return false;
    /* 只认"离当前显示帧 2 秒以内"的项：宁可这一帧不还原，也不要用错场景的参数 */
    const long long kMaxDeltaNs = 2000000000LL;
    bool hit = false;
    bool fromFuture = false;
    pthread_mutex_lock(&gDvPtsLock);
    DvPtEntry *best = nullptr;
    for (int i = 0; i < gDvPtsCount; i++) {
        DvPtEntry &e = gDvPtsRing[i];
        if (e.ptsNs <= ptsNs && ptsNs - e.ptsNs <= kMaxDeltaNs &&
            (best == nullptr || e.ptsNs > best->ptsNs)) {
            best = &e;
        }
    }
    if (best == nullptr) {
        /*
         * 表里最小一项都比当前显示帧晚（跳转/起播头一帧常见：参数是按关键帧推的，
         * 而首帧显示时间可能略早）。这时用最接近的一项，并用日志标明"略晚"，
         * 总比整帧不还原（明显偏色）好（豆豆 2026-11-21 的判断）。
         */
        for (int i = 0; i < gDvPtsCount; i++) {
            DvPtEntry &e = gDvPtsRing[i];
            if (e.ptsNs > ptsNs && e.ptsNs - ptsNs <= kMaxDeltaNs &&
                (best == nullptr || e.ptsNs < best->ptsNs)) {
                best = &e;
                fromFuture = true;
            }
        }
    }
    if (best != nullptr) {
        const int n = best->count < cap ? best->count : cap;
        memcpy(out, best->data, (size_t) n * sizeof(float));
        hit = true;
        if (best->ptsNs != gDvLastLookupPtsNs) {
            gDvLastLookupPtsNs = best->ptsNs;
            LOGI_RAW("按帧取参|取到 pts=%.3f|显示帧 pts=%.3f|差=%lldms%s",
                     (double) best->ptsNs / 1e9, (double) ptsNs / 1e9,
                     (long long) ((ptsNs - best->ptsNs) / 1000000),
                     fromFuture ? "（略晚）" : "");
        }
    }
    pthread_mutex_unlock(&gDvPtsLock);
    return hit;
}

static void dvLoadFromFile()
{
    static bool once;
    if (!once) { once = true; LOGI_RAW("读取杜比参数：调用到了"); }
    const char *path = getenv("B0B_DOVI_PATH");
    if (!path || !path[0]) return;
    struct stat st;
    if (stat(path, &st) != 0) {
        if (gDvFileValid) {
            gDvFileValid = false;
            gDvFileStamp = -1;
            LOGI_RAW("杜比参数文件已消失，还原关闭（当前片源不是杜比）");
        }
        return;
    }
    const long long stamp = (long long) st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    if (stamp == gDvFileStamp) { g_doviFlat = g_doviFlatFile; return; }
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    size_t got = fread(gDvFileBuf, sizeof(float), 128, fp);
    fclose(fp);
    if (got < 3) return;
    gDvFileStamp = stamp;
    gDvFileValid = true;
    g_doviFlatFile = gDvFileBuf;
    g_doviFlat = g_doviFlatFile;
    /*
     * 注意：这里**不能**顺手把渲染层还原打开（2026-11-14 教训）。
     * 之前写成"参数读到就 store(1)"，等于把调参开关架空 —— 一旦文件存在，
     * 无论开关写 0 都按渲染层算，导致后面所有颜色调整都没生效、也查不出原因。
     * 开关只由 dovi_renderer_reshape 决定。
     */
    if (!g_doviLogged) {
        g_doviLogged = true;
        LOGI_RAW("杜比参数已接通（文件）：版本=%.0f 通道=%.0f", (double) gDvFileBuf[0], (double) gDvFileBuf[1]);
    }
}

static void doviProbeShared()
{
    /*
     * 文件交接（2026-11-13 定）：FFmpeg 的链接脚本把全局符号藏了，dlsym 两次都取不到，
     * 改成内核把参数写到应用指定的文件里，这里每隔 250ms 看一次改动时间。
     * 参数是按镜头变的，不需要每帧读。
     */
    /*
     * 每帧都问一次（内部按修改时间判断是否重读）。
     *
     * 原来这里是 `if (!g_doviFlat)`，第一次读到参数之后指针就不为空，
     * 于是永不再读 —— 逐帧参数实际被冻在第一次那份上，换镜头也不更新。
     */
    dvLoadFromFile();
    /*
     * 按帧取参（2026-11-21 切换完成）。
     *
     * 为什么必须用这套：实测「按帧取到 pts = 显示帧 pts，差 0ms」，
     * 而文件里那套滞后 3 帧以上（写盘间隔 + 187ms 显示延迟），
     * 场景切换那一瞬就是"新画面用旧参数"，颜色跳一下 —— 这就是偏色的来源。
     * 表里没命中（跳转后 pts 回退、或刚起播还没推）时退回文件那套兜底。
     */
    {
        const long long pts = gVideoFramePtsNs.load();
        bool usedTable = false;
        bool usedFresh = false;
        if (gDvHold.load() != 0) {
            /*
             * 保持期：不取参、不改 g_doviFlat。
             * 约定：push 到达时只进表，绝不直接改 g_doviFlat —— 否则刚到的
             * 新场景参数会把"正在显示的上一帧"染色（豆豆 2026-11-21 的硬约束）。
             */
            gDvFrameReady.store(g_doviFlat != nullptr ? 1 : 0);
            gDvFrameFresh.store(0);
            return;
        }
        if (pts > 0 && dvPickByPts(pts, gDvPtsActive, 128)) {
            g_doviFlat = gDvPtsActive;
            usedTable = true;
            usedFresh = true;
        } else if (gDvFileValid) {
            g_doviFlat = g_doviFlatFile;
            usedFresh = true;
        }
        if (usedFresh) {
            /* 记住这套：跳转/换片清参数期间，旧画面继续用它，颜色不会突然变 */
            memcpy(gDvLastGood, (const void *) g_doviFlat, sizeof(float) * 128);
            gDvHasLastGood.store(1);
        } else if (gDvHasLastGood.load() != 0) {
            /* 冻结期（还没换新帧）：沿用最后一套有效参数，避免"参数消失→还原关掉→变紫" */
            g_doviFlat = gDvLastGood;
        }
        /*
         * 冻结期沿用 lastGood 也算"本帧有参数"。
         * 原来这里只认 usedFresh，于是：跳转认领 → 冻结 → 参数就绪恒为假 →
         * Kotlin 的放行门槛一直等 → 放行不发生 → 冻结永不解除，两边互相等待卡死
         * （2026-11-21 17:52 实测：跳转后画面冻住起不来）。
         */
        gDvFrameReady.store(usedFresh ? 1 : 0);
        gDvFrameFresh.store(usedFresh ? 1 : 0);
        /* 起播/跳转头几帧最关键：每帧都报来源，之后降到 3 秒一行 */
        {
            static long long frames;
            static long long lastLogNs;
            frames++;
            if (frames <= 5 || pts - lastLogNs > 3000000000LL) {
                lastLogNs = pts;
                LOGI_RAW("本帧取参=%s|显示帧 pts=%.3f|表项=%d",
                         usedTable ? "表" : (gDvFileValid ? "文件" : "无"),
                         (double) pts / 1e9, gDvPtsCount);
            }
        }
    }
    if (!g_doviFlat) {
        /*
         * 必须先按名字取到内核那个库的句柄再查符号（2026-11-13 实测）：
         * RTLD_DEFAULT 只搜全局作用域，而 libavcodec 是随 libmpv 以 LOCAL 组加载的，
         * 在那里查永远是空 —— 表现就是「参数通道一直没日志」。
         */
        void *h = dlopen("libavcodec.so", RTLD_LAZY | RTLD_NOLOAD);
        if (!h) h = dlopen("libavcodec.so", RTLD_LAZY);
        if (!h) return;
        g_doviFlat  = (volatile float *) dlsym(h, "b0b_dovi_flat");
        g_doviReady = (volatile int *)   dlsym(h, "b0b_dovi_ready");
        g_doviSeq   = (volatile int *)   dlsym(h, "b0b_dovi_seq");
    }
    if (!g_doviFlat || !g_doviReady || !*g_doviReady || !g_doviSeq) return;
    const int seq = *g_doviSeq;
    if (seq == g_doviLastSeq) return;
    g_doviLastSeq = seq;
    if (!g_doviLogged) {
        g_doviLogged = true;
        LOGI_RAW("杜比参数已接通：seq=%d 版本=%.0f 通道=%.0f", seq,
             (double) g_doviFlat[0], (double) g_doviFlat[1]);
    }
}

/**
 * 指定杜比参数文件路径（2026-11-13）：内核（libavcodec）按这个环境变量写，
 * 渲染层按同一个路径读。必须在起播前调用。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDoviParamPath(JNIEnv *env, jobject /* this */,
                                                          jstring path) {
    if (!path) return;
    const char *p = env->GetStringUTFChars(path, nullptr);
    if (p) {
        setenv("B0B_DOVI_PATH", p, 1);
        LOGI_RAW("杜比参数文件：%s", p);
        env->ReleaseStringUTFChars(path, p);
    }
}

/*
 * 按帧推送杜比参数（2026-11-21）。
 *
 * gen：管线代次，只接受不小于当前代次的推送（旧 VideoPipe 线程晚到的会被丢掉）
 * ptsNs：这一帧的片源时间（纳秒，与 SurfaceTexture.getTimestamp 同单位）
 * data：版本/通道/分段 + 3×33 曲线 + 21 色块，最多 128 个数（渲染层 uniform 容量）
 */
/*
 * 必须带 extern "C"：不带的话 C++ 会把符号名改写，Kotlin 侧调用就找不到、
 * runCatching 把 UnsatisfiedLinkError 吞掉，表现是"完全没有日志"（2026-11-21 踩过）。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativePushDoviParams(
        JNIEnv *env, jclass, jlong gen, jlong ptsNs, jint segments, jint channels,
        jfloatArray data) {
    if (data == nullptr || ptsNs <= 0) return;
    const jsize len = env->GetArrayLength(data);
    if (len <= 0 || len > 128) {
        __android_log_print(ANDROID_LOG_ERROR, "B0BEmbyVR-Native",
                            "参数长度异常（%d），丢弃这次推送", (int) len);
        return;
    }
    DvPtEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.ptsNs = (long long) ptsNs;
    entry.count = len;
    env->GetFloatArrayRegion(data, 0, len, entry.data);

    pthread_mutex_lock(&gDvPtsLock);
    if ((long long) gen < gDvGen) {
        pthread_mutex_unlock(&gDvPtsLock);
        LOGI_RAW("丢弃旧代参数推送|gen=%lld 当前=%lld", (long long) gen, gDvGen);
        return;
    }
    bool replaced = false;
    for (int i = 0; i < gDvPtsCount; i++) {
        if (gDvPtsRing[i].ptsNs == entry.ptsNs) {
            gDvPtsRing[i] = entry;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        if (gDvPtsCount < DV_PTS_CAP) {
            gDvPtsRing[gDvPtsCount++] = entry;
        } else {
            int oldest = 0;
            for (int i = 1; i < gDvPtsCount; i++) {
                if (gDvPtsRing[i].ptsNs < gDvPtsRing[oldest].ptsNs) oldest = i;
            }
            gDvPtsRing[oldest] = entry;
        }
    }
    const bool first = (gDvLastPushPtsNs < 0);
    gDvLastPushPtsNs = entry.ptsNs;
    pthread_mutex_unlock(&gDvPtsLock);
    if (first) {
        LOGI_RAW("按帧参数通道已接通|gen=%lld|pts=%.3f|分段=%d 通道=%d 长度=%d",
                 (long long) gen, (double) ptsNs / 1e9, (int) segments, (int) channels, (int) len);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDoviHold(JNIEnv *, jclass, jint on) {
    gDvHold.store(on != 0 ? 1 : 0);
    LOGI_RAW("杜比参数保持=%d", on);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeDoviFreshReady(JNIEnv *, jclass) {
    return gDvFrameFresh.load() != 0 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeResetDoviAll(JNIEnv *, jclass) {
    pthread_mutex_lock(&gDvPtsLock);
    gDvPtsCount = 0;
    gDvLastPushPtsNs = -1;
    gDvLastLookupPtsNs = -1;
    pthread_mutex_unlock(&gDvPtsLock);
    gDvFileValid = false;
    gDvFileStamp = -1;
    gDvHasLastGood.store(0);
    gDvFrameReady.store(0);
    gDvFrameFresh.store(0);
    gDvHold.store(0);
    LOGI_RAW("杜比参数全清（换片）：表/文件/最后一套/就绪/保持 全部复位");
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeDoviParamsReady(JNIEnv *, jclass) {
    return gDvFrameReady.load() != 0 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeResetDoviParams(JNIEnv *, jclass, jlong gen) {
    pthread_mutex_lock(&gDvPtsLock);
    gDvPtsCount = 0;
    gDvGen = (long long) gen;
    gDvLastPushPtsNs = -1;
    gDvLastLookupPtsNs = -1;
    /*
     * 文件也必须一起作废（豆豆 2026-11-21）：清表后、第一套新参数到达前，
     * 文件里还是上一部片/上一段的参数，若仍当作兜底就会被新片头几帧用上 —— 颜色闪一下。
     */
    gDvFileValid = false;
    gDvFileStamp = -1;
    pthread_mutex_unlock(&gDvPtsLock);
    LOGI_RAW("参数表已清空|gen=%lld", (long long) gen);
    return JNI_TRUE;
}

/**
 * 渲染层杜比还原的开关（2026-11-13）。
 * 打开时同时给内核置 B0B_DOVI_SKIP=1，让内核不再做还原 —— 否则两边都算一遍。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDvRendererReshape(JNIEnv * /* env */,
                                                              jobject /* this */, jint on) {
    gDvRendererReshape.store(on ? 1 : 0);
    setenv("B0B_DOVI_SKIP", on ? "1" : "0", 1);
    LOGI_RAW("渲染层杜比还原 → %d（内核跳过=%d）", on ? 1 : 0, on ? 1 : 0);
}

/*
 * 本次播放是否是杜比 P5（2026-11-16）。
 * 应用在起播时置 0；自管解码解出第一份 RPU 参数后置 1。
 * 与上面的总开关是"与"关系：总开关关掉时，P5 也不会走新路径。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetRawVideo(JNIEnv * /* env */,
                                                     jobject /* this */, jint on) {
    gRawVideo.store(on ? 1 : 0);
    LOGI_RAW("原始画面直出 → %d", on ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDumpRaw(JNIEnv *, jclass, jint v) {
    gDumpRaw.store(v ? 1 : 0);
    LOGI_RAW("取样导出 → %d", v ? 1 : 0);
}

/* HDR10 的可调项（调参 hdr10_knee / hdr10_peak / hdr10_exposure / hdr10_gamma） */
extern "C" void setHdr10Tuning(float knee, float peak, float exposure, float gamma) {
    if (knee > 1.f) gHdr10Knee.store(knee);
    if (peak > 1.f) gHdr10Peak.store(peak);
    if (exposure > 0.01f) gHdr10Exposure.store(exposure);
    if (gamma > 0.05f) gHdr10Gamma.store(gamma);
}

/* HDR10 走自管解码时，颜色由渲染层做（父亲 2026-11-23 定） */
static std::atomic<int> gHdr10Active{0};

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeDrainVideoFrames(JNIEnv * /* env */, jobject /* this */,
                                                          jint n) {
    gVideoDrainReq.store(n > 0 ? (int) n : 4);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetHdr10Tuning(JNIEnv * /* env */, jobject /* this */,
                                                        jfloat knee, jfloat peak,
                                                        jfloat exposure, jfloat gamma) {
    setHdr10Tuning((float) knee, (float) peak, (float) exposure, (float) gamma);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetHdr10StreamActive(JNIEnv * /* env */,
                                                             jobject /* this */, jint on) {
    gHdr10Active.store(on ? 1 : 0);
    LOGI_RAW("本次播放是 HDR10（渲染层做亮度与色域）→ %d", on ? 1 : 0);
}

extern "C" void setDoviTuning(float white, float knee, float gamma) {
    if (white > 10.f) gDoviWhite.store(white);
    if (knee > 0.05f) gDoviKnee.store(knee);
    if (gamma > 0.5f) gDoviGamma.store(gamma);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDoviTuning(JNIEnv * /* env */, jobject /* this */,
                                                       jfloat white, jfloat knee, jfloat gamma) {
    setDoviTuning((float) white, (float) knee, (float) gamma);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDoviStreamActive(JNIEnv * /* env */,
                                                            jobject /* this */, jint on) {
    gDvStreamActive.store(on ? 1 : 0);
    LOGI_RAW("本次播放是杜比 P5 → %d", on ? 1 : 0);
}

/*
 * 排查日志开关（父亲 2026-10-30 定：日志一行不删，只加开关）。
 * vr-tuning.txt 写 log_verbose=1 才输出排查日志，默认关（写日志会拖渲染线程）。
 * 报错与警告不设开关 —— 出问题时不能因为开关没开而丢证据。
 */
static std::atomic<int> gLogVerbose{0};
#define VLOGI(...) do { if (gLogVerbose.load() != 0) LOGI_RAW(__VA_ARGS__); } while (0)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

// ---------------------------------------------------------------- 函数指针表
// 按 Khronos 要求：用到的入口点都要先经 xrGetInstanceProcAddr 取一次
// （loader 需要知道应用用了哪些函数，运行时也可以覆盖实现）。
struct XrApi {
    // 手柄输入（XR_EXT / KHR 的标准动作集：aim + trigger + squeeze + thumbstick + 按钮）
    PFN_xrCreateActionSet CreateActionSet = nullptr;
    PFN_xrCreateAction CreateAction = nullptr;
    PFN_xrSuggestInteractionProfileBindings SuggestInteractionProfileBindings = nullptr;
    PFN_xrAttachSessionActionSets AttachSessionActionSets = nullptr;
    PFN_xrCreateActionSpace CreateActionSpace = nullptr;
    PFN_xrLocateSpace LocateSpace = nullptr;
    PFN_xrSyncActions SyncActions = nullptr;
    PFN_xrGetActionStateBoolean GetActionStateBoolean = nullptr;
    PFN_xrGetActionStateFloat GetActionStateFloat = nullptr;
    PFN_xrGetActionStateVector2f GetActionStateVector2f = nullptr;
    PFN_xrGetActionStatePose GetActionStatePose = nullptr;
    PFN_xrStringToPath StringToPath = nullptr;

    PFN_xrInitializeLoaderKHR InitializeLoaderKHR = nullptr;
    PFN_xrGetSystem GetSystem = nullptr;
    PFN_xrEnumerateViewConfigurationViews EnumerateViewConfigurationViews = nullptr;
    PFN_xrEnumerateEnvironmentBlendModes EnumerateEnvironmentBlendModes = nullptr;
    PFN_xrCreateSession CreateSession = nullptr;
    PFN_xrDestroySession DestroySession = nullptr;
    PFN_xrCreateReferenceSpace CreateReferenceSpace = nullptr;
    PFN_xrEnumerateSwapchainFormats EnumerateSwapchainFormats = nullptr;
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage WaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrPollEvent PollEvent = nullptr;
    PFN_xrBeginSession BeginSession = nullptr;
    PFN_xrEndSession EndSession = nullptr;
    PFN_xrWaitFrame WaitFrame = nullptr;
    PFN_xrBeginFrame BeginFrame = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
    PFN_xrLocateViews LocateViews = nullptr;
    PFN_xrGetOpenGLESGraphicsRequirementsKHR GetOpenGLESGraphicsRequirementsKHR = nullptr;
    /* PICO 专有扩展（2026-10-14）：取不到只降级对应特性，不影响画面 */
    PFN_xrCreateFoveationProfileFB CreateFoveationProfileFB = nullptr;
    PFN_xrDestroyFoveationProfileFB DestroyFoveationProfileFB = nullptr;
    PFN_xrUpdateSwapchainFB UpdateSwapchainFB = nullptr;
    PFN_xrUpdateAdaptiveResolutionPICO UpdateAdaptiveResolutionPICO = nullptr;
};

/*
 * 扩展可用性（createInstance 阶段探测填值，0 = 运行时没有这个扩展）：
 * 全部只影响对应的新特性，任一为 0 都不影响原有画面。
 */
std::atomic<int> gExtLayerSettings{0};
std::atomic<int> gExtFoveation{1};
std::atomic<int> gExtAdaptiveRes{0};

XrApi api;

template <typename T>
bool fetch(XrInstance instance, const char *name, T &out) {
    PFN_xrVoidFunction fn = nullptr;
    XrResult r = xrGetInstanceProcAddr(instance, name, &fn);
    if (XR_FAILED(r) || fn == nullptr) {
        LOGE("取函数失败 %s（xrResult=%d）", name, (int) r);
        return false;
    }
    out = reinterpret_cast<T>(fn);
    return true;
}

/*
 * PICO 专有扩展的函数入口（2026-10-14）。
 *
 * 取不到只是对应特性不生效（日志留痕），不影响画面 —— 和手柄输入那套同样的处理。
 * 扩展是否已启用由 createInstance 阶段的探测决定，这里只在已启用时才去取。
 */
void fetchPicoExtras(XrInstance instance) {
    if (gExtFoveation.load() != 0) {
        const bool ok =
                fetch(instance, "xrCreateFoveationProfileFB", api.CreateFoveationProfileFB) &&
                fetch(instance, "xrUpdateSwapchainFB", api.UpdateSwapchainFB);
        fetch(instance, "xrDestroyFoveationProfileFB", api.DestroyFoveationProfileFB);
        if (!ok) {
            gExtFoveation.store(0);
            LOGW("注视点渲染不可用：扩展函数取不到，已关闭");
        }
    }
    if (gExtAdaptiveRes.load() != 0) {
        if (!fetch(instance, "xrUpdateAdaptiveResolutionPICO",
                   api.UpdateAdaptiveResolutionPICO)) {
            gExtAdaptiveRes.store(0);
            LOGW("自适应分辨率不可用：扩展函数取不到，已关闭");
        }
    }
}

bool fetchAll(XrInstance instance) {
    bool ok = true;
    ok &= fetch(instance, "xrGetSystem", api.GetSystem);
    ok &= fetch(instance, "xrEnumerateViewConfigurationViews", api.EnumerateViewConfigurationViews);
    ok &= fetch(instance, "xrEnumerateEnvironmentBlendModes", api.EnumerateEnvironmentBlendModes);
    ok &= fetch(instance, "xrCreateSession", api.CreateSession);
    ok &= fetch(instance, "xrDestroySession", api.DestroySession);
    ok &= fetch(instance, "xrCreateReferenceSpace", api.CreateReferenceSpace);
    ok &= fetch(instance, "xrEnumerateSwapchainFormats", api.EnumerateSwapchainFormats);
    ok &= fetch(instance, "xrCreateSwapchain", api.CreateSwapchain);
    ok &= fetch(instance, "xrDestroySwapchain", api.DestroySwapchain);
    ok &= fetch(instance, "xrEnumerateSwapchainImages", api.EnumerateSwapchainImages);
    ok &= fetch(instance, "xrAcquireSwapchainImage", api.AcquireSwapchainImage);
    ok &= fetch(instance, "xrWaitSwapchainImage", api.WaitSwapchainImage);
    ok &= fetch(instance, "xrReleaseSwapchainImage", api.ReleaseSwapchainImage);
    ok &= fetch(instance, "xrPollEvent", api.PollEvent);
    ok &= fetch(instance, "xrBeginSession", api.BeginSession);
    ok &= fetch(instance, "xrEndSession", api.EndSession);
    ok &= fetch(instance, "xrWaitFrame", api.WaitFrame);
    ok &= fetch(instance, "xrBeginFrame", api.BeginFrame);
    ok &= fetch(instance, "xrEndFrame", api.EndFrame);
    ok &= fetch(instance, "xrLocateViews", api.LocateViews);
    ok &= fetch(instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                api.GetOpenGLESGraphicsRequirementsKHR);

    /*
     * 手柄输入相关入口点。这些是扩展函数，某些运行时可能不提供；
     * 单独取、失败只记日志不整体失败 —— 没有它们画面照样能渲染，
     * 只是收不到手柄输入（诊断阶段这点很重要，别因为输入不可用就黑屏）。
     */
    const bool inputOk = fetch(instance, "xrCreateActionSet", api.CreateActionSet)
            && fetch(instance, "xrCreateAction", api.CreateAction)
            && fetch(instance, "xrSuggestInteractionProfileBindings",
                     api.SuggestInteractionProfileBindings)
            && fetch(instance, "xrAttachSessionActionSets", api.AttachSessionActionSets)
            && fetch(instance, "xrCreateActionSpace", api.CreateActionSpace)
            && fetch(instance, "xrLocateSpace", api.LocateSpace)
            && fetch(instance, "xrSyncActions", api.SyncActions)
            && fetch(instance, "xrGetActionStateBoolean", api.GetActionStateBoolean)
            && fetch(instance, "xrGetActionStateFloat", api.GetActionStateFloat)
            && fetch(instance, "xrGetActionStateVector2f", api.GetActionStateVector2f)
            && fetch(instance, "xrGetActionStatePose", api.GetActionStatePose)
            && fetch(instance, "xrStringToPath", api.StringToPath);
    VLOGI("手柄输入入口点：%s", inputOk ? "齐备" : "部分缺失（输入不可用，渲染不受影响）");
    return ok;
}

// ---------------------------------------------------------------- 矩阵工具
// 全部按 OpenGL 列主序：m[列 * 4 + 行]
struct Mat4 {
    float m[16];
};

Mat4 identity() {
    Mat4 r{};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.f;
    return r;
}

Mat4 multiply(const Mat4 &a, const Mat4 &b) {
    Mat4 r{};
    for (int c = 0; c < 4; c++) {
        for (int row = 0; row < 4; row++) {
            float s = 0.f;
            for (int k = 0; k < 4; k++) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    }
    return r;
}

/*
 * 注意：OpenXR 核心头里**没有** XrMatrix4x4f（那是 OpenXR-SDK 示例工程
 * （hello_xr 的 xr_linear.h）里的工具类型）。这里自己做投影矩阵。
 */
Mat4 perspectiveFromFov(const XrFovf &fov, float nearZ, float farZ) {
    const float tanL = tanf(fov.angleLeft);
    const float tanR = tanf(fov.angleRight);
    const float tanU = tanf(fov.angleUp);
    const float tanD = tanf(fov.angleDown);
    const float tanW = tanR - tanL;
    const float tanH = tanU - tanD;

    Mat4 r{};
    r.m[0] = 2.f / tanW;                                   // 列 0
    r.m[5] = 2.f / tanH;                                   // 列 1
    r.m[8] = (tanR + tanL) / tanW;                         // 列 2
    r.m[9] = (tanU + tanD) / tanH;
    r.m[10] = -(farZ + nearZ) / (farZ - nearZ);
    r.m[11] = -1.f;
    r.m[14] = -(2.f * farZ * nearZ) / (farZ - nearZ);
    return r;
}

/** 头姿（LOCAL 空间）→ 视图矩阵（世界→相机），刚性变换直接取转置+平移 */
Mat4 viewMatrixFromPose(const XrPosef &pose) {
    const float x = pose.orientation.x, y = pose.orientation.y;
    const float z = pose.orientation.z, w = pose.orientation.w;
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;

    // 旋转矩阵 R（列主序）
    float r[9] = {
            1 - 2 * (yy + zz), 2 * (xy + wz), 2 * (xz - wy),
            2 * (xy - wz), 1 - 2 * (xx + zz), 2 * (yz + wx),
            2 * (xz + wy), 2 * (yz - wx), 1 - 2 * (xx + yy),
    };
    // 视图 = R^T | -R^T * t
    Mat4 v = identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) v.m[j * 4 + i] = r[i * 3 + j];
    const float tx = pose.position.x, ty = pose.position.y, tz = pose.position.z;
    v.m[12] = -(v.m[0] * tx + v.m[4] * ty + v.m[8] * tz);
    v.m[13] = -(v.m[1] * tx + v.m[5] * ty + v.m[9] * tz);
    v.m[14] = -(v.m[2] * tx + v.m[6] * ty + v.m[10] * tz);
    return v;
}

Mat4 translateScale(float tx, float ty, float tz, float sx, float sy) {
    Mat4 r = identity();
    r.m[0] = sx;
    r.m[5] = sy;
    r.m[12] = tx;
    r.m[13] = ty;
    r.m[14] = tz;
    return r;
}

/**
 * 四元数 → 旋转矩阵（列主序）。
 * 与官方 XrQuaternionf_RotateVector3f（xr_linear.h，PICO Native OpenXR SDK 自带）同一套公式。
 */
Mat4 rotationFromQuat(const XrQuaternionf &q) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    // 行主序的 3x3
    const float r[9] = {
            1 - 2 * (y * y + z * z), 2 * (x * y - z * w),       2 * (x * z + y * w),
            2 * (x * y + z * w),     1 - 2 * (x * x + z * z),   2 * (y * z - x * w),
            2 * (x * z - y * w),     2 * (y * z + x * w),       1 - 2 * (x * x + y * y),
    };
    Mat4 m = identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) m.m[j * 4 + i] = r[i * 3 + j];
    return m;
}

/** 位移 × 旋转 × 缩放（官方 UpdateRay 里的 handScale 就是这么用的） */
Mat4 poseScaleModel(const XrPosef &pose, float sx, float sy, float sz) {
    Mat4 s = identity();
    s.m[0] = sx;
    s.m[5] = sy;
    s.m[10] = sz;
    Mat4 m = multiply(rotationFromQuat(pose.orientation), s);
    m.m[12] = pose.position.x;
    m.m[13] = pose.position.y;
    m.m[14] = pose.position.z;
    return m;
}

// ---------------------------------------------------------------- 着色器
const char *kQuadVs = R"(
#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
uniform mat4 uMvp;
out vec2 vUv;
void main() {
    vUv = aUv;
    gl_Position = uMvp * vec4(aPos, 1.0);
}
)";

const char *kQuadFs = R"(
#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
/*
 * 必须是 highp（2026-11-16 定）。
 *
 * 杜比还原里有一段 PQ 逆曲线是 pow(x, 1/0.1593) ≈ x^6.28：输入只要带 1e-3 的相对误差，
 * 出来就是 6e-3 以上，再乘上 50 倍白点、走 gamma，平滑渐变会碎成一块块，色相跟着跳。
 * fp16（mediump）的尾数只有 10 位，正好落在这个量级 —— 表现就是「画面有一圈圈绿/红斑块，
 * 而同样的算法在服务器上按双精度算完全正常」。
 */
precision highp float;
in vec2 vUv;
uniform vec4 uColor;
uniform int uUseTexture;
uniform int uCircle;          // 1 = 只保留方形里的内切圆（光点用）
uniform int uExpandRange;     // 1 = 把「有限范围」(16-235) 的视频拉回全范围
uniform float uBrightness;    // 画面亮度（控制条上可调，1.0 = 原样）
uniform float uContrast;      // 对比度（1.0 = 原样）
uniform float uSaturation;    // 饱和度（1.0 = 原样）
uniform float uSharpen;       // 锐度（0 = 不锐化）
uniform float uTemperature;   // 色温（-1 冷 … 0 原样 … +1 暖）
uniform vec2 uTexel;          // 视频纹理一个像素的 UV 步长（锐化用）
uniform vec2 uScreenStep;     // 银幕上一个屏幕像素对应的 UV 步长（降采样用）
uniform int uDownsample;      // 1 = 视频降采样（4×4 盒式平均）
uniform float uJitter;        // 每帧变的抖动种子（打散 8 位量化的色带）
uniform int uTestPattern;     // 1 = 用固定测试图替代视频纹理（黑纹诊断，2026-10-09）
uniform int uRawVideo;        // 1 = 视频层直接吐原始取样值（定位画面变灰用，2026-11-16）
uniform int uHdr10;           // 1 = HDR10 自管路：渲染层做 PQ→线性→压亮度→BT.2020→709
uniform float uHdr10Gain;     // 纹理值补偿（10 位被按 8 位取时约需 4）
uniform float uHdr10Knee;     // 高光起压点（尼特）
uniform float uHdr10Peak;     // 目标峰值（尼特）
uniform float uHdr10Exposure; // 曝光（1.0 = 原亮度；压暗不影响饱和度）
uniform float uDvWhite;       // P5 白点（尼特）
uniform float uDvKnee;        // P5 膝点（0~1）
uniform float uDvGamma;       // P5 显示 gamma
uniform float uHdr10Gamma;    // 显示曲线（<1 提亮暗部）
uniform int uDumpRawPre;      // 1 = 把「上色前」的亮度写进 alpha（取样对照用，2026-11-24）
/*
 * 杜比视界还原（2026-11-13）：内核把每帧参数拍平成 96 个 float，这里整段上传。
 * 布局：0=版本 1=通道数；之后每通道 26 个 —— 1 个分段数 + 8 个分段点 + 8×3 段系数。
 * 打开时（uDvReshape=1）本着色器自己算还原，内核那边同时跳过还原（B0B_DOVI_SKIP）。
 */
uniform int uDvReshape;       // 1 = 由本着色器做杜比还原
uniform float uDv[128];       // 拍平后的还原参数（96 + 颜色矩阵 21）
uniform samplerExternalOES uTexture;
/*
 * 延迟画面（环形缓冲，stereo_ring 开启时才有）：解码器交出来的是 OES 外部纹理，
 * 环里存的是普通 2D 纹理，GLSL 里两种采样器类型不能共用一个 uniform。
 *
 * 这一段只在 B0B_RING 版程序里编译进来 —— 主程序（海报墙、控制条、菜单都用它）
 * 保持原样，多出来的采样器不可能波及那些图层：采样器一旦没绑纹理，Adreno 会
 * 直接拒掉整次绘制，症状是那几层整片变黑。
 */
#ifdef B0B_RING
uniform sampler2D uDelayedTex;
uniform int uUseDelayed;
/*
 * 槽里的画面是渲染进 FBO 拷出来的，FBO 的 V 轴与屏幕相反，
 * 所以取槽纹理时要把 V 翻回来，否则整幅画面上下颠倒（父亲 2026-11-01 实测）。
 */
#define SAMPLE_SRC(uv) (uUseDelayed == 1 ? texture(uDelayedTex, vec2((uv).x, 1.0 - (uv).y)) : texture(uTexture, uv))
#else
#define SAMPLE_SRC(uv) texture(uTexture, uv)
#endif
/*
 * 纹理采样窗口（父亲 2026-10-15：网页视频铺满墙宽）。
 * 默认 (1,1)/(0,0) = 整张纹理；网页在大银幕上时设成"视频画面"那一块，
 * 于是黑边不会被贴上银幕。除银幕以外的所有绘制都显式设回默认值。
 */
uniform vec2 uUvScale;
uniform vec2 uUvBias;
/*
 * 实时 2D→3D（2026-11-01）：按深度给左右眼各一个水平视差。
 *
 * 方案参照 DepthRay 的 warp 通道（逆向结论见
 * docs/plans/realtime-2d-to-3d-2026-11-01.md §2.5）：深度图存 R 通道
 * （0=近 … 1=远），零视差平面 uConvergence 之上往近处推、之下往远处推，
 * 于是同一条片子左眼看的是"往左错开一点"的画面、右眼相反，大脑合成出深度。
 *
 * uDepthEdgeFade：画面左右各留一小段淡出，否则最边上那一列会被采到画面外、
 * 表现为银幕两侧出现拉伸的竖条。
 */
uniform sampler2D uDepthTex;
uniform int uDepthOn;
/* 1 = 银幕直接显示深度图（灰度）。调试用：抓设备上真实用的那张深度，离线复现才有依据 */
uniform int uShowDepth;
uniform float uEyeSign;         // −1 = 左眼，+1 = 右眼；不用遮挡表那一路靠它分左右
uniform float uDisp;
uniform float uConvergence;
uniform float uDepthEdgeFade;
/*
 * 下面这组照 DepthRay 的立体着色器移植（u_offsets / u_dispTexels / u_occlusion ...）：
 * 深度图是低分辨率（模型输入 256x256），视差按"低分辨率像素"计，遮挡与补洞也用低分辨率单位。
 */
uniform sampler2D uOffsets;     // RG = 左右眼偏移（编码成 0..1），BA = 空洞标记
uniform float uDispTexels;      // 视差（低分辨率像素）
uniform float uLowResWidth;     // 深度图宽度
uniform float uFrameWidth;      // 视差采样用的画面宽度（上采样后）
uniform float uSrcInset;        // 采样边界内缩，防边缘拉出黑边
uniform float uEyeIndex;        // 0 = 左眼，1 = 右眼
uniform int uOcclusion;         // 1 = 用预计算遮挡表（默认），0 = 逐像素现算深度
uniform int uFill;              // 1 = 空洞沿扫描线补（默认），0 = 空洞也按偏移表走
uniform float uFillPx;          // 补洞搜索半径（画面像素，默认 24）
uniform int uFillPick;          // 1 = 就近取紧邻背景（默认），0 = 整个范围内取最远
uniform float uEdgeThr;         // 真边缘判据：深度跳变阈值（低分深度单位，默认 0.03）
uniform float uEdgeColorThr;    // 真边缘判据：两侧颜色差阈值（默认 0.06）
uniform int uSmoothRead;
uniform int uDepthManual;

/* 浮点/半浮点深度没有硬件线性过滤：这里手算双线性；8 位档走一次 texture() */
float depthTexSample(vec2 uv) {
    if (uDepthManual == 0) return texture(uDepthTex, uv).r;
    vec2 ds = vec2(textureSize(uDepthTex, 0));
    vec2 sp = uv * ds - 0.5;
    ivec2 b0 = ivec2(floor(sp));
    vec2 f = sp - vec2(b0);
    ivec2 lim = ivec2(ds) - 1;
    float v00 = texelFetch(uDepthTex, clamp(b0, ivec2(0), lim), 0).r;
    float v10 = texelFetch(uDepthTex, clamp(b0 + ivec2(1,0), ivec2(0), lim), 0).r;
    float v01 = texelFetch(uDepthTex, clamp(b0 + ivec2(0,1), ivec2(0), lim), 0).r;
    float v11 = texelFetch(uDepthTex, clamp(b0 + ivec2(1,1), ivec2(0), lim), 0).r;
    return mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);
}        // 1 = 深度三次插值读（默认），0 = 双线性
/*
 * 牛顿修正轮数 0..2。每轮 6 次深度采样，是每帧每眼都跑的开销；
 * 降到 0/1 就是"省采样换边缘精度"的对照档，必须肉眼 A/B 才知道值不值。
 */
uniform int uNewton;
out vec4 fragColor;

/*
 * 补洞搜索范围：一步 2 帧像素、最多 12 步 = 24 帧像素，与 DepthRay 同量级。
 *
 * 单位必须是**帧像素**：按低分辨率像素一步走，256 宽的深度图一步就是十个帧像素，
 * 两脚步跨完整个空洞，取到的"更远表面"其实是隔了半个画面的东西，补完颜色对不上。
 */
const int FILL_MAX = 12;
const float FILL_PX = 24.0;

/* 抖动用的哈希（打散 8 位量化色带）*/
float hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

/*
 * 深度读取（三次 B 样条，与 DepthRay 同款）：双线性放大会在物体边缘产生台阶，
 * 台阶在立体画面里就是"边缘一跳一跳"，用平滑插值能压掉。
 * u_smoothRead 保留关掉它的一路，用来对照"台阶到底是不是插值造成的"。
 */
float depthAt(vec2 uv) {
    if (uSmoothRead == 0) return depthTexSample(uv);
    vec2 size = vec2(textureSize(uDepthTex, 0));
    vec2 tc = uv * size - 0.5;
    vec2 base = floor(tc);
    vec2 f = tc - base;
    vec2 f2 = f * f;
    vec2 f3 = f2 * f;
    vec2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0;
    vec2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;
    vec2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0;
    vec2 w3 = f3 / 6.0;
    vec2 g0 = w0 + w1;
    vec2 g1 = w2 + w3;
    vec2 h0 = (base - 0.5 + w1 / max(g0, vec2(1e-6))) / size;
    vec2 h1 = (base + 1.5 + w3 / max(g1, vec2(1e-6))) / size;
    float a00 = depthTexSample(vec2(h0.x, h0.y));
    float a10 = depthTexSample(vec2(h1.x, h0.y));
    float a01 = depthTexSample(vec2(h0.x, h1.y));
    float a11 = depthTexSample(vec2(h1.x, h1.y));
    return mix(mix(a11, a01, g0.x), mix(a10, a00, g0.x), g0.y);
}

/* 画面颜色（视频纹理或环形缓冲，跟最终采样同一个源） */
vec3 frameAt(vec2 uv) {
    /*
     * 必须走 SAMPLE_SRC：uDelayedTex / uUseDelayed 只在环版（B0B_RING）里声明，
     * 主程序直接引用它们会让整份着色器链接失败 —— 症状是海报墙、控制条、菜单
     * 那几层全部不显示（它们用的是主程序）。
     */
    return SAMPLE_SRC(uv * uUvScale + uUvBias).rgb;
}

/*
 * 颜色判据：断口两侧的画面颜色必须确实不同。
 *
 * 深度断口与连续性已经在偏移表那趟判过（每帧一次），这里只补颜色这一条 ——
 * 每个洞像素两次取样，而不是几十次，GPU 预算才留得住。
 */
bool colorEdge(vec2 uv) {
    float cx = 6.0 / max(uFrameWidth, 1.0);
    return distance(frameAt(uv - vec2(cx, 0.0)), frameAt(uv + vec2(cx, 0.0))) > uEdgeColorThr;
}

/*
 * 4XVR 的立体变形函数（2026-11-12 从其 libvr4p-oculus.so 提取的 GLSL 原文移植）。
 *
 * 三条要点缺一不可，少一条就是几倍采样：
 *  1. 先算一次原位置；误差不到半像素就直接用 —— 平滑表面根本不进搜索。
 *  2. 搜索只有 13 个候选（i/6-1 铺满 ±reach），不是逐像素扫。
 *  3. 候选点的深度用双线性读（texelFetch 四次），不是三次插值。
 * 命中判据也照原文：候选误差在容差内且深度更远者优先，全都不在容差内才比误差。
 */
float depthAtBilinear(vec2 p) {
    vec2 sz = vec2(textureSize(uDepthTex, 0));
    vec2 q = clamp(p, 0.0, 1.0) * sz - 0.5;
    vec2 b = floor(q);
    vec2 f = q - b;
    vec2 hi = sz - vec2(1.0);
    float a = texelFetch(uDepthTex, ivec2(clamp(b, vec2(0.0), hi)), 0).r;
    float c = texelFetch(uDepthTex, ivec2(clamp(b + vec2(1.0, 0.0), vec2(0.0), hi)), 0).r;
    float d = texelFetch(uDepthTex, ivec2(clamp(b + vec2(0.0, 1.0), vec2(0.0), hi)), 0).r;
    float e = texelFetch(uDepthTex, ivec2(clamp(b + vec2(1.0, 1.0), vec2(0.0), hi)), 0).r;
    return mix(mix(a, c, f.x), mix(d, e, f.x), f.y);
}

vec2 warpedXvr(vec2 p, float eye) {
    float fade = smoothstep(0.0, 0.035, min(p.x, 1.0 - p.x));
    float disp = eye * uDisp * fade;
    if (abs(disp) < 1e-6) return p;

    float h = 1.0 / max(uFrameWidth, 1.0);
    float source = clamp(p.x - disp * (depthAtBilinear(p) - uConvergence), 0.0, 1.0);
    float bestDepth = depthAtBilinear(vec2(source, p.y));
    float bestError = abs(source + disp * (bestDepth - uConvergence) - p.x);
    if (bestError > 0.5 * h) {
        float reach = abs(disp) * max(uConvergence, 1.0 - uConvergence) + h;
        float tolerance = max(0.75 * h, reach / 12.0);
        for (int i = 0; i <= 12; i++) {
            float x = clamp(p.x + reach * (float(i) / 6.0 - 1.0), 0.0, 1.0);
            float z = depthAtBilinear(vec2(x, p.y));
            float error = abs(x + disp * (z - uConvergence) - p.x);
            bool candidateValid = error <= tolerance;
            bool bestValid = bestError <= tolerance;
            if ((candidateValid && (!bestValid || z > bestDepth)) ||
                (!candidateValid && !bestValid && error < bestError)) {
                source = x; bestDepth = z; bestError = error;
            }
        }
    }
    return vec2(source, p.y);
}

void main() {
    vec4 outColor;
    /*
     * 纹理采样窗口（网页视频那块画面）；测试图与圆点仍用原始 vUv，不受影响。
     *
     * 2D→3D 的视差在**窗口坐标里**先加、再套 uUvScale/uUvBias ——
     * 反过来（先缩窗口再加视差）会让网页在大银幕上那种"只取画面一块"的场景
     * 把视差算到黑边上。
     */
    vec2 uvT = vUv;
    if (uShowDepth == 1) {
        float dz = depthAt(vUv);
        fragColor = vec4(dz, dz, dz, 1.0);
        return;
    }
    if (uDepthOn == 1 && uFillPick >= 3) {
        /*
         * 整条走 4XVR 的立体变形：一个像素从算源点到采样一次走完，
         * 不做偏移表、不做牛顿修正、也不补洞（洞里自然落到最近的合法表面）。
         * 这是 2026-11-13 父亲拍板"完全改成和它一样"的第一批。
         */
        uvT = warpedXvr(vUv, uEyeSign);
    } else if (uDepthOn == 1) {
        /*
         * 立体视差：照 DepthRay 的立体着色器移植。
         *
         * 视差由两只眼**各推一半**、方向相反：左眼往左、右眼往右，屏幕上两眼之间
         * 出现的就是完整视差。只推一只眼同样能出立体，但强度只有一半，而且画面整体
         * 会朝推的那一边偏 —— 观感是"立体偏弱、画面往一边斜"。
         *
         * 两条路：
         *  · 遮挡表这条路（uOcclusion=1，默认）：空洞像素沿扫描线找更远的深度把洞填上，
         *    正常像素用预计算偏移定位，再做两次牛顿迭代压掉误差；
         *  · 直接这条路（uOcclusion=0）：逐像素现算深度，边缘比预计算糙，
         *    留着是给"遮挡表算错"这类问题做对照用的。
         */
        float edgeW = smoothstep(0.0, max(uDepthEdgeFade, 1e-6),
                                 min(vUv.x, 1.0 - vUv.x));
        float disp = edgeW * uDisp;
        int reach = int(ceil(abs(uDispTexels) *
                             max(uConvergence, 1.0 - uConvergence))) + 2;
        vec4 enc = texture(uOffsets, vUv);
        float off = (uEyeIndex < 0.5 ? enc.r : enc.g) - 0.5;
        float hole = (uEyeIndex < 0.5 ? enc.b : enc.a);
        if (uOcclusion == 1) {
            /*
             * 这个像素被更近的表面挡住（偏移表标了洞）。只有洞确实压在一条真边缘上时
             * 才换用背景补，否则照正常偏移走 —— 假洞去补就是拿背景啃掉人像一块，
             * 而且逐帧在"补/不补"之间切，那就是肉眼看到的边缘游移。
             */
            float offX = edgeW * off * 2.0 * float(reach) / max(uLowResWidth, 1.0);
            bool doFill = (uFill == 1 && hole > 0.5);
            /* uEdgeColorThr <= 0 = 关掉颜色这一条 */
            if (doFill && uEdgeColorThr > 0.0) doFill = colorEdge(vUv);
            if (doFill && uFillPick >= 2) {
                /*
                 * 补洞改成 4XVR 的"按误差挑源点"（2026-11-13 父亲判断"补得不好"后改）。
                 *
                 * 原做法是在变形之后回头找"更远的深度"当来源，本质是事后打补丁：挑哪一层、
                 * 挑多远、挑到没有，全靠阈值，边缘因此有过渡带和游移。
                 * 改成的做法不分"洞"和"非洞"：在 ±reach 里铺 13 个候选源点，每个都用当前
                 * 视差投回屏幕，取落点离本像素最近的那个。洞像素自然落到最近的合法表面上，
                 * 不需要判断层级，也不会把整片背景铺进人像边缘。
                 */
                float eyeDisp = disp * uEyeSign;
                float searchUV = float(reach) / max(uLowResWidth, 1.0);
                float bestErr = 1e9;
                float bestX = vUv.x + offX;
                for (int i = 0; i <= 12; i++) {
                    float fx = clamp(vUv.x + searchUV * (float(i) / 6.0 - 1.0), 0.0, 1.0);
                    float z = depthAt(vec2(fx, vUv.y));
                    float src = clamp(fx - eyeDisp * (z - uConvergence), 0.0, 1.0);
                    float e = abs(src - vUv.x);
                    if (e < bestErr) { bestErr = e; bestX = fx; }
                }
                uvT.x = bestX;
            } else if (doFill) {
                /*
                 * 旧路径（uFillPick 0/1）：沿扫描线找更远的深度补，留作对照。
                 */
                float here = depthAt(vUv);
                float far = here;
                bool found = false;
                float fillPx = clamp(uFillPx, 2.0, 96.0);
                float stepUV = fillPx / float(FILL_MAX) / max(uFrameWidth, 1.0);
                float reachUV = float(reach) / max(uLowResWidth, 1.0);
                int span = int(min(float(FILL_MAX), ceil(reachUV / stepUV)));
                for (int i = 1; i <= FILL_MAX; i++) {
                    if (i > span) break;
                    float o = float(i) * stepUV;
                    float dl = depthTexSample(vec2(vUv.x - o, vUv.y));
                    float dr = depthTexSample(vec2(vUv.x + o, vUv.y));
                    bool hl = dl > here + 0.01;
                    bool hr = dr > here + 0.01;
                    if (uFillPick == 1) {
                        if (hl && hr) far = min(dl, dr);
                        else if (hl) far = dl;
                        else if (hr) far = dr;
                        if (hl || hr) { found = true; break; }
                    } else {
                        if (hl) far = max(far, dl);
                        if (hr) far = max(far, dr);
                    }
                }
                uvT.x = found ? (vUv.x - disp * (far - uConvergence)) : (vUv.x + offX);
            } else {
                uvT.x = vUv.x + offX;
                /*
                 * 两次牛顿迭代：把采样点推到"落在该像素应有的视差位置"上。
                 * 斜率带 uEyeSign —— 右眼的约束方向与左眼相反，漏掉符号就是右眼被往
                 * 反方向修正最多 4 个像素，这正是"一只眼边缘发虚"的来源。
                 */
                float h = 1.0 / max(uFrameWidth, 1.0);
                for (int i = 0; i < 2; i++) {
                    /* 轮数由 stereo_newton 控制（0/1/2）。ES 3.0 的循环上限必须是常量，所以按上限 2 循环、提前跳出 */
                    if (i >= uNewton) break;
                    float d0 = depthAt(vec2(uvT.x, vUv.y));
                    float dm = depthTexSample(vec2(uvT.x - h, vUv.y));
                    float dp = depthTexSample(vec2(uvT.x + h, vUv.y));
                    float e = (uvT.x - vUv.x) - uEyeSign * disp * (d0 - uConvergence);
                    float slope = 1.0 - uEyeSign * disp * (dp - dm) / (2.0 * h);
                    /*
                     * 斜率触底时保住符号：只把绝对值抬到 0.25，不能一律写成 +0.25。
                     * 写成正数会让负斜率的修正方向整个反过来，本该不动的那一轮
                     * 反而把采样点往反方向推最多 4 个像素。
                     */
                    if (abs(slope) < 0.25) slope = slope < 0.0 ? -0.25 : 0.25;
                    uvT.x -= clamp(e / slope, -4.0 * h, 4.0 * h);
                }
            }
        } else {
            uvT.x = vUv.x + uEyeSign * disp * (depthAt(vUv) - uConvergence);
        }
        uvT.x = clamp(uvT.x, uSrcInset, 1.0 - uSrcInset);
    }
    uvT = uvT * uUvScale + uUvBias;
    if (uTestPattern == 1) {
        /*
         * 固定测试图（2026-10-09 黑纹诊断）：完全不依赖视频输入链路。
         *
         * 用途：把 mpv / MediaCodec / SurfaceTexture 这条输入链整个切掉，
         * 只保留"写交换链 + 提交图层"的路径。若测试图也有黑纹 → 黑纹不需要视频链路；
         * 若测试图干净 → 视频输入链路（外部纹理/OES 采样/帧交付）是必要条件。
         * 图里带细横线与竖条，便于发现"横条状未更新"。
         */
        /*
         * 图样改版（2026-10-09）：**不再画任何细线**。
         *
         * 上一版画了 100 条 0.2 像素粗的细线，缩放后会混成摩尔纹、显出几根粗带 ——
         * 父亲把它当成黑纹，等于测试图自己制造了干扰。现在改成：
         *   · 左边 3/4：8 段大块纯色（亮，条纹最容易看见）
         *   · 右边 1/4：一条水平灰阶（最容易被"横条"破坏，一眼能看出来）
         * 这样画面上任何线条都只可能来自真实的显示问题。
         */
        vec3 col;
        if (vUv.x < 0.75) {
            float bars = floor(vUv.x / 0.75 * 8.0);
            if (bars < 1.0)      col = vec3(1.0, 1.0, 1.0);
            else if (bars < 2.0) col = vec3(1.0, 1.0, 0.0);
            else if (bars < 3.0) col = vec3(0.0, 1.0, 1.0);
            else if (bars < 4.0) col = vec3(0.0, 1.0, 0.0);
            else if (bars < 5.0) col = vec3(1.0, 0.0, 1.0);
            else if (bars < 6.0) col = vec3(1.0, 0.0, 0.0);
            else if (bars < 7.0) col = vec3(0.0, 0.0, 1.0);
            else                 col = vec3(1.0, 1.0, 1.0);
        } else {
            float g = 1.0 - vUv.y;          // 上黑下白的平滑灰阶
            col = vec3(g, g, g);
        }
        outColor = vec4(col, 1.0);
    } else if (uUseTexture == 1) {
        vec4 c;
        if (uDownsample == 1) {
            /*
             * 视频降采样（父亲 2026-10-06：画面「有失真」，并「极度怀疑采样丢了细节」）。
             *
             * 4K 画面贴到银幕上，银幕在单眼画面里只占一千多像素宽，缩到约三分之一。
             * 单点采样（双线性）只看周围 4 个像素，缩这么狠时细线条和小亮点会时有时无。
             *
             * 但单纯平均也不对：盒式平均会把星星这类极小的亮点一起摊平、变淡。
             * 所以用高斯加权取 16 点 —— 中心那个点权重最高，邻域次之，角上最低。
             * 既压住了缩小时的混叠（不再闪），又尽量把细节点状物留住。
             */
            /*
             * 采样点数按缩小倍率自适应（2026-11-13）。
             *
             * 16 点固定是给「4K 贴到约 1/3 宽」那种狠缩小准备的。上屏宽度提到 1920、
             * 2560 之后缩小倍率降到 2 倍以内，16 次取样就是白花：每像素 16 次纹理读，
             * 正好是宽度一涨就掉帧的原因（2560 实测 17~54ms）。
             *
             * 判据用两个现成的 uniform：uTexel 是片源一个像素的 UV 步长，
             * uScreenStep 是屏幕一个像素的 UV 步长，两者之比就是缩小倍率。
             *   倍率 ≤ 1.5：一次双线性就够（自己就覆盖了邻近像素）
             *   倍率 ≤ 2.5：2×2 四点
             *   更大：仍用 16 点，保住「细线不闪、亮点不糊」的观感
             */
            float ratio = length(uScreenStep) / max(length(uTexel), 1e-6);
            vec3 acc = vec3(0.0);
            if (ratio <= 1.5) {
                acc = SAMPLE_SRC(uvT).rgb;
                c = vec4(acc, 1.0);
            } else if (ratio <= 2.5) {
                float w4[4] = float[4](1.0, 2.0, 2.0, 4.0);
                for (int i = 0; i < 2; i++) {
                    for (int j = 0; j < 2; j++) {
                        vec2 o = (vec2(float(i), float(j)) - vec2(0.5)) * uScreenStep;
                        acc += SAMPLE_SRC(uvT + o).rgb * w4[i * 2 + j];
                    }
                }
                c = vec4(acc / 9.0, 1.0);
            } else {
                float w[16] = float[16](
                        1.0, 2.0, 2.0, 1.0,
                        2.0, 4.0, 4.0, 2.0,
                        2.0, 4.0, 4.0, 2.0,
                        1.0, 2.0, 2.0, 1.0);
                for (int i = 0; i < 4; i++) {
                    for (int j = 0; j < 4; j++) {
                        vec2 o = (vec2(float(i), float(j)) - vec2(1.5)) * 0.5 * uScreenStep;
                        acc += SAMPLE_SRC(uvT + o).rgb * w[i * 4 + j];
                    }
                }
                c = vec4(acc / 36.0, 1.0);
            }
        } else {
            c = SAMPLE_SRC(uvT);
        }
        /*
         * 杜比视界还原（2026-11-13）：输入是内核交出来的 IPT-PQ 信号（8 位）。
         * 三步跟 4XVR 一致：逐通道分段多项式 → 固定矩阵 → PQ 逆曲线，最后走 Hable。
         * 逐像素只做几次乘加，不做循环搜索 —— 这是 4XVR 比我们省的地方。
         */
        /*
         * 杜比视界 Profile 5 还原（2026-11-16 重写，顺序按 libplacebo 源码）。
         *
         * 上一版顺序是错的：先乘矩阵、再做逆重塑。libplacebo 是反过来的 ——
         * `pl_shader_decode_color` 里 `pl_shader_dovi_reshape` 跑在
         * `pl_color_repr_decode_ex`（含 YCbCr→LMS 矩阵）之前。
         *
         * 正确链路（已在 .15 上与 ffmpeg+libplacebo 的输出逐像素对齐，差 0.004~0.011）：
         *   1. 从解码纹理反推 YUV（显卡已把 YUV 转成 RGB，这里按 BT.709 反解；
         *      色度保留 0.5 中心，曲线吃的是原值）
         *   2. 逐通道逆重塑（分段多项式）
         *   3. 减 ycc_to_rgb 偏移、乘 ycc_to_rgb 矩阵
         *   4. PQ 逆曲线（ST2084）
         *   5. LMS → RGB（固定矩阵）
         *   6. BT.2020 → BT.709 色域转换
         *   7. 白点缩放 + gamma 2.2
         */
        /*
         * 定位开关（2026-11-16）：直接吐取样到的原始值，不做任何颜色处理，
         * 也不走后面的输出转换。用来判断"画面变灰"是我们处理造成的，还是拿到的就已经是灰的。
         */
        if (uRawVideo == 1) {
            /* 提前返回前必须自己写输出：GLSL 里从 main 返回而没写 out 变量，片元输出未定义，
             * Adreno 上表现为全黑（2026-11-24 定案） */
            fragColor = vec4(c.rgb, 1.0);
            return;
        }
        /*
         * HDR10（父亲 2026-11-23 定）：参数在 .15 上按真机观感扫定 ——
         * mobius 曲线（拐点 0.3、高光去饱和 2、目标亮度 52），色域 BT.2020→BT.709，
         * 输出按 BT.709 编码。单位约定：线性量 1.0 = 100 nit。
         */
        if (uHdr10 == 1 && uDvReshape == 0) {
            /*
             * 纹理值补偿：解码器交出来的画面被按 8 位取（10 位数据被压小约 4 倍），
             * 直接做 PQ 解码会越算越黑（.15 实测：值÷4 → 输出均值 0.008，等价全黑）。
             * 这里先补回增益再解码；uHdr10Gain 由调参 hdr10_gain 控制，默认 4。
             */
            /*
             * 增益兜底：uniform 没被设上时 GLSL 里是 0，乘出来整幅全黑（r1733 实测）。
             * 取不到有效值时按 4 倍走（10 位被按 8 位取的补偿量）。
             */
            float gain = uHdr10Gain > 0.5 ? uHdr10Gain : 1.0;
            vec3 pq = clamp(c.rgb * gain, 0.0, 1.0);
            /* ST2084 EOTF：PQ 码值 → 归一化亮度（1.0 = 10000 nit），再换成 1.0 = 100 nit */
            vec3 n = pow(pq, vec3(1.0 / 78.84375));            /* m2 */
            vec3 num = max(n - 0.8359375, 0.0);                /* c1 */
            vec3 den = max(18.8515625 - 18.6875 * n, 1e-6);    /* c2 - c3*n */
            vec3 lq = pow(num / den, vec3(1.0 / 0.1593017578));/* m1；0..1 = 0..10000 nit */
            vec3 lin = lq * 100.0;                             /* 换成 1.0 = 100 nit */
            /*
             * 曝光：整体亮度只在这里调。
             * 不能靠压 knee 来变暗 —— knee 同时是高光去饱和的起点，压低了整幅颜色被抽掉，
             * 海水变灰白（父亲 2026-11-25 实测）。
             */
            lin *= max(uHdr10Exposure, 0.01);
            /*
             * 以下两步都在"尼特"刻度上（lin = lq * 100，1.0 表示 100 nit）。
             *
             * 这里曾经照抄 ffmpeg tonemap 的三参数表达式（a/b/comp），但那个式子的
             * 输入是"归一化到峰值"的 0..1；传 0..100 尼特进去，压完等于再乘 1/peak，
             * 整幅被压到百分之一 —— 表现就是纯黑（父亲 2026-11-24 实测：
             * 开关打开全黑、关掉能看到发灰画面）。改成与 .15 上验过的那版等价写法。
             */
            float y = dot(lin, vec3(0.2627, 0.6780, 0.0593));
            /* 高光去饱和：亮度超过 200 nit（desat 2 档，1.0=100nit 刻度）才往灰收 */
            /*
             * uHdr10Knee 以**尼特**填写（人读着直观），而这里的 y 是"每 100 尼特算 1"的刻度，
             * 必须换算。漏了这一步时填 200/1400 都等于"永不到达"，高光一次都没被压过，
             * 只有峰值在起作用 —— 这就是"怎么调都过曝、只是整体变暗"的原因（2026-11-25 逐像素比对定案）。
             */
            float knee = uHdr10Knee * 0.01;
            float over = max(y - knee, 1e-6) / max(y, 1e-6);
            lin = mix(lin, vec3(y), over);
            /*
             * 肩部压缩（2026-11-25 逐像素比对定案，替掉原来的"整幅等比缩放"）。
             *
             * 旧写法 sig2 = sig*peak/(sig+peak)、lin *= sig2/sig 是按画面最亮点整体缩，
             * 结果中间调跟着一起暗（.15 上与官方客户端比对：削顶 0% 但均值只有 0.325，官方 0.701）。
             * 现在只压超过拐点的部分：低于 knee 的原样保留，高于的部分指数平滑压到 peak 以内。
             * peak 单位尼特（100 = 10000nit 刻度的 1.0）。
             */
            float peak = uHdr10Peak * 0.01;
            float span = max(peak - knee, 1e-4);
            vec3 ex = max(lin - knee, 0.0);
            vec3 shoulder = knee + span * (1.0 - exp(-ex / span));
            lin = mix(lin, shoulder, step(knee, lin));
            /*
             * 显示曲线：压完高光后按幂次收尾，gamma < 1 提亮暗部。
             * 只有曝光时暗部残差 0.080，加这条后 0.008（.15 上对同一帧逐像素比对）。
             */
            lin = pow(clamp(lin, 0.0, 1.0), vec3(max(uHdr10Gamma, 0.05)));
            /* BT.2020 → BT.709（线性光） */
            vec3 r709 = vec3(
                dot(lin, vec3( 1.6605, -0.5876, -0.0728)),
                dot(lin, vec3(-0.1246,  1.1329, -0.0083)),
                dot(lin, vec3(-0.0182, -0.1006,  1.1187)));
            r709 = clamp(r709, 0.0, 1.0);
            /* BT.709 编码 */
            vec3 enc = mix(4.5 * r709, 1.099 * pow(r709, vec3(0.45)) - 0.099, step(0.018, r709));
            /*
             * 取样对照：alpha 在视频层不参与合成（这一层不透明），借它把「上色前」的
             * 纹理三通道值逐帧带出去 —— 相邻三次取样分别带上色前的 R / G / B，
             * 与同一帧输出的 RGB（= 上色后）成对，就能离线按同一公式复算核对。
             * 平时恒为 1.0，不影响显示。
             */
            float preC = uDumpRawPre == 1 ? c.rgb.r
                       : (uDumpRawPre == 2 ? c.rgb.g
                       : (uDumpRawPre == 3 ? c.rgb.b : 0.0));
            /*
             * 同上：HDR10 分支提前返回，必须自己写输出。
             * 另外这里要把 BT.709 编码值线性化再交给 sRGB 交换链 —— 末尾统一输出那条路
             * 就是"显示空间值 → 线性化 → 写 sRGB"；不线性化等于编码两遍，画面整体偏亮。
             */
            vec3 disp = clamp(enc, 0.0, 1.0);
            vec3 linOut = mix(disp / 12.92,
                              pow((disp + 0.055) / 1.055, vec3(2.4)),
                              step(0.04045, disp));
            fragColor = vec4(linOut, uDumpRawPre != 0 ? preC : 1.0);
            return;
        }
        if (uDvReshape == 1 && uDv[0] > 1.5) {
            /*
             * 杜比 P5 还原：十步照搬 `.15` 上验过的原型（`sim/p5render.c` 的 FS_SRC），
             * 一条不多一条不少 —— 那份结果是父亲在 Mac 上确认过颜色的，搬过来就不用再比谁对。
             *
             * 与原型唯一的差别：原型直接拿 Y/Cb/Cr 三张纹理，我们这里是硬件转好的 RGB，
             * 所以先按 BT.709 反解回 Y/Cb/Cr（曲线吃的是原值，不是 RGB）。
             */
            float yv = dot(c.rgb, vec3(0.2126, 0.7152, 0.0722));
            float cbv = (c.rgb.b - yv) / 1.8556 + 0.5;
            float crv = (c.rgb.r - yv) / 1.5748 + 0.5;
            vec3 sig = clamp(vec3(yv, cbv, crv), 0.0, 1.0);

            /* ① 逆重塑：逐通道分段多项式 */
            vec3 reshaped = sig;
            for (int ch = 0; ch < 3; ch++) {
                int base = 2 + ch * 33;
                int pivCount = int(uDv[base] + 0.5);
                float x = sig[ch];
                int seg = 0;
                for (int k = 1; k <= 8; k++) {
                    if (k < pivCount && x >= uDv[base + k]) seg = k - 1;
                }
                int c0 = base + 9 + seg * 3;
                reshaped[ch] = clamp((uDv[c0 + 2] * x + uDv[c0 + 1]) * x + uDv[c0], 0.0, 1.0);
            }

            /* ② 减偏移 → 乘码流自带的 YCbCr→LMS 矩阵 */
            vec3 d = reshaped - vec3(uDv[110], uDv[111], uDv[112]);
            vec3 lms = clamp(vec3(
                uDv[101] * d.x + uDv[102] * d.y + uDv[103] * d.z,
                uDv[104] * d.x + uDv[105] * d.y + uDv[106] * d.z,
                uDv[107] * d.x + uDv[108] * d.y + uDv[109] * d.z), 0.0, 1.0);

            /* ③ 高光软限幅：PQ 逆曲线在接近 1 时分母趋零，单通道先溢出会把整幅带偏 */
            {
                float lmx = max(max(lms.r, lms.g), lms.b);
                if (lmx > 0.985) lms *= (0.985 / lmx);
            }

            /* ④ PQ 逆曲线（ST2084） */
            const float M1 = 1.0 / 0.1593017578125;
            const float M2 = 1.0 / 78.84375;
            const float C1 = 0.8359375;
            const float C2 = 18.8515625;
            const float C3 = 18.6875;
            vec3 pw = pow(lms, vec3(M2));
            vec3 lin = pow(max(pw - C1, 0.0) / max(C2 - C3 * pw, 1e-5), vec3(M1));

            /* ⑤ LMS → BT.2020 RGB（固定矩阵） */
            vec3 rgb2020 = max(vec3(
                dot(lin, vec3( 3.06441879, -2.16597676,  0.10155818)),
                dot(lin, vec3(-0.65612108,  1.78554118, -0.12943749)),
                dot(lin, vec3( 0.01736321, -0.04725154,  1.03004253))), 0.0);

            /* ⑥ BT.2020 → BT.709（线性光域） */
            vec3 rgb709 = max(vec3(
                dot(rgb2020, vec3( 1.660491, -0.587641, -0.072850)),
                dot(rgb2020, vec3(-0.124550,  1.132900, -0.008349)),
                dot(rgb2020, vec3(-0.018151, -0.100579,  1.118730))), 0.0);

            /* ⑦ 白点：1.0 对应一万尼特，显示白点约 200 尼特 → 乘 50，并按峰值/0.75 等比压 */
            float peak = max(max(rgb709.r, rgb709.g), max(rgb709.b, 1e-5));
            /* 白点与膝点可调（dovi_white / dovi_knee）：改调参文件即生效，不必重编 */
            float wScale = 10000.0 / max(uDvWhite, 10.0);
            float kneeDv = max(uDvKnee, 0.05);
            vec3 o3 = rgb709 * (wScale / max(peak / kneeDv, 1.0));

            /* ⑧ gamma 2.2 */
            c = vec4(pow(clamp(o3, 0.0, 1.0), vec3(1.0 / max(uDvGamma, 0.5))), 1.0);
        } else if (uDvReshape == 1 && uDv[0] > 0.5) {
            /*
             * 旧通道（版本 1，只有曲线没有矩阵）：保持原来的近似，避免回归。
             * 客户端从这一版起写版本 2，所以正常不会走到这里。
             */
            vec3 sig = clamp(c.rgb, 0.0, 1.0);
            vec3 out3 = sig;
            for (int ch = 0; ch < 3; ch++) {
                int base = 2 + ch * 33;
                int pivCount = int(uDv[base] + 0.5);
                float x = sig[ch];
                int seg = 0;
                for (int k = 1; k <= 8; k++) {
                    if (k < pivCount && x >= uDv[base + k]) seg = k - 1;
                }
                int c0 = base + 9 + seg * 3;
                out3[ch] = clamp((uDv[c0 + 2] * x + uDv[c0 + 1]) * x + uDv[c0], 0.0, 1.0);
            }
            const float M1 = 1.0 / 0.1593017578125;
            const float M2 = 1.0 / 78.84375;
            const float C1 = 0.8359375;
            const float C2 = 18.8515625;
            const float C3 = 18.6875;
            vec3 pw = pow(clamp(out3, 0.0, 1.0), vec3(M2));
            vec3 lms = pow(max(pw - C1, 0.0) / max(C2 - C3 * pw, 1e-5), vec3(M1));
            const mat3 lmsToRgb2 = mat3(
                 3.06441879, -0.65612108,  0.01736321,
                -2.16597676,  1.78554118, -0.04725154,
                 0.10155818, -0.12943749,  1.03004253);
            vec3 rgbLin = max(lms * lmsToRgb2, 0.0);
            const float A = 0.15, B = 0.50, Cc = 0.10, D = 0.20, E = 0.02, F = 0.30;
            vec3 t = (rgbLin * (A * rgbLin + Cc * B) + D * E) / (rgbLin * (A * rgbLin + B) + D * F) - E / F;
            const float wNorm = (1.0 * (A + Cc * B) + D * E) / (1.0 * (A + B) + D * F) - E / F;
            t = clamp(t / max(wNorm, 1e-5), 0.0, 1.0);
            c = vec4(pow(t, vec3(1.0 / 2.2)), 1.0);
        }
        /* 杜比还原这条路进来的信号本来就是全幅，做完还原的 RGB 不能再扩一次 */
        if (uExpandRange == 1 && uDvReshape != 1) {
            /*
             * 父亲 2026-10-06：「视频还是灰蒙蒙，像蒙了一层纱」。
             *
             * 片源是「有限范围」（黑=16、白=235），硬件按「全范围」显示时整体被压扁：
             * 黑不黑、白不白、对比度低，观感就是蒙了一层纱。这里按标准公式拉回全范围。
             * 只对视频纹理开 —— 面板/控制条是我们自己按全范围画的，动了会过曝。
             */
            c.rgb = clamp((c.rgb - 0.0625) * 1.164, 0.0, 1.0);
        }
        outColor = c;
    } else if (uCircle == 1) {
        // 圆形光点：方形面片上按 UV 半径裁掉四角，边缘做 1 像素软化
        float d = length(vUv - vec2(0.5));
        if (d > 0.5) discard;
        outColor = vec4(uColor.rgb, uColor.a * smoothstep(0.5, 0.44, d));
    } else {
        outColor = uColor;
    }
    /*
     * 画面调整（父亲 2026-10-06「画面太亮」+「调图像的功能都加上」）。
     * 顺序固定：亮度 → 对比度 → 饱和度 → 锐度，最后夹到 0~1。
     * 这些都在「显示空间」里做，跟人眼直觉一致（先调，再做输出转换）。
     */
    outColor.rgb *= uBrightness;
    outColor.rgb = (outColor.rgb - 0.5) * uContrast + 0.5;
    float luma = dot(outColor.rgb, vec3(0.2126, 0.7152, 0.0722));
    outColor.rgb = mix(vec3(luma), outColor.rgb, uSaturation);
    if (uTemperature != 0.0) {
        // 色温：暖了抬红压蓝，冷了反过来
        outColor.rgb *= vec3(1.0 + uTemperature * 0.10, 1.0, 1.0 - uTemperature * 0.10);
    }
    if (uSharpen > 0.001 && uUseTexture == 1) {
        /*
         * 锐化：中心与四邻域均值之差加回去（近似 unsharp mask）。
         * 只在视频上做 —— 面板/控制条是文字界面，锐化只会生出毛边。
         */
        vec3 nb = SAMPLE_SRC(uvT + vec2(uTexel.x, 0.0)).rgb
                + SAMPLE_SRC(uvT - vec2(uTexel.x, 0.0)).rgb
                + SAMPLE_SRC(uvT + vec2(0.0, uTexel.y)).rgb
                + SAMPLE_SRC(uvT - vec2(0.0, uTexel.y)).rgb;
        outColor.rgb += (outColor.rgb - nb * 0.25) * uSharpen;
    }
    outColor.rgb = clamp(outColor.rgb, 0.0, 1.0);

    /*
     * 输出到 sRGB 交换链（父亲 2026-10-06：画面「有色斑」）。
     *
     * 来龙去脉：先把交换链改成线性，是为了治「蒙了一层纱」—— 那时候怀疑硬件做了两遍 sRGB。
     * 改完亮度是对了，但暗部的色带冒出来了：8 位线性在暗部只有几个码值，天空、暗场景的
     * 渐变就会一条一条的（色斑）。
     * 正确做法是两头都要：交换链留在 sRGB（暗部码值多、不色带），但我们写进去的值必须先
     * 转成线性 —— 这样硬件再编码一次正好还原成原来的值，亮度不会像当初那样被抬亮。
     * 最后再撒一点点抖动，把 8 位量化剩下的色带打散成看不清的噪点。
     */
    outColor.rgb = mix(
            outColor.rgb / 12.92,
            pow((outColor.rgb + 0.055) / 1.055, vec3(2.4)),
            step(vec3(0.04045), outColor.rgb));
    outColor.rgb += (hash21(vUv * 1024.0 + uJitter) - 0.5) / 255.0;
    fragColor = outColor;
}
)";

GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        LOGE("着色器编译失败: %s", log);
    }
    return s;
}

GLuint buildProgram() {
    GLuint vs = compile(GL_VERTEX_SHADER, kQuadVs);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kQuadFs);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        LOGE("着色器链接失败: %s", log);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return p;
}

/** 用给定的着色器源码建程序（抓帧那一路用，和主程序互不影响） */
GLuint buildProgramFrom(const char *vsSrc, const char *fsSrc) {
    GLuint vs = compile(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fsSrc);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        LOGE("着色器链接失败（抓帧）: %s", log);
        glDeleteProgram(p);
        p = 0;
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return p;
}

/**
 * 主着色器的「带延迟画面」变体。
 *
 * 只在视频层启用环形缓冲时绑到绘制上；所有非视频图层继续用原版程序。
 * 这样新增的采样器（uDelayedTex）永远不可能把海报墙、控制条、菜单带黑。
 */
GLuint buildRingProgram() {
    std::string src = kQuadFs;
    const std::string ver = "#version 300 es";
    const size_t at = src.find(ver);
    if (at == std::string::npos) {
        LOGE("环形缓冲：着色器源码里找不到版本行，环程序不建");
        return 0;
    }
    const size_t verEnd = src.find('\n', at);
    /*
     * #define 插在 #extension 之后，不插在紧跟 #version 的位置。
     *
     * 规范允许 #define 出现在 #extension 之前（两者都是预处理指令），但部分驱动把
     * "#extension 必须紧跟 #version"当成硬要求，插在前面会让整份着色器编译失败 ——
     * 后果是环程序建不起来、环永远不启用。
     */
    size_t ins = (verEnd == std::string::npos) ? src.size() : verEnd + 1;
    while (src.compare(ins, 10, "#extension") == 0) {
        const size_t eol = src.find('\n', ins);
        if (eol == std::string::npos) break;
        ins = eol + 1;
    }
    src.insert(ins, "#define B0B_RING 1\n");
    /*
     * 扩展行必须留着：环版程序里 uTexture 仍然声明着（只是环路径不采样它），
     * 删掉扩展会让整份着色器编译失败。
     */
    const GLuint p = buildProgramFrom(kQuadVs, src.c_str());
    LOGI_RAW("环形缓冲：环版着色器建立结果 %u（源码 %zu 字节）", p, src.size());
    return p;
}

/**
 * 把着色器源码里的 %SAMPLER% 换成本次要用的采样器类型再编译。
 *
 * 引导上采样与抓帧两趟都要读"画面"，而画面有两个来源：实时路径读 OES 外部纹理、
 * 环形缓冲路径读槽里的 2D 副本。着色器逻辑一模一样，只有采样器类型不同，所以
 * 同一份源码编两份程序，而不是写两份 GLSL。
 */
GLuint buildProgramWithSampler(const char *vs, const char *fs, const char *samplerType) {
    std::string src = fs;
    const std::string token = "%SAMPLER%";
    for (size_t at = src.find(token); at != std::string::npos; at = src.find(token)) {
        src.replace(at, token.size(), samplerType);
    }
    return buildProgramFrom(vs, src.c_str());
}

/*
 * ==================== 影厅环境 + 选座（父亲 2026-10-10 17:35「我要坐着看电影」） ====================
 *
 * 不再是"两块银幕尺寸"，而是**在影厅里换排**：近 / 中 / 远 = 影厅第 1 / 3 / 6 排。
 * 影厅是真实坡度（每排抬高 0.3 米，银幕中心固定在厅里、在座位区地面之上 2.3 米），
 * 所以换排时整间影厅要同时平移 y 与 z —— 让**选中那一排的座位正好落在父亲身上**：
 *   dy / dz = 影厅几何（assets/cinema.b0bcin）的平移量，米；
 *   distance = 那一排眼睛到银幕的距离，直接写进 gScreenDistance
 *              （视频层、弹幕层、光柱、进度环都读这个值，所以一处改、处处对）。
 *
 * 数值怎么来的（不许手改，改就重算）：
 *   影厅模型第 k 排：座位下沿 y = -0.5 + 0.3(k-1)，眼睛在座位上方 1.15 米（坐姿）；
 *   第 k 排眼睛到银幕：z 距离 3.44 / 5.14 / 7.74 米（第 1 / 3 / 6 排）。
 *   导出资产时已把"第 1 排眼睛"放在原点，所以 dy = -(该排眼高) + 1.65、dz = -(该排眼距) + 3.2。
 */
struct CinemaSeat {
    const char *name;
    float dy;         // 影厅整体上下平移（米）
    float dz;         // 影厅整体前后平移（米）
    float distance;   // 该排眼睛到银幕的距离（米）
};
/* dy = -(该排眼高 - 基准排眼高)；dz = -(该排离幕距离) + 基准排离幕距离(12.18) */
constexpr CinemaSeat kCinemaSeats[3] = {
        {"近排 · 第 4 排", 0.39f, 2.62f, 9.47f},    // 水平视角 86°，最包裹
        {"中排 · 第 6 排", 0.00f, 0.00f, 12.09f},   // 72°，默认
        {"远排 · 第 9 排", -0.60f, -3.06f, 15.15f}, // 61°
};
/**
 * 影厅自带那块银幕（模型几何）——我们的画面就钉在它上面。
 *
 * 量出来的精确值（tools 里的测量脚本，模型坐标）：白幕 4.07 × 1.85，
 * 中心 (x=房间中线, y=1.792, z=-22.461)。这几个数**必须跟着模型走**，
 * 父亲 2026-10-10 实测的怪现象就是它们没跟着走：
 * 「坐最后一排感觉屏幕贴在墙上，坐第一排就不对，中间那排又贴上了」——
 * 因为换排时影厅整体上下平移（dy），而我们那块画面一直钉在眼睛高度，
 * 于是画面与墙上原有银幕开口的相对关系随排数漂移。
 */
/*
 * ============ 换厅：CGTrader「Movie Theater Low-poly」（父亲 2026-10-10 买） ============
 *
 * 旧厅（Sketchfab 漫画背景用的那个）三个死结：座距 0.44 米、舞台把幕顶到仰角 19°、
 * 天花板离幕顶一大截。新厅是真正的放映厅（实测）：
 *   厅 20.04 × 9.82 × 20.5 米 · 12 排 271 座 · 座距 0.72 米 · 台阶式 · 幕 17.62 × 7.74 米
 *   幕顶离天花板 1.04 米 · 幕底比眼睛低 → 不用仰头看。
 * 资产里已经把「第 6 排眼睛」放在原点：第 6 排 = 12.18 米、水平视角 71.7°
 * （比 IMAX 参考座位 60~70° 略猛，幕顶仰角 26.1°，在 SMPTE 35° 限内）。
 */
constexpr float kHallScreenModelY = 4.91f;     // 模型坐标：影厅银幕中心高度
constexpr float kHallScreenModelZ = -22.461f;  // 模型坐标：前墙/银幕平面
constexpr float kHallScreenModelX = 0.f;       // 模型坐标：影厅银幕中心（横向，厅左右对称）
/** 导出资产时用的横向原点（build_cinema_asset.py 的 SCREEN[0]） */
constexpr float kAssetOriginModelX = 0.f;
/**
 * 他坐的那一列座位的中心（模型坐标）。
 *
 * 父亲 2026-10-10 实测：「我坐在了椅子的扶手上」。第一排相邻两条扶手在
 * x = -69.82 与 -69.37（座距 0.44 米），中间那个座位中心 = -69.595；
 * 而导出原点是 -69.475，正落在这个座位靠右扶手 0.12 米处 —— 所以屁股坐在扶手上。
 * 把影厅横向挪 0.12 米，让座位中心正对观影位。
 */
constexpr float kSeatColumnModelX = 0.f;
/**
 * 影厅横向平移量（app 米）：让他坐进**一个座位**，而不是骑在两条扶手上。
 *
 * 父亲 2026-10-10 实测：「我正好坐在椅子扶手上，椅面太低」。
 * 新厅第 6 排座垫 x 中心是 …-0.34、+0.38…（座距 0.72 米），原点 x=0 正落在两个座位之间，
 * 也就是骑在两条扶手中间 —— 往 +x 挪 0.34 米，让 x=-0.34 那个座位正对观影位。
 */
constexpr float kCinemaShiftX = 0.34f;
/**
 * 影厅这块银幕的宽度（米）：**前墙的宽度**（父亲 2026-10-10 定：铺满前面那面墙）。
 * 模型前墙 x 从 -72.21 到 -66.78，宽 5.43 米。
 */
constexpr float kSeatScreenWidth = 5.43f;
/** 新厅（CGTrader Movie Theater）自带那块幕的矩形：宽 17.62 · 高 7.74 米（实测） */
constexpr float kHallScreenW = 17.62f;
constexpr float kHallScreenH = 7.74f;
/**
 * 画面下沿高度（模型坐标，米）。
 * 模型自带那块幕下沿在 1.04 米，父亲 2026-10-10 要求再降——降到 0.30 米
 * （墙能容的极限：16:9 时幕顶 8.04，仍在天花板 9.82 以下，也不会贴地）。
 */
/*
 * 影厅基准偏移（2026-10-30 父亲定：他调好的座椅位置烘进代码，调参归零即等于这个位置）。
 * kHallBakeY = 整间影厅抬高多少米；kHallBakeZ = 整间影厅沿 Z 挪多少米（正 = 往后、离银幕更远）。
 * 影厅、银幕、前墙共用这两个数，否则幕与墙会脱开。
 */
constexpr float kHallBakeY = 0.13f;
constexpr float kHallBakeZ = 0.35f;
constexpr float kHallScreenBottomY = 0.30f;
/** 基准排（第 6 排）眼睛高度（模型坐标）——资产就是按它归零的 */
constexpr float kHallRefEyeY = 2.80f;
/** 当前座位：0 近 / 1 中 / 2 远（父亲坐在影厅里换排） */
std::atomic<int> gSeat{0};
/** 影厅环境总开关（0 = 回到黑背景，出问题时可远程关掉） */
std::atomic<int> gCinemaOn{1};
/**
 * 影厅图层的渲染分辨率比例（0.4~1.0，默认 0.75）。
 *
 * 影厅是暗场低模，缩小渲染再交给合成器放大，肉眼几乎看不出；而实测把影厅整个
 * 关掉能把帧率从 54~60 抬到 65~68、GPU 占用从 96% 掉到 55~60%，说明这层的填充
 * 开销实打实，值得单独给一个可调档位。
 */
std::atomic<float> gCinemaScale{0.5f};
/**
 * 影厅画在哪一层（vr-tuning 的 cinema_layer）：
 *   1 = 独立底层（默认，父亲要的正解：谁都不挡谁）
 *   0 = 画进主投影层（老路：会挡住海报墙/控制条/视频，只作应急对照）
 */
std::atomic<int> gCinemaLayerMode{1};
/**
 * 坐姿眼高微调（米）：新厅资产当初是用"座位网格中心 + 0.75"估的眼睛，而网格中心被高椅背
 * 拉高了约 0.23 米 → 人整体偏高（父亲实测「椅面太低、还要抬高」）。
 * 实测座垫面：第 4/6/9 排分别 1.46 / 1.85 / 2.45 米，座垫离台阶 0.46 米（椅子本身正常）；
 * 标准坐姿眼睛在座垫上方 0.72 米 → 资产基准（第 6 排 2.80）要降到 2.57，即整体 −0.23 米。
 * 默认 1.88 = 1.65 + 0.23，vr-tuning 的 cinema_eye_height 仍可现场调。
 *
 * 父亲 2026-10-10 装机实测：「椅子太高了，座椅台面跑到我胸口了」——
 * 这个模型是按"站着的 1.65 米眼高"建的，座椅本身就偏高偏大；按真实坐姿 1.15 米摆，
 * 椅面只落在眼睛下方 0.37 米（胸口高度）。取 1.50 米把它压回大腿高度
 * （椅面约在眼睛下方 0.72 米），看上去才是"坐在椅子上"。
 */
std::atomic<float> gCinemaEyeHeight{1.65f};

/*
 * 世界整体竖直补偿（父亲 2026-10-28 实测"站起来按圆圈，地面和座椅也一起往上跑"）：
 *
 * 圆圈键会让系统把头位原点搬到当前头位，头显报出的高度瞬间归零 —— 但我们画的影厅、银幕
 * 一直钉在世界坐标里没动，于是"世界相对人"凭空升高了那段高差（实测 0.38 米），
 * 人看到的就是地面和座椅一起抬到胸口。
 *
 * 所以重居中时把这段跳变补进世界：影厅与银幕按这个量反向平移，人相对世界的观感不变；
 * 控制条 / 海报墙 / 菜单**不参与**这个补偿，它们只按眼高采样值上抬（父亲要的"跟着站姿变"）。
 */
std::atomic<float> gWorldShiftY{0.f};
/*
 * 头显自己发了"参考空间变更"（按圆圈键重新居中）的事件（2026-10-28 立）。
 *
 * 以前只靠猜：位置突然跳 1.5 米、或高度突然跳 0.3 米才算重新居中。
 * 实测（父亲 2026-10-28 21:08-21:10 日志，累计走动在 1.04 / -0.17 / 0.67 / 1.85 / 0.62 / -0.26
 * 之间乱跳）证明猜不准：走得不够远、或同一姿势连按两次时判不出来，累计走动记错，
 * 地形补偿按错的位移整间影厅升降 —— 父亲的原话是"地面高度乱套"。
 * 系统本来就会告诉我们，不用猜。
 */
/* 控制条中心相对眼睛的高度（米，负 = 下方）。运行时可用 vr-tuning.txt 的 osd_y 改 */
std::atomic<float> gOsdCenterY{-0.65f};
/* 走动判据：一秒内累积路程超过 gWalkPathM 才算在走；停走后 gWalkStillMs 毫秒内收到的重新居中算噪声 */
std::atomic<float> gWalkPathM{0.15f};
std::atomic<float> gWalkStillMs{600.f};
std::atomic<int> gRecenterEvent{0};

/*
 * 【2026-10-22 10:55 父亲定：走坡道，按前后位置补高度】
 *
 * 影厅是真实坡度（每排抬高 0.3 米、排间前后差约 0.86 米 ⇒ 斜率 ≈0.35）。
 * 原来行走高度是"平地"口径：往后走地面升到人头上（椅子比人高），往前走地面降下去（人悬空）。
 * 现在按 gViewerZ 把整间影厅上下平移 -斜率×前后位移 —— 走到哪儿，脚下那一块地面
 * 始终在眼睛下方 1.65 米（坐姿眼高另算），观感就是"顺着坡道走"。
 * 系数运行时可调（调参键 32，`floor_slope`）。
 *
 * 2026-10-27 修正：补偿不能是一条直线。从 assets/cinema.b0bcin 中间通道量出来的地板高度是
 * 分段地形 —— 银幕前（z ≤ -7）平地，之后 14.5 米连续坡道（抬高 2.6 米，坡度 0.18），
 * 坡顶（z ≥ 7.5）又是平地。原来按单一斜率 0.35 平移整间影厅，两个毛病：
 * 平地段走动时地面也跟着上下动，坡道段又按近两倍的坡度翻，脚下对不上。
 * 现在按地形曲线补偿：平地段高度恒定（走过去地面不动），只有坡道段才升降。
 */
std::atomic<float> gFloorSlope{0.205f};  // 实测坡度：地板从 z=-7 的 -1.96 米升到 z=7.5 的 +1.01 米 ⇒ 2.97/14.5

/*
 * 影厅地面是阶梯，不是斜坡（Movie_Theater.glb 实测：13 级台阶、每级约 1 米深、升高 0.20 米）。
 * 用一条线性坡度代替会把台阶磨成斜的 —— 站在两级之间脚下就悬空或陷进去。
 * 座位标高实测：第 4 排座垫面 1.46 米、第 6 排 1.85 米、第 9 排 2.45 米，座垫离台阶 0.46 米，
 * 由此得台阶面：第 4 排 1.00、第 6 排 1.40、第 9 排 2.00（模型坐标，基准排眼高 2.80 米）。
 *
 * 表的坐标 = app 空间（模型 z 减中排 z 2.26、模型 y 减基准眼高 2.80），与影厅局部坐标同一套。
 * z 是这一级地面的起点，y 是这一级地面的高度。
 */
struct HallStep { float z; float y; };
static const HallStep kHallSteps[] = {
        {-7.60f, -2.80f},   // 银幕前舞台台面（模型 y=0.00）
        {-6.77f, -2.60f},   // 座椅区第 1 级（模型 y=0.20）
        {-5.77f, -2.40f},
        {-4.77f, -2.20f},
        {-3.77f, -2.00f},
        {-2.77f, -1.80f},   // 中排前走道（模型 y=1.00）
        {-1.77f, -1.61f},
        {-0.45f, -1.41f},   // 中排（第 6 排）脚下这一级
        {+0.87f, -1.21f},
        {+1.87f, -1.01f},
        {+2.87f, -0.81f},
        {+3.87f, -0.61f},
        {+4.87f, -0.41f},
        {+5.87f, -0.21f},
        {+7.32f, -0.01f},   // 后排最高一级
};
static const int kHallStepCount = (int) (sizeof(kHallSteps) / sizeof(kHallSteps[0]));

/** 影厅地面在 app 坐标 z 处的高度（逐级查表，级间跳变 0.20 米） */
static float hallFloorY(float z) {
    if (z <= kHallSteps[0].z) return kHallSteps[0].y;
    for (int i = kHallStepCount - 1; i >= 0; i--) {
        if (z >= kHallSteps[i].z) return kHallSteps[i].y;
    }
    return kHallSteps[0].y;
}

/** 走动时要给整间影厅加的升降量：你走到哪一级，那一级的地面就贴到脚底 */
static float hallFloorDy(float z) { return -(hallFloorY(z) - hallFloorY(0.f)); }

/* 观影位的前后位移在本文件后半段才定义（drawCinema 比它早），这里先声明一下 */
extern std::atomic<float> gViewerZ;
/* 累计走动量（米，不随「重新居中」归零）。凡是"人相对固定世界几何在哪"的判断都必须用它：
   归零过的相对量只反映最近 1.5 米 —— 地形补偿会因此看不出高低变化，
   「人是否走到面板背面」也会因此判成正面，背面效果直接消失（父亲 2026-10-27 报的两次都是这个根子）。 */
extern std::atomic<float> gWalkX;
extern std::atomic<float> gWalkZ;

// ------------------------------------------------- 影厅环境（父亲 2026-10-10）
/*
 * 影厅几何 assets/cinema.b0bcin —— 由 tools/build_cinema_asset.py 生成。
 *
 * 源模型：Sketchfab `cinema/movie theater_[interior]` by **Comicaroid**（CC-BY，须署名）。
 * 处理：烘焙节点变换（模型是毫米建的）→ 摆位（转 180°、银幕对到 -z、第 1 排眼睛落在原点）
 *      → 减面到约 18 万面 → 顶点色合并成单一缓冲。
 *
 * 为什么自带 loader：现有渲染器只有"画方片"一条路，没有 glTF 解析器；
 * 这个格式就是几段裸数组（见文件头注释），读进来直接上传，比引第三方库省事也更可控。
 *
 * 深度：影厅是 3D 几何，必须开深度测试（原来全关、纯 2D 叠层），所以眼缓冲加了深度附件；
 * 影厅画完立刻关掉深度，后面的视频/面板/弹幕照旧按图层顺序叠着画。
 */
const char *kCinemaVs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNrm;
layout(location = 2) in vec4 aCol;
layout(location = 3) in vec2 aUv;      // UV.x < 0 = 这个部件不贴图
uniform mat4 uMvp;
uniform mat4 uModel;
out vec3 vNrm;
out vec4 vCol;
out vec3 vPos;
out vec2 vUv;
void main() {
    vNrm = mat3(uModel) * aNrm;
    vCol = aCol;
    vPos = (uModel * vec4(aPos, 1.0)).xyz;
    vUv = aUv;
    gl_Position = uMvp * vec4(aPos, 1.0);
}
)";

const char *kCinemaFs = R"(#version 300 es
precision mediump float;
in vec3 vNrm;
in vec4 vCol;
in vec3 vPos;
in vec2 vUv;
uniform sampler2D uSeatTex;  // 座椅贴图集（绒布/扶手皮面/木框/杯托 四宫格，父亲 2026-10-10）
uniform float uSeatTexOn;    // 贴图有没有就绪（没就绪就退回纯色）
uniform float uSeatBandZ;    // 只在这条 z 带内采样（观影位前后各 2 排 ≈ ±2.3 米）
uniform vec3 uScreenPos;     // 银幕中心（世界坐标）—— 影厅里唯一的主光源
uniform vec3 uScreenTint;    // 银幕发光的颜色（跟画面联动，父亲后面要"画面照亮影厅"）
uniform float uScreenGlow;   // 银幕光强
uniform float uAmbient;      // 底噪环境光（暗厅，但不至于全黑）
uniform vec3 uEye;           // 当前眼睛位置（用于双面法线）
uniform sampler2D uEnv;      // 影院 HDRI（Poly Haven CC0）降采样成 256×128 的环境光
uniform float uEnvStrength;  // 环境光强度（vr-tuning 的 cinema_env）
uniform float uBright;       // 影厅亮度条：顶灯余光等固定光也要跟着它走，否则拉到 0 还有微光
out vec4 fragColor;

/** 世界方向 → 等距柱状投影 UV（环境贴图是 360×180 全景） */
vec2 envUv(vec3 dir) {
    const float kPi = 3.14159265358979;
    float u = atan(dir.z, dir.x) / (2.0 * kPi) + 0.5;
    float v = acos(clamp(dir.y, -1.0, 1.0)) / kPi;
    return vec2(u, v);
}

void main() {
    vec3 n = normalize(vNrm);
    if (dot(n, normalize(uEye - vPos)) < 0.0) n = -n;   // 双面：暗厅里背面也要有亮度
    vec3 L = uScreenPos - vPos;
    float d = length(L);
    L /= max(d, 0.001);
    float lam = max(dot(n, L), 0.0);
    float atten = uScreenGlow / (1.0 + 0.06 * d * d);
    /* 顶灯余光：乘亮度条（父亲 2026-10-10：「亮度 0 不是真全黑」就是它漏的）
     * 父亲 2026-10-12：1 对应的亮度减小一半 */
    float ceiling = max(dot(n, vec3(0.0, 1.0, 0.0)), 0.0) * 0.06 * uBright * 0.5;
    /*
     * 环境光：拿 HDRI 沿法线方向采一次（降采样后本身就非常糊，等于粗糙辐照度），
     * 给暗厅一点真实的"影院空气感"——墙面、地毯、座椅不至于纯黑。
     */
    vec3 env = texture(uEnv, envUv(n)).rgb * uEnvStrength;
    /*
     * 座椅布纹（父亲 2026-10-10 定：只贴座椅、只贴观影位前后各两排）：
     * 带外的像素一次采样都不做 —— 采样开销只发生在眼前那几排座椅上。
     * UV 用 mipmap 采样，远处座椅自动落到低分辨率级（"越远越模糊"）。
     */
    vec3 albedo = vCol.rgb;
    if (uSeatTexOn > 0.5 && vUv.x >= 0.0 && abs(vPos.z) < uSeatBandZ) {
        /* 贴图集每格都归一化过（均值 0.55）→ 花纹来自贴图、颜色来自顶点色 */
        albedo = vCol.rgb * texture(uSeatTex, vUv).rgb * 1.8;
    }
    vec3 lit = albedo * (uAmbient + ceiling + env + lam * atten * uScreenTint);
    fragColor = vec4(lit, vCol.a);
}
)";

GLuint gCinemaProgram = 0;
GLint gCinemaMvpLoc = -1;
GLint gCinemaModelLoc = -1;
GLint gCinemaScreenPosLoc = -1;
GLint gCinemaTintLoc = -1;
GLint gCinemaGlowLoc = -1;
GLint gCinemaAmbientLoc = -1;
GLint gCinemaEyeLoc = -1;
GLint gCinemaEnvLoc = -1;
GLint gCinemaEnvStrengthLoc = -1;
GLint gCinemaBrightLoc = -1;
GLint gCinemaSeatTexLoc = -1;
GLint gCinemaSeatTexOnLoc = -1;
GLint gCinemaSeatBandZLoc = -1;
/** 座椅布纹贴图（由 Java 侧解码 PNG 后传像素上来） */
GLuint gSeatTex = 0;
std::atomic<bool> gSeatTexReady{false};
/** 待上传的像素（Java 侧填，渲染线程 GL 就绪后上传） */
std::vector<unsigned char> gSeatTexPixels;
int gSeatTexW = 0, gSeatTexH = 0;
/** 采样带半宽（米）：观影位前后各两排 —— 一排约 1.05 米 */
constexpr float kSeatTextureBandZ = 2.3f;
/** 环境光贴图（影院 HDRI，256×128 RGB；由 Java 侧把 assets 里的 .b0benv 拷出来再加载） */
GLuint gEnvTex = 0;
std::atomic<float> gEnvStrength{2.6f};
/*
 * 影厅几何与环境光贴图的文件路径：由 Java 侧先把 assets 里的文件拷到应用目录，
 * 再把路径传进来（native 读不到 APK 里的 assets）。真正的读盘+上传发生在这里——
 * 在渲染线程、EGL 上下文就绪之后，GL 对象才建得对。
 */
std::string gCinemaAssetPath;
std::string gEnvAssetPath;
GLuint gCinemaVbo = 0;
GLuint gCinemaIbo = 0;
int gCinemaIndexCount = 0;
/** 法线 / 顶点色 / UV 三段在 VBO 里的字节偏移（加载时算好，绘制时用） */
long gCinemaNormalOffset = 0;
long gCinemaColorOffset = 0;
long gCinemaUvOffset = 0;
std::atomic<bool> gCinemaReady{false};
/** 影厅参数（可在 vr-tuning.txt 里改：cinema_glow / cinema_ambient / cinema_on） */
std::atomic<float> gCinemaGlow{1.35f};
std::atomic<float> gCinemaAmbient{0.05f};
/**
 * 影厅环境亮度条 0~1（父亲 2026-10-10）：同时驱动底光、环境光强度、以及
 * "画面照亮影厅"那一份。0 = 全黑（只剩我们那块画面的自发光），1 = 最亮。
 */
std::atomic<float> gCinemaBright{0.f};
/** 银幕竖直微调（米，vr-tuning 的 screen_up）：正数 = 往上挪 */
std::atomic<float> gScreenUp{0.f};
/**
 * 座椅调节（父亲 2026-10-10 22:56：控制条「更多 → 座椅调节」里两条滑条）。
 *
 *   gSeatUp  · 低 ↔ 高：正数 = 椅子相对人抬高（影厅整体上移）
 *   gSeatFwd · 前 ↔ 后：正数 = 人往椅子前部坐（影厅整体后移）
 *
 * 初始值 +0.23 米：实测座垫面在第 6 排是 1.85 米，标准坐姿眼睛应在座垫上方 0.72 米，
 * 而资产当初按"座位网格中心 + 0.75"估的眼睛（被高椅背拉高 0.23 米）→ 抬高 0.23 修回来。
 */
std::atomic<float> gSeatUp{0.f};
std::atomic<float> gSeatFwd{0.f};
/** 银幕发出的光色（默认中性白；后面按视频画面实时取样） */
std::atomic<float> gScreenTintR{1.f};
std::atomic<float> gScreenTintG{1.f};
std::atomic<float> gScreenTintB{1.f};

GLuint buildCinemaProgram() {
    GLuint vs = compile(GL_VERTEX_SHADER, kCinemaVs);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kCinemaFs);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        LOGE("影厅着色器链接失败: %s", log);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return p;
}

/** 读 cinema.b0bcin（格式见文件头注释），上传顶点/索引缓冲 */
bool loadCinemaAsset(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == nullptr) {
        LOGE("影厅几何打开失败：%s", path);
        return false;
    }
    char magic[8] = {0};
    uint32_t geomCount = 0, vcount = 0, icount = 0, matCount = 0;
    float posOffset[3] = {0, 0, 0}, bmin[3] = {0, 0, 0}, bmax[3] = {0, 0, 0};
    bool ok = fread(magic, 1, 8, f) == 8 && memcmp(magic, "B0BCIN1", 7) == 0 &&
              fread(&geomCount, sizeof(uint32_t), 1, f) == 1 &&
              fread(&vcount, sizeof(uint32_t), 1, f) == 1 &&
              fread(&icount, sizeof(uint32_t), 1, f) == 1 &&
              fread(posOffset, sizeof(float), 3, f) == 3 &&
              fread(bmin, sizeof(float), 3, f) == 3 &&
              fread(bmax, sizeof(float), 3, f) == 3 &&
              fread(&matCount, sizeof(uint32_t), 1, f) == 1;
    if (ok && matCount > 0) {
        ok = fseek(f, (long) (4 * matCount), SEEK_CUR) == 0;
    }
    std::vector<float> pos, nrm, uvs;
    std::vector<unsigned char> col;
    std::vector<uint32_t> idx;
    if (ok && vcount > 0 && icount > 0) {
        pos.resize((size_t) vcount * 3);
        nrm.resize((size_t) vcount * 3);
        col.resize((size_t) vcount * 4);
        uvs.resize((size_t) vcount * 2);
        idx.resize(icount);
        ok = fread(pos.data(), sizeof(float), pos.size(), f) == pos.size() &&
             fread(nrm.data(), sizeof(float), nrm.size(), f) == nrm.size() &&
             fread(col.data(), 1, col.size(), f) == col.size() &&
             fread(uvs.data(), sizeof(float), uvs.size(), f) == uvs.size() &&
             fread(idx.data(), sizeof(uint32_t), idx.size(), f) == idx.size();
    }
    fclose(f);
    if (!ok) {
        LOGE("影厅几何解析失败（magic/长度不符）");
        return false;
    }

    if (gCinemaVbo == 0) glGenBuffers(1, &gCinemaVbo);
    if (gCinemaIbo == 0) glGenBuffers(1, &gCinemaIbo);
    glBindBuffer(GL_ARRAY_BUFFER, gCinemaVbo);
    glBufferData(GL_ARRAY_BUFFER,
                 (GLsizeiptr) ((size_t) vcount * (3 + 3 + 2) * sizeof(float) +
                               (size_t) vcount * 4), nullptr, GL_STATIC_DRAW);
    glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr) (pos.size() * sizeof(float)),
                    pos.data());
    glBufferSubData(GL_ARRAY_BUFFER, (GLintptr) (pos.size() * sizeof(float)),
                    (GLsizeiptr) (nrm.size() * sizeof(float)), nrm.data());
    glBufferSubData(GL_ARRAY_BUFFER,
                    (GLintptr) ((pos.size() + nrm.size()) * sizeof(float)),
                    (GLsizeiptr) col.size(), col.data());
    glBufferSubData(GL_ARRAY_BUFFER,
                    (GLintptr) ((pos.size() + nrm.size()) * sizeof(float) + col.size()),
                    (GLsizeiptr) (uvs.size() * sizeof(float)), uvs.data());
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gCinemaIbo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr) (idx.size() * sizeof(uint32_t)),
                 idx.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    gCinemaIndexCount = (int) idx.size();
    gCinemaNormalOffset = (long) (pos.size() * sizeof(float));
    gCinemaColorOffset = (long) ((pos.size() + nrm.size()) * sizeof(float));
    gCinemaUvOffset = (long) ((pos.size() + nrm.size()) * sizeof(float) + col.size());
    gCinemaReady.store(true);
    VLOGI("影厅几何已加载：%u 顶点 / %u 三角形（%s）", vcount, icount / 3, path);
    return true;
}

/** 读 cinema_env.b0benv（256×128 RGB888），上传成 GL 纹理 */
bool loadEnvAsset(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == nullptr) {
        LOGE("环境光贴图打开失败：%s", path);
        return false;
    }
    char magic[8] = {0};
    uint32_t w = 0, h = 0;
    bool ok = fread(magic, 1, 8, f) == 8 && memcmp(magic, "B0BENV1", 7) == 0 &&
              fread(&w, sizeof(uint32_t), 1, f) == 1 &&
              fread(&h, sizeof(uint32_t), 1, f) == 1 && w > 0 && h > 0 && w <= 4096 &&
              h <= 4096;
    std::vector<unsigned char> px;
    if (ok) {
        px.resize((size_t) w * h * 3);
        ok = fread(px.data(), 1, px.size(), f) == px.size();
    }
    fclose(f);
    if (!ok) {
        LOGE("环境光贴图解析失败（magic/长度不符）");
        return false;
    }
    if (gEnvTex == 0) glGenTextures(1, &gEnvTex);
    glBindTexture(GL_TEXTURE_2D, gEnvTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, (GLsizei) w, (GLsizei) h, 0, GL_RGB,
                 GL_UNSIGNED_BYTE, px.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    VLOGI("环境光贴图已加载：%ux%u（%s）", w, h, path);
    return true;
}

/** 上传座椅布纹（Java 侧已解码成 RGBA8888；mipmap 让远处座椅自动用低分辨率级） */
void uploadSeatTexture() {
    if (gSeatTexPixels.empty() || gSeatTexW <= 0 || gSeatTexH <= 0) return;
    if (gSeatTex == 0) glGenTextures(1, &gSeatTex);
    glBindTexture(GL_TEXTURE_2D, gSeatTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, gSeatTexW, gSeatTexH, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, gSeatTexPixels.data());
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    gSeatTexReady.store(true);
    VLOGI("座椅贴图集已上传：%dx%d（四宫格：绒布/皮面/木框/杯托；带内采样 ±%.1f 米）",
         gSeatTexW, gSeatTexH, (double) kSeatTextureBandZ);
}

/** 画影厅：模型矩阵 = 换排平移；光源就是银幕 */
void drawCinema(const Mat4 &proj, const Mat4 &view, const XrVector3f &eyePos) {
    if (!gCinemaReady.load() || gCinemaOn.load() == 0 || gCinemaProgram == 0) return;
    const int seat = gSeat.load();
    const CinemaSeat &s = kCinemaSeats[seat];

    Mat4 model = identity();
    model.m[12] = kCinemaShiftX;                              // 横向：让座位中心正对观影位
    /* 坡度补偿：人往后走（gViewerZ 增大）→ 影厅整体下移，脚底那格地面始终在眼睛下方 */
    const float slopeDy = hallFloorDy(gWalkZ.load() + gViewerZ.load());
    model.m[13] = s.dy + (1.65f - gCinemaEyeHeight.load()) + gSeatUp.load() + slopeDy +
                  gWorldShiftY.load() + kHallBakeY;
    model.m[14] = s.dz - gSeatFwd.load() + kHallBakeZ;                     // 前/后：正数 = 人往椅子前部坐
    const Mat4 mvp = multiply(multiply(proj, view), model);

    glUseProgram(gCinemaProgram);
    glUniformMatrix4fv(gCinemaMvpLoc, 1, GL_FALSE, mvp.m);
    glUniformMatrix4fv(gCinemaModelLoc, 1, GL_FALSE, model.m);
    /* 银幕中心：世界坐标里就在观影位正前方 distance 米处（影厅平移也跟着走） */
    glUniform3f(gCinemaScreenPosLoc, 0.f, 0.55f + slopeDy, -s.distance);
    glUniform3f(gCinemaTintLoc, gScreenTintR.load(), gScreenTintG.load(),
                gScreenTintB.load());
    /* 画面照亮影厅的那份也乘亮度条（0 = 全黑），并按父亲 2026-10-11 的要求砍半 */
    glUniform1f(gCinemaGlowLoc,
                gCinemaGlow.load() * gCinemaBright.load() * 0.5f);
    glUniform1f(gCinemaAmbientLoc, gCinemaAmbient.load());
    glUniform3f(gCinemaEyeLoc, eyePos.x, eyePos.y, eyePos.z);
    /* 环境光：HDRI 放 1 号纹理单元（0 号单元是运行时的 OES 视频纹理，别抢） */
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, gEnvTex);
    if (gCinemaEnvLoc >= 0) glUniform1i(gCinemaEnvLoc, 1);
    if (gCinemaEnvStrengthLoc >= 0) glUniform1f(gCinemaEnvStrengthLoc, gEnvStrength.load());
    if (gCinemaBrightLoc >= 0) glUniform1f(gCinemaBrightLoc, gCinemaBright.load());
    /* 座椅布纹：贴 2 号纹理单元（0 号是视频、1 号是环境光） */
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, gSeatTex);
    if (gCinemaSeatTexLoc >= 0) glUniform1i(gCinemaSeatTexLoc, 2);
    if (gCinemaSeatTexOnLoc >= 0) {
        glUniform1f(gCinemaSeatTexOnLoc, gSeatTexReady.load() ? 1.f : 0.f);
    }
    if (gCinemaSeatBandZLoc >= 0) glUniform1f(gCinemaSeatBandZLoc, kSeatTextureBandZ);
    glActiveTexture(GL_TEXTURE0);
    glActiveTexture(GL_TEXTURE0);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDisable(GL_CULL_FACE);
    glBindBuffer(GL_ARRAY_BUFFER, gCinemaVbo);
    /*
     * 缓冲是「三段连续」而不是交错：[所有位置][所有法线][所有顶点色]，
     * 所以每个属性各自 stride = 0（紧密排列），靠偏移跳到自己的那段。
     */
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, (void *) 0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0,
                          (void *) (size_t) gCinemaNormalOffset);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 0,
                          (void *) (size_t) gCinemaColorOffset);
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, 0, (void *) (size_t) gCinemaUvOffset);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gCinemaIbo);
    glDrawElements(GL_TRIANGLES, gCinemaIndexCount, GL_UNSIGNED_INT, nullptr);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDisable(GL_DEPTH_TEST);
}

// ---------------------------------------------------------------- 会话上下文
struct EyeSwapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    int32_t width = 0;
    int32_t height = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    std::vector<GLuint> fbos;
    /* 深度附件（影厅几何要深度测试；面板/视频照旧不测深度） */
    std::vector<GLuint> depthRbos;
};

/**
 * 视频独立合成层用的交换链（父亲 2026-10-06 定的大方向）。
 *
 * 原来的路子：视频先缩到银幕在单眼画面里占的那点像素（约三分之一），再随整幅画面
 * 一起被镜片校正重采样 —— 「缩小」发生在我们这里，细信息就丢在这一步。
 * 换成独立图层：我们只把视频原样搬进一块和视频同尺寸的缓冲，缩放到面板分辨率那一步
 * 交给系统合成器做，不再经过我们自己的画面缓冲。这是专业 VR 播放器的做法。
 */
/**
 * 弹幕层比银幕靠前多少米、宽度是银幕的多少倍。
 *
 * 2026-10-07 父亲定：Z 不要和银幕差太多，弹幕要**几乎贴在画面**上 ——
 * 原来靠前 0.35 米（-2.85 vs 银幕 -3.2），弹幕浮在画面前面一大截；
 * 现在只留 2 厘米，与转圈那条（+0.012）同一个量级，肉眼就是贴在屏幕上。
 * 层序仍由提交顺序保证（视频层先提交在下、弹幕层后提交在上），不靠这点 Z 差。
 * 宽度倍率 0.92 保留（弹幕层比银幕小一圈，四边各内缩 4%）。
 */
constexpr float kDanmakuNearer = 0.02f;
/*
 * 弹幕层相对银幕的宽度系数。
 *
 * 2026-10-07 父亲：弹幕层贴到银幕上（kDanmakuNearer=0.02）之后，原来靠
 * "离眼睛近 0.35m"补出来的透视放大没有了，0.92 就露出银幕四周一圈，
 * 看着像没盖住银幕。改成 1.0 —— 与银幕等宽，正好铺满。
 */
constexpr float kDanmakuScale = 1.0f;

struct VideoLayerBuf {
    bool built = false;              // 交换链建好了（尺寸匹配当前视频）
    bool submitted = false;          // 本帧有内容、可以提交
    XrSwapchain handle = XR_NULL_HANDLE;
    int32_t width = 0, height = 0;   // 缓冲尺寸 = 视频分辨率（上限 3840×2160）
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    std::vector<GLuint> fbos;
    /**
     * 每张交换链图**是否写过内容**（2026-10-14 海报墙省 GPU 用）。
     *
     * 内容没换新帧时会跳过重画，但交换链是多张轮转的：acquire 到一张
     * 从没写过的图，跳过就等于显示空白。所以跳之前先查这张写没写过。
     */
    std::vector<char> writtenIdx;
    uint32_t index = 0;              // 本帧写好待提交的那张
    /*
     * Warp 的低分辨率中间缓冲。
     *
     * warp_scale < 1 时，视差 Warp 画进这块更小的纹理，再由边缘感知上采样
     * 放大进交换链。交换链本身保持全分辨率 —— 交给系统合成器的始终是全尺寸图，
     * 缩小的只有"每像素十几份深度采样"那一段最贵的计算。
     */
    GLuint srcTex = 0;
    GLuint srcFbo = 0;
    int32_t srcW = 0, srcH = 0;
};

/** 一块虚拟屏的摆位：中心、朝向（偏航 + 仰角）、宽度（米） */
struct ScreenPlacement {
    float cx, cy, cz;
    float yawDeg;    // 绕 Y 轴偏航（左右）
    float pitchDeg;  // 绕 X 轴仰角（上下；拖动时用来始终正对人）
    float width;
    float aspect;    // 宽/高（银幕按片子实际比例调，父亲 2026-10-06）
};

/** 正前方那块屏（银幕）：播放时贴视频，没播时是暗色空屏 */
constexpr ScreenPlacement kFrontScreen{0.f, 0.f, -3.2f, 0.f, 0.f, 3.5f, 16.f / 9.f};

/*
 * 银幕尺寸与距离（2026-10-09 父亲定：按「标准 IMAX 影厅第 10 排」的观影几何）。
 *
 * 专业依据：IMAX 的坐席深度刻意做得很浅，行业经典规则是「最后一排到银幕 ≈ 1 个银幕高度」。
 * 以 IMAX with Laser 常见的 1.90:1 银幕（约 26 m × 13.7 m、15~18 排、总深约 25 m）为例：
 *   第 10 排（约 2/3 深度）距银幕 ≈ 15 m → 水平视角 2·atan(13/15) ≈ 82°
 * 经典 1.43:1 IMAX（22 m × 15.4 m）：第 10 排 ≈ 13 m → 2·atan(11/13) ≈ 80°
 * 取两者下限 78° 落到我们的 16:9 银幕：
 *   宽 5.2 m、距离 3.2 m → 水平 2·atan(2.6/3.2) ≈ 78°，垂直 2·atan(1.4625/3.2) ≈ 49°
 * 对照：THX/SMPTE 对普通影厅的要求是最远座 ≥36°、最佳座约 45~50° —— 所以这个值
 * 明显比普通影厅大，观感就是"巨幕压在眼前"。
 *
 * 两者都做成运行时可调（vr-tuning.txt 的 `screen_width` / `screen_distance`），
 * 免得以后调尺寸还要重新编译。
 */
/*
 * 默认 = 方案 C「照实」：26 m 宽的银幕放在 15 m 外（父亲 2026-10-09 选定）。
 *
 * 与真实 IMAX 第 10 排同一组比例（26/15），水平视角 2·atan(13/15) ≈ 81.6°、
 * 垂直（16:9 内容）≈ 52°。**画面观感与"缩放到 5.2 m / 3.2 m"完全一样**
 * （角度相同），区别只在深度感：
 *   · 眼睛会聚接近平行 —— 与真影厅一致，也是 VR 里最舒服的注视距离；
 *   · 走动一步，银幕的角大小几乎不变（真影厅行为）；小距离构型会明显"胀大"；
 *   · 与既有摆位规则天然契合：银幕/弹幕固定在世界里、控制条与海报墙跟随观影位。
 * 前提：走动的活动范围要有边界（别穿到银幕后面）。
 */
/*
 * 光柱粗细倍率（父亲 2026-10-09：银幕挪到 15 米后那根光柱"像拿着一根棍"，要细一点）。
 * 距离缩放保证角粗细不随银幕远近变，这个倍率是在此基础上再乘一档。
 * 1.0 = 与银幕 3.2 米时代同样的角粗细；0.35 = 现在采用的细光柱。
 */
std::atomic<float> gRayScale{0.35f};

std::atomic<float> gScreenWidth{26.f};
std::atomic<float> gScreenDistance{15.f};

/*
 * 网页里"那块视频画面"在画布上的位置与大小（父亲 2026-10-15 要求：网页视频也跟 Emby 播片一样
 * 自动调高宽、把墙宽用足）。
 *
 * 背景：三站的网页播放器都按视频原始比例居中显示，比例不是 16:9 时四周留黑边；我们这块银幕
 * 以前固定按 16:9 贴整张画布，于是黑边被一起贴上去、画面显得小一圈。
 *
 * Java 侧每 250ms 从网页里读一次这块画面（归一化到视口的 0~1 矩形）连同视频真实比例报上来：
 *   · 银幕比例改用视频比例（宽银幕就能像播片那样顶满墙宽）
 *   · 纹理只采这一块（黑边不带上银幕）
 * gWebAspect = 0 表示"没读到"（没在播、页面还没好）→ 按整张纹理、用原来的比例走。
 */
std::atomic<float> gWebUvX{0.f};
std::atomic<float> gWebUvY{0.f};
std::atomic<float> gWebUvW{1.f};
std::atomic<float> gWebUvH{1.f};
std::atomic<float> gWebAspect{0.f};



/*
 * ==================== 观影位锚点 / 走动（父亲 2026-10-10） ====================
 *
 * 父亲原话：「改成不固定屏幕和观影位距离，我可以走近屏幕，只是不允许穿过屏幕」。
 *
 * 做法：
 *   1) 银幕、视频层、弹幕层固定在世界里（本来就是）—— 他往前走，银幕角尺寸自然变大；
 *   2) 头显位置每帧读一次，算「他离银幕还有多远」；距离小于 gMinScreenGap（默认 1.0 m）时，
 *      把整个场景往远处推同样多的量 —— 到墙根就推不动了，永远不会穿到银幕背后；
 *   3) 控制条 / 菜单 / 海报墙（panelPlacement 那套）跟随观影位（父亲 2026-10-07 的规则），
 *      他走近银幕时，控制条仍在伸手可及的位置，不会留在身后。
 *
 * 注意：起点是**开应用那一刻**的头显位置（首次读到有效位姿时记录），所有计算都用相对量。
 */
std::atomic<float> gViewerX{0.f};        // 平滑后的相对左右位移（相对起点）
std::atomic<float> gViewerZ{0.f};        // 平滑后的相对前后位移（相对起点）
std::atomic<float> gWalkX{0.f};          // 累计左右位移（重新居中不清零）
std::atomic<float> gWalkZ{0.f};          // 累计前后位移（重新居中不清零）
std::atomic<float> gScenePush{0.f};      // 防穿越：场景整体往远处推多少米
std::atomic<float> gMinScreenGap{1.0f};  // 最近允许走到离银幕多远
/*
 * 控制条/菜单/海报墙是否跟随观影位（1 = 跟，0 = 固定在世界里）。
 *
 * 2026-10-12 父亲明确：**默认必须是 0（固定不动）**。
 * 原话「我原来就叫你改过一次嘛…你怎么又给我打开了」—— 上一次只写了设备上的
 * vr-tuning.txt，这里的默认值一直是 1，重装或清数据就会弹回跟随，等于白改。
 * 现在默认 0；vr-tuning.txt 的 follow_viewer 仍可现场临时打开做对照。
 */
std::atomic<int> gFollowViewer{0};
std::atomic<float> gViewerOriginX{0.f};
std::atomic<float> gViewerOriginZ{0.f};
/*
 * 眼高（父亲 2026-10-28）：控制条与菜单要贴在"当前这双眼睛"下方，
 * 站着坐着都得合身。原来它们的 Y 是常量（按坐姿校准的），站起来用就落到胸口。
 *
 * 做法：记下起点眼高，之后每帧取相对变化，带 5cm 死区 + 低通 ——
 * 死区挡住呼吸和轻微点头（否则面板会跟着点头上下跳），低通保证站起来时是"抬上去"而不是"蹦一下"。
 * 只影响贴身的两块面板；银幕、海报墙、影厅本身固定在世界里，不随身高动。
 */
std::atomic<float> gViewerOriginY{0.f};
std::atomic<float> gEyeY{0.f};
/*
 * 面板（控制条 / 海报墙 / 菜单）吃多少眼高（父亲 2026-10-28 23:51 定）：
 * 站着的高差只加**一半**，再叠回坐姿基准。全量加上去实际戴着偏高——父亲原话
 * "把站起来的高差减半以后，再加上原来坐下时那个控制条和海报的高度"。
 * 系数留成全局量，现场还能调。
 */
std::atomic<float> gPanelLiftK{0.5f};
/*
 * 符号是负的：原点是"当前眼睛"，站着时原点已经比坐姿高了整个高差，
 * 要让面板落在"坐姿世界高度 + 半个高差"，相对当前眼睛就得**减去**半个高差。
 * 写成加号会得到"坐姿高度 + 一个半高差"，实测就是比眼睛还高（父亲 2026-10-28 报的现象）。
 */
static inline float panelLift() { return -gEyeY.load() * gPanelLiftK.load(); }
std::atomic<float> gLastHeadY{0.f};
/*
 * 眼高的两级记账（父亲 2026-10-28 实测"站起来按圆圈后眼高算成 -0.41"）：
 *
 * 系统每次重新居中都会把追踪原点搬到当前头位，Y 归零。所以"当前头显 Y"只能表示
 * 相对**上一次重居中**的位移，不是相对开应用时的高度。
 * 只拿它当眼高，第一次按圆圈就会把之前的高度差丢掉，甚至因为两套坐标系相减算出负数。
 *
 * 正确记法：base = 历次重居中保住的累计高度差，raw = 当前原点下的位移，
 * 真实眼高 = base + raw。重居中时把 raw 并入 base 再换原点。
 */
std::atomic<float> gEyeBase{0.f};
std::atomic<float> gLastRawEyeY{0.f};
/** 参考空间是不是 STAGE（1 = 原点在地面，Y 是真实离地高度） */
std::atomic<int> gStageSpace{0};
std::atomic<bool> gViewerOriginSet{false};
/** 头部位置读数日志的节流（~1 秒一次），诊断用 */
std::chrono::steady_clock::time_point gLastHeadLog{};

/** 头部位姿 → 观影位锚点 + 防穿越推量。每帧在 LocateViews 成功之后调一次。 */
void updateViewerAnchor(const XrPosef &head) {
    const float hx = head.position.x;
    const float hz = head.position.z;
    if (!gViewerOriginSet.load()) {
        gViewerOriginX.store(hx);
        gViewerOriginZ.store(hz);
        gViewerOriginY.store(head.position.y);
        gLastHeadY.store(head.position.y);
        gEyeBase.store(0.f);
        gLastRawEyeY.store(0.f);
        gViewerOriginSet.store(true);
        VLOGI("观影位锚点 → 起点记为 x=%.2f y=%.2f z=%.2f（后续所有走动与身高都相对这个点）",
             (double) hx, (double) head.position.y, (double) hz);
    }
    /*
     * 【2026-10-22 10:57 父亲：按圆圈键必须还能回到原来位置】
     *
     * 圆圈键是系统的"重新居中"：按下后头显把自己的追踪原点重置到当前站位，
     * 原来记录的锚点就作废了 —— 如果我们还按老锚点算前后位移，
     * 坡度补偿会把整间影厅顶歪（人回原位、画面却不在原位）。
     * 这里检测"位置突然跳变"（一次超过 1.5 米）判定为重新居中，重设锚点、位移归零。
     */
    {
        const float dx = hx - gViewerOriginX.load();
        const float dz = hz - gViewerOriginZ.load();
        const float headY = head.position.y;
        /*
         * 圆圈键是系统的"重新居中"：头显把追踪原点搬到当前头位，三个轴一起跳。
         * 只按 x/z 判定会漏掉"原地坐着/站着不挪窝就按圆圈"这种情况 —— 那时只有 Y 跳，
         * 而 Y 恰好就是要采样的眼高。所以竖直方向的跳变也当作重新居中。
         */
        const bool jumpedEvent = gRecenterEvent.exchange(0) == 1;
        /*
         * 事件本身不算数：必须姿态真的跟着跳了才算重新居中。
         * 只有事件、姿态没动的那种，是运行时在重复通告，照它处理就会把累计走动清零。
         */
        const bool eventWithJump = jumpedEvent &&
                                   (dx * dx + dz * dz > 0.02f ||
                                    fabsf(headY - gLastHeadY.load()) > 0.12f);
        /*
         * 父亲只在站定或坐定时按圆圈（按圆圈 = 把人瞬移回锚点），走动过程中不会按。
         * 所以"走动途中"收到的重新居中都是运行时在重新定位，必须当噪声忽略，
         * 否则正走着忽然把累计走动清零，脚下的台阶就会被抽走。
         */
        /*
         * "在走动"的判据用一秒内的累积路程，不用单帧位移：
         * 身体晃动、换重心时头显每秒会晃几厘米，单帧判据会被误触发；
         * 真走一步通常一秒内累积几十厘米。单帧超过 0.5 米的算瞬移（重新居中的跳变），
         * 不计入路程，否则按圆圈那一下会被自己判成"正在走"。
         */
        static long long walkWinMs = 0;
        static float walkPrevX = 0.f, walkPrevZ = 0.f;
        static float walkPath = 0.f;
        static long long lastWalkMs = 0;
        const long long nowMoveMs = (long long) std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        if (walkWinMs == 0 || nowMoveMs - walkWinMs > 1000) {
            walkWinMs = nowMoveMs;
            walkPath = 0.f;
        }
        {
            const float mx2 = hx - walkPrevX, mz2 = hz - walkPrevZ;
            const float d2 = mx2 * mx2 + mz2 * mz2;
            if (d2 < 0.25f) walkPath += sqrtf(d2);
            walkPrevX = hx;
            walkPrevZ = hz;
            if (walkPath > gWalkPathM.load()) lastWalkMs = nowMoveMs;   // 一秒走了多少米才算在走（可调）
        }
        const bool whileWalking = lastWalkMs != 0 &&
                                  (nowMoveMs - lastWalkMs) < (long long) gWalkStillMs.load();
        const bool jumped = !whileWalking &&
                            (eventWithJump ||
                             dx * dx + dz * dz > 1.5f * 1.5f ||
                             fabsf(headY - gLastHeadY.load()) > 0.3f);
        if (jumped) {
            /*
             * 记账必须在覆盖锚点之前：先 store 新锚点再减，位移恒为 0，累计走动永远是 0
             * —— 表现就是"地面刚抬起来又被拉回去"（父亲 2026-10-30 实测）。
             * 位移取此刻头位减旧锚点，不用低通后的 gViewerX/Z（那值滞后好几帧，会少记）。
             */
            const float ox = gViewerOriginX.load();
            const float oz = gViewerOriginZ.load();
            gWalkX.store(gWalkX.load() + (hx - ox));
            gWalkZ.store(gWalkZ.load() + (hz - oz));
            gViewerOriginX.store(hx);
            gViewerOriginZ.store(hz);
            gViewerX.store(0.f);
            gViewerZ.store(0.f);
            /*
             * 眼高采样：跳变前那一帧的头部高度相对起点的高度差，就是按下圆圈那一刻
             * 眼睛的高度（相对开应用时的位置）。这一枪之后就定死了：
             * 站着按 → 面板整体抬高；坐着按 → 回到坐姿高度；之后走动不受影响。
             */
            {
                /*
                 * 按圆圈采样眼高（父亲 2026-10-28 定的校准规则）：
                 *
                 *   坐下按一次 = 把当前高度定成零点，面板回到"眼睛下方 0.62 米"的默认位置；
                 *   站起按一次 = 只把站坐差加上去，面板保持原地，人就有站起来的感觉。
                 *
                 * 判据用"这次比上次低 0.15 米以上"，只有坐下（或蹲下）才算校准，
                 * 站起来和走动不会被误判。这样累计漂移每次坐下都被清零，
                 * 不会越按越偏 —— 这是纯相对坐标系下唯一能自校准的办法。
                 */
                const float base = gEyeBase.load() + gLastRawEyeY.load();
                const float prev = gEyeY.load();
                float next;
                if (base < prev - 0.15f) {
                    gEyeBase.store(0.f);
                    next = 0.f;
                } else {
                    gEyeBase.store(base);
                    /* 夹在 ±1 米内：异常读数（追踪抖动、重新居中没被识别）不至于把面板甩上天 */
                    next = fmaxf(-1.f, fminf(1.f, base));
                }
                gEyeY.store(next);
                VLOGI("圆圈键采样眼高：上次 %.2f，本次累计 %.2f → %.2f 米%s",
                     (double) prev, (double) base, (double) next,
                     next == 0.f ? "（坐下校准为零点）" : "");
            }
            /* 世界补偿：头显高度从 oldY 掉到 headY，世界就跟着下移同样的量，人看着场景不跳 */
            gWorldShiftY.store(gWorldShiftY.load() + (headY - gLastHeadY.load()));
            gViewerOriginY.store(headY);
            gLastHeadY.store(headY);
            gLastRawEyeY.store(0.f);
            /* 定位"站起来按圆圈后面板太高"用：把三项实际生效的高度一次打全（2026-10-28 晚） */
            VLOGI("面板高度体检：眼高采样 %.2f｜世界补偿 %.2f｜原始眼位 %.2f",
                 (double) gEyeY.load(), (double) gWorldShiftY.load(),
                 (double) gLastRawEyeY.load());
            VLOGI("重新居中：锚点已重设（x=%.2f z=%.2f），累计走动 %.2f 米，眼高保持 %.2f 米",
                 (double) hx, (double) hz, (double) gWalkZ.load(), (double) gEyeY.load());
            return;
        }
    }
    // 低通平滑（0.25）：位姿有轻微抖动，直接跟随会让控制条抖
    const float px = gViewerX.load(), pz = gViewerZ.load();
    const float sx = px + ((hx - gViewerOriginX.load()) - px) * 0.25f;
    const float sz = pz + ((hz - gViewerOriginZ.load()) - pz) * 0.25f;
    gViewerX.store(sx);
    gViewerZ.store(sz);

    /*
     * 防穿越：他离银幕（未推状态）的距离 = 前后位移 + 银幕距离。
     * 小于 min_screen_gap 时，场景整体后推差值 —— 效果 = 到墙根推不动。
     */
    const float dist = sz + gScreenDistance.load();
    const float gap = gMinScreenGap.load();
    gScenePush.store(dist < gap ? gap - dist : 0.f);

    /*
     * 眼高只在按圆圈键那一刻采样（父亲 2026-10-28）：站起来或坐下去，按一下圆圈，
     * 控制条与海报墙的高度就按那一刻的眼睛高度定死；之后在影厅里走动、点头、蹲下站起，
     * 它们都不再动 —— 定死的东西跟着人动会晃眼。
     * 采样发生在下面的"重新居中"分支（圆圈键会让头显把手里的追踪原点搬到当前头位）。
     */
    gLastHeadY.store(head.position.y);
    gLastRawEyeY.store(head.position.y - gViewerOriginY.load());

    // 1 秒一次的位置日志：诊断"走动到底有没有被头显报出来"就靠它
    const auto now = std::chrono::steady_clock::now();
    if (now - gLastHeadLog > std::chrono::seconds(1)) {
        gLastHeadLog = now;
        VLOGI("观影位：x=%+.2f z=%+.2f 眼高 %+.2f（离银幕 %.2f 米，场景后推 %.3f 米）",
             (double) sx, (double) sz, (double) gEyeY.load(), (double) dist, (double) gScenePush.load());
    }
}

/** 跟随观影位的 XY 偏移（gFollowViewer=0 时为 0，退回固定世界摆位） */
float viewerOffsetX() {
    return gFollowViewer.load() != 0 ? gViewerX.load() : 0.f;
}
float viewerOffsetZ() {
    return gFollowViewer.load() != 0 ? gViewerZ.load() : 0.f;
}

/*
 * =========== 面片朝向：人绕到面板背面也能看见（父亲 2026-10-12） ===========
 *
 * 父亲原话：「我在虚拟影院走动，走到海报墙和控制条后面去，还能看到它们的背面？」
 * 现状看不到 —— quad 图层只画正面，人一到背面整块消失。
 *
 * 做法：**不新增图层**（PICO 对同帧合成层数有上限），按人头位置翻面片朝向：
 * 人绕到背面时把这张面片整体转 180°，它就一直朝着人。转的是**面片自身 Y 轴**，
 * 所以面板所在平面、画面上下方向都不变。
 *
 * 注意：翻过来看到的是"正面像"（不是镜像）。父亲要的是**真背面**（镜像 + 蒙层），
 * 那部分在界面层做（面板内容镜像 + 盖一层半透明），原生这里只负责"看得见"。
 */
std::chrono::steady_clock::time_point gLastFlipLog{};
/*
 * 人在哪些面板的背面（bit0 海报墙 / bit1 控制条 / bit2 菜单）。
 *
 * 由**渲染帧**（frameLoop 组图层时）算出，由**输入帧**（pushInput）回推给 Java ——
 * 因为 pushInput 手里才有 JNIEnv，frameLoop 里没有。差一帧无所谓。
 * 初值 -1 = 还没算过，什么都不推。
 */
std::atomic<int> gPanelBackMask{-1};
/** 判定阈值（米）：越过面板平面这么多才算"到背面"，避免站在平面上来回抖 */
constexpr float kBackFaceBias = 0.02f;

/** 观影位是否已经绕到该面板的背面 */
bool viewerBehindPanel(float yawDeg, float pitchDeg, float cx, float cy, float cz) {
    const float yawRad = yawDeg * 3.14159265358979f / 180.f;
    const float pitchRad = pitchDeg * 3.14159265358979f / 180.f;
    /* 正面法线（落地到世界系）= R*(0,0,1) */
    const float nx = sinf(yawRad) * cosf(pitchRad);
    const float ny = -sinf(pitchRad);
    const float nz = cosf(yawRad) * cosf(pitchRad);
    /*
     * 观影位必须取累计走动量（gWalk + gViewer），不能用 viewerOffsetX()（跟随开关的输出，
     * 固定摆位时恒为 0），也不能只用 gViewerX/Z —— 那对量在「重新居中」时会被清零。
     */
    const float vx = gWalkX.load() + gViewerX.load() - cx;
    /* 眼睛的竖直位置也要算进去（父亲 2026-10-28）：站着看面板和坐着看，上下关系不同 */
    const float vy = gEyeY.load() - cy;
    const float vz = gWalkZ.load() + gViewerZ.load() - cz;
    return (nx * vx + ny * vy + nz * vz) < -kBackFaceBias;
}

/** 生成面片朝向：默认正面朝人，人在背面时翻 180° */
void quadOrientation(float yawDeg, float pitchDeg, float cx, float cy, float cz,
                     XrQuaternionf *out) {
    const float hy = yawDeg * 3.14159265358979f / 360.f;
    const float hp = pitchDeg * 3.14159265358979f / 360.f;
    const float sy = sinf(hy), cyw = cosf(hy);
    const float sp = sinf(hp), cp = cosf(hp);
    if (viewerBehindPanel(yawDeg, pitchDeg, cx, cy, cz)) {
        /* 背面：绕面片自身 Y 轴再转 180°（q ⊗ qY180） */
        out->x = sy * sp;
        out->y = cyw * cp;
        out->z = cyw * sp;
        out->w = -sy * cp;
        const auto now = std::chrono::steady_clock::now();
        if (now - gLastFlipLog > std::chrono::seconds(1)) {
            gLastFlipLog = now;
            VLOGI("面片翻到背面朝人：中心 (%.2f, %.2f, %.2f) 观影位 x=%+.2f z=%+.2f",
                 (double) cx, (double) cy, (double) cz, (double) gViewerX.load(),
                 (double) gViewerZ.load());
        }
        return;
    }
    out->x = cyw * sp;
    out->y = sy * cp;
    out->z = -sy * sp;
    out->w = cyw * cp;
}

/**
 * 画面尺寸：永远塞进影厅自带那块幕的矩形里（保住片子比例）。
 *
 * 16:9（1.778）比这块幕（2.28:1）高，就按高度顶满 → 宽 7.74×1.778 = 13.76 米；
 * 宽银幕（2.39:1）比幕扁，就按宽度顶满 → 17.62 米宽、7.37 米高。
 */
float hallScreenFitWidth(float aspect) {
    const float a = fmaxf(0.2f, aspect);
    return (a <= kHallScreenW / kHallScreenH) ? (kHallScreenH * a) : kHallScreenW;
}

/**
 * 当前座位下，影厅自带那块银幕在我们坐标里的中心高度。
 *
 * 影厅的纵向平移 = s.dy + (1.65 - 坐姿眼高)，影厅几何里银幕中心在
 * kHallScreenModelY，导出时又整体减掉了 1.15（SCREEN_FLOOR_Y + EYE_HEIGHT）——
 * 所以 app_y = (kHallScreenModelY - 1.15) + 影厅纵向平移量。
 */
float hallScreenCenterY() {
    const int seat = gSeat.load();
    const CinemaSeat &s = kCinemaSeats[seat];
    return (kHallScreenModelY - kHallRefEyeY) + s.dy + (1.65f - gCinemaEyeHeight.load()) + hallFloorDy(gWalkZ.load() + gViewerZ.load()) +
           gWorldShiftY.load() +
           gScreenUp.load();
}

/**
 * 我们那块画面**下沿**在 app 坐标里的高度（父亲 2026-10-10 定的口径）。
 *
 * 取「舞台台面 + 0.15 米」：画面下沿永远贴着舞台上方一点点，
 * 上沿按片子比例自动往上长（16:9 时正好到天花板下方 0.30 米；
 * 宽银幕片矮一些，上面留出的那截墙已经涂黑，看不出来）。
 */
float hallScreenBottomY() {
    const int seat = gSeat.load();
    const CinemaSeat &s = kCinemaSeats[seat];
    return (kHallScreenBottomY - kHallRefEyeY) + s.dy + (1.65f - gCinemaEyeHeight.load()) + hallFloorDy(gWalkZ.load() + gViewerZ.load()) +
           gWorldShiftY.load() + kHallBakeY +
           gScreenUp.load();
}

/** 换排：整间影厅平移 + 银幕距离跟着变（父亲戴着时靠这行日志确认换到哪排） */
void applySeat(int seat) {
    if (seat < 0) seat = 0;
    if (seat > 2) seat = 2;
    gSeat.store(seat);
    gScreenWidth.store(kHallScreenW);
    gScreenDistance.store(kCinemaSeats[seat].distance);
    VLOGI("选座 → %s：屏幕距离 %.2f 米 · 影厅平移 dy=%.2f dz=%.2f（水平视角 %.1f°）",
         kCinemaSeats[seat].name, (double) kCinemaSeats[seat].distance,
         (double) kCinemaSeats[seat].dy, (double) kCinemaSeats[seat].dz,
         (double) (2.0 * atan((kHallScreenW * 0.5) / kCinemaSeats[seat].distance) *
                   180.0 / 3.14159265358979));
}
/**
 * 海报墙的**初始**摆位：左前方、斜着正对观影者。
 *
 * 父亲 2026-10-05 定：进 VR 空间就是「前方一块银幕、左侧斜放海报墙」。
 * 之后可以用光柱按住扳机把它拖走（球面移动，见 pushInput），
 * 所以真正的位置记在 VrContext 的 panelPos* 里，这里只是起点。
 */
constexpr ScreenPlacement kSideScreen{-2.25f, -0.05f, -2.05f, 46.f, 0.f, 2.8f, 16.f / 9.f};

/*
 * 刷新率切换（XR_FB_display_refresh_rate，父亲 2026-10-06）：
 * 头文件（Khronos loader prefab 自带的 openxr.h）未必包含这个厂商扩展，缺了就自己声明，
 * 名字与规范一致。PICO 运行时支持它（PICO 自带播放器播片时就在跑 72Hz）。
 */
#ifndef XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME
#define XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME "XR_FB_display_refresh_rate"
#endif

typedef XrResult(XRAPI_PTR *PFN_xrRequestDisplayRefreshRateAVS)(XrSession session,
                                                               float displayRefreshRate);

/**
 * 一张离屏目标：纹理 + 帧缓冲 + 尺寸。
 *
 * 深度这条链路上有四五处都要"建一张纹理当渲染目标"（槽里的画面副本、槽里的深度、
 * 遮挡表、上采样深度），同一个套路写一遍就够 —— 每次重建都要删旧的、设过滤与环绕、
 * 查完整性，散着写迟早有一处漏掉。
 */
struct RenderTarget {
    GLuint fbo = 0;
    GLuint tex = 0;
    int w = 0;
    int h = 0;
    GLint fmt = 0;   // 内部格式：换格式（8 位↔半浮点↔浮点）必须重建纹理
};

/**
 * 画面环形缓冲的一个槽：一份画面副本 + 由这一帧算出来的深度。
 *
 * 深度必须跟着槽走。上屏的是"几十毫秒之前那一帧"，推理却一直在为更新的帧干活；
 * 只留一份全局深度，它会被下一个推理结果覆盖 —— 上屏的深度就成了别人那一帧的，
 * 物体边缘必然错位。帧序号（seq）是画面与深度之间的唯一凭证。
 */
struct RingSlot {
    RenderTarget color;                    // 画面副本（视频层尺寸的 2D 纹理）
    RenderTarget depth;                    // RGBA8：RGB = 这一帧低分画面，A = 深度
    std::vector<unsigned char> lowColor;   // 这一帧抓给推理的低分画面（引导上采样用）
    long long seq = -1;     // 画面帧序号，推理结果带着它回来
    long long tsMs = 0;     // 拷进槽的时刻（毫秒）
    long long depthMs = 0;  // 深度就绪的时刻（毫秒）
    bool hasFrame = false;
    bool depthReady = false;
};

/**
 * 视频层这一帧的画面与深度来源。
 *
 * 环启用时四项必须来自同一个槽：画面是那一帧的副本、深度是那一帧算出来的、
 * 遮挡表也是按它算的、视差按它的深度宽度折算。任何一项取到别的帧，边缘就会错位。
 * 用完这一帧的深度还没到时 parallax = false —— 那一帧照常出画，只是平面。
 */
struct StereoSrc {
    GLuint colorTex = 0;      // 延迟画面（2D 纹理）
    GLuint depthTex = 0;      // 上采样后的深度（R8）
    GLuint offsetsTex = 0;    // 遮挡表
    int lowW = 0;             // 深度图宽度（视差按低分辨率像素计）
    int frameW = 0;           // 上采样后的画面宽度
    bool parallax = false;
};

/**
 * 主着色器的 uniform 位置集合。
 *
 * 着色器源码只有一份，编出两个程序：原版（所有图层）与带延迟画面那一版（视频层）。
 * 两套程序的位置各查一份，绘制时先选程序、再选这一套位置，写入代码只有一条路。
 */
struct QuadLocs {
    GLint mvp = -1, color = -1, useTex = -1, tex = -1, uvScale = -1, uvBias = -1;
    GLint depthTex = -1, depthOn = -1, eyeSign = -1, disp = -1, conv = -1;
    GLint depthFade = -1, offsets = -1, dispTexels = -1;
    GLint lowResW = -1, frameW = -1, srcInset = -1, eyeIndex = -1;
    GLint occl = -1, fill = -1, smoothRead = -1;
    GLint depthManual = -1;   // 浮点深度走手算双线性
    GLint newton = -1;
    GLint showDepth = -1;
    GLint fillPx = -1;
    GLint fillPick = -1;
    GLint edgeThr = -1;
    GLint edgeColorThr = -1;
    GLint circle = -1, expand = -1, bright = -1, contrast = -1, sat = -1;
    GLint sharpen = -1, temp = -1, texel = -1, screenStep = -1, down = -1;
    GLint jitter = -1, testPattern = -1, rawVideo = -1;
    GLint dvReshape = -1, dvParams = -1;   // 杜比还原：开关 + 每帧参数（2026-11-13）
    GLint hdr10 = -1;                      // HDR10 自管路：渲染层做 PQ/色域（2026-11-23）
    GLint hdr10Gain = -1;                  // HDR10 纹理值补偿
    GLint hdr10Knee = -1;                  // 高光起压点
    GLint hdr10Peak = -1;
    GLint hdr10Exposure = -1;
    GLint hdr10Gamma = -1;
    GLint dvWhite = -1;
    GLint dvKnee = -1;
    GLint dvGamma = -1;                  // 目标峰值
    GLint dumpRawPre = -1;                 // uDumpRawPre：把上色前的亮度写进 alpha
    GLint delayed = -1, useDelayed = -1;   // 只有 B0B_RING 版有
};

/** 深度上采样那一趟的程序与 uniform 位置（引导画面的采样器类型决定用哪一套） */
struct UpsamplePipe {
    GLuint prog = 0;
    GLint depthLoc = -1;
    GLint colorLoc = -1;
    GLint uvScaleLoc = -1;
    GLint uvBiasLoc = -1;
    GLint upModeLoc = -1;
    GLint sharpLoc = -1;
    GLint edgeSigmaLoc = -1;
    GLint sigmaRLoc = -1;
};

/** 查一套主着色器的 uniform 位置（原版与 B0B_RING 版各查一次） */
void fillQuadLocs(GLuint prog, QuadLocs &u) {
    u.mvp = glGetUniformLocation(prog, "uMvp");
    u.color = glGetUniformLocation(prog, "uColor");
    u.useTex = glGetUniformLocation(prog, "uUseTexture");
    u.tex = glGetUniformLocation(prog, "uTexture");
    u.uvScale = glGetUniformLocation(prog, "uUvScale");
    u.uvBias = glGetUniformLocation(prog, "uUvBias");
    u.depthTex = glGetUniformLocation(prog, "uDepthTex");
    u.depthOn = glGetUniformLocation(prog, "uDepthOn");
    u.eyeSign = glGetUniformLocation(prog, "uEyeSign");
    u.disp = glGetUniformLocation(prog, "uDisp");
    u.conv = glGetUniformLocation(prog, "uConvergence");
    u.depthFade = glGetUniformLocation(prog, "uDepthEdgeFade");
    u.offsets = glGetUniformLocation(prog, "uOffsets");
    u.dispTexels = glGetUniformLocation(prog, "uDispTexels");
    u.lowResW = glGetUniformLocation(prog, "uLowResWidth");
    u.frameW = glGetUniformLocation(prog, "uFrameWidth");
    u.srcInset = glGetUniformLocation(prog, "uSrcInset");
    u.eyeIndex = glGetUniformLocation(prog, "uEyeIndex");
    u.occl = glGetUniformLocation(prog, "uOcclusion");
    u.fill = glGetUniformLocation(prog, "uFill");
    u.smoothRead = glGetUniformLocation(prog, "uSmoothRead");
    u.depthManual = glGetUniformLocation(prog, "uDepthManual");
    u.newton = glGetUniformLocation(prog, "uNewton");
    u.showDepth = glGetUniformLocation(prog, "uShowDepth");
    u.fillPx = glGetUniformLocation(prog, "uFillPx");
    u.fillPick = glGetUniformLocation(prog, "uFillPick");
    u.edgeThr = glGetUniformLocation(prog, "uEdgeThr");
    u.edgeColorThr = glGetUniformLocation(prog, "uEdgeColorThr");
    u.circle = glGetUniformLocation(prog, "uCircle");
    u.expand = glGetUniformLocation(prog, "uExpandRange");
    u.bright = glGetUniformLocation(prog, "uBrightness");
    u.contrast = glGetUniformLocation(prog, "uContrast");
    u.sat = glGetUniformLocation(prog, "uSaturation");
    u.sharpen = glGetUniformLocation(prog, "uSharpen");
    u.temp = glGetUniformLocation(prog, "uTemperature");
    u.texel = glGetUniformLocation(prog, "uTexel");
    u.screenStep = glGetUniformLocation(prog, "uScreenStep");
    u.down = glGetUniformLocation(prog, "uDownsample");
    u.jitter = glGetUniformLocation(prog, "uJitter");
    u.testPattern = glGetUniformLocation(prog, "uTestPattern");
    u.rawVideo = glGetUniformLocation(prog, "uRawVideo");
    u.hdr10 = glGetUniformLocation(prog, "uHdr10");
    u.hdr10Gain = glGetUniformLocation(prog, "uHdr10Gain");
    u.hdr10Knee = glGetUniformLocation(prog, "uHdr10Knee");
    u.hdr10Peak = glGetUniformLocation(prog, "uHdr10Peak");
    u.hdr10Exposure = glGetUniformLocation(prog, "uHdr10Exposure");
    u.hdr10Gamma = glGetUniformLocation(prog, "uHdr10Gamma");
    u.dvWhite = glGetUniformLocation(prog, "uDvWhite");
    u.dvKnee = glGetUniformLocation(prog, "uDvKnee");
    u.dvGamma = glGetUniformLocation(prog, "uDvGamma");
    u.dumpRawPre = glGetUniformLocation(prog, "uDumpRawPre");
    u.dvReshape = glGetUniformLocation(prog, "uDvReshape");
    u.dvParams = glGetUniformLocation(prog, "uDv");
    u.delayed = glGetUniformLocation(prog, "uDelayedTex");   // 只有 B0B_RING 版有
    u.useDelayed = glGetUniformLocation(prog, "uUseDelayed");
}

struct VrContext {
    JavaVM *jvm = nullptr;
    jobject activity = nullptr;   // 全局引用

    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    /** 刷新率切换（XR_FB_display_refresh_rate）：播放中 72Hz，界面 90Hz */
    PFN_xrRequestDisplayRefreshRateAVS requestRefreshRate = nullptr;
    XrSpace localSpace = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning = false;

    EGLDisplay eglDisplay = EGL_NO_DISPLAY;
    EGLConfig eglConfig = nullptr;
    EGLContext eglContext = EGL_NO_CONTEXT;
    EGLSurface eglSurface = EGL_NO_SURFACE;

    std::vector<EyeSwapchain> eyes;
    /*
     * 影厅独立底层（父亲 2026-10-10 装机实测后改的架构）。
     *
     * 图层顺序里投影层在最上面，而影厅是布满整个视野的 3D 几何 —— 画进投影层就等于
     * 把下面的视频、弹幕、海报墙、控制条、菜单全糊住（父亲实测：一转头控制条闪一下
     * 局部就没了，把影厅关掉它们立刻回来）。
     *
     * 所以影厅自己拿一对交换链，作为**最底下**的投影层提交；原来那层投影层保持
     * 透明背景，只画光柱这类近场元素。谁都不挡谁，视频与面板的独立层清晰度也不受影响。
     */
    std::vector<EyeSwapchain> cinemaEyes;
    bool cinemaEyesOk = false;
    float cinemaScaleUsed = 0.f;   // 当前影厅交换链按哪个比例建的（改档位要重建）
    int64_t eyeFormat = 0;
    std::vector<XrViewConfigurationView> viewConfigs;

    GLuint program = 0;
    GLint mvpLoc = -1;
    GLint colorLoc = -1;
    GLint useTexLoc = -1;
    GLint texLoc = -1;
    /* 纹理采样窗口（网页视频铺满墙宽，2026-10-15）：默认整张，银幕那一路按视频画面裁 */
    GLint uvScaleLoc = -1;
    GLint uvBiasLoc = -1;
    /* 实时 2D→3D（2026-11-01）：深度图与视差参数 */
    GLint depthTexLoc = -1;
    GLint depthOnLoc = -1;
    GLint convLoc = -1;
    GLint depthFadeLoc = -1;
    GLint circleLoc = -1;          // uCircle：纯色画成圆点还是方块
    GLint expandLoc = -1;          // uExpandRange：视频有限范围 → 全范围
    GLint brightLoc = -1;          // uBrightness：画面亮度（控制条上可调）
    GLint contrastLoc = -1;        // uContrast：对比度
    GLint satLoc = -1;             // uSaturation：饱和度
    GLint sharpenLoc = -1;         // uSharpen：锐度
    GLint tempLoc = -1;            // uTemperature：色温
    GLint texelLoc = -1;           // uTexel：视频纹理像素步长
    GLint screenStepLoc = -1;      // uScreenStep：屏幕像素对应的 UV 步长（降采样）
    GLint downLoc = -1;            // uDownsample：是否对视频做盒式降采样
    GLint jitterLoc = -1;          // uJitter：抖动种子
    GLint testPatternLoc = -1;     // uTestPattern：固定测试图（黑纹诊断）
    GLint rawVideoLoc = -1;        // uRawVideo：直接吐原始取样值（画面变灰定位）
    GLint hdr10Loc = -1;           // uHdr10：HDR10 自管路的颜色处理
    GLint dvReshapeLoc = -1;       // uDvReshape：1 = 由渲染层做杜比还原
    GLint dvParamsLoc = -1;        // uDv[96]：内核上传的还原参数
    GLuint vbo = 0;                // 单位方块（面板 / 光点）
    /*
     * 手柄放着不动就把激光收起来（父亲 2026-10-07）。
     * aimLastMoveMs 记"上次判定手柄在动"的时刻，aimLastPose 是上次比较用的姿态。
     */
    double aimLastMoveMs[2] = {0.0, 0.0};
    XrPosef aimLastPose[2] = {};
    bool aimPoseInit[2] = {false, false};

    GLuint rayVbo = 0;             // 手柄射线网格（圆锥）
    int rayVertexCount = 0;
    GLuint triVbo = 0;             // 实心三角（加载转圈的箭头）

    // ---- VR 输入回推给 Java（光柱 → 面板点击/滚动，2026-10-05）----
    jobject inputSink = nullptr;        // VrNative.InputSink 的全局引用
    jmethodID sinkPointer = nullptr;
    jmethodID sinkClick = nullptr;
    jmethodID sinkStick = nullptr;
    /*
     * 大银幕上的网页专用通道（父亲 2026-10-13）。
     *
     * 为什么不能复用 onClick/onStick：海报墙和网页面是**两套独立的坐标空间**
     * （都是 1920×1080），光柱落点换算出来的像素值会撞在一起 —— 点海报墙时
     * 界面层会当成"点在网页上"吃掉，于是海报墙点不动、摇杆也被网页抢去滚。
     * 分开两条回调，界面层就不必猜落点在哪块面上。
     */
    jmethodID sinkWebClick = nullptr;
    jmethodID sinkWebStick = nullptr;
    jmethodID sinkWebHover = nullptr; // 光柱在银幕上移动（网页当鼠标用，父亲 2026-10-13）
    /*
     * 悬停派发节流（父亲 2026-10-13）：位置每变 4 像素、且距上次至少 60ms 才回推一次。
     * 每帧都发的话网页要为每个 mousemove 做命中测试与重绘，反而把它拖慢。
     */
    double sinkWebHoverAt[2] = {0.0, 0.0};
    float sinkWebHoverX[2] = {-9999.f, -9999.f};
    /* 光柱当前是否"正悬在银幕上"（2026-10-15）：用来在它离开时补发一条移出信号，
     * 否则网页一直以为鼠标停在画面上，播放器控制条不会自动收起。 */
    bool sinkWebHoverOn[2] = {false, false};
    float sinkWebHoverY[2] = {-9999.f, -9999.f};
    jmethodID sinkBack = nullptr;
    jmethodID sinkOsdPointer = nullptr; // 控制条上的指针
    jmethodID sinkOsdClick = nullptr;   // 控制条上的点击
    jmethodID sinkMenuPointer = nullptr; // 展开菜单上的指针
    jmethodID sinkMenuClick = nullptr;   // 展开菜单上的点击
    jmethodID sinkToggleOsd = nullptr;  // 播放中扣扳机 = 开关控制条
    jmethodID sinkPanelFocus = nullptr; // 光柱是否落在海报墙上（决定 B 键给谁）
    jmethodID sinkPanelBack = nullptr;  // 哪些面板"人在背面"（bit 掩码，界面层做镜像+蒙层）
    int sinkPanelBackMask = -1;         // 上一次回推的掩码（-1 = 还没推过）
    jmethodID sinkVideoFrame = nullptr; // 视频画面首次到纹理层（换片黑幕收起用）
    bool sinkPointerValid = false;      // 上一次回推的指针位置（只在明显移动时回推）
    float sinkPointerX = 0.f;
    float sinkPointerY = 0.f;
    double sinkLastToggleMs = 0.0;      // 上一次开关控制条的时刻（去抖）
    bool sinkOsdPointerValid = false;   // 控制条上的指针位置
    float sinkOsdPointerX = 0.f;
    float sinkOsdPointerY = 0.f;
    bool sinkOsdPressed = false;
    // 上一次采样时，光柱是不是指着控制条（离开时补一个面板外坐标，清掉悬停高亮）
    bool sinkOsdOnPanel = false;
    bool sinkMenuPointerValid = false;  // 展开菜单上的指针位置
    bool sinkMenuPressed = false;       // 展开菜单上的扳机态（亮度条要按住拖）
    float sinkMenuPointerX = 0.f;
    float sinkMenuPointerY = 0.f;
    bool sinkLastTrigger[2] = {false, false};
    /* 扳机按住的**状态**（不是边沿）：界面要拿它做"按住连发"（父亲 2026-10-09） */
    jmethodID sinkTriggerState = nullptr;
    bool sinkLastTriggerState[2] = {false, false};
    bool sinkPanelFocusOn[2] = {false, false};   // 上一次回推的"光柱在海报墙上"状态

    /**
     * 海报墙当前位置与朝向（父亲 2026-10-06：按住扳机拖它，在以手柄为球心的球面上挪）。
     * 初值 = kSideScreen（左前方斜放）；拖动时更新位置，朝向始终对着观影者。
     */
    std::atomic<float> panelPosX{kSideScreen.cx};
    std::atomic<float> panelPosY{kSideScreen.cy};
    std::atomic<float> panelPosZ{kSideScreen.cz};
    std::atomic<float> panelYawDeg{kSideScreen.yawDeg};
    std::atomic<float> panelPitchDeg{kSideScreen.pitchDeg};

    /** 海报墙宽度（米）：握着握把键推摇杆左右可以缩放（父亲 2026-10-06） */
    std::atomic<float> panelWidth{kSideScreen.width};

    /**
     * 当前片子的宽高比（宽/高）。ExoPlayer 报一次、Java 侧推过来，
     * 银幕按它调高度 —— 否则 2.35:1 的片子会被拉成 16:9（父亲 2026-10-06）。
     */
    std::atomic<float> videoAspect{16.f / 9.f};

    /**
     * 弹幕画布的像素尺寸：宽固定 2560，高 = 2560 ÷ 影片比例（Java 侧算好推来）。
     *
     * 父亲 2026-10-07：弹幕层原来固定 16:9，贴到银幕上后遇到 4:3 或宽银幕片，
     * 画布被拉伸 → 弹幕字、片名 logo、字幕、快进快退进度条全都变形；
     * 反过来锁死 16:9 又会让弹幕跑出画面。现在画布比例 = 影片比例，
     * 层尺寸仍跟银幕（等宽），两边一致 → 不变形也不出画面。
     */
    // 弹幕画布默认尺寸（2026-10-14 父亲定）：1920 与银幕对齐（原 2560 比银幕还大三分之一，
    // 多出来的像素在 VR 里看不见、却每帧要整张拷进图层）。Java 侧起播时按影片比例推真实值覆盖。
    std::atomic<int32_t> danmakuPxW{1920};
    std::atomic<int32_t> danmakuPxH{1080};
    /**
     * 画面亮度/对比度/饱和度（父亲 2026-10-06：「调图像的功能都加上」）。
     */
    std::atomic<float> brightness{1.f};
    std::atomic<float> contrast{1.f};
    std::atomic<float> saturation{1.f};
    std::atomic<float> sharpen{0.f};
    std::atomic<float> temperature{0.f};
    /** 视频纹理一个像素的 UV 步长（锐化用，随视频尺寸更新）*/
    std::atomic<float> texelX{1.f / 1920.f};
    std::atomic<float> texelY{1.f / 1080.f};
    /** 视频独立合成层（父亲 2026-10-06）：建不起来就退回老路，画进我们自己的画面 */
    VideoLayerBuf videoLayer;
    bool videoLayerOk = true;      // 运行时拒绝过就永久关掉，免得每帧报错
    /*
     * 实时 2D→3D（2026-11-01）：右眼交换链。
     *
     * 一个 quad 层的同一张图两只眼共用，做不到左右眼不同，所以把视频层拆成
     * 左（videoLayer）右（videoLayerR）两条交换链、两个 quad 层，各自只对一只眼可见
     * （XR_EYE_VISIBILITY_LEFT / RIGHT）。关闭 2D→3D 时右眼这条不建、不提交，
     * 走回原来单层的零额外开销路径。
     */
    VideoLayerBuf videoLayerR;
    bool videoLayerROk = true;
    RenderTarget depth;            // 实时路径的深度图（RGBA8：RGB 低分画面 + A 深度）
    bool depthOn = false;          // 2D→3D 生效中（决定抓不抓帧）
    bool depthFresh = true;        // 手上的深度够不够新（决定能不能拿它变形）
    float depthDisp = 0.014f;      // 视差强度（UV 单位，按整幅宽度，标准档）
    float depthConv = 0.5f;        // 零视差平面
    float depthFade = 0.04f;       // 左右边缘淡出宽度
    /** 主着色器的两套程序与位置：原版给所有图层，B0B_RING 版只给视频层 */
    GLuint ringProg = 0;
    QuadLocs quadU;
    QuadLocs ringU;
    /* 占位纹理：采样器不用时也得绑一张完整的纹理，绑 0 会让 Adreno 拒掉整次绘制 */
    GLuint placeholderTex = 0;
    /* 深度抓帧（把视频缩到模型输入尺寸、读回 CPU） */
    GLuint depthGrabProg = 0;      // 实时路径：画面是 OES 外部纹理
    GLuint depthGrabProg2d = 0;    // 环形缓冲路径：画面是槽里的 2D 副本
    GLint depthGrabUvScaleLoc = -1;
    GLint depthGrabUvBiasLoc = -1;
    GLint depthGrabUvScaleLoc2d = -1;
    GLint depthGrabUvBiasLoc2d = -1;
    GLuint depthGrabFbo = 0;
    GLuint depthGrabTex = 0;
    int depthGrabW = 0;
    int depthGrabH = 0;
    std::vector<unsigned char> depthGrabPixels;
    long long depthLastGrabMs = 0;
    /* 自上次抓帧以来收到的新视频帧数：按帧数决定抓不抓（stereo_interval 只是毫秒下限） */
    int depthFrameTick = 0;
    /* 深度上采样（边缘引导）：把 256x256 的深度对齐到画面边缘后铺到 kDepthUpW 宽 */
    UpsamplePipe upOes;            // 引导画面来自 OES 视频纹理（实时路径）
    UpsamplePipe up2d;             // 引导画面来自槽里的 2D 副本（环形缓冲路径）
    RenderTarget depthUp;          // 上采样后的深度（R8）
    bool depthUpDirty = true;
    /* 遮挡预计算（DepthRay 的 offsets 那趟）：RG = 左右眼偏移，BA = 空洞标记 */
    GLuint offsetsProg = 0;
    GLint offsetsDepthLoc = -1;
    GLint offsetsDispLoc = -1;
    GLint offsetsConvLoc = -1;
    GLint offsetsSrcLoc = -1;       // 偏移表：源深度尺寸
    GLint offsetsOutLoc = -1;       // 偏移表：输出尺寸
    GLint offsetsSrcRLoc = -1;      // 偏移表：源通道（R8 取 .r）
    GLint offsetsManualLoc = -1;    // 偏移表：浮点深度走手算双线性
    GLint offsetsFeatherLoc = -1;   // 局部液化：羽化半径（源像素）
    GLint offsetsStretchLoc = -1;   // 局部液化：背景修正权重
    GLint offsetsEdgeThrLoc = -1;   // 真边缘判据：3x3 动态范围阈值
    GLint offsetsSamplerLoc = -1;
    RenderTarget offsets;
    /*
     * 画面环形缓冲（stereo_ring，默认开，与 DepthRay 的 zero age ring 一致）。
     *
     * 画面进环、延后 delayMs 上屏，深度按帧序号配对 —— 这是「边缘错位」的正解：
     * 推理要几十毫秒，拿刚到站的深度去变形刚到站的画面，物体边缘永远对不上。
     * 环建不起来、纹理不完整、延迟超过环容量时一律整功能关闭并退回实时路径
     * （画面照常出，绝不黑屏）；关掉时整条路径不碰。
     */
    std::vector<RingSlot> ringSlots;
    int ringCount = 0;
    int ringW = 0;
    int ringH = 0;
    int ringNext = 0;
    bool ringActive = false;
    bool ringFailed = false;        // 拷贝着色器链路建不起来：本进程整功能关闭，绝不黑屏
    /*
     * 某个尺寸试过建不起来（像素超限 / 显存不够）：只封这条尺寸，换片换分辨率再试一次 ——
     * DepthRay 的"no ring at WxH，这个文件不带零延迟播"就是按文件算，不是一棍子打死。
     */
    int ringFailedW = 0;
    int ringFailedH = 0;
    /* 需要的延迟超过环能装的长度：这一片不再做逐帧配对（DepthRay 的 zero age off） */
    bool ringOffForFile = false;
    /* 上一次报过的"不建环"原因码（0 = 没在跳过状态）：同一个原因只报一次，不按帧刷屏 */
    int ringSkipCode = 0;
    long long ringSeq = 0;
    GLuint ringCopyProg = 0;        // OES 画面 → 槽（普通 2D 纹理）
    GLint ringCopyTexLoc = -1;
    /* 显示槽的遮挡表与上采样深度：只算当前显示的那一个槽，换槽才重算 */
    RenderTarget ringOffsets;
    RenderTarget ringUp;
    long long ringArtifactsSeq = -1;
    /* 这套产物对应的低分辨率深度宽度：沿用旧产物时视差换算仍按它算 */
    int ringArtifactsLowW = 0;
    float ringArtifactsDisp = -1.f;
    float ringArtifactsConv = -1.f;
    int ringArtifactsUpMode = -1;
    float ringArtifactsSharp = -1.f;
    float ringArtifactsSigma = -1.f;
    float ringArtifactsStretch = -1.f;   // 局部液化参数：改了要重算偏移表
    float ringArtifactsFeather = -1.f;
    int ringArtifactsDense = -1;     // 边缘加密开关：变了要重算偏移表
    int ringArtifactsOcclDiv = -1;   // 遮挡表降档：变了要重算偏移表
    /* 延迟自适应：深度迟到量的 90 分位数，每秒重算一次 */
    float ringDelayMs = 0.f;
    std::vector<float> ringLateMs;
    long long ringDelayUpdatedMs = 0;
    float ringFrameMs = 0.f;        // 相邻两帧的间隔（估算环能装多少毫秒）
    long long ringLastPushMs = 0;
    long long ringStatPushed = 0;   // 推进去的帧数
    long long ringStatPaired = 0;   // 上屏时配到"本来就是它"的深度
    long long ringStatReuse = 0;    // 上屏时沿用最近一次的深度（隔帧推理的中间两帧）
    long long ringStatFlat = 0;     // 上屏时连一次深度都还没有（只出平面）
    long long ringStatStale = 0;    // 深度回来时对应槽已被顶掉
    long long ringStatShort = 0;    // 环不够长，退回最老那一槽

    /*
     * 弹幕独立合成层（父亲 2026-10-06 晚定）：弹幕与字幕离开视频画面，做成
     * 单独一层摆在银幕前面一点点。原来画在视频层里 / GL 场景里，前者会跟着
     * 视频缩放、后者被视频层整个盖住。这块缓冲与视频层同一套机制。
     */
    VideoLayerBuf danmakuLayer;
    bool danmakuLayerOk = true;    // 同上：运行时拒绝过就永久关掉
    /*
     * 海报墙独立合成层（2026-10-09 讨论后实做）：海报墙面板按纹理原始分辨率
     * （1920×1080）直接交给系统合成器，不再画进眼睛画布被降采样糊掉。
     * 海报墙是不透明面板（底色由 Compose 画好），提交时不带 alpha 混合标志。
     */
    VideoLayerBuf panelLayer;
    bool panelLayerOk = true;
    /*
     * 空屏层（2026-10-09 父亲实测）：未播放时，正前方那块暗色银幕原来画在投影层里，
     * 而投影层永远在最上面 —— 它会把海报墙独立层整个盖住（现象：一播放就不挡了，
     * 因为播放时投影层留空）。改成独立层后，它排在视频层的位置，稳在海报墙下面。
     */
    VideoLayerBuf blankLayer;
    bool blankLayerOk = true;
    /*
     * 控制条 / 菜单独立合成层（2026-10-09，第二次实做）。
     *
     * 上一次（build 318）失败的教训有两条，这次都堵住：
     *  1) 上一版拷贝纹理时开了 GL_BLEND —— 面板纹理的透明通道若为 0，
     *     混合结果就是全透明，两块面板直接消失。这次**按弹幕层那条已验证的路子**：
     *     清成透明后关混合、原样拷贝（alpha 原样带过去，交给系统合成器混合）。
     *  2) 上一版把 renderEye 里的绘制删掉了，没有兜底 —— 层一旦出问题就彻底看不见。
     *     这次**保留绘制**，只在层提交成功时跳过，层挂了自动退回老路。
     */
    VideoLayerBuf osdLayer;
    bool osdLayerOk = true;
    VideoLayerBuf menuLayer;
    bool menuLayerOk = true;
    GLuint videoLayerVao = 0;
    GLuint videoLayerVbo = 0;

    /** 握把键按住时，上一帧处理摇杆调整的时刻（算增量用，秒） */
    double panelAdjustAt[2] = {0.0, 0.0};

    /** 拖海报墙的手感状态：是否抓着、是否真拖动过、按下那一刻的球面半径与起点 */
    bool panelDragActive[2] = {false, false};
    bool panelDragMoved[2] = {false, false};
    float panelDragRadius[2] = {0.f, 0.f};
    float panelDragStartX[2] = {0.f, 0.f};
    float panelDragStartY[2] = {0.f, 0.f};
    float panelDragStartZ[2] = {0.f, 0.f};
    bool sinkStickPushed[2] = {false, false};   // 摇杆是否处在"推着"的状态（回中要补一帧零值）
    bool sinkLastBack[2] = {false, false};
    // 扳机按下的时刻：扣下去那一下手会带偏摇杆，250ms 内不把它当滚动
    double triggerDownAtMs[2] = {0.0, 0.0};
    double sinkStickAt[2] = {0.0, 0.0}; // 摇杆滚动节拍（毫秒）

    /*
     * 面板（现有 Compose 界面）纹理：由 Java 侧的 SurfaceTexture 提供。
     * 画面来源链路与 2D 模式下完全一样，只是"贴到哪"变了：
     *   面板 SurfaceTexture（Kotlin 建）→ 这里 updateTexImage 取帧 → 贴到 VR 平面。
     */
    GLuint panelTex = 0;
    std::atomic<bool> panelActive{false};
    /*
     * 这块纹理自己拿到过帧没有 —— 三块屏（面板/播放画面/控制条）都必须有这一位。
     *
     * 为什么：没拿到帧的 OES 外部纹理在 Adreno 上采样出来不是黑的，而是**上一张
     * 外部纹理的画面**（同一纹理单元的 image 被顶替）。所以"谁先有帧，另一块屏就会
     * 借它的画面"：
     *   · 2026-10-05 上半天：控制条借了视频 → 控制条上贴的是视频（那次只给控制条加了判据）
     *   · 2026-10-05 晚上：播放画面借了控制条 → 播放屏上贴的是控制条按钮
     * 两块屏是同一个根因的两面，所以判据必须三块屏都有、统一走 OesSource。
     */
    std::atomic<bool> panelHasFrame{false};

    /*
     * 播放画面（VR 原生，2026-10-05）：与面板同一个套路 —— 在 VR 上下文里建一张
     * 外部纹理 + SurfaceTexture 交给 ExoPlayer 当视频输出，播放时取代面板贴到同一块平面上。
     */
    GLuint videoTex = 0;
    std::atomic<bool> videoActive{false};
    std::atomic<bool> videoHasFrame{false};   // 见 panelHasFrame 的注释
    /*
     * 银幕改显示"面板那块画面"（父亲 2026-10-13：网页全屏投到大银幕）。
     *
     * 网页在我们自己的面板里渲染，网页全屏时面板上就是视频本身，
     * 所以银幕只要照搬面板纹理即可 —— 不用再开一路播放器，
     * 也就不会出现"海报墙和银幕各放各的、进度不同步"。
     */
    std::atomic<bool> screenShowsPanel{false};
    /*
     * 银幕放网页（父亲 2026-10-13 定）：true 时银幕取样"网页面"那块纹理，
     * 网页在大银幕上照常可点可滚；海报墙不受影响，照常浏览。
     * 它和 screenShowsPanel 互斥，网页优先。
     */
    std::atomic<bool> screenShowsWeb{false};
    /*
     * 网页面仍然取帧、但不上银幕（2026-10-18）。
     *
     * 背景：攒分片接管播放时要把网页面收起来，可网页面的纹理一旦没人取帧，
     * 生产端（火狐内核）的缓冲队列就满了 —— 页面整个冻住，分片不再来，
     * 表现就是"只播一小段"。所以这里跟"上不上银幕"分开：
     * 收起来的时候照样取帧（把队列吃空），只是不画。
     */
    std::atomic<bool> webKeepSampling{false};
    /*
     * 上一次见到的视频帧时间戳 —— 换片时用来识别"残留的旧帧"（父亲 2026-10-07）。
     *
     * ExoPlayer 释放旧片后，Surface 里还留着上一部的最后一帧，它的 getTimestamp
     * 与停播前相同；若把它当成新片第一帧，黑幕/转圈就会被秒收。
     */
    int64_t lastVideoFrameTs = 0;
    /* 显示帧序号（片源时间改由文件级 gVideoFramePtsNs 承载，见文件前部说明） */
    std::atomic<int64_t> videoFrameSeq{0};
    /*
     * 换片 / 首播的等待期：Java 明确要求银幕转圈（父亲 2026-10-07）。
     *
     * 这段时间 videoActive 是 false（银幕已经清空），所以转圈不能再以 videoActive
     * 为前提 —— 否则就是"屏幕黑了但一直不转圈"。
     */
    std::atomic<bool> spinnerWanted{false};

    /*
     * 控制条（OSD，2026-10-05）：架在视频屏下方的矮条，与面板/视频同一套
     * SurfaceTexture 机制，只是尺寸 1920×270、位置在视频下面。
     */
    GLuint osdTex = 0;
    std::atomic<bool> osdVisible{false};

    /**
     * 海报墙是否摆出来（父亲 2026-10-05：控制条上的「选片」按钮切换它）。
     * 只是"要不要画"，和 panelActive（界面有没有在画）是两回事。
     */
    std::atomic<bool> panelShown{true};
    std::atomic<int> osdFrames{0};      // 控制条 updateTexImage 的调用次数（诊断用）
    /*
     * 控制条纹理是否真的拿到过帧（2026-10-05）。
     *
     * 为什么不能只看"调用过 updateTexImage"：没画面的 OES 纹理在 Adreno 上采样出来
     * 不是黑的，而是上一张 OES 图（实测：控制条那块显示的是视频画面被压扁的副本）。
     * SurfaceTexture.getTimestamp() 在第一帧之前恒为 0 —— 用它当"有画面"的判据。
     */
    std::atomic<bool> osdHasFrame{false};

    /*
     * 展开菜单（2026-10-06 父亲定）：控制条上点开菜单时**另开一块面板**，架在控制条
     * 正上方、与控制条等宽（像素 2560×1200）。控制条那块矮条尺寸不变。
     * 窗口背景透明，只有菜单卡片有底色，其余透出影院画面。
     */
    GLuint menuTex = 0;
    std::atomic<bool> menuVisible{false};
    std::atomic<bool> menuHasFrame{false};

    /*
     * 菜单**卡片实际占的那块矩形**（归一化，相对整块菜单面板；左/上/右/下）。
     *
     * 父亲 2026-10-06：光点从卡片上移开以后，射线要继续射到后面的面上去 ——
     * 原来整块面板都算命中，透明区也在半路把射线拦住，看着像"射不出去"。
     * 卡片矩形由界面层量好上报（setMenuHitRect）。
     */
    std::atomic<float> menuHitL{0.f};
    std::atomic<float> menuHitT{0.f};
    std::atomic<float> menuHitR{1.f};
    std::atomic<float> menuHitB{1.f};

    // 弹幕层（2026-10-06）：贴银幕、比银幕小一圈，独立一层纹理
    GLuint danmakuTex = 0;
    std::atomic<bool> danmakuVisible{false};
    std::atomic<bool> danmakuHasFrame{false};

    // 片名 logo（2026-10-06）：银幕左上角那块小透明层
    GLuint logoTex = 0;
    std::atomic<bool> logoVisible{false};
    std::atomic<bool> logoHasFrame{false};

    /*
     * 网页面（父亲 2026-10-13 定：网页整块上大银幕，海报墙照常能浏览别的页面）。
     *
     * 网页在**自己的一块离屏画面**上渲染（不出现在世界里任何位置），银幕取样它：
     * 海报墙显示详情页/别的页面，银幕上就是纯网页，互不干扰。
     * 银幕这一路只画网页本身 —— 转圈、片名 logo、弹幕都不往它上面画。
     */
    GLuint webTex = 0;
    std::atomic<bool> webHasFrame{false};

    /*
     * ---- 纹理的创建者：VR 渲染线程自己（2026-10-05 晚修）----
     *
     * 前面三块屏互相串画面的真正根因：纹理是在 Java 那条 GL 线程的上下文里
     * （Java 调 nativeCreateXxxSurfaceTexture）建的，却拿到 VR 渲染线程的
     * **另一个** EGL 上下文里采样。两个上下文不共享纹理对象，同编号在 VR 侧
     * 指向的是别的纹理 —— 于是谁先出画面、画面就串到谁身上（控制条贴视频、
     * 播放屏贴控制条，来回换）。加「有帧才贴」只换了串的方向，治不了根。
     *
     * 现在改成本线程（VR 上下文）里建纹理 + SurfaceTexture，建好再通过
     * Java 侧注册进来的 textureSink 推过去，由界面层拿去建虚拟显示器 /
     * 交给播放器。这些 SurfaceTexture 的全局引用留在下面这三个字段里。
     */
    jobject panelSt = nullptr;
    jobject videoSt = nullptr;
    jobject osdSt = nullptr;
    jobject menuSt = nullptr;
    jobject danmakuSt = nullptr;
    jobject logoSt = nullptr;
    jobject webSt = nullptr;
    jobject textureSink = nullptr;
    /*
     * 画面纹理回调（2026-10-06 晚改）：原来六块画面各有一个方法，实测弹幕与
     * 片名 logo 这两个方法在推送时查不到（GetMethodID 拿到空），这两块画面
     * 因此从启动起就没被绘制过。现在统一成一个 onTexture(kind, st)，
     * 以后再加层只需扩编号。
     */
    jmethodID sinkTexture = nullptr;    // onTexture(int kind, SurfaceTexture st)

    // ---- 手柄输入 ----
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction aimPoseAction = XR_NULL_HANDLE;      // 手柄指向（激光方向）
    XrAction triggerAction = XR_NULL_HANDLE;      // 扳机（布尔按下）
    XrAction triggerValueAction = XR_NULL_HANDLE; // 扳机（浮点力度）
    XrAction squeezeAction = XR_NULL_HANDLE;      // 侧握（按键式）
    XrAction squeezeValueAction = XR_NULL_HANDLE; // 侧握力度（有些运行时只给这个）
    XrAction thumbstickAction = XR_NULL_HANDLE;   // 摇杆二维轴
    XrAction aAction = XR_NULL_HANDLE;            // A / X
    XrAction bAction = XR_NULL_HANDLE;            // B / Y
    XrAction menuAction = XR_NULL_HANDLE;         // 菜单
    XrSpace aimSpaces[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    bool inputReady = false;
    XrTime frameDisplayTime = 0;   // 本帧预测显示时间（定位手柄姿态要用它）

    // 每帧记录的手柄状态（供打日志与后续交互使用）
    XrPosef aimPose[2];
    bool aimValid[2] = {false, false};
    bool triggerDown[2] = {false, false};
    float triggerValue[2] = {0.f, 0.f};
    bool squeezeDown[2] = {false, false};
    float squeezeValue[2] = {0.f, 0.f};   // 侧握模拟量（0-1）
    double videoActiveAtMs = 0.0;         // 本次开播的时刻（转圈延迟出现用）
    XrVector2f thumbstick[2] = {{0.f, 0.f}, {0.f, 0.f}};
    bool aDown[2] = {false, false};
    bool bDown[2] = {false, false};
    bool menuDown[2] = {false, false};
};

VrContext g;
std::thread gThread;

/**
 * 面板帧更新回调。
 *
 * updateTexImage 必须在**创建该纹理的 GL 上下文**里调用，也就是本渲染线程；
 * 但 SurfaceTexture 对象在 Java 侧，所以这里存一个由 Java 提供的函数指针
 * （VrNative.attachPanelUpdater），每帧回调过去让它 updateTexImage。
 */
std::function<void()> gPanelUpdate;
std::function<void()> gVideoUpdate;
/*
 * 跳转时清掉 Surface 队列里的积压帧（2026-11-25 定案方向）。
 * 跳转前送进 Surface 的帧仍排在队列里，队列满后解码器 release 就会阻塞，
 * 表现是画面停在最后一帧、解码计数不涨。这里在渲染线程连续取几次把队列抽干。
 */

static std::atomic<int> gVideoTexUpdates{0};   // 播放画面纹理被取帧的次数（取样日志用来对齐"当时有没有帧"）
/**
 * 海报墙内容是否换了新帧（2026-10-14）。
 *
 * Java 侧面板是「Compose → 虚拟显示器 → SurfaceTexture」，内容不变时不来新帧；
 * 取帧回调每次比对 SurfaceTexture 的 timestamp，变了才置位。渲染循环用它决定
 * 要不要把整张 1920×1080 重画进图层（静止时省掉这一趟）。
 */
std::atomic<bool> gPanelFrameChanged{true};
/*
 * 海报墙静态内容复用（2026-11-03）：内容没变时不再重画整张 1920×1080。
 * 2026-10-14 试过直接跳过，父测"海报墙抖动"——交换链多张图轮转，跳过的图还留着旧内容。
 * 这次先把**所有交换链图都写成新内容**，之后没变化才允许跳过；写不满就退回每帧照画。
 */
static bool gPanelContentNew = true;   // 本帧海报墙纹理来了新内容
static bool gPanelPreferSkip = false;
/* 面板复用开关：1=内容不变就不重画（默认）0=每帧照画（用来确认滚动/刷新的问题是否由复用引起） */
std::atomic<int> gPanelReuse{0};  // 0 = 每帧照画（复用档会让海报墙滚不动）
std::atomic<float> gWarpScale{1.0f};  // Warp 输出缩放（1.0=全分辨率；0.8=视频层交换链 80%）
/* 上采样的深度差惩罚强度：深度图是 0..1 归一化，0.03 = 差 3% 就压掉大半权重 */
std::atomic<float> gWarpEdgeSigma{0.03f};
/*
 * 视频帧序号：只在真的来了新视频帧时 +1。
 *
 * 视频 24/25 帧、屏幕 72 帧，每三个屏幕帧只有一个是新画面；拿它当缓存键，
 * 没新画的那些帧就不必重算一遍视差（每像素十几次深度采样）。
 */
std::atomic<long long> gVideoFrameSeq{0};

/*
 * 视频层 Warp 结果缓存（每只眼一张）。
 *
 * 交换链的图是轮转的，跳过重画会让各张图内容不一致、肉眼看就是抖 —— 所以不能
 * "不画"，而是"算一次、拷 N 次"：warp 只在视频有新帧时跑一趟写进这里，
 * 其余帧把这它原样拷进当次 acquire 到的那张交换链图。拷贝每像素 1 次采样，
 * 与 warp 的十几次不是一个量级。
 */
struct VideoWarpCache {
    GLuint tex = 0;
    GLuint fbo = 0;
    int w = 0, h = 0;
    long long key = -1;
    long long dispKey = 0;
};
static VideoWarpCache gVCache[2];
static GLuint gCopy2dProg = 0;
static GLint gCopy2dLoc = -1;

/** 统计周期内所有交换链等待（双眼/视频层/弹幕层）累计毫秒，读后清零 */
double gSwapWaitMs = 0.0;

/*
 * 运行时可调参数（父亲 2026-10-08：「做一个能随时调参数的版本，别每次都编译」）。
 *
 * 参数写在 /sdcard/Android/data/com.xxxx.emby_vr/files/vr-tuning.txt，
 * 界面层每秒读一次，变化就调这里的接口。戴着调参比反复编译划算得多。
 */
/* 默认 1.0 是实测值：3D 全开时 1.25 让显卡每帧 21.3ms（72Hz 预算 13.9），帧率掉到 50 并出黑纹 */
std::atomic<float> gSuperSample{1.0f};
/*
 * GPU 分步计时（2026-11-14）。
 * 动机：4K 档 CPU 分项都只有零点几毫秒，帧却掉了，说明时间花在显卡上；
 * 只有量 GPU 各段耗时才能知道砍哪一步。
 * 做法：三段（视频层 / 界面 / 收尾）各用一对计时查询，结果异步读回，不打断流水线。
 */
#ifndef GL_TIME_ELAPSED
#define GL_TIME_ELAPSED 0x88BF      /* GL_TIME_ELAPSED_EXT，GLES 头里不一定有 */
#endif
namespace {
/*
 * GPU 分段计时（2026-11-14 第二版）。
 * 上一版直接复用同一个查询对象、边用边读，结果跨帧累加出 4 秒的假峰值。
 * 现在每段用 4 组查询的环形缓冲：每帧写一组，另一头读已经算完的那组，
 * 写入与读回永不撞同一个对象。
 */
struct GpuSegTimer {
    static const int kSlots = 4;
    GLuint q[kSlots][2]{{0, 0}, {0, 0}, {0, 0}, {0, 0}};
    bool inited = false;
    bool running = false;
    int wi = 0, ri = 0, pending = 0;
    double sum = 0.0, peak = 0.0;
    int n = 0;

    void init() {
        for (int i = 0; i < kSlots; i++) glGenQueries(2, q[i]);
        inited = true;
    }

    void begin() {
        if (!inited) init();
        if (pending == kSlots) drainOne();     /* 环满了先消化一组，避免覆盖未读结果 */
        glBeginQuery(GL_TIME_ELAPSED, q[wi][0]);
        running = true;
    }

    void end() {
        if (!running) return;              /* 这一段这帧没开始，别去结束别人的查询 */
        glEndQuery(GL_TIME_ELAPSED);
        running = false;
        wi = (wi + 1) % kSlots;
        pending++;
    }

    void drainOne() {
        if (pending == 0) return;
        GLuint avail = 0;
        glGetQueryObjectuiv(q[ri][0], GL_QUERY_RESULT_AVAILABLE, &avail);
        if (!avail) return;
        GLuint ns = 0;
        glGetQueryObjectuiv(q[ri][0], GL_QUERY_RESULT, &ns);
        const double ms = (double) ns / 1e6;
        sum += ms;
        if (ms > peak) peak = ms;
        n++;
        ri = (ri + 1) % kSlots;
        pending--;
    }

    void drainAll() {
        for (int i = 0; i < kSlots; i++) drainOne();
    }

    void logOnce(const char *what) {
        if (n < 30) return;
        VLOGI("GPU %s：均 %.2f 峰 %.2f 毫秒（%d 帧）", what, sum / n, peak, n);
        sum = 0.0; peak = 0.0; n = 0;
    }
};
GpuSegTimer gGpuVideo, gGpuUi, gGpuEnd;
}
      // 双眼渲染超采样倍数（下次起播生效）
/*
 * PICO 官方合成层能力（父亲 2026-10-14：「1、2、3 都做」）。
 *
 * 背景：我们之前靠"把眼缓冲渲染分辨率乘 1.25 倍"提清晰度，像素一多 GPU 就吃紧，
 * 而 GPU 吃紧正是黑纹（重投影）的根因。官方这三个能力都跑在合成器里，代价固定。
 * 三个都能在 vr-tuning.txt 里改（layer_boost / foveation / adaptive_res）。
 */
/* 默认关：合成器那条增强链和 3D 抢同一块显卡，开着时显卡占用 99%、帧率在预算边缘抖 */
std::atomic<int> gLayerBoost{0};      // 视频层增强：0关 1超采样 2超采样高 3锐化 4锐化高 5自适应锐化 6自适应锐化高 7超分辨率
std::atomic<int> gFoveationLevel{2};  // 固定注视点渲染：0关 1低 2中 3高
std::atomic<int> gAdaptiveRes{2};     // 自适应分辨率：0关 1高画质 2平衡 3省电
XrFoveationProfileFB gFoveationProfile = XR_NULL_HANDLE;
std::atomic<int> gAdaptiveLastW{0};   // 运行时回的建议分辨率（日志用）
std::atomic<int> gAdaptiveLastH{0};

/*
 * 配置值 → 合成层增强位（0 = 不挂结构体，等于关）。
 * 官方约束：同一个合成层只能开启其中一种，所以这里是单选不是叠加。
 */
XrLayerSettingsFlagsPICO layerBoostFlags(int mode) {
    switch (mode) {
        case 1: return XR_LAYER_SETTINGS_FIXED_FOVEATED_NORMAL_SUPER_SAMPLING_BIT_PICO;
        case 2: return XR_LAYER_SETTINGS_FIXED_FOVEATED_QUALITY_SUPER_SAMPLING_BIT_PICO;
        case 3: return XR_LAYER_SETTINGS_FIXED_FOVEATED_NORMAL_SHARPENING_BIT_PICO;
        case 4: return XR_LAYER_SETTINGS_FIXED_FOVEATED_QUALITY_SHARPENING_BIT_PICO;
        case 5: return XR_LAYER_SETTINGS_SELF_ADAPTIVE_NORMAL_SHARPENING_BIT_PICO;
        case 6: return XR_LAYER_SETTINGS_SELF_ADAPTIVE_QUALITY_SHARPENING_BIT_PICO;
        case 7: return XR_LAYER_SETTINGS_SUPER_RESOLUTION_BIT_PICO;
        default: return 0;
    }
}
std::atomic<int> gSwapWaitTimeoutMs{4};      // 等交换链图像超时（毫秒，可运行时调）
std::atomic<int> gLayerMask{0x3F};            // bit0 视频 bit1 弹幕 bit2 logo bit3 海报墙 bit4 控制条 bit5 菜单
/*
 * 实时 2D→3D（2026-11-01）：运行时可调的四个参数，走 vr-tuning.txt。
 * 默认关 —— 打开后视频层拆成左右两条交换链、GPU 开销翻倍，必须是父亲主动开。
 */
std::atomic<int> gStereo3d{0};
/*
 * 视差强度：UV 单位（相对整幅画面宽度的比例），**不是**角度预算也不是倍数。
 *
 * 数值照 DepthRay 在同一台机器上的档位给（它的日志：depth strength 6 and convergence 50）：
 * 强度按千分位整数写，6 = 0.006；舒适档按同一比例取 4。与银幕尺寸、距离、座位无关 ——
 * 这组数一变，观感就会"强度时有时无"。
 */
constexpr float kStereoDispStandard = 14.f / 1000.f;   // 标准档 14‰（6 那档肉眼看不出立体）
constexpr float kStereoDispComfort = 9.f / 1000.f;     // 舒适档 9‰
/*
 * 每眼 DIBR 输出的宽度上限（DepthRay 日志：video eye 2560x1440 capped from 3840x2160）。
 * 这是**每只眼**的宽度：双眼是两次独立的 2560 宽绘制，不是两只眼合计 2560。
 * 只在 3D 分支生效，2D 播放保持视频原分辨率。
 */
constexpr int kStereo3dEyeW = 2560;
/*
 * 3D 时每只眼的宽度上限（运行时可调，vr-tuning 的 stereo_eye_w）。
 *
 * 必须和 2D 分开：2D 一条链、3D 两条链，同一个宽度在 3D 下像素量翻倍。
 * 实测 4K 片源在 3D 下：每眼 3840 → 22 帧（GPU 31~45ms）；每眼 2560 → 41~48 帧
 * （GPU 19~28ms）；每眼 1920 → 69~71 帧（GPU 11~16ms）。1920 是这台的实际上限。
 */
std::atomic<int> gStereoEyeW{1920};
/*
 * 深度每几帧算一次，运行时可调（调参 key 60，参数名 depth_every，范围 1~6，默认 6）。
 *
 * 默认取 6 是照 DepthRay 的头显日志：「fast file: depth every 6th frame, eye cap 2560」。
 * 一张深度图管六帧画面，省下的 CPU 全给渲染 —— 它开 3D 实测也是三十帧出头，
 * 但画面稳，因为深度不追着每一帧改，位移场本身就不抖。
 *
 * 我们此前的 3 帧是「省一点」的思路，方向相反：推理更勤，与解码渲染抢 CPU，
 * 深度反而更晚到站（父测 2 帧一次时单次推理 110→136ms、配对率 18%→14%）。
 * 越勤越差这一点已经用 2 帧验证过，6 帧是同一方向的另一端。
 */
std::atomic<int> gDepthEveryN{6};

/** 当前节奏值，调用处统一走这个，别直接读原子量。 */
inline int depthEveryN() {
    const int n = gDepthEveryN.load();
    return n < 1 ? 1 : (n > 6 ? 6 : n);
}
/*
 * 深度上采样目标的宽度。高度按画面比例算，不写死 —— 宽高比变了还按 16:9 铺，
 * 采样坐标会整体歪。
 *
 * 取 640 是照 4XVR 的实测值：它的深度图只有 640×360，边缘却比我们的 2560 更稳，
 * 说明边缘锐度不靠深度分辨率，靠立体变形里按误差找源点（见 warped 那一段）。
 * 放大深度图反而把边缘抹平，还多一次全屏 pass 与四倍采样带宽。
 */
constexpr int kDepthUpW = 640;
/*
 * 遮挡表输出分辨率的除数（调参 key 66，stereo_occl_div，1/2/4，默认 1 = 原样）。
 *
 * 遮挡表这趟的代价是"每像素每只眼沿扫描线扫 2·reach+1 步"：1080p 下一次约一亿九千万次
 * 纹理采样，是这条链路里最重的一趟 GPU pass（比深度上采样还重，而且每三帧就跑一次）。
 * 输出宽高各降一半，采样量降到四分之一。
 *
 * 为什么敢降：这张表存的是偏移量、采样走线性过滤（相邻像素的偏移本来就该插值），
 * warp 里后面还有牛顿修正把落点推回去，所以降档表现为边缘偏移略糙，而不是错位。
 * 留 1 档就是随时能退回去对照。
 */
std::atomic<int> gStereoOcclDiv{4};
/*
 * 牛顿修正轮数（调参 key 67，stereo_newton，0~2，默认 1）。
 *
 * 每轮 6 次深度采样（depthAt 四次 + 左右邻点各一次），两轮就是 12 次，**每帧每眼**都跑。
 * 默认取 1 是实测换来的：3D 全开时两轮让显卡每帧 14.4~17.5ms，超出 72Hz 的 13.9ms 预算，
 * 表现是帧率 56~65 抖动加黑纹；降到一轮后显卡 9.6~11.4ms、迟到帧 0、帧率钉死 72。
 * 代价是大视差处残差多留一点，前景边缘略糙。
 */
std::atomic<int> gStereoNewton{1};
/* 补洞搜索半径（画面像素）与取层策略：父亲实测补洞是边缘游移的来源，两项都要能运行时对比 */
std::atomic<float> gStereoFillPx{24.f};
std::atomic<int> gStereoFillPick{3};
/* 真边缘判据：深度跳变阈值与两侧颜色差阈值，运行时可比，避免硬编码猜值 */
std::atomic<float> gStereoEdgeThr{0.08f};
std::atomic<float> gStereoEdgeColorThr{0.06f};
/** 遮挡表降档的除数：调用处统一走这个，别直接读原子量（非法值当 1） */
inline int stereoOcclDiv() {
    const int d = gStereoOcclDiv.load();
    return d >= 4 ? 4 : (d >= 2 ? 2 : 1);
}
std::atomic<float> gStereoDisp{kStereoDispStandard};
std::atomic<float> gStereoConv{0.5f};
std::atomic<float> gStereoFade{0.04f};
/*
 * 立体链路的六个画质开关（vr-tuning.txt 的 stereo_up_mode / stereo_sharp /
 * stereo_edge_sigma / stereo_fill / stereo_occl / stereo_smooth）。
 *
 * 默认值就是 DepthRay 那一套：引导上采样、分层锐化全开、σe=0.1（它写成 0.01 的平方项）、
 * 遮挡表 + 补洞都开、深度三次插值读。把任一项拨到对照档，就是排查"哪一步出了问题"的 A/B。
 */
std::atomic<int> gStereoUpMode{1};         // 0 = 双线性放大，1 = 引导，2 = 双边
/*
 * 局部液化（照 tachi 的 SBS 实现，2026-11-02）：
 * 出现空洞时不是硬拉整幅画面，而是把附近背景按羽化范围稍微拉过去填。
 *  - 拉伸权重 0 = 关（退回纯偏移），越大背景被拉得越多；
 *  - 羽化 96 px（按每眼 1920 源宽折算）是参考实现的默认值。
 */
std::atomic<float> gStereoStretch{0.65f};
std::atomic<float> gStereoFeather{16.f};
/*
 * 环形缓冲延迟强制值（毫秒，0 = 按迟到自动算）。
 * 远程推理的迟到是"网络 + 推理"两段固定开销，自动 p90 在配对稀疏时估不准，
 * 直接给一个能盖住它的值最省事。
 */
std::atomic<float> gRingDelayOverride{0.f};
/* 边缘加密：1 = 偏移表用全分辨率深度算（边缘贴得紧，算得重），0 = 用低分深度（老算法） */
std::atomic<int> gStereoEdgeDense{1};
/* 1 = 银幕显示深度图（调参 stereo_show_depth）。只用于抓设备真实深度，默认关 */
std::atomic<int> gStereoShowDepth{0};
/* 远程深度一批几帧（客户端组批用，原生侧仅记录，供诊断对账） */
std::atomic<int> gDepthRemoteBatch{3};
std::atomic<float> gStereoSharp{1.0f};     // 分层锐化强度 0..1
std::atomic<float> gStereoEdgeSigma{0.1f}; // 引导回归正则项 σe
std::atomic<int> gStereoFill{1};
std::atomic<int> gStereoOccl{1};
std::atomic<int> gStereoSmooth{1};
/*
 * 画面环形缓冲开关（vr-tuning.txt 的 stereo_ring）。
 *
 * 默认开：逐帧配对是「边缘不错位」的正解，关掉就退回"用最近一次深度变形新画面"，
 * 动态场景里物体边缘会朝反方向错开。出问题时写 0 即可回到直采路径。
 */
std::atomic<int> gStereoRing{1};
/* 请求清空环形缓冲（seek / 换片时置 1，渲染线程取走并清零） */
static std::atomic<int> gRingFlush{0};
/* 各路画面是否换了新一帧（环只在有新帧时推进，否则同一帧会占满整环） */
static std::atomic<bool> gVideoFrameChanged{false};
static std::atomic<bool> gWebFrameChanged{false};
/*
 * 真实深度（2026-11-01）：模型在 Kotlin 侧跑，原生只负责
 * 抓帧（缩到模型输入尺寸读回 CPU）→ 交 Kotlin → 收结果 → 上传成纹理。
 * 推理不在渲染线程做：渲染线程只做读回和上传，一次几毫秒。
 */
std::atomic<int> gDepthInputW{0};
std::atomic<int> gDepthInputH{0};
/*
 * 抓帧的毫秒下限（vr-tuning.txt 的 stereo_interval，0 = 纯按帧数）。
 *
 * 帧数节奏是主判据（每 depthEveryN() 帧一次）；这一项只用来兜住
 * "片源帧率很高时按帧数算也太密"的情况，正常留 0。
 */
std::atomic<int> gDepthMsFloor{0};
std::atomic<int> gDepthInvert{0};   // 深度的近远方向（1 = 用之前取反）
/* 深度计算是否走点 15 远程：远程一开，本地零拷贝推理必须停，否则两路同时写同一张图 */
std::atomic<int> gDepthRemote{0};
/** 本地零拷贝（显卡直写）这条要不要跑：管线选 2 且深度不走远程 */
static inline bool localZeroCopy() { return depthGlPipeMode() == 2 && gDepthRemote.load() == 0; }
/* 深度精度：0 = 8 位（RGBA8），1 = 半浮点 R16F，2 = 浮点 R32F。由客户端随帧告知。 */
std::atomic<int> gDepthPrecision{0};
static jobject gDepthSink = nullptr;      // DepthEngine 单例的全局引用
static jmethodID gDepthSubmit = nullptr;  // DepthEngine.submitFrame([BIIJ)V
/* DepthEngine.setActive(Z)V —— 3D 关掉时让推理线程真正收工，不留空转的四个核 */
static jmethodID gDepthSetActive = nullptr;
static std::mutex gDepthMutex;
static std::vector<unsigned char> gDepthStage;
/* 浮点/半浮点深度暂存（远程 16/32 位回传走这条） */
static std::vector<float> gDepthStageF;
static std::atomic<bool> gDepthFreshF{false};
static std::atomic<int> gDepthStageW{0};
static std::atomic<int> gDepthStageH{0};
/* 这份深度属于环形缓冲里的哪一帧（-1 = 实时路径，没有帧号） */
static std::atomic<long long> gDepthStageSeq{-1};
static std::atomic<bool> gDepthFresh{false};
/* 最近一次深度到位的时间：太久没新深度就说明画面已换（跳转/换集），先退回 2D */
static std::atomic<long long> gDepthStampMs{0};
/*
 * 交回图像前的同步档（父亲 2026-10-08 手机拍到撕裂后加的对照开关）。
 *
 * 0 = glFlush（只把命令推进命令流，正常档）
 * 1 = glFinish（等 GPU 真正画完，重一档；用来验证「撕裂是否因为图还没画完」）
 */
std::atomic<int> gSyncMode{0};

/*
 * 刷新率档（父亲 2026-10-08：PICO 4 面板在 72Hz 下偶发横向黑线，
 * 官方论坛与 Reddit 都有同类报告，且多出现在「平面银幕 + 72Hz」场景）。
 *
 * 0 = 按原逻辑（播放 72Hz / 界面 90Hz）
 * 72 / 90 = 固定该刷新率。运行时改立即生效，用来对照黑线。
 */
std::atomic<int> gRefreshHz{0};

/*
 * 跳过提交的计数（父亲 2026-10-08：「场景里有时候会出现黑纹」）。
 *
 * 投影层（双眼）是必交层：等图超时 → 这一帧没有投影层 → 运行时就拿上一帧做
 * 时间扭曲，转头时边缘会露出黑边/黑纹。所以超时不是"省一点"那么简单，
 * 必须数出来，才能判断黑纹是不是它造成的。
 */
std::atomic<int> gEyeSkipCount{0};
std::atomic<int> gVideoLayerSkipCount{0};
std::atomic<int> gOtherLayerSkipCount{0};   // 播放画面取帧（同面板：必须在 VR 渲染线程调）
/*
 * 交换链等图的三种结果分别计数（2026-10-09 定位黑纹时补）。
 *
 * 为什么必须分开数：`XR_TIMEOUT_EXPIRED` 是**正值 1**，而 `XR_FAILED()` 只判负值 ——
 * 原来是 `if (XR_FAILED(WaitSwapchainImage(...)))`，超时会被当成"成功"，
 * 于是照样往一张**没等到**的图里写、照样 release → 合成器可能正在读它 → 横向撕裂。
 * 更糟的是超时分支不执行，跳过计数器永远是 0，日志里「视频层 0」把证据也吞了。
 */
std::atomic<int> gSwapWaitOk{0};
std::atomic<int> gSwapWaitTimeout{0};
std::atomic<int> gSwapWaitError{0};
std::atomic<int> gEyeWaitTimeout{0};    // 眼缓冲（投影层）单独计数
std::atomic<int> gLastLayerCount{0};
/* 最近一次交给模型的那一帧的序号（新管线用来把深度贴回同一槽） */
std::atomic<long long> gPipeGrabSeq{-1};
/* 深度管线开关：0=老路（读回内存） 1=仅建环境 2=画面与深度都留在显卡（S2/S3） */
/* 深度管线开关由 depth_litert_gl.cpp 持有（JNI 设置），这里只读 */

/*
 * 黑纹诊断用的运行时开关（2026-10-09 父亲要求：多给参数，就能多做实验，不用反复编译）。
 * 全部可在 vr-tuning.txt 里改，每秒生效。
 */
std::atomic<int> gHideProjection{0};    // 1 = 不提交投影层（只留 quad 层）—— ChatGPT 点名的判定实验
std::atomic<int> gTestPattern{0};       // 1 = 用固定测试图替代视频纹理（切断解码输入链）
/*
 * 视频层交换链宽度上限。0 = 按视频原分辨率（4K 片源就是 3840，很贵）。
 *
 * 默认 **1280**（2026-10-09 实测定案）：
 * 按 IMAX 银幕（82°）的解析力推算，1664 才算"像素够"；但**实测 1664 会让
 * GPU 每帧涨到 15.2ms（最差 17.8）、超出 13.9ms 预算 → 黑纹复现**；
 * 而 1280 只要 6.2~8.1ms、满帧、迟到 0~2（银幕保持 IMAX 不变）。
 * 两者独立：银幕大小没缩，只是视频像素密度让了一步，画面略软换稳定。
 */
std::atomic<int> gVideoLayerMaxW{1280};
/*
 * 视频层宽度的绝对上限（全工程唯一一处，vr-tuning 的 video_max_w 可改）。
 *
 * 之前这个数散在 Kotlin 与 native 共八九处、还硬编码过 1920/3840，放开宽度时
 * 漏改一处就白忙一场（系统播放器那条就把 4K 卡在半分辨率）。现在所有上限逻辑
 * 都读这一个值，默认 4096（DCI 4K 宽）。
 */
std::atomic<int> gVideoMaxW{4096};
static std::atomic<int> gVideoLayerRealW{0};   // 视频层交换链的真实宽度（控制条显示用，父亲 2026-11-24）
static std::atomic<int> gVideoLayerRealH{0};
std::atomic<int> gNoDownsample{0};      // 1 = 关掉视频降采样分支（只做单次纹理采样）
std::atomic<int> gNoJitter{0};          // 1 = 抖动种子固定（排除逐帧变化输入）
std::atomic<int> gForceRgba8{0};        // 1 = 视频层交换链强制 GL_RGBA8（不试 sRGB）
std::atomic<int> gNoPostfx{0};          // 1 = 关掉全部画质增强与颜色调整
/*
 * 1 = 在每次 updateTexImage 之前先 glFinish（2026-10-09 黑纹主嫌疑开关）。
 *
 * 机制：SurfaceTexture 取帧后，我们对 OES 纹理的采样是**异步 GPU 命令**；
 * 而下一帧再调 updateTexImage 时，上一张缓冲会被还给生产者（mpv/MediaCodec），
 * 生产者可能立刻往同一块缓冲写新帧 —— 若上一帧的采样还没执行完，
 * 就会读到半新半旧的图像，表现正是**横向条带**。
 * 只 glFlush（命令入队）不保证采样已经执行完；必须在"要回缓冲之前"等 GPU 干完。
 * 这也解释了：拷贝模式能改变生产者时序、杜比还原让每帧 GPU 更重使窗口变大、
 * 亮场景更明显、软解不走共享缓冲所以干净。
 */
std::atomic<int> gFinishBeforeTexUpdate{0};

/* 无限等待的兜底定义（个别版本的 openxr.h 不带这个宏） */
#ifndef XR_INFINITE_DURATION
#define XR_INFINITE_DURATION 0x7fffffffffffffffLL
#endif
std::function<void()> gOsdUpdate;     // 控制条取帧（同上）
std::function<void()> gMenuUpdate;    // 展开菜单取帧（同上）
std::function<void()> gDanmakuUpdate; // 弹幕层取帧
std::function<void()> gLogoUpdate;    // 片名 logo 取帧
std::function<void()> gWebUpdate;     // 网页面取帧
std::atomic<bool> gRunning{false};
std::atomic<bool> gRequestStop{false};

void makeQuadBuffers(VrContext &c) {
    const float hw = 0.5f, hh = 0.5f;
    // 位置 + UV：面向 +z 观察者的矩形（中心在原点）
    const float verts[] = {
            -hw, -hh, 0.f, 0.f, 1.f,
            hw, -hh, 0.f, 1.f, 1.f,
            hw, hh, 0.f, 1.f, 0.f,
            -hw, -hh, 0.f, 0.f, 1.f,
            hw, hh, 0.f, 1.f, 0.f,
            -hw, hh, 0.f, 0.f, 0.f,
    };
    glGenBuffers(1, &c.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
}

/**
 * 实心三角 —— 加载转圈的箭头（父亲 2026-10-07 给的样式）。
 * 顶点朝 +Y（尖端），底边在 -Y，位置 + UV 与方块同格式，drawMesh 直接能用。
 */
void makeTriBuffer(VrContext &c) {
    const float verts[] = {
            -0.5f, -0.5f, 0.f, 0.f, 1.f,
            0.5f, -0.5f, 0.f, 1.f, 1.f,
            0.0f, 0.9f, 0.f, 0.5f, 0.f,
    };
    glGenBuffers(1, &c.triVbo);
    glBindBuffer(GL_ARRAY_BUFFER, c.triVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
}

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/**
 * 手柄射线网格 —— 形状**照抄官方** PICO Native OpenXR SDK：
 *   framework/src/model/objects/TruncatedCone.cpp  GenerateRayMeshAtDefaultRadius(1.0, 32, 85°)
 *   → 近端半径 1、远端半径 1 - 1/tan(85°) ≈ 0.9125、长度 1、沿局部 -Z、32 段。
 * 绘制时按官方 AndroidOpenXrProgram::UpdateRay 只给缩放 (0.001, 0.001, 命中距离)，
 * 所以到眼睛前就是一根 1mm 粗的细光柱。
 */
void makeRayBuffer(VrContext &c) {
    const int segments = 32;
    const float r1 = 1.0f;
    const float r2 = 1.0f - 1.0f / tanf(85.0f * (float) M_PI / 180.0f);

    std::vector<float> verts;
    verts.reserve(segments * 6 * 5);
    for (int i = 0; i < segments; i++) {
        const float a0 = 2.0f * (float) M_PI * (float) i / (float) segments;
        const float a1 = 2.0f * (float) M_PI * (float) (i + 1) / (float) segments;
        const float b0x = r1 * cosf(a0), b0y = r1 * sinf(a0);   // 近端（贴手柄）
        const float b1x = r1 * cosf(a1), b1y = r1 * sinf(a1);
        const float t0x = r2 * cosf(a0), t0y = r2 * sinf(a0);   // 远端
        const float t1x = r2 * cosf(a1), t1y = r2 * sinf(a1);
        const float quad[] = {
                b0x, b0y, 0.f, 0.f, 1.f,
                b1x, b1y, 0.f, 1.f, 1.f,
                t1x, t1y, -1.f, 1.f, 0.f,
                b0x, b0y, 0.f, 0.f, 1.f,
                t1x, t1y, -1.f, 1.f, 0.f,
                t0x, t0y, -1.f, 0.f, 0.f,
        };
        verts.insert(verts.end(), quad, quad + 30);
    }

    glGenBuffers(1, &c.rayVbo);
    glBindBuffer(GL_ARRAY_BUFFER, c.rayVbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (verts.size() * sizeof(float)), verts.data(),
                 GL_STATIC_DRAW);
    c.rayVertexCount = (int) (verts.size() / 5);
}

/** 用当前 program 画一个网格：纯色 / 圆点两种（都走同一个 VBO 布局：pos(3) + uv(2)） */
void drawMesh(VrContext &c, GLuint vbo, int vertexCount, const Mat4 &mvp, float r, float g, float b,
              bool circle) {
    glUseProgram(c.program);
    glUniformMatrix4fv(c.mvpLoc, 1, GL_FALSE, mvp.m);
    glUniform1i(c.useTexLoc, 0);
    /* 除银幕以外的绘制一律采整张纹理（银幕那一路在 drawScreen 里自己设窗口） */
    if (c.uvScaleLoc >= 0) glUniform2f(c.uvScaleLoc, 1.f, 1.f);
    if (c.uvBiasLoc >= 0) glUniform2f(c.uvBiasLoc, 0.f, 0.f);
    glUniform4f(c.colorLoc, r, g, b, 1.f);
    if (c.circleLoc >= 0) glUniform1i(c.circleLoc, circle ? 1 : 0);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *) 0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          (void *) (3 * sizeof(float)));
    glDrawArrays(GL_TRIANGLES, 0, vertexCount);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
}

/**
 * 关键前置步骤（run 94 实测踩坑）：官方 Android 加载器要求应用在 xrCreateInstance
 * **之前**先调 xrInitializeLoaderKHR，把 JavaVM 与 Activity 交给它，
 * 否则报：
 *   Error [GENERAL | xrCreateInstance | OpenXR-Loader] :
 *     RuntimeInterface::LoadRuntime cannot run because xrInitializeLoaderKHR
 *     was not successfully called.
 *   xrCreateInstance 失败：-6（XR_ERROR_RUNTIME_UNAVAILABLE）
 * 注意这一步要通过 xrGetInstanceProcAddr(XR_NULL_HANDLE, ...) 取函数
 * （还没有 instance，只能从 loader 本身取）。
 */
bool initializeLoader(VrContext &c) {
    PFN_xrVoidFunction fn = nullptr;
    XrResult r = xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", &fn);
    if (XR_FAILED(r) || fn == nullptr) {
        LOGE("取不到 xrInitializeLoaderKHR：%d", (int) r);
        return false;
    }
    auto initLoader = reinterpret_cast<PFN_xrInitializeLoaderKHR>(fn);

    XrLoaderInitInfoAndroidKHR androidInit{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    androidInit.applicationVM = c.jvm;
    androidInit.applicationContext = c.activity;

    r = initLoader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&androidInit));
    if (XR_FAILED(r)) {
        LOGE("xrInitializeLoaderKHR 失败：%d", (int) r);
        return false;
    }
    VLOGI("OpenXR loader 已初始化（JavaVM + Activity 已交付）");
    return true;
}

bool createInstance(VrContext &c) {
    XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    androidInfo.applicationVM = c.jvm;
    androidInfo.applicationActivity = c.activity;

    /*
     * 先问运行时有哪些扩展，再决定要哪些（父亲 2026-10-14）。
     * xrCreateInstance 只要有一个扩展名不被支持就整体失败，所以必须"先问再要"。
     * 顺手把清单打进日志，实机核对用。
     */
    uint32_t extCount = 0;
    std::vector<XrExtensionProperties> available;
    if (XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr)) &&
        extCount > 0) {
        available.resize(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
        if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount,
                                                             available.data()))) {
            available.clear();
        }
    }
    auto hasExt = [&available](const char *name) {
        for (const auto &p : available) {
            if (strcmp(p.extensionName, name) == 0) return true;
        }
        return false;
    };
    VLOGI("运行时扩展：枚举到 %u 个%s", (unsigned) available.size(),
         available.empty() ? "（枚举失败，新特性一律按不可用处理）" : "");

    std::vector<const char *> exts = {
            XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
            XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
    };
    if (hasExt(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) {
        exts.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    }

    /* 合成层增强：超采样 / 锐化 / 超分辨率 */
    gExtLayerSettings.store(hasExt(XR_PICO_LAYER_SETTINGS_EXTENSION_NAME) ? 1 : 0);
    /* 固定注视点渲染：profile 扩展 + 等级配置 + 运行期改交换链状态，三个都得有 */
    gExtFoveation.store((hasExt(XR_FB_FOVEATION_EXTENSION_NAME) &&
                         hasExt(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME) &&
                         hasExt(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME)) ? 1 : 0);
    gExtAdaptiveRes.store(hasExt(XR_PICO_ADAPTIVE_RESOLUTION_EXTENSION_NAME) ? 1 : 0);

    if (gExtLayerSettings.load()) exts.push_back(XR_PICO_LAYER_SETTINGS_EXTENSION_NAME);
    if (gExtFoveation.load()) {
        exts.push_back(XR_FB_FOVEATION_EXTENSION_NAME);
        exts.push_back(XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME);
        exts.push_back(XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME);
    }
    if (gExtAdaptiveRes.load()) exts.push_back(XR_PICO_ADAPTIVE_RESOLUTION_EXTENSION_NAME);

    VLOGI("PICO 能力探测：合成层增强 %s · 固定注视点 %s · 自适应分辨率 %s",
         gExtLayerSettings.load() ? "有" : "无",
         gExtFoveation.load() ? "有" : "无",
         gExtAdaptiveRes.load() ? "有" : "无");

    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &androidInfo;
    ci.enabledExtensionCount = (uint32_t) exts.size();
    ci.enabledExtensionNames = exts.data();
    ci.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    snprintf(ci.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "B0BEmby VR");
    snprintf(ci.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "B0BEmby");

    XrResult r = xrCreateInstance(&ci, &c.instance);
    if (XR_FAILED(r)) {
        LOGE("xrCreateInstance 失败：%d", (int) r);
        return false;
    }
    VLOGI("OpenXR 实例已建立（apiVersion=%u.%u.%u）",
         XR_VERSION_MAJOR(XR_CURRENT_API_VERSION),
         XR_VERSION_MINOR(XR_CURRENT_API_VERSION),
         XR_VERSION_PATCH(XR_CURRENT_API_VERSION));

    /* 探测通过后再取函数入口（取不到就关掉对应特性） */
    fetchPicoExtras(c.instance);

    /*
     * 取刷新率切换函数（父亲 2026-10-06：学 PICO 自带播放器，播放时把刷新率降到 72Hz）。
     *
     * 实测 PICO 自带播放器播片时跑 72Hz，每帧比 90Hz 多出约三成时间，那些时间用来
     * 把画面渲染得更实。我们播放时也这么干，停播回 90Hz（界面滑动更顺）。
     * 扩展名和函数名按 XR_FB_display_refresh_rate 规范；头文件未必带，所以这里自己声明。
     */
    PFN_xrVoidFunction refreshFn = nullptr;
    if (XR_SUCCEEDED(xrGetInstanceProcAddr(c.instance, "xrRequestDisplayRefreshRateFB",
                                          &refreshFn)) &&
        refreshFn != nullptr) {
        c.requestRefreshRate = reinterpret_cast<PFN_xrRequestDisplayRefreshRateAVS>(refreshFn);
        VLOGI("刷新率切换可用：播放中 72Hz / 界面 90Hz");
    } else {
        LOGW("刷新率扩展不可用，保持运行时默认刷新率");
    }
    return fetchAll(c.instance);
}

bool initEgl(VrContext &c) {
    c.eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (c.eglDisplay == EGL_NO_DISPLAY) {
        LOGE("eglGetDisplay 失败");
        return false;
    }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(c.eglDisplay, &major, &minor)) {
        LOGE("eglInitialize 失败");
        return false;
    }
    VLOGI("EGL 就绪 %d.%d", major, minor);

    const EGLint configAttrs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            /* 而不是 0：影厅是 3D 几何，要深度测试才能正确遮挡（父亲 2026-10-10） */
            EGL_DEPTH_SIZE, 24,
            EGL_NONE,
    };
    EGLint numConfigs = 0;
    if (!eglChooseConfig(c.eglDisplay, configAttrs, &c.eglConfig, 1, &numConfigs) || numConfigs < 1) {
        LOGE("eglChooseConfig 失败");
        return false;
    }
    const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    c.eglContext = eglCreateContext(c.eglDisplay, c.eglConfig, EGL_NO_CONTEXT, ctxAttrs);
    if (c.eglContext == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext 失败");
        return false;
    }
    const EGLint pbAttrs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    c.eglSurface = eglCreatePbufferSurface(c.eglDisplay, c.eglConfig, pbAttrs);
    if (c.eglSurface == EGL_NO_SURFACE) {
        LOGE("eglCreatePbufferSurface 失败");
        return false;
    }
    if (!eglMakeCurrent(c.eglDisplay, c.eglSurface, c.eglSurface, c.eglContext)) {
        LOGE("eglMakeCurrent 失败");
        return false;
    }
    /* S1：若 Kotlin 侧已准备好模型，就在这个上下文里把 LiteRT 环境建起来（同源，不另起上下文） */
    depthGlPipeWarmupIfPending();
    return true;
}

bool createSwapchains(VrContext &c) {
    // 首选 GL_RGBA8 / GL_SRGB8_ALPHA8
    uint32_t count = 0;
    if (XR_FAILED(api.EnumerateSwapchainFormats(c.session, 0, &count, nullptr)) || count == 0) {
        LOGE("取不到 swapchain 格式列表");
        return false;
    }
    std::vector<int64_t> formats(count);
    api.EnumerateSwapchainFormats(c.session, count, &count, formats.data());
    /*
     * 交换链格式：**优先非 sRGB（GL_RGBA8）**，这是「灰蒙蒙」的真正根因（2026-10-06）。
     *
     * 我们喂进去的两路纹理都是 sRGB 编码值：视频是 OES 外部纹理（硬件已把 BT.709 YUV
     * 转成 sRGB 编码的 RGB），面板是 Compose 画到虚拟显示器后的 sRGB 输出。
     * 而交换链选 GL_SRGB8_ALPHA8 时，硬件会把我们写入的值当成"线性"再编码一次 ——
     * 等于做了两遍 sRGB，画面整体被抬亮、对比度被压扁，观感就是蒙了一层纱。
     * 这也解释了为什么底色一直"太亮"：设 0.018 的灰会被抬到 0.16 上下。
     * 原生 VR 播放器（Unity 系）用的也是线性交换链。
     */
    int64_t chosen = formats[0];
    for (int64_t f : formats) {
        if (f == GL_SRGB8_ALPHA8) { chosen = f; break; }
        if (f == GL_RGBA8) chosen = f;
    }
    VLOGI("swapchain 格式选定 0x%llx（候选 %u 个）", (unsigned long long) chosen, count);
    c.eyeFormat = chosen;   // 影厅图层的交换链用同一个格式

    c.eyes.resize(c.viewConfigs.size());
    for (size_t i = 0; i < c.viewConfigs.size(); i++) {
        const auto &vc = c.viewConfigs[i];
        EyeSwapchain &eye = c.eyes[i];
        /*
         * 渲染分辨率超采样（父亲 2026-10-06：「感觉没有投影和小米电视清晰」）。
         *
         * 推荐值只是"够用"档，画面在银幕上会明显发软。这里按 1.6 倍渲染再让运行时
         * 降采样回去，边缘会锐一截。倍数依据：实测同期 PICO 自带 VR 播放器与 4XVR，
         * 它们的合成开销（ATWGPU 5.8ms）是我们的 5 倍多，说明它们的渲染分辨率远高于
         * 推荐值 —— 我们还有一半 GPU 预算没用。上限 3200 防显存意外。
         */
        const float kSuperSample = gSuperSample.load();
        eye.width = (int32_t) fminf(3200.f, vc.recommendedImageRectWidth * kSuperSample);
        eye.height = (int32_t) fminf(3200.f, vc.recommendedImageRectHeight * kSuperSample);
        VLOGI("渲染分辨率：推荐 %ux%u → 实际 %dx%d（超采样 %.2f 倍）",
             vc.recommendedImageRectWidth, vc.recommendedImageRectHeight,
             eye.width, eye.height, (double) kSuperSample);

        XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sci.arraySize = 1;
        sci.mipCount = 1;
        sci.faceCount = 1;
        sci.format = chosen;
        sci.width = eye.width;
        sci.height = eye.height;
        sci.sampleCount = 1;
        sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        if (XR_FAILED(api.CreateSwapchain(c.session, &sci, &eye.handle))) {
            LOGE("xrCreateSwapchain 失败（眼 %zu）", i);
            return false;
        }

        uint32_t imgCount = 0;
        api.EnumerateSwapchainImages(eye.handle, 0, &imgCount, nullptr);
        eye.images.resize(imgCount, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
        XrResult r = api.EnumerateSwapchainImages(
                eye.handle, imgCount, &imgCount,
                reinterpret_cast<XrSwapchainImageBaseHeader *>(eye.images.data()));
        if (XR_FAILED(r)) {
            LOGE("xrEnumerateSwapchainImages 失败：%d", (int) r);
            return false;
        }
        eye.fbos.resize(imgCount, 0);
        eye.depthRbos.assign(imgCount, 0);
        for (uint32_t k = 0; k < imgCount; k++) {
            glGenFramebuffers(1, &eye.fbos[k]);
            glBindFramebuffer(GL_FRAMEBUFFER, eye.fbos[k]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                   static_cast<GLuint>(eye.images[k].image), 0);
            /*
             * 深度附件（父亲 2026-10-10 影院）：每张眼图配一个深度 renderbuffer。
             * 不共用同一个 —— 交换链多图轮转，共用会导致上一张图的深度被下一张读到。
             */
            glGenRenderbuffers(1, &eye.depthRbos[k]);
            glBindRenderbuffer(GL_RENDERBUFFER, eye.depthRbos[k]);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, eye.width,
                                  eye.height);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                                      eye.depthRbos[k]);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                LOGE("FBO 不完整（眼 %zu 图 %u）", i, k);
                return false;
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        VLOGI("眼 %zu：swapchain %dx%d，%u 张图", i, eye.width, eye.height, imgCount);
    }
    return true;
}

/*
 * 固定注视点渲染（2026-10-14）：视野中心全分辨率、边缘降采样，省 GPU。
 *
 * PICO 4 没有眼动追踪，走固定注视点（dynamic = 等级随负载自动调）。
 * 失败不影响画面：日志留痕、特性自动关闭。
 * 只在渲染线程（帧循环内）调用 —— 和其他 XR/GL 调用同线程才安全。
 */
void setupFoveation(VrContext &c) {
    if (gExtFoveation.load() == 0 || api.CreateFoveationProfileFB == nullptr ||
        api.UpdateSwapchainFB == nullptr) {
        return;
    }
    const int lvl = gFoveationLevel.load();
    if (lvl <= 0) {
        VLOGI("注视点渲染：配置为关，跳过");
        return;
    }
    /*
     * 旧 profile 不销毁：交换链可能还引用它，运行中销毁有踩空风险。
     * profile 是个极小的对象，重复建几个的代价可以忽略。
     */
    XrFoveationLevelProfileCreateInfoFB lci{XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB};
    lci.level = (lvl >= 3) ? XR_FOVEATION_LEVEL_HIGH_FB
                           : ((lvl == 2) ? XR_FOVEATION_LEVEL_MEDIUM_FB
                                         : XR_FOVEATION_LEVEL_LOW_FB);
    lci.verticalOffset = 0.f;
    lci.dynamic = XR_FOVEATION_DYNAMIC_LEVEL_ENABLED_FB;

    XrFoveationProfileCreateInfoFB pci{XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB};
    pci.next = &lci;
    XrFoveationProfileFB profile = XR_NULL_HANDLE;
    XrResult r = api.CreateFoveationProfileFB(c.session, &pci, &profile);
    if (XR_FAILED(r)) {
        LOGE("注视点渲染：建 profile 失败（xrResult=%d），特性关闭", (int) r);
        gExtFoveation.store(0);
        return;
    }
    gFoveationProfile = profile;
    int applied = 0;
    for (auto &eye : c.eyes) {
        XrSwapchainStateFoveationFB st{XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB};
        st.flags = 0;
        st.profile = profile;
        const XrResult sr = api.UpdateSwapchainFB(
                eye.handle, reinterpret_cast<const XrSwapchainStateBaseHeaderFB *>(&st));
        if (XR_SUCCEEDED(sr)) {
            applied++;
        } else {
            LOGE("注视点渲染：应用到眼交换链失败（xrResult=%d）", (int) sr);
        }
    }
    VLOGI("注视点渲染：等级 %d，已应用到 %d/%zu 只眼", lvl, applied, c.eyes.size());
}

bool createSession(VrContext &c) {
    XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    XrResult r = api.GetOpenGLESGraphicsRequirementsKHR(c.instance, c.systemId, &req);
    if (XR_FAILED(r)) {
        LOGE("取 GLES 图形要求失败：%d", (int) r);
        return false;
    }

    XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    binding.display = c.eglDisplay;
    binding.config = c.eglConfig;
    binding.context = c.eglContext;

    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = c.systemId;
    r = api.CreateSession(c.instance, &sci, &c.session);
    if (XR_FAILED(r)) {
        LOGE("xrCreateSession 失败：%d", (int) r);
        return false;
    }

    XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    /*
     * 必须用 LOCAL，不能用 STAGE（父亲 2026-10-28 实测"人悬在半空"）：
     * 整间影厅、座椅、银幕、面板的几何都是按"原点 = 观看者眼睛位置"建的，
     * STAGE 的原点在地面，Y 变成离地高度，几何却没跟着抬高 1.2 米 ——
     * 结果整个厅沉到脚下，人就像飘在半空。
     * 要换 STAGE 就必须同时把所有几何上移一个眼高，那是另一件事，不在这一版里做。
     */
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}};
    r = api.CreateReferenceSpace(c.session, &rsci, &c.localSpace);
    gStageSpace.store(0);
    if (XR_FAILED(r)) {
        // 退一步用 STAGE（有些运行时只给 STAGE），此时高度是离地值，只做兜底
        rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
        r = api.CreateReferenceSpace(c.session, &rsci, &c.localSpace);
        gStageSpace.store(XR_SUCCEEDED(r) ? 1 : 0);
        if (XR_FAILED(r)) {
            LOGE("xrCreateReferenceSpace 失败：%d", (int) r);
            return false;
        }
    }
    VLOGI("OpenXR 会话已建立");
    return true;
}

/* ------------------------------------------------------------------ 手柄输入
 *
 * 走 OpenXR 标准动作集（Khronos 官方 loader 那套）：
 *   动作集 emby  →  交互配置建议（simple_controller / oculus touch 等都绑一遍）
 *   →  会话附加动作集  →  每帧 SyncActions 后读状态。
 *
 * aim 姿态单独建 ActionSpace，就是激光的起点与朝向；
 * 没有它就没有激光可画。
 */

/** 交互配置里用到的路径 → XrPath，失败返回 XR_NULL_PATH */
XrPath pathOf(VrContext &c, const char *s) {
    XrPath p = XR_NULL_PATH;
    if (api.StringToPath == nullptr) return p;
    if (XR_FAILED(api.StringToPath(c.instance, s, &p))) return XR_NULL_PATH;
    return p;
}

bool setupInput(VrContext &c) {
    if (api.CreateActionSet == nullptr || api.AttachSessionActionSets == nullptr) {
        LOGW("运行时未提供动作集接口，跳过手柄输入");
        return false;
    }

    XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
    strncpy(asci.actionSetName, "emby", sizeof(asci.actionSetName) - 1);
    strncpy(asci.localizedActionSetName, "Emby 控制", sizeof(asci.localizedActionSetName) - 1);
    asci.priority = 0;
    XrResult r = api.CreateActionSet(c.instance, &asci, &c.actionSet);
    if (XR_FAILED(r)) {
        LOGE("创建动作集失败：%d", (int) r);
        return false;
    }

    auto makeAction = [&](const char *name, const char *label, XrActionType type,
                          XrAction *out) -> bool {
        XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
        strncpy(aci.actionName, name, sizeof(aci.actionName) - 1);
        strncpy(aci.localizedActionName, label, sizeof(aci.localizedActionName) - 1);
        aci.actionType = type;
        aci.countSubactionPaths = 2;
        const XrPath subPaths[2] = {
                pathOf(c, "/user/hand/left"),
                pathOf(c, "/user/hand/right"),
        };
        aci.subactionPaths = subPaths;
        const XrResult ar = api.CreateAction(c.actionSet, &aci, out);
        if (XR_FAILED(ar)) {
            LOGE("创建动作失败 %s：%d", name, (int) ar);
            return false;
        }
        return true;
    };

    bool ok = true;
    ok &= makeAction("aim_pose", "手柄指向", XR_ACTION_TYPE_POSE_INPUT, &c.aimPoseAction);
    ok &= makeAction("trigger", "扳机", XR_ACTION_TYPE_BOOLEAN_INPUT, &c.triggerAction);
    ok &= makeAction("trigger_value", "扳机力度", XR_ACTION_TYPE_FLOAT_INPUT, &c.triggerValueAction);
    ok &= makeAction("squeeze", "侧握", XR_ACTION_TYPE_BOOLEAN_INPUT, &c.squeezeAction);
    ok &= makeAction("squeeze_value", "侧握力度", XR_ACTION_TYPE_FLOAT_INPUT,
                     &c.squeezeValueAction);
    ok &= makeAction("thumbstick", "摇杆", XR_ACTION_TYPE_VECTOR2F_INPUT, &c.thumbstickAction);
    ok &= makeAction("a_click", "A 键", XR_ACTION_TYPE_BOOLEAN_INPUT, &c.aAction);
    ok &= makeAction("b_click", "B 键", XR_ACTION_TYPE_BOOLEAN_INPUT, &c.bAction);
    ok &= makeAction("menu_click", "菜单键", XR_ACTION_TYPE_BOOLEAN_INPUT, &c.menuAction);
    if (!ok) return false;

    /*
     * 交互配置建议（2026-10-05 run 101 实机踩坑后重写）。
     *
     * 原来一次性绑 four 套配置、每套 16 条，运行时**全部退回 -22
     * （XR_ERROR_PATH_UNSUPPORTED）** —— 只要一条绑定的路径该配置不支持，
     * 整批建议就被拒。正确做法是每套配置只绑它真正支持的输入，逐套独立提交。
     *
     * 配置名取自 PICO 运行时的实际清单（从 /system/priv-app/XRRuntime/XRRuntime.apk
     * 里提取的字符串）：
     *   /interaction_profiles/bytedance/pico4_controller   ← PICO 4 手柄
     *   /interaction_profiles/bytedance/pico_neo3_controller
     *   /interaction_profiles/khr/simple_controller        ← 兜底（只有 select/menu）
     *   /interaction_profiles/oculus/touch_controller      ← 兼容写法
     */
    struct BindingSpec {
        const char *leftPath;
        const char *rightPath;
        XrAction action;
    };

    auto bindProfile = [&](const char *profile, const std::vector<BindingSpec> &specs) -> bool {
        const XrPath profilePath = pathOf(c, profile);
        if (profilePath == XR_NULL_PATH) return false;

        std::vector<XrActionSuggestedBinding> bindings;
        for (const auto &s : specs) {
            if (s.leftPath != nullptr) {
                const XrPath p = pathOf(c, s.leftPath);
                if (p != XR_NULL_PATH) bindings.push_back({s.action, p});
            }
            if (s.rightPath != nullptr) {
                const XrPath p = pathOf(c, s.rightPath);
                if (p != XR_NULL_PATH) bindings.push_back({s.action, p});
            }
        }
        if (bindings.empty()) return false;

        XrInteractionProfileSuggestedBinding sbi{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sbi.interactionProfile = profilePath;
        sbi.countSuggestedBindings = (uint32_t) bindings.size();
        sbi.suggestedBindings = bindings.data();
        const XrResult sr = api.SuggestInteractionProfileBindings(c.instance, &sbi);
        VLOGI("绑定交互配置 %s：%u 条 → xrResult=%d%s", profile, sbi.countSuggestedBindings,
             (int) sr, XR_SUCCEEDED(sr) ? "（成功）" : "（被拒）");
        return XR_SUCCEEDED(sr);
    };

    // PICO 4 / Neo3 手柄：完整输入（姿态、扳机、侧握、摇杆、A/B/X/Y、菜单）
    const std::vector<BindingSpec> fullSpecs = {
            {"/user/hand/left/input/aim/pose",   "/user/hand/right/input/aim/pose",   c.aimPoseAction},
            {"/user/hand/left/input/trigger/value", "/user/hand/right/input/trigger/value", c.triggerAction},
            {"/user/hand/left/input/trigger/value", "/user/hand/right/input/trigger/value", c.triggerValueAction},
            {"/user/hand/left/input/squeeze/click", "/user/hand/right/input/squeeze/click", c.squeezeAction},
            {"/user/hand/left/input/squeeze/value", "/user/hand/right/input/squeeze/value", c.squeezeValueAction},
            {"/user/hand/left/input/thumbstick", "/user/hand/right/input/thumbstick", c.thumbstickAction},
            {"/user/hand/left/input/x/click",    "/user/hand/right/input/a/click",    c.aAction},
            {"/user/hand/left/input/y/click",    "/user/hand/right/input/b/click",    c.bAction},
            {"/user/hand/left/input/menu/click", "/user/hand/right/input/menu/click", c.menuAction},
    };

    /*
     * simple_controller 只有 select / menu / aim，没有 thumbstick 与 A/B，
     * 给它绑全套同样会被整批拒 —— 这是 run 101 四套全废的关键。
     */
    const std::vector<BindingSpec> simpleSpecs = {
            {"/user/hand/left/input/aim/pose",   "/user/hand/right/input/aim/pose",   c.aimPoseAction},
            {"/user/hand/left/input/select/click", "/user/hand/right/input/select/click", c.triggerAction},
            {"/user/hand/left/input/menu/click", "/user/hand/right/input/menu/click", c.menuAction},
    };

    bool anyBound = false;
    anyBound |= bindProfile("/interaction_profiles/bytedance/pico4_controller", fullSpecs);
    anyBound |= bindProfile("/interaction_profiles/bytedance/pico_neo3_controller", fullSpecs);
    anyBound |= bindProfile("/interaction_profiles/oculus/touch_controller", fullSpecs);
    anyBound |= bindProfile("/interaction_profiles/khr/simple_controller", simpleSpecs);
    if (!anyBound) LOGE("四套交互配置都没绑上，手柄事件将收不到");

    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &c.actionSet;
    r = api.AttachSessionActionSets(c.session, &attach);
    if (XR_FAILED(r)) {
        LOGE("附加动作集失败：%d", (int) r);
        return false;
    }

    // aim 姿态空间：激光的起点与朝向
    for (int i = 0; i < 2; i++) {
        XrActionSpaceCreateInfo asci2{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        asci2.action = c.aimPoseAction;
        asci2.subactionPath = pathOf(c, i == 0 ? "/user/hand/left" : "/user/hand/right");
        asci2.poseInActionSpace = {{0, 0, 0, 1}, {0, 0, 0}};
        const XrResult sr2 = api.CreateActionSpace(c.session, &asci2, &c.aimSpaces[i]);
        if (XR_FAILED(sr2)) {
            LOGE("创建手柄姿态空间失败（%d）：%d", i, (int) sr2);
        }
    }

    c.inputReady = true;
    VLOGI("手柄输入已就绪（动作集 + 姿态空间）");
    return true;
}

/** 每帧同步动作并读状态；变化时打日志（诊断阶段的主要输出） */
void syncInput(VrContext &c) {
    if (!c.inputReady || api.SyncActions == nullptr) return;

    XrActiveActionSet active{c.actionSet, XR_NULL_PATH};
    XrActionsSyncInfo syncInfo{XR_TYPE_ACTIONS_SYNC_INFO};
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &active;
    if (XR_FAILED(api.SyncActions(c.session, &syncInfo))) return;

    const char *handName[2] = {"左手", "右手"};
    XrPath handPaths[2] = {pathOf(c, "/user/hand/left"), pathOf(c, "/user/hand/right")};

    for (int i = 0; i < 2; i++) {
        // --- aim 姿态 ---
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        /*
         * 用本帧预测显示时间定位（原来传 0）。
         * time=0 在部分运行时下"该时刻的姿态无法确定"，会一直返回无效 ——
         * run 104 实机就是这样：按键全通，但姿态始终拿不到，画不出激光。
         */
        const bool located = api.LocateSpace != nullptr &&
                XR_SUCCEEDED(api.LocateSpace(c.aimSpaces[i], c.localSpace,
                                             c.frameDisplayTime, &loc));
        if (located) {
            const bool posValid = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
            const bool oriValid = (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
            c.aimValid[i] = posValid && oriValid;
            if (c.aimValid[i]) c.aimPose[i] = loc.pose;
            if (!c.aimValid[i] && loc.locationFlags != 0) {
                // 首次拿到"有标志位但不可用"的情况，打一次便于定位原因
                static int flagLog = 0;
                if (flagLog < 4) {
                    VLOGI("手柄姿态标志位（%s）=0x%x（含位置位=%d 朝向位=%d）",
                         handName[i], (unsigned) loc.locationFlags,
                         (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ? 1 : 0,
                         (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) ? 1 : 0);
                    flagLog++;
                }
            }
        } else {
            c.aimValid[i] = false;
        }

        auto readBool = [&](XrAction action, bool &prev, const char *label) {
            if (action == XR_NULL_HANDLE || api.GetActionStateBoolean == nullptr) return;
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
            gi.action = action;
            gi.subactionPath = handPaths[i];
            XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
            if (XR_FAILED(api.GetActionStateBoolean(c.session, &gi, &st))) return;
            const bool now = st.isActive && st.currentState == XR_TRUE;
            if (now != prev) {
                VLOGI("手柄事件：%s %s %s", handName[i], label, now ? "按下" : "松开");
                prev = now;
            }
        };

        readBool(c.triggerAction, c.triggerDown[i], "扳机");
        readBool(c.squeezeAction, c.squeezeDown[i], "侧握");
        /*
         * 侧握力度也要读：run 128 实测握把键没反应（拖动、远近都不动），
         * 怀疑运行时只给 /input/squeeze/value、不给 click。两个通道任一过半即算按住。
         */
        if (api.GetActionStateFloat != nullptr && c.squeezeValueAction != XR_NULL_HANDLE) {
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
            gi.action = c.squeezeValueAction;
            gi.subactionPath = handPaths[i];
            XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
            if (XR_SUCCEEDED(api.GetActionStateFloat(c.session, &gi, &st))) {
                c.squeezeValue[i] = st.isActive ? st.currentState : 0.f;
            }
        }
        if (c.squeezeValue[i] > 0.5f) c.squeezeDown[i] = true;
        readBool(c.aAction, c.aDown[i], "A");
        readBool(c.bAction, c.bDown[i], "B");
        readBool(c.menuAction, c.menuDown[i], "菜单");

        if (api.GetActionStateFloat != nullptr && c.triggerValueAction != XR_NULL_HANDLE) {
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
            gi.action = c.triggerValueAction;
            gi.subactionPath = handPaths[i];
            XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
            if (XR_SUCCEEDED(api.GetActionStateFloat(c.session, &gi, &st))) {
                c.triggerValue[i] = st.isActive ? st.currentState : 0.f;
            }
        }

        if (api.GetActionStateVector2f != nullptr && c.thumbstickAction != XR_NULL_HANDLE) {
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
            gi.action = c.thumbstickAction;
            gi.subactionPath = handPaths[i];
            XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
            if (XR_SUCCEEDED(api.GetActionStateVector2f(c.session, &gi, &st))) {
                const XrVector2f v = st.isActive ? st.currentState : XrVector2f{0.f, 0.f};
                const XrVector2f prev = c.thumbstick[i];
                if (fabsf(v.x - prev.x) > 0.25f || fabsf(v.y - prev.y) > 0.25f) {
                    VLOGI("手柄事件：%s 摇杆 (%.2f, %.2f)", handName[i], v.x, v.y);
                }
                c.thumbstick[i] = v;
            }
        }
    }
}

/**
 * 手柄指向 → 世界方向。**官方做法**（PICO Native OpenXR SDK v3.0.0，
 * Samples/framework/src/model/collision/SampleCollisionDetector.cpp）：
 *   XrVector3f rayDir = {0, 0, -1};
 *   XrQuaternionf_RotateVector3f(&rayDir, &aimQuat, &rayDir);
 * 也就是把本地 -Z（手柄指向）按姿态四元数旋转出来。
 */
void aimDirection(const XrPosef &aim, float *dx, float *dy, float *dz) {
    const float vx = 0.f, vy = 0.f, vz = -1.f;
    const float x = aim.orientation.x, y = aim.orientation.y;
    const float z = aim.orientation.z, w = aim.orientation.w;
    const float tx = 2.f * (y * vz - z * vy);   // t = 2 * (q × v)
    const float ty = 2.f * (z * vx - x * vz);
    const float tz = 2.f * (x * vy - y * vx);
    *dx = vx + w * tx + (y * tz - z * ty);      // v' = v + w·t + q × t
    *dy = vy + w * ty + (z * tx - x * tz);
    *dz = vz + w * tz + (x * ty - y * tx);
}

/**
 * 一块虚拟屏的摆位（2026-10-05 父亲定：海报墙与播放屏要分开）。
 *
 * 中心点 + 绕 Y 轴偏航（度）+ 宽度（米），高按 16:9 推。
 * 想调"两块屏离多远、斜多少、多大"，只改下面两个常量。
 */
/** 拖海报墙时"算不算动了"的阈值（米，面板中心位移） */
constexpr float kPanelDragSlop = 0.02f;
/** 握着握把键推摇杆：前后推的远近速度（米/秒）与左右推的缩放速度（米/秒） */
constexpr float kPanelDistSpeed = 2.0f;
constexpr float kPanelSizeSpeed = 1.6f;
/** 海报墙宽度范围（米），防止缩没了或者糊满视野 */
constexpr float kPanelMinWidth = 1.2f;
constexpr float kPanelMaxWidth = 5.0f;

/**
 * 海报墙常驻左前方（浏览、播放都在那儿；前方那块留给银幕）。
 * 父亲可以用光柱按住扳机把它拖走，位移量记在 VrContext 里。
 */
ScreenPlacement panelPlacement(const VrContext &c) {
    ScreenPlacement p = kSideScreen;
    // 跟随观影位（父亲 2026-10-10：走近银幕时控制条/菜单不能留在身后）
    p.cx = c.panelPosX.load() + viewerOffsetX();
    /* 海报墙高度也跟眼高（父亲 2026-10-28）：站着看、坐下看都在合适高度 */
    p.cy = c.panelPosY.load() + panelLift();
    p.cz = c.panelPosZ.load() + viewerOffsetZ();
    p.yawDeg = c.panelYawDeg.load();
    p.pitchDeg = c.panelPitchDeg.load();
    p.width = c.panelWidth.load();
    return p;
}

/** 银幕当前摆位（宽高比跟着片子的实际比例走，父亲 2026-10-06） */
ScreenPlacement frontScreen(const VrContext &c) {
    ScreenPlacement p = kFrontScreen;
    // 防穿越推量（2026-10-10）：走近银幕到墙根时场景整体后推，见 updateViewerAnchor
    p.cz = -gScreenDistance.load() - gScenePush.load();
    p.width = gScreenWidth.load();      // 尺寸可运行时调
    /*
     * 网页在大银幕上、并且读到了那块视频画面 → 银幕形状按**视频**比例（父亲 2026-10-15：
     * 网页视频要跟 Emby 播片一样自动调高宽、把墙宽用足）。读不到就退回原来的比例。
     */
    const float webAspect = gWebAspect.load();
    p.aspect = (c.screenShowsWeb.load() && webAspect > 0.01f) ? webAspect : c.videoAspect.load();
    /*
     * 影厅开着的时候，画面必须钉在影厅前墙那块银幕开口上（跟着换排一起挪），
     * 而不是钉在眼睛高度 —— 否则换一排除屏与墙的关系就变（父亲 2026-10-10 实测）。
     */
    if (gCinemaOn.load() != 0 && gCinemaReady.load()) {
        /*
         * 下沿锚定 + 按片子比例往上长（父亲 2026-10-10）：宽银幕时画面矮一些，
         * 上面露出的墙已经涂黑，观感上就是"幕布上边空着"，不会看到灰墙。
         */
        p.width = hallScreenFitWidth(p.aspect);
        /* 下沿锚定在 kHallScreenBottomY（换排/座椅调节都跟着走），上沿按片子比例往上长 */
        const float h = p.width / fmaxf(0.2f, p.aspect);
        p.cy = hallScreenBottomY() + h * 0.5f;
        p.cz += -gSeatFwd.load() + kHallBakeZ;
        /* 横向取影厅前墙/银幕的位置（他比厅中线偏 0.12 米，画面跟着墙走） */
        p.cx = -(kHallScreenModelX - kAssetOriginModelX) + kCinemaShiftX;
    }
    return p;
}

/**
 * 摆位 → 模型矩阵（位置 + 偏航/仰角 + 尺寸；复用控制条那套 poseScaleModel）。
 * 旋转顺序：先绕 X 轴仰角、再绕 Y 轴偏航 → q = qYaw ⊗ qPitch。
 */
Mat4 placementModel(const ScreenPlacement &p) {
    const float hy = p.yawDeg * 3.14159265358979f / 360.f;
    const float hp = p.pitchDeg * 3.14159265358979f / 360.f;
    const float sy = sinf(hy), cy = cosf(hy);
    const float sp = sinf(hp), cp = cosf(hp);
    XrPosef pose{};
    pose.position = {p.cx, p.cy, p.cz};
    pose.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp};
    const float asp = p.aspect > 0.1f ? p.aspect : (16.f / 9.f);
    return poseScaleModel(pose, p.width, p.width / asp, 1.f);
}

/**
 * 手柄射线 × 某块屏的平面 —— 官方 DetectRayPlaneIntersection 的等价写法
 * （t > 0 且交点落在矩形内才算命中）。
 *
 * 输出：平面距离 t（只要穿过平面就给，用于把光束收在屏上）、面内坐标 u/v
 * （米，右正 / 上正，用来换算面板像素）、世界命中点（画光点用）。
 */
bool rayHitsPlacement(const XrPosef &aim, const ScreenPlacement &p, float *outT, float *outU,
                      float *outV, float *outWx, float *outWy, float *outWz) {
    float dx = 0.f, dy = 0.f, dz = 0.f;
    aimDirection(aim, &dx, &dy, &dz);
    *outT = 0.f;
    // 屏的基向量：由偏航 + 仰角算（先绕 X 仰角、再绕 Y 偏航）
    const float yaw = p.yawDeg * 3.14159265358979f / 180.f;
    const float pitch = p.pitchDeg * 3.14159265358979f / 180.f;
    const float cyaw = cosf(yaw), syaw = sinf(yaw);
    const float cpit = cosf(pitch), spit = sinf(pitch);
    const float nx = syaw * cpit, ny = -spit, nz = cyaw * cpit;      // 法线
    const float ux = cyaw, uy = 0.f, uz = -syaw;                     // 面内 x 轴
    const float vx = syaw * spit, vy = cpit, vz = cyaw * spit;       // 面内 y 轴
    const float denom = dx * nx + dy * ny + dz * nz;
    if (fabsf(denom) < 1e-6f) return false;                        // 与屏平行，永不相交
    const float t = ((p.cx - aim.position.x) * nx + (p.cy - aim.position.y) * ny +
                     (p.cz - aim.position.z) * nz) / denom;
    if (t <= 0.f) return false;                                    // 交点在身后
    *outT = t;
    const float wx = aim.position.x + dx * t;
    const float wy = aim.position.y + dy * t;
    const float wz = aim.position.z + dz * t;
    const float rx = wx - p.cx, ry = wy - p.cy, rz = wz - p.cz;
    const float u = rx * ux + ry * uy + rz * uz;
    const float v = rx * vx + ry * vy + rz * vz;
    const float halfW = p.width * 0.5f;
    const float halfH = p.width * 9.f / 16.f * 0.5f;
    if (fabsf(u) > halfW || fabsf(v) > halfH) return false;         // 交点出了屏范围
    *outU = u;
    *outV = v;
    *outWx = wx;
    *outWy = wy;
    *outWz = wz;
    return true;
}

/**
 * 银幕上的转圈提示（父亲 2026-10-05 要求）。
 *
 * 起播/换片到第一帧之间可能有好几秒（服务端选流、转码、缓冲），这段时间银幕上
 * 要看得见"在加载"，不能是一块死屏。做法：一圈小点绕着银幕中心转，越靠"头"越亮。
 */
/**
 * 银幕上的加载转圈（父亲 2026-10-07 给的样式：**青色**圆环 + 实心三角箭头，顺时针）。
 *
 * 用一圈小方块拼出环，缺口处不画；缺口那一端放一个实心三角当箭头，尖朝转动方向。
 * 只在「已开播但第一帧还没到」这段时间画（换片清屏后的等待）。
 */
void drawSpinner(VrContext &c, const Mat4 &proj, const Mat4 &view4) {
    if (c.vbo == 0 || c.program == 0) return;
    const double now = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    constexpr int kSegs = 72;         // 整圈 72 段（每段 5°；父亲 2026-10-07：48 段太糙）
    constexpr int kGapSegs = 9;       // 缺口仍占 45°（9/72），缺口那头放箭头
    /*
     * 环的半径与粗细按银幕距离等比缩放（2026-10-09）：
     * 这两个值当年是按银幕 3.2 米外调定的；现在银幕挪到 15 米外，
     * 10 厘米的环只有 0.38° 视角，等于看不见。按距离放大以保持同样的观感。
     * （这个转圈目前是关闭状态，先保持一致，免得以后打开就"没有圈"。）
     */
    const float ringScale = fmaxf(0.5f, gScreenDistance.load() / 3.2f);
    const float kRadius = 0.10f * ringScale;   // 环半径（米）
    const float kThick = 0.012f * ringScale;   // 环的粗细（米）
    /*
     * 段长 = 弧长 × 1.25：段与段首尾重叠才看不出接缝。
     * （原来按半径方向摆段、段间只剩细缝，远看就是毛糙的虚线。）
     */
    const float segLen = 2.f * 3.14159265358979f * kRadius / (float) kSegs * 1.25f;
    const float step = 2.f * 3.14159265358979f / (float) kSegs;
    const float base = (float) (-now * 2.6);   // 角度递减 = 顺时针
    for (int i = 0; i < kSegs - kGapSegs; i++) {
        /*
         * 环沿**顺时针**方向排（父亲 2026-10-07：整个图案以 Y 轴镜像）：
         * i = 0 是起笔的尾巴（最暗），i 越大越靠近缺口端（越亮），
         * 而缺口落在箭头「前方」—— 顺时针转动时，箭头正好朝着运动方向。
         */
        const float ang = base - (float) i * step;
        /*
         * 尾巴 → 缺口端：**又从暗到亮、又从细到粗**（父亲 2026-10-07：
         * 线条从暗到亮、从细到粗，箭头就落在最亮最粗的缺口端）。
         * p = 0 是起笔的尾巴，p = 1 紧挨缺口。
         */
        const float p = (float) i / (float) (kSegs - kGapSegs - 1);
        const float fade = 0.45f + 0.55f * p;
        const float thick = kThick * (0.45f + 0.9f * p);
        XrPosef seg{};
        seg.position = {kFrontScreen.cx + cosf(ang) * kRadius,
                        kFrontScreen.cy + sinf(ang) * kRadius,
                        -gScreenDistance.load() + 0.012f};   // 稍微抬出来，别和银幕抢像素
        /*
         * 段的**长边沿切线**摆（父亲 2026-10-07：线要连续、不能毛糙）：
         * 绕 Z 转 θ 时方块的 +X 指向 θ —— 取 θ = ang + 90° 就是切线方向，
         * 相邻段于是首尾相接、互相搭接，看着是一条实线。
         */
        const float half = (ang + 1.5707963268f) * 0.5f;
        seg.orientation = {0.f, 0.f, sinf(half), cosf(half)};   // 绕 Z 轴摆到这一段
        const Mat4 m = poseScaleModel(seg, segLen, thick, 1.f);
        drawMesh(c, c.vbo, 6, multiply(multiply(proj, view4), m),
                 0.13f * fade, 0.86f * fade, 0.94f * fade, false);
    }
    /*
     * 箭头（父亲 2026-10-07 的图）：一个**实心三角**落在环的头部，尖朝转动方向。
     * 原来是两撇组成的 V 形，太细，远看不像箭头。
     */
    if (c.triVbo != 0) {
        const float ang = base - (float) (kSegs - kGapSegs) * step;
        XrPosef tip{};
        tip.position = {kFrontScreen.cx + cosf(ang) * kRadius,
                        kFrontScreen.cy + sinf(ang) * kRadius,
                        kFrontScreen.cz + 0.013f};
        /*
         * 三角的尖在 +Y，要让它朝**缺口那一侧**（父亲 2026-10-07：箭尖朝着缺口方向）。
         * 镜像之后缺口在箭头顺时针前方，切向角 = ang - 90°；
         * 绕 Z 转 θ 时 +Y 指向 θ + 90°，所以 θ = ang - 180°。
         */
        const float theta = ang - 3.14159265358979f;
        tip.orientation = {0.f, 0.f, sinf(theta * 0.5f), cosf(theta * 0.5f)};
        const Mat4 m = poseScaleModel(tip, kThick * 2.8f, kThick * 3.4f, 1.f);
        drawMesh(c, c.triVbo, 3, multiply(multiply(proj, view4), m),
                 0.13f, 0.86f, 0.94f, false);
    }
}

/** 面板像素尺寸：与 PanelLayer 的常量（1920×1080）保持一致 */
constexpr float kPanelPxW = 1920.f;
constexpr float kPanelPxH = 1080.f;

/**
 * 控制条几何（2026-10-05 父亲定）：**贴近观影者**，在他正前方偏下，像一块
 * 悬在身前的手柄面板，而不是贴在远处的视频屏下面。上仰一点正对他的眼睛。
 *
 * 位置/尺寸都在这里调：距离 [kOsdDistance]、高度 [gOsdCenterY.load()]、宽度 [kOsdWidth]、
 * 仰角 [kOsdTiltDeg]。后续「指着它扣扳机拖走」也基于这几个量。
 */
/*
 * 宽度：1.60 → 2.00 米（父亲 2026-10-06 晚：+1/3，太长还可以缩短）。
 *
 * 严格 +1/3 是 2.13m，但在 0.85m 的近场距离上水平视角已 102°，条的两头会跑出
 * 视野边缘；按钮放大 1/3 后内容最少要 1.9m 以上（12 颗按钮约 1.14m + 时长 +
 * 进度条 + 留白），所以取 2.00m（96°）作为「够放、又没那么满」的值。
 * 像素保持 1800px/米，字不会糊。
 */
constexpr float kOsdPxW = 2331.f;
/*
 * 控制条尺寸（父亲 2026-10-06 晚定稿的图，逐项算出来的）：
 *
 *   宽 2331 = 按钮行左右各 114 + 12 个正方形按钮框 1908 + 框缝 5×9 + 组间距 75×2
 *   高  474 = 上边距 75 + 标题行 50 + 行距 30 + 进度行 55 + 行距 30 + 按钮行 159 + 下边距 75
 *
 * 像素密度保持 1800px/米 → 实宽 1.828 米。Java 侧 panelW / panelH 必须同值，
 * 否则光柱点击坐标会错位。
 */
constexpr float kOsdPxH = 474.f;
constexpr float kOsdWidth = 1.295f;  // 米 = 2331px / 1800px每米（父亲 2026-10-06 晚定稿）
constexpr float kOsdHeight = kOsdWidth * kOsdPxH / kOsdPxW;
constexpr float kOsdDistance = 0.85f;                     // 正前方距离（米，父亲：再近些）
constexpr float kOsdTiltDeg = -24.f;                      // 上仰角（度），正对观影者

/** 控制条平面：中心与两条轴（含仰角）。返回法线 n 与面内 x/y 轴 */
void osdBasis(float *cx, float *cy, float *cz, float *nx, float *ny, float *nz, float *ux,
              float *uy, float *uz, float *vx, float *vy, float *vz) {
    const float th = kOsdTiltDeg * 3.14159265358979f / 180.f;
    const float ct = cosf(th), st = sinf(th);
    /* 控制条跟随观影位（2026-10-10）：命中计算必须和实际渲染位置一致，否则光柱偏 */
    /* Y 跟着当前眼高（父亲 2026-10-28）：站着坐着都贴在眼前下方，不再固定按坐姿算 */
    *cx = viewerOffsetX(); *cy = gOsdCenterY.load() + panelLift(); *cz = -kOsdDistance + viewerOffsetZ();
    // 绕 X 轴转 th：法线 (0,0,1) → (0,-sin,cos)；面内 y 轴 (0,1,0) → (0,cos,sin)
    *nx = 0.f; *ny = -st; *nz = ct;
    *ux = 1.f; *uy = 0.f; *uz = 0.f;
    *vx = 0.f; *vy = ct;  *vz = st;
}

/** 射线与控制条矩形的交点；命中返回 true（同一套路：交点必须在矩形内） */
bool rayHitsOsd(const VrContext &c, const XrPosef &aim, float *outT, float *outX, float *outY) {
    (void) c;
    float dx = 0.f, dy = 0.f, dz = 0.f;
    aimDirection(aim, &dx, &dy, &dz);
    *outT = 0.f;
    float cx, cy, cz, nx, ny, nz, ux, uy, uz, vx, vy, vz;
    osdBasis(&cx, &cy, &cz, &nx, &ny, &nz, &ux, &uy, &uz, &vx, &vy, &vz);
    const float denom = dx * nx + dy * ny + dz * nz;
    if (fabsf(denom) < 1e-6f) return false;                 // 与平面平行
    const float t = ((cx - aim.position.x) * nx + (cy - aim.position.y) * ny +
                     (cz - aim.position.z) * nz) / denom;
    if (t <= 0.f) return false;                             // 交点在身后
    const float hx = aim.position.x + dx * t;
    const float hy = aim.position.y + dy * t;
    const float hz = aim.position.z + dz * t;
    const float relx = hx - cx, rely = hy - cy, relz = hz - cz;
    const float u = relx * ux + rely * uy + relz * uz;      // 面内横向
    const float v = relx * vx + rely * vy + relz * vz;      // 面内纵向
    if (fabsf(u) > kOsdWidth * 0.5f) return false;
    if (fabsf(v) > kOsdHeight * 0.5f) return false;
    *outT = t;
    *outX = u;
    *outY = v;
    return true;
}

/*
 * 展开菜单几何（2026-10-06 父亲定）：菜单是**另一块面板**，架在控制条正上方、
 * 与控制条等宽（像素 2560×1200）。位置：底边贴着控制条顶边留一点缝，
 * 距离与仰角跟控制条一致，看起来像同一套控件。
 */
/*
 * 菜单像素尺寸（父亲 2026-10-06 晚定）：与控制条**同一像素密度** 1800px/米，
 * 所以字和控制条一样大。宽度与控制条等宽（kMenuWidth = kOsdWidth），卡片对位与
 * 光柱点击沿用原逻辑，不需要换算系数。
 *
 *   菜单项字号 24sp（与「正在播放」同档）：项高 92、卡片高 1175、面板高 1200
 */
constexpr float kMenuPxW = 2331.f;
/*
 * 菜单面板像素高度 = 控制条面板高度（父亲 2026-10-07：菜单面板的厚度改成和控制条一样）。
 * Java 侧 PlayerMenuPanel.kt 的 MENU_PANEL_H 必须同步改，否则物理尺寸与命中判定对不上。
 */
constexpr float kMenuPxH = 760.f;
constexpr float kMenuWidth = kOsdWidth;
constexpr float kMenuHeight = kMenuWidth * kMenuPxH / kMenuPxW;
constexpr float kMenuGap = 0.02f;
constexpr float kMenuTiltDeg = kOsdTiltDeg;
/*
 * 菜单中心由「与控制条共面」推出来（父亲 2026-10-06 实测：菜单比控制条离人更近，
 * 要一样的距离）。两块面同仰角、同斜面：菜单**底边**贴控制条顶边、沿法线留 kMenuGap。
 *
 *   控制条顶边 = 中心 + v*(kOsdHeight/2)，v = (0, cos t, sin t)
 *   菜单中心   = 控制条顶边 + n*kMenuGap + v*(kMenuHeight/2)，法线 n = (0, -sin t, cos t)
 *
 * 结果：控制条与菜单在同一张斜面上连着，距离从控制条中心的 0.85m 连续到菜单中心的
 * 约 1.0m，不再出现「菜单悬在人脸前」。
 */

/** 菜单面板平面：中心与两条轴（与控制条同一仰角，中心抬到控制条上方） */
void menuBasis(float *cx, float *cy, float *cz, float *nx, float *ny, float *nz, float *ux,
               float *uy, float *uz, float *vx, float *vy, float *vz) {
    const float th = kMenuTiltDeg * 3.14159265358979f / 180.f;
    const float ct = cosf(th), st = sinf(th);
    const float half = kOsdHeight * 0.5f + kMenuHeight * 0.5f;   // 两块面沿 v 轴的半高之和
    const float menuY = gOsdCenterY.load() + ct * half - st * kMenuGap;
    const float menuDist = kOsdDistance - st * half - ct * kMenuGap;
    *cx = viewerOffsetX(); *cy = menuY + panelLift(); *cz = -menuDist + viewerOffsetZ();
    *nx = 0.f; *ny = -st; *nz = ct;
    *ux = 1.f; *uy = 0.f; *uz = 0.f;
    *vx = 0.f; *vy = ct;  *vz = st;
}

/** 射线与菜单矩形的交点；命中返回 true */
bool rayHitsMenu(const VrContext &c, const XrPosef &aim, float *outT, float *outX, float *outY) {
    float dx = 0.f, dy = 0.f, dz = 0.f;
    aimDirection(aim, &dx, &dy, &dz);
    *outT = 0.f;
    float cx, cy, cz, nx, ny, nz, ux, uy, uz, vx, vy, vz;
    menuBasis(&cx, &cy, &cz, &nx, &ny, &nz, &ux, &uy, &uz, &vx, &vy, &vz);
    const float denom = dx * nx + dy * ny + dz * nz;
    if (fabsf(denom) < 1e-6f) return false;
    const float t = ((cx - aim.position.x) * nx + (cy - aim.position.y) * ny +
                     (cz - aim.position.z) * nz) / denom;
    if (t <= 0.f) return false;
    const float hx = aim.position.x + dx * t;
    const float hy = aim.position.y + dy * t;
    const float hz = aim.position.z + dz * t;
    const float relx = hx - cx, rely = hy - cy, relz = hz - cz;
    const float u = relx * ux + rely * uy + relz * uz;
    const float v = relx * vx + rely * vy + relz * vz;
    if (fabsf(u) > kMenuWidth * 0.5f) return false;
    if (fabsf(v) > kMenuHeight * 0.5f) return false;

    /*
     * 只有落在**卡片**上才算命中（父亲 2026-10-06）：
     * 卡片以外是透明区，射线要从那儿穿过去，打到后面的控制条 / 银幕 / 海报墙。
     */
    const float nu = u / kMenuWidth + 0.5f;     // 0…1，左 → 右
    const float nv = 0.5f - v / kMenuHeight;    // 0…1，上 → 下
    if (nu < c.menuHitL.load() || nu > c.menuHitR.load() ||
        nv < c.menuHitT.load() || nv > c.menuHitB.load()) {
        return false;
    }

    *outT = t;
    *outX = u;
    *outY = v;
    return true;
}

/**
 * 摇杆状态上报（2026-10-05 改）：按状态而不是按步长。
 *
 * 平滑与惯性由 Java 侧统一算（PanelLayer 的逐帧滚动 + 松手线性减速），
 * 原生只负责"把摇杆当前量送过去"。30Hz 上报，回中时补一帧零值 ——
 * 那一帧零值就是惯性滑行的触发点。
 */
constexpr double kStickStateMs = 33.0;
constexpr float kStickDeadzone = 0.15f;   // 上报阈值取得低，死区交给 Java 侧判

double nowMs() {
    using namespace std::chrono;
    return (double) duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

/**
 * 清掉 JNI 调用挂起的 Java 异常（run 109 闪退的根因）。
 *
 * Java 回调（updateTexImage / 输入回调）出错时会在渲染线程留下挂起异常；
 * 原生代码不查，它就一直挂着，直到**下一次** CallVoidMethod 才被抛出来 ——
 * 实测表现：面板偶尔 updateTexImage 报错没人管，父亲一抬手让光柱指到屏幕，
 * 异常从输入回调里炸出来，进程直接挂掉。
 *
 * 这里统一在每次 Java 回调后检查并清除；前几次把堆栈打到日志里便于定位，
 * 之后只计数（避免刷屏）。
 */
void clearJavaException(JNIEnv *env, const char *what) {
    if (env == nullptr || !env->ExceptionCheck()) return;
    static int cleared = 0;
    cleared++;
    if (cleared <= 5) {
        LOGW("Java 异常（来自 %s，第 %d 次）—— 堆栈如下，已清除：", what, cleared);
        env->ExceptionDescribe();
    } else if (cleared == 6) {
        LOGW("Java 异常继续出现，后续只计数不再打堆栈");
    }
    env->ExceptionClear();
}

/**
 * 把本帧的手柄状态回推给 Java —— VR 模式的唯一输入通道（2026-10-05）。
 *
 * VR 里没有系统合成的触摸流，所以光柱指向 / 扳机 / 摇杆 / B 键全从这里下发。
 * 坐标换算：光柱命中点（米，落在面板平面上）→ 面板像素（0..1920 / 0..1080），
 * 与 2D 面板模式共用同一套坐标，界面代码一行都不用改。
 * 语义（父亲定）：指哪儿扣扳机就点哪儿；摇杆滚光柱底下那一排；B 键返回；
 * 指到面板外只留光柱，不点不滚。
 */
void pushInput(VrContext &c) {
    if (c.inputSink == nullptr || c.jvm == nullptr) return;
    JNIEnv *env = nullptr;
    if (c.jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK ||
        env == nullptr) {
        return;
    }

    /*
     * 背面状态回推（只在变化时调一次）：界面层据此把面板内容左右镜像 + 盖蒙层，
     * 走到背面看到的就是"真正的背面"（左右反，像隔着毛玻璃从前面透过来）。
     */
    const int backMask = gPanelBackMask.load();
    if (backMask >= 0 && backMask != c.sinkPanelBackMask) {
        c.sinkPanelBackMask = backMask;
        if (c.sinkPanelBack != nullptr) {
            env->CallVoidMethod(c.inputSink, c.sinkPanelBack, (jint) backMask);
            clearJavaException(env, "输入回调 onPanelBackMask");
        }
    }

    const double t = nowMs();
    const char *handName[2] = {"左手", "右手"};

    for (int h = 0; h < 2; h++) {
        /*
         * B 键 → 返回。
         *
         * 【2026-10-17 19:26 父亲定：接管之后，只有光柱**指着大银幕**那一按才回网页】
         *
         * 原来这里只报"按下去了"，界面层无从知道光柱落在哪，于是对着天上、地板按 B
         * 也把银幕交回网页（父亲实测反馈）。射线打没打中银幕只有这边算得出来，
         * 所以跟着这次按键一起报上去，由界面层决定管不管。
         */
        if (c.bDown[h] && !c.sinkLastBack[h] && c.sinkBack != nullptr) {
            float bT = 0.f, bu = 0.f, bv = 0.f, bx = 0.f, by = 0.f, bz = 0.f;
            const bool aimOnScreen = rayHitsPlacement(c.aimPose[h], frontScreen(c),
                                                      &bT, &bu, &bv, &bx, &by, &bz);
            VLOGI("VR 输入：%s B 键 → 返回（光柱落在银幕上=%d）", handName[h],
                 aimOnScreen ? 1 : 0);
            env->CallVoidMethod(c.inputSink, c.sinkBack,
                                (jboolean) (aimOnScreen ? JNI_TRUE : JNI_FALSE));
            clearJavaException(env, "输入回调 onBack");
        }
        c.sinkLastBack[h] = c.bDown[h];

        /*
         * 扳机状态回推（父亲 2026-10-09：弹幕时间偏移要"点一下走一档、按住连续跑"）。
         *
         * 只在**按下/松开变化**时回推一次，界面据此启动 / 停止连发。
         * 用独立的上次值，不碰 sinkLastTrigger —— 那个是"按下边沿"用的，两码事。
         */
        if (c.triggerDown[h] != c.sinkLastTriggerState[h]) {
            c.sinkLastTriggerState[h] = c.triggerDown[h];
            if (c.sinkTriggerState != nullptr) {
                env->CallVoidMethod(c.inputSink, c.sinkTriggerState,
                                    (jboolean) c.triggerDown[h]);
                clearJavaException(env, "输入回调 onTriggerState");
            }
        }

        if (!c.aimValid[h]) continue;

        /*
         * ⓪ 展开菜单最优先（2026-10-06）：它架在控制条正上方，指着它时指针与点击都归菜单。
         */
        if (c.menuVisible.load() && c.menuTex != 0 && c.menuHasFrame.load()) {
            float mT = 0.f, mu = 0.f, mv = 0.f;
            if (rayHitsMenu(c, c.aimPose[h], &mT, &mu, &mv)) {
                const float mpx = (mu / kMenuWidth + 0.5f) * kMenuPxW;
                const float mpy = (0.5f - mv / kMenuHeight) * kMenuPxH;
                /*
                 * 菜单指针改成「按下 / 拖动 / 抬起」三态（父亲 2026-10-10 玩亮度条）：
                 * 与控制条同一条路子 —— 面板层发鼠标式事件，行按钮照样点得动
                 * （按下没动就抬起 = 点击），亮度条则能按住拖。
                 * 原来的单次 onMenuClick 不再发：两套一起发会让"按住拖"顺带点一次行。
                 */
                const bool menuPressed = c.triggerDown[h];
                if (!c.sinkMenuPointerValid || fabsf(mpx - c.sinkMenuPointerX) > 2.f ||
                    fabsf(mpy - c.sinkMenuPointerY) > 2.f ||
                    menuPressed != c.sinkMenuPressed) {
                    if (c.sinkMenuPointer != nullptr) {
                        env->CallVoidMethod(c.inputSink, c.sinkMenuPointer, mpx, mpy,
                                            menuPressed ? JNI_TRUE : JNI_FALSE);
                        clearJavaException(env, "输入回调 onMenuPointer");
                    }
                    c.sinkMenuPointerX = mpx;
                    c.sinkMenuPointerY = mpy;
                    c.sinkMenuPressed = menuPressed;
                    c.sinkMenuPointerValid = true;
                }
                c.sinkLastTrigger[h] = c.triggerDown[h];

                /*
                 * 菜单分支也要把摇杆推给界面层（2026-10-06 深夜根因）：
                 * 这里原来直接 continue，摇杆从未离开原生 —— 菜单开着时怎么推都
                 * 滚不动，日志里一条「收到摇杆」都没有。菜单滚动（menu.vrStick）靠它。
                 * 坐标用菜单像素坐标（mpx/mpy），滚动定位与菜单面板一致。
                 */
                const float msx = c.thumbstick[h].x;
                const float msy = c.thumbstick[h].y;
                if (fabsf(msx) > kStickDeadzone || fabsf(msy) > kStickDeadzone) {
                    if (t - c.sinkStickAt[h] >= kStickStateMs) {
                        c.sinkStickAt[h] = t;
                        c.sinkStickPushed[h] = true;
                        if (c.sinkStick != nullptr) {
                            env->CallVoidMethod(c.inputSink, c.sinkStick, mpx, mpy, msx, msy);
                            clearJavaException(env, "输入回调 onStick（菜单分支）");
                        }
                    }
                } else if (c.sinkStickPushed[h] && c.sinkStick != nullptr) {
                    c.sinkStickPushed[h] = false;
                    c.sinkStickAt[h] = 0.0;
                    env->CallVoidMethod(c.inputSink, c.sinkStick, mpx, mpy, 0.f, 0.f);
                    clearJavaException(env, "输入回调 onStick（菜单分支回中）");
                }

                continue;
            }

            /*
             * 光柱不在菜单上时**什么都不推**（父亲 2026-10-12 晚立的规矩）：
             * 「必须激光指到菜单面板上，摇杆才能滚菜单」。
             * 曾经在这里兜过一手（拿菜单里最后一次落点继续滚菜单），
             * 父亲实测报「激光指到菜单以外，演职人员列表也能滚」—— 撤销。
             * 海报墙那一侧的摇杆通道同样被掐掉（见 ④ 的 !menuVisible 条件），
             * 于是菜单开着时：指着菜单 = 滚菜单，指着别处 = 不动。
             */
        }

        /*
         * ① 控制条优先：指着控制条时，指针与点击都给控制条，不碰主面板。
         *    （控制条是近场小面板，尺寸 1920×270，坐标单独换算。）
         */
        bool osdHitThisHand = false;
        if (c.osdVisible.load() && c.osdTex != 0 && c.osdHasFrame.load()) {
            float osdT = 0.f, ou = 0.f, ov = 0.f;
            if (rayHitsOsd(c, c.aimPose[h], &osdT, &ou, &ov)) {
                osdHitThisHand = true;
                const float opx = (ou / kOsdWidth + 0.5f) * kOsdPxW;
                const float opy = (0.5f - ov / kOsdHeight) * kOsdPxH;
                /*
                 * 位置变了**或扳机态变了**都要推（父亲 2026-10-06：指着进度条扣扳机
                 * 能直接拖着走）。扳机按住 = 一次"按压"，界面侧据此发 DOWN/MOVE/UP，
                 * 进度条才吃得到拖动；松开那一下即使光点没动也必须推上去，否则松手
                 * 会卡在按下态。
                 */
                const bool osdPressed = c.triggerDown[h];
                if (!c.sinkOsdPointerValid || fabsf(opx - c.sinkOsdPointerX) > 2.f ||
                    fabsf(opy - c.sinkOsdPointerY) > 2.f || osdPressed != c.sinkOsdPressed) {
                    if (c.sinkOsdPointer != nullptr) {
                        env->CallVoidMethod(c.inputSink, c.sinkOsdPointer, opx, opy, osdPressed);
                        clearJavaException(env, "输入回调 onOsdPointer");
                    }
                    c.sinkOsdPointerX = opx;
                    c.sinkOsdPointerY = opy;
                    c.sinkOsdPointerValid = true;
                    c.sinkOsdPressed = osdPressed;
                }
                if (c.triggerDown[h] && !c.sinkLastTrigger[h] && c.sinkOsdClick != nullptr) {
                    VLOGI("VR 输入：%s 扳机 → 控制条点击 (%d, %d)", handName[h], (int) opx, (int) opy);
                    env->CallVoidMethod(c.inputSink, c.sinkOsdClick, opx, opy);
                    clearJavaException(env, "输入回调 onOsdClick");
                }
                c.sinkLastTrigger[h] = c.triggerDown[h];
                continue;
            }
        }

        /*
         * 光柱扫出控制条（或控制条收起）时补一次「松手」：
         * 按住扳机拖进度条，手一动光点就出界，原生不再推指针 —— 不补这一下，
         * 界面那边会一直卡在按下态（父亲 2026-10-06：拖进度条要跟手）。
         */
        if (c.sinkOsdPressed) {
            c.sinkOsdPressed = false;
            if (c.sinkOsdPointer != nullptr) {
                env->CallVoidMethod(c.inputSink, c.sinkOsdPointer,
                                    c.sinkOsdPointerX, c.sinkOsdPointerY, false);
                clearJavaException(env, "输入回调 onOsdPointer(补松手)");
            }
        }
        // 光柱本来指着控制条、这回没指着了：推一个面板外的坐标，界面清掉悬停高亮
        if (osdHitThisHand) {
            c.sinkOsdOnPanel = true;
        }
        if (c.sinkOsdOnPanel && !osdHitThisHand) {
            c.sinkOsdOnPanel = false;
            if (c.sinkOsdPointer != nullptr) {
                env->CallVoidMethod(c.inputSink, c.sinkOsdPointer, -1.f, -1.f, false);
                clearJavaException(env, "输入回调 onOsdPointer(离开)");
            }
        }

        /*
         * ② 海报墙优先（2026-10-06 父亲：播放期间海报墙照样能操作）：
         *    光柱指在海报墙上 → 指针 / 点击 / 摇杆 / 拖动都给它，与是否正在播放无关。
         *    命中判定按摆位求交（含朝向），否则点击坐标会整体错位。
         */
        const ScreenPlacement place = panelPlacement(c);
        float planeT = 0.f, hu = 0.f, hv = 0.f, wx = 0.f, wy = 0.f, wz = 0.f;
        /*
         * 光点是否落在海报墙上。**必须在握把键之前算**（父亲 2026-10-07）：
         * 起手那一下要用它决定"抓不抓"—— 之前不管光点在哪，一按握把键整块墙
         * 就按「半径 × 手柄指向」跳到光柱方向上，看着就是瞬移。
         */
        const bool onPanel = c.panelShown.load() &&
                             rayHitsPlacement(c.aimPose[h], place, &planeT, &hu, &hv,
                                              &wx, &wy, &wz);
        /*
         * 握把键（Grip / squeeze，手柄侧面中指那个）按住 = 抓住海报墙：
         *   球心 = 手柄位置，半径 = 按下那一刻手柄到面板中心的距离；按住期间
         *   面板中心 = 球心 + 半径 × 手柄指向，朝向反解成"正对球心"。
         *   松开握把键就是松手。父亲 2026-10-06 定：拖动归握把键，别和点击打架。
         *
         * 这一段**刻意不放在 onPanel 分支里**（父亲 2026-10-06 报"按住握把键推摇杆
         * 调远近没生效"）：拖的时候手一动，光柱就扫出海报墙边界，onPanel 变 false，
         * 整段被跳过 —— 摇杆调远近也跟着没了。抓取只认握把键，不认光柱落点。
         */
        if (c.squeezeDown[h]) {
            const XrVector3f hand = c.aimPose[h].position;
            /*
             * 抓住的前提：光点正落在海报墙上（父亲 2026-10-07 实测报"光点在哪，
             * 一按握把键墙就跑到光点位置"）。抓住之后不再要求 —— 手一动光柱就会
             * 扫出墙面，那也算还抓着，否则拖到一半就掉。
             */
            if (!c.panelDragActive[h] && onPanel) {
                c.panelDragActive[h] = true;
                c.panelDragMoved[h] = false;
                const float dx = c.panelPosX.load() - hand.x;
                const float dy = (c.panelPosY.load() + panelLift()) - hand.y;
                const float dz = c.panelPosZ.load() - hand.z;
                c.panelDragRadius[h] = sqrtf(dx * dx + dy * dy + dz * dz);
                c.panelDragStartX[h] = c.panelPosX.load();
                c.panelDragStartY[h] = c.panelPosY.load() + panelLift();
                c.panelDragStartZ[h] = c.panelPosZ.load();
                c.panelAdjustAt[h] = t;
                VLOGI("海报墙：%s 握把键按住 → 抓住（半径 %.2f 米）", handName[h],
                     (double) c.panelDragRadius[h]);
            }
            /*
             * 抓住之后每帧跑：拖动（球面）+ 握着握把键推摇杆调远近 / 缩放
             * （父亲 2026-10-06 定：前后推 = 远近，左右推 = 大小）。
             */
            if (c.panelDragActive[h]) {
                float ddx = 0.f, ddy = 0.f, ddz = 0.f;
                aimDirection(c.aimPose[h], &ddx, &ddy, &ddz);
                const float r = c.panelDragRadius[h];
                const float tx = hand.x + ddx * r;
                const float ty = hand.y + ddy * r;
                const float tz = hand.z + ddz * r;
                const float mx = tx - c.panelDragStartX[h];
                const float my = ty - c.panelDragStartY[h];
                const float mz = tz - c.panelDragStartZ[h];
                if (sqrtf(mx * mx + my * my + mz * mz) > kPanelDragSlop) {
                    c.panelDragMoved[h] = true;
                }
                if (c.panelDragMoved[h]) {
                    c.panelPosX = tx;
                    c.panelPosY = ty - panelLift();
                    c.panelPosZ = tz;
                    // 法线指回球心（= 手柄指向的反向），反解偏航与仰角
                    const float kRad2Deg = 180.f / 3.14159265358979f;
                    c.panelPitchDeg = asinf(ddy) * kRad2Deg;
                    c.panelYawDeg = atan2f(-ddx, -ddz) * kRad2Deg;
                }

                const float sx2 = c.thumbstick[h].x;
                const float sy2 = c.thumbstick[h].y;
                const double dt = t - c.panelAdjustAt[h];
                const float step = (float) ((dt > 0.0 && dt < 0.2) ? dt : 0.016);
                if (fabsf(sy2) > kStickDeadzone) {
                    /*
                     * 远近调的是「球面半径」，不是坐标本身 —— 父亲 2026-10-06 实测：
                     * 缩放好用、远近完全没用。原因是这一段每帧都按「半径 × 手柄指向」
                     * 重算面板位置，直接改坐标会被下一帧覆盖，所以必须改半径。
                     */
                    c.panelDragRadius[h] =
                            fmaxf(0.8f, c.panelDragRadius[h] + sy2 * kPanelDistSpeed * step);
                    float ndx = 0.f, ndy = 0.f, ndz = 0.f;
                    aimDirection(c.aimPose[h], &ndx, &ndy, &ndz);
                    const float rr = c.panelDragRadius[h];
                    c.panelPosX = hand.x + ndx * rr;
                    c.panelPosY = hand.y + ndy * rr - panelLift();
                    c.panelPosZ = hand.z + ndz * rr;
                    VLOGI("海报墙：摇杆远近 → 半径 %.2f 米", (double) rr);
                }
                if (fabsf(sx2) > kStickDeadzone) {
                    const float w = c.panelWidth.load() + sx2 * kPanelSizeSpeed * step;
                    c.panelWidth = fminf(kPanelMaxWidth, fmaxf(kPanelMinWidth, w));
                    VLOGI("海报墙：摇杆缩放 → 宽 %.2f 米", (double) c.panelWidth.load());
                }
                c.panelAdjustAt[h] = t;
            }
        } else if (c.panelDragActive[h]) {
            c.panelDragActive[h] = false;
            c.panelDragMoved[h] = false;
            VLOGI("海报墙：挪到 (%.2f, %.2f, %.2f) 朝向 %.0f°/%.0f° 宽 %.2f 米",
                 c.panelPosX.load(), c.panelPosY.load(), c.panelPosZ.load(),
                 c.panelYawDeg.load(), c.panelPitchDeg.load(), c.panelWidth.load());
        }

        // 告诉界面层：光柱在不在海报墙上（决定 B 键给谁、面板接不接输入）
        if (onPanel != c.sinkPanelFocusOn[h]) {
            c.sinkPanelFocusOn[h] = onPanel;
            if (c.sinkPanelFocus != nullptr) {
                env->CallVoidMethod(c.inputSink, c.sinkPanelFocus, (jboolean) onPanel);
                clearJavaException(env, "输入回调 onPanelFocus");
            }
        }

        if (onPanel) {
            const float px = (hu / place.width + 0.5f) * kPanelPxW;
            const float py = (0.5f - hv / (place.width * 9.f / 16.f)) * kPanelPxH;

            // 指针移动：超过 2px 才回推，避免每帧刷屏
            if (!c.sinkPointerValid || fabsf(px - c.sinkPointerX) > 2.f ||
                fabsf(py - c.sinkPointerY) > 2.f) {
                if (c.sinkPointer != nullptr) env->CallVoidMethod(c.inputSink, c.sinkPointer, px, py);
                clearJavaException(env, "输入回调 onPointer");
                c.sinkPointerX = px;
                c.sinkPointerY = py;
                c.sinkPointerValid = true;
            }

            /*
             * ① 扳机（按下那一刻）→ 在光柱位置点一下。拖动整块墙改由握把键承担。
             *
             * 父亲 2026-10-06 晚明确：**对准海报扣扳机时，海报不许上下左右滚动** ——
             * 手一抖海报就跟着滚，很难对准要点的那张。所以按住扳机期间，
             * 摇杆滚动通道在下面 ④ 被掐掉（见那里的条件）。
             */
            if (c.triggerDown[h] && !c.sinkLastTrigger[h]) {
                c.triggerDownAtMs[h] = t;
            }
            if (!c.squeezeDown[h] && c.triggerDown[h] && !c.sinkLastTrigger[h] &&
                c.sinkClick != nullptr) {
                VLOGI("VR 输入：%s 扳机 → 面板点击 (%d, %d)", handName[h], (int) px, (int) py);
                env->CallVoidMethod(c.inputSink, c.sinkClick, px, py);
                clearJavaException(env, "输入回调 onClick");
            }
            c.sinkLastTrigger[h] = c.triggerDown[h];

            /*
             * ④ 摇杆滚动：连状态上报（30Hz）；回中补一帧零值，Java 侧据此进入惯性滑行。
             *
             * 两种时候不滚：
             *   · 按着握把键 —— 那时候的摇杆在调远近与大小（见 ③）；
             *   · 刚扣下扳机的 250ms 内 —— 扣扳机去点海报时手会带偏摇杆，海报会跟着跑。
             *     只掐这一小段，过了照常滚，**绝不锁死滚动**（父亲：不要点过一次海报，
             *     海报就永远不滚了）。
             */
            const bool triggerJustPressed =
                    c.triggerDown[h] && (t - c.triggerDownAtMs[h] < 250.0);
            /*
             * 菜单开着时海报墙这一侧不收摇杆（父亲 2026-10-12）：
             * 滚轮按坐标派发，光柱在海报墙上时会把海报墙一起滚 ——
             * 菜单开着的时候摇杆只滚菜单（由上面的菜单分支负责）。
             */
            if (!c.squeezeDown[h] && !triggerJustPressed && !c.menuVisible.load()) {
                const float sx = c.thumbstick[h].x;
                const float sy = c.thumbstick[h].y;
                /*
                 * 诊断（父亲 2026-10-06 深夜）：菜单开着推摇杆，界面层一条都收不到，
                 * 连「推给界面层」的原生日志都没有 —— 推送是无条件的，那只剩一种
                 * 可能：这里读到的摇杆值本身在死区内（比如被系统收走）。
                 * 打印原始值，一次看清。
                 */
                static int stickRawLogTick = 0;
                if ((stickRawLogTick++ % 60) == 0) {
                    VLOGI("摇杆原始值：x=%.3f y=%.3f 握把=%d 扳机=%d 菜单=%d",
                         sx, sy, c.squeezeDown[h] ? 1 : 0, c.triggerDown[h] ? 1 : 0,
                         c.menuVisible.load() ? 1 : 0);
                }
                if (fabsf(sx) > kStickDeadzone || fabsf(sy) > kStickDeadzone) {
                    if (t - c.sinkStickAt[h] >= kStickStateMs) {
                        c.sinkStickAt[h] = t;
                        c.sinkStickPushed[h] = true;
                        if (c.sinkStick != nullptr) {
                            // 坐标 + 摇杆量（x 右正、y 上正，与 OpenXR 一致；方向语义在 Java 侧翻）
                            static int stickLogTick = 0;
                            if ((stickLogTick++ % 60) == 0) {
                                VLOGI("摇杆推给界面层：x=%.2f y=%.2f 接收对象=%p", sx, sy,
                                     (void *) c.inputSink);
                            }
                            env->CallVoidMethod(c.inputSink, c.sinkStick, px, py, sx, sy);
                            if (env->ExceptionCheck()) {
                                LOGW("摇杆回调抛异常（界面侧 onStick 没跑完）");
                            }
                            clearJavaException(env, "输入回调 onStick");
                        }
                    }
                } else if (c.sinkStickPushed[h] && c.sinkStick != nullptr) {
                    c.sinkStickPushed[h] = false;
                    c.sinkStickAt[h] = 0.0;
                    env->CallVoidMethod(c.inputSink, c.sinkStick, px, py, 0.f, 0.f);
                    clearJavaException(env, "输入回调 onStick(回中)");
                }
            }
            continue;
        }

        /*
         * ③ 光柱指着银幕。父亲 2026-10-13 定的三条：
         *
         *  · 银幕上放网页时，扣扳机 = **点网页**（落点换算成网页像素交给界面层），
         *    摇杆 = 滚网页（见下面 ⑤）；
         *  · 控制条开关（不分银幕上是网页还是 Emby 片子）= **按住侧握键 + 扣扳机**；
         *  · 单扣扳机不再切控制条 —— 原来会切，与"点网页里的链接"是同一个动作，冲突。
         *
         * 光柱落在海报墙上时前面已经 continue 掉，不会和"点海报"打架；
         * 侧握键在银幕这一侧本来是空的（抓海报墙只在光柱落在海报墙上时才发生）。
         */
        {
            float vT = 0.f, vu = 0.f, vv = 0.f, vwx = 0.f, vwy = 0.f, vwz = 0.f;
            const bool onScreen = rayHitsPlacement(c.aimPose[h], frontScreen(c), &vT, &vu, &vv,
                                                   &vwx, &vwy, &vwz);
            const double nowToggle = nowMs();
            const bool triggerJust = c.triggerDown[h] && !c.sinkLastTrigger[h];
            const bool webOnScreen = onScreen && c.screenShowsWeb.load();
            if (webOnScreen && triggerJust && !c.squeezeDown[h] && c.sinkWebClick != nullptr) {
                /* 落点 → 网页像素（网页面固定 1920×1080，与 PanelLayer 常量一致） */
                const ScreenPlacement &sp = frontScreen(c);
                const float px = (vu / sp.width + 0.5f) * kPanelPxW;
                const float py = (0.5f - vv / (sp.width * 9.f / 16.f)) * kPanelPxH;
                VLOGI("VR 输入：%s 扳机 → 网页点击 (%d, %d)", handName[h], (int) px, (int) py);
                env->CallVoidMethod(c.inputSink, c.sinkWebClick, px, py);
                clearJavaException(env, "输入回调 onWebClick（网页）");
            } else if (onScreen && triggerJust && c.squeezeDown[h] &&
                       c.sinkToggleOsd != nullptr && nowToggle - c.sinkLastToggleMs > 300.0) {
                c.sinkLastToggleMs = nowToggle;
                VLOGI("VR 输入：%s 侧握+扳机 → 控制条开关（指着银幕）", handName[h]);
                env->CallVoidMethod(c.inputSink, c.sinkToggleOsd);
                clearJavaException(env, "输入回调 onToggleOsd");
            }
            c.sinkLastTrigger[h] = c.triggerDown[h];
            /*
             * ⑥ 光柱在大银幕上（网页模式）→ 回推"悬停"坐标（父亲 2026-10-13：手柄当鼠标）。
             *
             * 只在这一路发（银幕上放着网页、且光柱落在银幕矩形内），所以天然限制在大屏幕上，
             * 海报墙与控制条那两路不受影响。网页收到 mousemove 才会像真鼠标那样浮出菜单。
             */
            if (onScreen && c.screenShowsWeb.load() && c.sinkWebHover != nullptr) {
                const ScreenPlacement &spH = frontScreen(c);
                const float hx = (vu / spH.width + 0.5f) * kPanelPxW;
                const float hy = (0.5f - vv / (spH.width * 9.f / 16.f)) * kPanelPxH;
                const bool hoverMoved = fabsf(hx - c.sinkWebHoverX[h]) > 4.f ||
                                        fabsf(hy - c.sinkWebHoverY[h]) > 4.f;
                c.sinkWebHoverOn[h] = true;
                if (hoverMoved && nowToggle - c.sinkWebHoverAt[h] > 60.0) {
                    c.sinkWebHoverAt[h] = nowToggle;
                    c.sinkWebHoverX[h] = hx;
                    c.sinkWebHoverY[h] = hy;
                    env->CallVoidMethod(c.inputSink, c.sinkWebHover, hx, hy);
                    clearJavaException(env, "输入回调 onWebHover（网页悬停）");
                }
            } else if (c.sinkWebHoverOn[h] && c.sinkWebHover != nullptr) {
                /*
                 * ⑦ 光柱离开大银幕（2026-10-15 父亲提：网页播放时控制条不收起来）。
                 *
                 * 原来只在上面的分支里发悬停坐标，光柱一旦移开就什么都不发 ——
                 * 网页那边以为鼠标还停在画面上，播放器控制条一直挂着。
                 * 这里补一条"移出"：用负坐标当哨兵，界面侧据此发 ACTION_HOVER_EXIT。
                 */
                c.sinkWebHoverOn[h] = false;
                env->CallVoidMethod(c.inputSink, c.sinkWebHover, -1.f, -1.f);
                clearJavaException(env, "输入回调 onWebHover（离开银幕）");
            }
        }

        /*
         * ⑤ 摇杆 → 界面层（父亲 2026-10-07：光柱指着屏幕时拨摇杆没反应）。
         *
         * 原来摇杆只在"光柱落在菜单"和"光柱落在海报墙"两路推出去，指着屏幕这一路
         * 根本没有推送 —— 播放页的左右快进快退（stickSeek）因此永远收不到摇杆。
         * 这一段的位置天然是"既不在菜单、也不在海报墙"，正好补上这一路。
         * 坐标传 0：播放页只用摇杆量；面板滚动在 Java 侧另有 panelPointerOnPanel 把关。
         */
        /*
         * ⑤ 摇杆 → 界面层。
         *
         * 两种情形走这一路：
         *  · 播放中（Emby 片子）：坐标传 0，播放页只用摇杆量（左右快进快退）；
         *  · 银幕上放网页（父亲 2026-10-13）：坐标传**网页像素落点**，
         *    界面层据此滚网页（WebPageHub.scroll 要坐标才认）。
         */
        {
            float sT = 0.f, su = 0.f, sv = 0.f, swx = 0.f, swy = 0.f, swz = 0.f;
            const bool onScreenStick = rayHitsPlacement(c.aimPose[h], frontScreen(c), &sT, &su,
                                                        &sv, &swx, &swy, &swz);
            const bool webScroll = onScreenStick && c.screenShowsWeb.load();
            /*
             * 父亲 2026-10-16 实测：光点没对着银幕时推摇杆也会快进快退。
             * 网页那条路本来就要求光点打中银幕（webScroll 自带 onScreenStick），
             * 播放中这条路原来只看"有没有在播"，没看光点在哪儿 —— 补上。
             */
            if ((webScroll || (c.videoActive.load() && onScreenStick)) &&
                !c.menuVisible.load()) {
                float pxStick = 0.f, pyStick = 0.f;
                if (webScroll) {
                    const ScreenPlacement &sp = frontScreen(c);
                    pxStick = (su / sp.width + 0.5f) * kPanelPxW;
                    pyStick = (0.5f - sv / (sp.width * 9.f / 16.f)) * kPanelPxH;
                }
                const float sxScreen = c.thumbstick[h].x;
                const float syScreen = c.thumbstick[h].y;
                if (fabsf(sxScreen) > kStickDeadzone || fabsf(syScreen) > kStickDeadzone) {
                    if (t - c.sinkStickAt[h] >= kStickStateMs) {
                        c.sinkStickAt[h] = t;
                        c.sinkStickPushed[h] = true;
                        if (webScroll && c.sinkWebStick != nullptr) {
                            env->CallVoidMethod(c.inputSink, c.sinkWebStick, pxStick, pyStick,
                                                sxScreen, syScreen);
                            clearJavaException(env, "输入回调 onWebStick（网页）");
                        } else if (c.sinkStick != nullptr) {
                            env->CallVoidMethod(c.inputSink, c.sinkStick, pxStick, pyStick,
                                                sxScreen, syScreen);
                            clearJavaException(env, "输入回调 onStick（画面分支）");
                        }
                    }
                } else if (c.sinkStickPushed[h]) {
                    // 回中补一帧零值：界面侧据此清"已触发"状态（快进快退要回中才能再触发）
                    c.sinkStickPushed[h] = false;
                    c.sinkStickAt[h] = 0.0;
                    if (webScroll && c.sinkWebStick != nullptr) {
                        env->CallVoidMethod(c.inputSink, c.sinkWebStick, pxStick, pyStick,
                                            0.f, 0.f);
                        clearJavaException(env, "输入回调 onWebStick（回中）");
                    } else if (c.sinkStick != nullptr) {
                        env->CallVoidMethod(c.inputSink, c.sinkStick, pxStick, pyStick, 0.f, 0.f);
                        clearJavaException(env, "输入回调 onStick（画面分支 · 回中）");
                    }
                }
            }
        }
    }
}

/** 处理会话事件：READY→Begin，STOPPING→End，EXITING/LOSS_PENDING→退出 */
void pumpEvents(VrContext &c) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (api.PollEvent(c.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            /*
             * 参考空间变更 = 重新居中。运行时会连发一串（实测 2026-10-29 凌晨每秒数次），
             * 每次处理都会把锚点搬到当前头位、累计走动清零 —— 父亲往前走时累计值永远是 0，
             * 地形补偿算不出位移，脚下地面不跟着抬，人就悬在半空。
             * 只认一秒半内的第一次，后面的连发丢掉。
             */
            const auto nowMs = (long long) std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            static long long lastMs = 0;
            if (nowMs - lastMs > 1500) {
                lastMs = nowMs;
                gRecenterEvent.store(1);
                VLOGI("系统重新居中（参考空间变更事件）");
            }
            continue;
        }
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto *sc = reinterpret_cast<XrEventDataSessionStateChanged *>(&ev);
            c.state = sc->state;
            VLOGI("会话状态 → %d", (int) sc->state);
            switch (sc->state) {
                case XR_SESSION_STATE_READY: {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    if (XR_SUCCEEDED(api.BeginSession(c.session, &bi))) {
                        c.sessionRunning = true;
                        VLOGI("会话已开始（立体渲染）");
                    } else {
                        LOGE("xrBeginSession 失败");
                    }
                    break;
                }
                case XR_SESSION_STATE_STOPPING:
                    c.sessionRunning = false;
                    api.EndSession(c.session);
                    break;
                case XR_SESSION_STATE_EXITING:
                case XR_SESSION_STATE_LOSS_PENDING:
                    gRequestStop = true;
                    break;
                default:
                    break;
            }
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

/* drawCinema 在后面定义，这里先用一声明（影厅图层要在它前面调用） */
void drawCinema(const Mat4 &proj, const Mat4 &view, const XrVector3f &eyePos);

/** 拆掉影厅图层的交换链（改渲染比例时重建用） */
void destroyCinemaSwapchains(VrContext &c) {
    for (size_t i = 0; i < c.cinemaEyes.size(); i++) {
        EyeSwapchain &ce = c.cinemaEyes[i];
        for (uint32_t k = 0; k < ce.fbos.size(); k++) {
            if (ce.fbos[k]) glDeleteFramebuffers(1, &ce.fbos[k]);
        }
        for (uint32_t k = 0; k < ce.depthRbos.size(); k++) {
            if (ce.depthRbos[k]) glDeleteRenderbuffers(1, &ce.depthRbos[k]);
        }
        ce.fbos.clear();
        ce.depthRbos.clear();
        if (ce.handle != XR_NULL_HANDLE) {
            api.DestroySwapchain(ce.handle);
            ce.handle = XR_NULL_HANDLE;
        }
    }
    c.cinemaEyesOk = false;
    c.cinemaScaleUsed = 0.f;
}

/** 建影厅图层的交换链（分辨率按 scale 缩一点：影厅是暗场，省下来的 GPU 留给正片） */
bool createCinemaSwapchains(VrContext &c, float scale) {
    if (c.cinemaEyesOk && fabsf(c.cinemaScaleUsed - scale) < 0.001f) return true;
    if (c.cinemaEyesOk) destroyCinemaSwapchains(c);
    c.cinemaScaleUsed = scale;
    c.cinemaEyes.clear();
    c.cinemaEyes.resize(c.eyes.size());
    for (size_t i = 0; i < c.eyes.size(); i++) {
        EyeSwapchain &ce = c.cinemaEyes[i];
        ce.width = (int32_t) fmaxf(64.f, (float) c.eyes[i].width * scale);
        ce.height = (int32_t) fmaxf(64.f, (float) c.eyes[i].height * scale);
        XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sci.arraySize = 1;
        sci.mipCount = 1;
        sci.faceCount = 1;
        sci.format = c.eyeFormat;
        sci.width = ce.width;
        sci.height = ce.height;
        sci.sampleCount = 1;
        sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        if (XR_FAILED(api.CreateSwapchain(c.session, &sci, &ce.handle))) {
            LOGE("影厅交换链创建失败（眼 %zu）", i);
            return false;
        }
        uint32_t imgCount = 0;
        api.EnumerateSwapchainImages(ce.handle, 0, &imgCount, nullptr);
        ce.images.resize(imgCount, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
        if (XR_FAILED(api.EnumerateSwapchainImages(
                ce.handle, imgCount, &imgCount,
                reinterpret_cast<XrSwapchainImageBaseHeader *>(ce.images.data())))) {
            return false;
        }
        ce.fbos.resize(imgCount, 0);
        ce.depthRbos.assign(imgCount, 0);
        for (uint32_t k = 0; k < imgCount; k++) {
            glGenFramebuffers(1, &ce.fbos[k]);
            glBindFramebuffer(GL_FRAMEBUFFER, ce.fbos[k]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                   static_cast<GLuint>(ce.images[k].image), 0);
            glGenRenderbuffers(1, &ce.depthRbos[k]);
            glBindRenderbuffer(GL_RENDERBUFFER, ce.depthRbos[k]);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, ce.width, ce.height);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                                      ce.depthRbos[k]);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                LOGE("影厅 FBO 不完整（眼 %zu 图 %u）", i, k);
                return false;
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        VLOGI("影厅图层交换链：眼 %zu %dx%d（%u 张图）", i, ce.width, ce.height, imgCount);
    }
    c.cinemaEyesOk = true;
    return true;
}

/** 把影厅画进影厅图层（一只眼一张） */
bool renderCinemaEye(VrContext &c, int i, const XrView &view) {
    if (i < 0 || i >= (int) c.cinemaEyes.size()) return false;
    EyeSwapchain &ce = c.cinemaEyes[i];
    uint32_t imageIndex = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    const XrResult ar = api.AcquireSwapchainImage(ce.handle, &ai, &imageIndex);
    if (XR_FAILED(ar)) {
        static int acqFail = 0;
        if (acqFail++ < 3) LOGE("影厅图层取图失败：%d", (int) ar);
        return false;
    }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    /*
     * 这一层**无限等**：它不是关键路径（影厅画面晚一帧没人看得出来），
     * 超时后按规范那张图仍是 acquired、不能写也不能 release，索性等到底。
     */
    wi.timeout = XR_INFINITE_DURATION;
    const XrResult wr = api.WaitSwapchainImage(ce.handle, &wi);
    if (XR_FAILED(wr)) {
        static int waitFail = 0;
        if (waitFail++ < 3) LOGE("影厅图层等图失败：%d", (int) wr);
        XrSwapchainImageReleaseInfo fri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        api.ReleaseSwapchainImage(ce.handle, &fri);
        return false;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, ce.fbos[imageIndex]);
    glViewport(0, 0, ce.width, ce.height);
    /* 透明底：影厅没盖到的地方（理论上没有）也不该糊住下面 */
    glClearColor(0.f, 0.f, 0.f, 0.f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    const Mat4 proj = perspectiveFromFov(view.fov, 0.05f, 100.f);
    const Mat4 view4 = viewMatrixFromPose(view.pose);
    /*
     * 这里**必须无条件画**（2026-10-10 19:31 抓到的真凶）：
     * 上一版把"独立层模式下不画"的判断条件误插进了这个函数 —— 结果影厅图层
     * 每帧都被清空成透明，父亲那边就是"影厅环境又不见了"。
     * 那句判断只属于 renderEye（主投影层那边）。
     */
    drawCinema(proj, view4, view.pose.position);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    return XR_SUCCEEDED(api.ReleaseSwapchainImage(ce.handle, &ri));
}


/*
 * ==================== 银幕灯光联动（父亲 2026-10-10「把灯光也要加进去」） ====================
 *
 * 影厅里唯一的光源就是那块银幕 —— 所以银幕演什么，厅里就被照成什么颜色：
 * 爆炸场面偏橙、雪景偏冷白、黑场时厅里几乎全黑（只剩顶灯余光）。
 *
 * 做法（花钱最少的那条）：把这个视频帧缩到 16×16 画进一张小 FBO，readPixels 取回来
 * 算平均色与亮度，再指数平滑一下喂给影厅着色器。16×16 的绘制 + 回读，每 4 帧一次，
 * 开销可以忽略；比"在片源里插探针"稳得多，也不用改播放器。
 */
GLuint gLightFbo = 0;
GLuint gLightTex = 0;
int gLightTick = 0;
/** 影厅里的实际亮度（0~1，日志与调参用） */
std::atomic<float> gCinemaLuma{0.f};

void updateScreenLightFromVideo(VrContext &c) {
    const int N = 16;
    const bool hasVideo = c.videoTex != 0 && c.videoActive.load() && c.videoHasFrame.load();

    if (!hasVideo) {
        /* 没画面（空闲/等待中）：灯慢慢暗下去，留一点顶灯余光，别让厅里全黑 */
        const float k = 0.12f;
        gScreenTintR.store(gScreenTintR.load() + (0.55f - gScreenTintR.load()) * k);
        gScreenTintG.store(gScreenTintG.load() + (0.58f - gScreenTintG.load()) * k);
        gScreenTintB.store(gScreenTintB.load() + (0.70f - gScreenTintB.load()) * k);
        gCinemaGlow.store(gCinemaGlow.load() + (0.28f - gCinemaGlow.load()) * k);
        gCinemaLuma.store(gCinemaLuma.load() * (1.f - k));
        return;
    }
    /*
     * 读回 16×16 会强制整条 GL 流水线排空（同步等待），代价与读 1MB 一样 ——
     * 而它只喂影院底光的亮度/色调，后面还有一阶平滑，晚两三帧完全无感。
     * 所以这里放宽到每 12 帧一次，把排空次数压到原来的三分之一。
     */
    if ((gLightTick++ % 12) != 0) return;

    if (gLightFbo == 0) {
        glGenFramebuffers(1, &gLightFbo);
        glGenTextures(1, &gLightTex);
        glBindTexture(GL_TEXTURE_2D, gLightTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, N, N, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER, gLightFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               gLightTex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            LOGE("灯光采样 FBO 建不起来，灯光联动关掉");
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &gLightFbo);
            gLightFbo = 0;
            return;
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, gLightFbo);
    glViewport(0, 0, N, N);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glClearColor(0.f, 0.f, 0.f, 1.f);

    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(c.program);
    Mat4 id = identity();
    glUniformMatrix4fv(c.mvpLoc, 1, GL_FALSE, id.m);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, c.videoTex);
    doviProbeShared();
    if (c.texLoc >= 0) glUniform1i(c.texLoc, 0);
    if (c.useTexLoc >= 0) glUniform1i(c.useTexLoc, 1);
    if (c.circleLoc >= 0) glUniform1i(c.circleLoc, 0);
    if (c.expandLoc >= 0) glUniform1i(c.expandLoc, 0);
    if (c.downLoc >= 0) glUniform1i(c.downLoc, 0);
    if (c.testPatternLoc >= 0) glUniform1i(c.testPatternLoc, 0);
    if (c.rawVideoLoc >= 0) glUniform1i(c.rawVideoLoc, gRawVideo.load() != 0 ? 1 : 0);
    /*
     * 杜比还原参数（2026-11-13）：只在开关打开、且内核已经交出参数时才上传；
     * 否则 uDvReshape 保持 0，着色器走原来的路，画面与现在完全一致。
     */
    if (c.dvReshapeLoc >= 0 && c.dvParamsLoc >= 0) {
        /*
         * 判据与真正上色的那处（videoLayerPass）一致。
         *
         * 这里原本还要求内核导出的 g_doviReady —— 那是内核解析完参数的信号；
         * 自管解码不走内核，这个信号永远不置位，于是日志一直显示"生效=0"，
         * 与实际画面不符（2026-11-21 查）。
         */
        /*
         * 生效 = 开关 + 数据流 + 有一套可用参数。
         * 参数来源有二：按帧表（主）或文件（兜底）；表命中时 g_doviFlat 已指向表数据，
         * 所以这里不能再要求 gDvFileValid —— 否则重建瞬间文件被删就掉还原（偏色闪一下）。
         */
        const bool dvOn = gDvRendererReshape.load() != 0 && gDvStreamActive.load() != 0 &&
                          g_doviFlat != nullptr && g_doviFlat[0] >= 0.5f && g_doviFlat[0] < 2.5f;
        /*
         * 只在状态变化时打一行，报告五项条件各自的值。
         * 画面偏紫但看不出为什么时，这一行直接说明是哪一项没满足（每帧打印会影响帧率）。
         */
        {
            static int lastDvOn = -1;
            const int nowDvOn = dvOn ? 1 : 0;
            if (nowDvOn != lastDvOn) {
                lastDvOn = nowDvOn;
                LOGI_RAW("还原状态：生效=%d（开关=%d 数据流=%d 表项=%d 文件=%d 参数=%d）",
                         nowDvOn, gDvRendererReshape.load(), gDvStreamActive.load(),
                         gDvPtsCount, gDvFileValid ? 1 : 0, g_doviFlat ? 1 : 0);
            }
        }
        /*
         * 本帧取不到参数时**什么都不改**（豆豆 2026-11-21）：
         * GL 的 uniform 是持久的，不设置它就还是上一次上色用的值。
         * 这样"参数暂时没有"的任何窗口都不会把还原关掉、让画面变紫。
         * 代价：换片没清干净时会把上一部片的参数一直用下去 —— 所以换片流程必须
         * 显式清 streamActive + flat + hasLastGood（见 stopPlaybackInternal 的配套）。
         */
        /*
         * 只读参数、不写 uniform。
         *
         * `c.dvReshapeLoc` 与 renderQuadLayer 的 `u.dvReshape` 是**同一套 program 的同一个 uniform**
         * （9902 把 quadU.dvReshape 赋给 dvReshapeLoc）。这一段没有 videoLayerPass 门，
         * 一旦写就可能把 renderQuadLayer 刚设好的 0 改成 1，面板/海报墙随之沿用杜比还原分支 ——
         * 这正是"有时偏、有时不偏"的第二个来源。写这个 uniform 只允许 renderQuadLayer 一处做
         * （豆豆 2026-11-21 复核结论）。
         */
    }
    if (c.brightLoc >= 0) glUniform1f(c.brightLoc, 0.f);
    if (c.contrastLoc >= 0) glUniform1f(c.contrastLoc, 1.f);
    if (c.satLoc >= 0) glUniform1f(c.satLoc, 1.f);
    if (c.sharpenLoc >= 0) glUniform1f(c.sharpenLoc, 0.f);
    if (c.tempLoc >= 0) glUniform1f(c.tempLoc, 0.f);
    if (c.jitterLoc >= 0) glUniform1f(c.jitterLoc, 0.f);
    glUniform4f(c.colorLoc, 1.f, 1.f, 1.f, 1.f);
    glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *) 0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          (void *) (3 * sizeof(float)));
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);

    unsigned char px[N * N * 4];
    glReadPixels(0, 0, N, N, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    float sr = 0.f, sg = 0.f, sb = 0.f;
    for (int i = 0; i < N * N; i++) {
        sr += (float) px[i * 4 + 0];
        sg += (float) px[i * 4 + 1];
        sb += (float) px[i * 4 + 2];
    }
    const float inv = 1.f / (float) (N * N * 255);
    sr *= inv;
    sg *= inv;
    sb *= inv;
    /* 亮度用 Rec.709 加权（和人眼感受一致） */
    const float luma = 0.2126f * sr + 0.7152f * sg + 0.0722f * sb;
    /* 颜色归一化成"色相"：暗场不要被噪声带偏，亮度单独走 glow */
    const float mx = fmaxf(sr, fmaxf(sg, sb));
    float tr = 1.f, tg = 1.f, tb = 1.f;
    if (mx > 0.02f) {
        tr = sr / mx;
        tg = sg / mx;
        tb = sb / mx;
    }
    /* 平滑（0.18）：灯别跟着画面闪，一帧一变的灯会晃眼 */
    const float k = 0.18f;
    gScreenTintR.store(gScreenTintR.load() + (tr - gScreenTintR.load()) * k);
    gScreenTintG.store(gScreenTintG.load() + (tg - gScreenTintG.load()) * k);
    gScreenTintB.store(gScreenTintB.load() + (tb - gScreenTintB.load()) * k);
    const float wantGlow = fminf(3.0f, 0.30f + luma * 3.2f);
    gCinemaGlow.store(gCinemaGlow.load() + (wantGlow - gCinemaGlow.load()) * k);
    gCinemaLuma.store(gCinemaLuma.load() + (luma - gCinemaLuma.load()) * k);

    /* 每 5 秒一行体检：父亲戴着时读这一行就能报"灯太亮/太暗/偏色" */
    static double lastLightLog = 0.0;
    if (nowMs() - lastLightLog > 5000.0) {
        lastLightLog = nowMs();
        VLOGI("影厅灯光：画面亮度 %.2f → 光强 %.2f · 色调 (%.2f,%.2f,%.2f) · 环境光 %.2f · 座位 %d",
             (double) gCinemaLuma.load(), (double) gCinemaGlow.load(),
             (double) gScreenTintR.load(), (double) gScreenTintG.load(),
             (double) gScreenTintB.load(), (double) gEnvStrength.load(), gSeat.load());
    }
}

bool renderEye(VrContext &c, int eyeIndex, const XrView &view) {
    /* 银幕灯光联动（只算一次，两只眼共用）：把当前画面采成 16×16 喂给影厅光照 */
    if (eyeIndex == 0) updateScreenLightFromVideo(c);
    EyeSwapchain &eye = c.eyes[eyeIndex];
    uint32_t imageIndex = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    const XrResult ar = api.AcquireSwapchainImage(eye.handle, &ai, &imageIndex);
    if (XR_FAILED(ar)) {
        LOGE("取图失败（眼 %d）：%d", eyeIndex, (int) ar);
        return false;
    }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    /*
     * 原来写的是无限等待（父亲 2026-10-08 定案）：
     * 系统合成器没准备好这块图时，渲染线程就卡在这里等，一卡就 10~30ms，
     * 帧率从 72 掉到 50，头一转动就抖。
     * 改成 4ms（一帧预算的三分之一）：超时跳过这一帧的图层提交，场景照常跑。
     */
    wi.timeout = (XrDuration) (gSwapWaitTimeoutMs.load() * 1000000);
    const auto eyeWaitT0 = std::chrono::steady_clock::now();
    XrResult wr = api.WaitSwapchainImage(eye.handle, &wi);
    /*
     * 眼缓冲这条等待**有和视频层一模一样的 bug**（2026-10-09 一起修）：
     * `XR_TIMEOUT_EXPIRED` 是正值，`XR_FAILED()` 判不出来 → 超时被当成成功，
     * 于是往一张还没拿到所有权的图里画。
     *
     * 这一条比视频层更值得怀疑：眼缓冲就是**投影层**，覆盖整个视野 ——
     * 与父亲描述的"黑纹贯穿整个 VR 空间"吻合。规范要求超时后这张图仍处于
     * acquired 状态，不能写、不能 release，只能继续等同一张图。
     */
    if (wr == XR_TIMEOUT_EXPIRED) {
        gEyeWaitTimeout.fetch_add(1);
        wi.timeout = XR_INFINITE_DURATION;
        wr = api.WaitSwapchainImage(eye.handle, &wi);
    }
    gSwapWaitMs += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - eyeWaitT0).count();
    if (XR_FAILED(wr)) {
        gEyeSkipCount.fetch_add(1);
        gSwapWaitError.fetch_add(1);
        LOGE("等图失败（眼 %d）：%d", eyeIndex, (int) wr);
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        api.ReleaseSwapchainImage(eye.handle, &ri);
        return false;
    }
    gSwapWaitOk.fetch_add(1);

    if (imageIndex >= eye.fbos.size() || eye.fbos[imageIndex] == 0) {
        LOGE("FBO 下标越界（眼 %d，index=%u，共 %zu）", eyeIndex, imageIndex, eye.fbos.size());
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        api.ReleaseSwapchainImage(eye.handle, &ri);
        return false;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, eye.fbos[imageIndex]);
    glViewport(0, 0, eye.width, eye.height);
    /*
     * 每眼渲染开头读一次杜比参数（2026-11-13）。放在这里而不是只放视频层绘制里，
     * 是因为那条路径在某些状态下不跑（面板遮挡、起播瞬间），参数就永远读不到。
     */
    doviProbeShared();
    /*
     * 背景透明（alpha 0）：视频走独立图层之后，我们这一层必须让出银幕那块位置，
     * 不然整幅清屏色会把系统合成的视频盖住（配合投影层的源透明度标志）。
     */
    glClearColor(0.f, 0.f, 0.f, 0.f);
    /* 每帧统一刷一次画面调整（亮度/对比度/饱和度，视频与界面一起变）*/
    glUseProgram(c.program);
    if (c.brightLoc >= 0) glUniform1f(c.brightLoc, c.brightness.load());
    if (c.contrastLoc >= 0) glUniform1f(c.contrastLoc, c.contrast.load());
    if (c.satLoc >= 0) glUniform1f(c.satLoc, c.saturation.load());
    if (c.sharpenLoc >= 0) glUniform1f(c.sharpenLoc, c.sharpen.load());
    if (c.tempLoc >= 0) glUniform1f(c.tempLoc, c.temperature.load());
    if (c.texelLoc >= 0) glUniform2f(c.texelLoc, c.texelX.load(), c.texelY.load());
    /* 抖动种子每帧换一个：固定图案会被看成一层噪点纹理，随机的才是杂讯 */
    if (c.jitterLoc >= 0) {
        static uint32_t jitterTick = 0;
        glUniform1f(c.jitterLoc, (float) (jitterTick++ % 64u) * 1.7f);
    }
    /*
     * 影院独立成层后，眼缓冲里只剩光柱与光点；深度附件只有 drawCinema 会碰，
     * 那一支不通时清它是纯浪费（2290×2400×2 眼每帧一遍）。
     */
    const bool cinemaInEye = (!c.cinemaEyesOk || gCinemaLayerMode.load() == 0);
    if (cinemaInEye) {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    } else {
        glClear(GL_COLOR_BUFFER_BIT);
    }

    const Mat4 proj = perspectiveFromFov(view.fov, 0.05f, 100.f);
    const Mat4 view4 = viewMatrixFromPose(view.pose);
    /*
     * 影厅先画（父亲 2026-10-10）：开深度、画完立刻关掉 —— 后面的银幕/海报墙/控制条/弹幕
     * 还是原来的图层顺序，一层层叠上去，不受影厅遮挡影响。
     */
    /* 独立层模式下影厅不画在这里（画在下面那层），否则会糊住面板 */
    if (cinemaInEye) {
        drawCinema(proj, view4, view.pose.position);
    }
    if (c.program != 0 && c.mvpLoc >= 0) {
        /*
         * 一块屏：摆位 → 位置/朝向/尺寸，贴 tex（tex = 0 就画底色）。
         *
         * 播放画面与海报墙走同一条绘制路径，只有摆位不同 —— 2026-10-05 父亲要求
         * 「海报墙与播放屏分开」：以前是同一块屏来回换贴图，播放一开海报墙就被顶掉。
         */
        auto drawScreen = [&](const ScreenPlacement &place, unsigned tex, bool isVideo = false,
                              bool webCrop = false) {
            const Mat4 mvp = multiply(multiply(proj, view4), placementModel(place));
            glUseProgram(c.program);
            /*
             * 采样窗口：网页在大银幕上（webCrop）时只采"视频画面"那一块 —— 网页播放器留的
             * 黑边不带上银幕，视频正好铺满（父亲 2026-10-15）。其余情况采整张。
             */
            if (c.uvScaleLoc >= 0) {
                glUniform2f(c.uvScaleLoc, webCrop ? gWebUvW.load() : 1.f,
                            webCrop ? gWebUvH.load() : 1.f);
            }
            if (c.uvBiasLoc >= 0) {
                glUniform2f(c.uvBiasLoc, webCrop ? gWebUvX.load() : 0.f,
                            webCrop ? gWebUvY.load() : 0.f);
            }
            /* 这一路永远不用测试图（2026-10-09 诊断开关，只在视频独立层开） */
            if (c.testPatternLoc >= 0) glUniform1i(c.testPatternLoc, 0);
            if (gNoPostfx.load() != 0) {
                if (c.brightLoc >= 0) glUniform1f(c.brightLoc, 0.f);
                if (c.contrastLoc >= 0) glUniform1f(c.contrastLoc, 1.f);
                if (c.satLoc >= 0) glUniform1f(c.satLoc, 1.f);
                if (c.sharpenLoc >= 0) glUniform1f(c.sharpenLoc, 0.f);
                if (c.tempLoc >= 0) glUniform1f(c.tempLoc, 0.f);
            }
            glUniformMatrix4fv(c.mvpLoc, 1, GL_FALSE, mvp.m);
            if (c.circleLoc >= 0) glUniform1i(c.circleLoc, 0);   // 屏是方的，不做圆形裁剪
            /*
             * 三块屏统一规矩：**只有这块纹理自己拿到过帧，才贴它**；没有帧就画底色。
             * 不这么做的后果（见 panelHasFrame 的注释）：显卡会把另一张外部纹理的画面
             * 借过来 —— 上一轮是控制条贴上视频，这一轮是播放屏贴上控制条按钮。
             */
            if (tex != 0) {
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
                glUniform1i(c.texLoc, 0);
                glUniform1i(c.useTexLoc, 1);
                if (c.expandLoc >= 0) glUniform1i(c.expandLoc, 0);
                /* no_downsample：强制走单次纹理采样（2026-10-09 诊断开关） */
                if (c.downLoc >= 0) {
                    glUniform1i(c.downLoc, (isVideo && gNoDownsample.load() == 0) ? 1 : 0);
                }
                if (isVideo && c.screenStepLoc >= 0) {
                    /*
                     * 银幕上一个屏幕像素对应多大一块 UV —— 按投影的水平视角、银幕宽度、
                     * 银幕距离和渲染缓冲宽度算出来。缩得越狠这个步长越大，
                     * 4×4 平均覆盖的纹理范围也越大，正好抵消缩小带来的细节丢失。
                     */
                    const float fovH = 2.f * atanf(1.f / fmaxf(0.1f, proj.m[0]));
                    const float dist = fmaxf(0.5f, fabsf(place.cz));
                    const float px = place.width * (float) c.eyes[0].width /
                                     (2.f * dist * tanf(fovH * 0.5f));
                    const float step = 1.f / fmaxf(128.f, px);
                    glUniform2f(c.screenStepLoc, step, step);
                }
                glUniform4f(c.colorLoc, 1.f, 1.f, 1.f, 1.f);
            } else {
                glUniform1i(c.useTexLoc, 0);
                if (c.downLoc >= 0) glUniform1i(c.downLoc, 0);
                /*
                 * 空屏（没播片时那块"银幕"）：亮度拉到 0 时也要几乎看不见，
                 * 否则黑厅里会浮出一块灰板（父亲 2026-10-10：「要真全黑」）。
                 */
                const float blankK = 0.15f + 0.85f * gCinemaBright.load();
                glUniform4f(c.colorLoc, 0.018f * blankK, 0.019f * blankK, 0.022f * blankK, 1.f);
            }
            glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *) 0);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                                  (void *) (3 * sizeof(float)));
            glDrawArrays(GL_TRIANGLES, 0, 6);
            glDisableVertexAttribArray(0);
            glDisableVertexAttribArray(1);
        };

        /*
         * 一块**正对观影者**的透明覆盖层（弹幕层 / 片名 logo 用）。
         * 这两块都是平面正对着人，不需要偏航/仰角，单位四元数就够。
         */
        auto drawFlatOverlay = [&](GLuint tex, float cx, float cy, float cz,
                                   float w, float h) {
            XrPosef pose{};
            pose.position = {cx, cy, cz};
            pose.orientation = {0.f, 0.f, 0.f, 1.f};
            const Mat4 model = poseScaleModel(pose, w, h, 1.f);
            const Mat4 mvp = multiply(multiply(proj, view4), model);
            glUniformMatrix4fv(c.mvpLoc, 1, GL_FALSE, mvp.m);
            if (c.circleLoc >= 0) glUniform1i(c.circleLoc, 0);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
            glUniform1i(c.texLoc, 0);
            glUniform1i(c.useTexLoc, 1);
            if (c.expandLoc >= 0) glUniform1i(c.expandLoc, 0);
            if (c.downLoc >= 0) glUniform1i(c.downLoc, 0);
            glUniform4f(c.colorLoc, 1.f, 1.f, 1.f, 1.f);
            glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *) 0);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                                  (void *) (3 * sizeof(float)));
            glDrawArrays(GL_TRIANGLES, 0, 6);
            glDisableVertexAttribArray(0);
            glDisableVertexAttribArray(1);
        };

        // 前方银幕：播放时贴视频；没播时是一块空屏（暗色），空间里有"银幕"在
        const bool videoReady = c.videoActive.load() && c.videoTex != 0 && c.videoHasFrame.load();
        /*
         * 视频屏：交给独立图层时这里留空（背景是透明的），交给系统合成器去缩；
         * 独立层建不起来才退回老路 —— 画进我们自己的画面，带 4×4 降采样。
         */
        /*
         * 换片 / 首播的等待期（spinnerWanted）：这里也要留空。
         * 此刻弹幕层是「黑幕 + 转圈 + 片名提示」，而它压在这一层（投影层）下面 ——
         * 这里再画一块不透明的视频或黑，就把黑幕和提示全盖掉了（父亲 2026-10-07）。
         */
        if (c.videoLayer.submitted || c.spinnerWanted.load()) {
            // 留空：视频在黑幕下面那层，位置一致
        } else if (!c.blankLayer.submitted) {
            /*
             * 空屏层已提交时这里留空（2026-10-09）：那块暗色银幕改走独立层了，
             * 位置一致、层次稳在弹幕/海报墙/控制条/菜单下面；这里再画一份会把它们盖回去
             * （父亲实测：控制条菜单被黑屏遮挡，就是这个原因）。
             * 独立层没建起来（blankLayer 失败）时仍走老路，银幕不会整个消失。
             */
            /* 网页在大银幕上时显示网页面纹理；其次才是"网页全屏时的面板"；最后是影片 */
            const bool panelOnScreen2 = c.screenShowsPanel.load() && c.panelActive.load() &&
                                        c.panelHasFrame.load() && c.panelTex != 0;
            const bool webOnScreen2 = c.screenShowsWeb.load() && c.webTex != 0 &&
                                      c.webHasFrame.load();
            const GLuint screenTex =
                webOnScreen2 ? c.webTex
                             : (panelOnScreen2 ? c.panelTex : (videoReady ? c.videoTex : 0));
            drawScreen(frontScreen(c), screenTex, true, webOnScreen2);
        }

        /*
         * 图层体检（2026-10-06 晚加）：父亲报「弹幕和片名 logo 看不见」。
         * 每 3 秒打一行，一眼看出是"没出帧"还是"状态没开"。
         */
        {
            static double lastLayerLog = 0.0;
            if (nowMs() - lastLayerLog > 3000.0) {
                lastLayerLog = nowMs();
                VLOGI("图层体检：面板帧%d 视频帧%d 控制条帧%d/开%d 菜单帧%d/开%d 弹幕帧%d/开关%d logo帧%d/开关%d",
                     c.panelHasFrame.load() ? 1 : 0,
                     c.videoHasFrame.load() ? 1 : 0,
                     c.osdHasFrame.load() ? 1 : 0, c.osdVisible.load() ? 1 : 0,
                     c.menuHasFrame.load() ? 1 : 0, c.menuVisible.load() ? 1 : 0,
                     c.danmakuHasFrame.load() ? 1 : 0, c.danmakuVisible.load() ? 1 : 0,
                     c.logoHasFrame.load() ? 1 : 0, c.logoVisible.load() ? 1 : 0);
            }
        }

        // 海报墙：常驻左前方斜放；收起时不画，没出帧也先不画（不闪也不串）
        const bool panelReady = c.panelActive.load() && c.panelTex != 0 && c.panelHasFrame.load();
        /*
         * 海报墙走独立合成层（2026-10-09）：平时不再画进眼缓冲（否则被降采样糊掉），
         * 由系统合成器按纹理原始像素贴。仅当独立层建不出来（panelLayerOk 被永久关掉）
         * 才退回老路画进眼缓冲兜底，免得海报墙整个消失。
         */
        if (panelReady && c.panelShown.load() && !c.panelLayer.built &&
            (gLayerMask.load() & 8) != 0) {
            drawScreen(panelPlacement(c), c.panelTex);
        }

        // 起播 / 换片到第一帧之间：银幕上转圈，别留上一部的画面（父亲 2026-10-05 要求）
        // 换片时先让银幕空一拍，再出转圈 —— 父亲 2026-10-06："先清屏，再显示加载箭头"
        /*
         * 两种等待都画转圈：
         *  · videoActive 已开、第一帧还没到（起播中）；
         *  · 换片 / 首播的等待期 —— 这时 videoActive 是 false（银幕已清空），
         *    靠 Java 侧的 spinnerWanted 顶上（父亲 2026-10-07 实测：清空了但不转圈，
         *    就是因为这里只认 videoActive）。
         */
        /*
         * GL 版转圈**停用**（父亲 2026-10-07）：实测"开关一直开着、圈就是不出现"
         * （日志里 `银幕转圈 → 等第一帧` 持续数秒，银幕上却没有圈）。
         * 等待期的转圈改由弹幕层画布提供（Java 侧 drawLoadingSpinner）——
         * 那一层反复验证可见，而且黑幕、提示都在同一张画布上，层序自洽。
         * 代码保留，要回退时恢复这个 if 即可。
         */
        if (false && (c.videoActive.load() || c.spinnerWanted.load()) && !videoReady &&
            nowMs() - c.videoActiveAtMs > 250.0) {
            drawSpinner(c, proj, view4);
        }

        /*
         * 控制条（近场小面板，2026-10-05）：贴在观影者正前方偏下、上仰一点，
         * 与主画面同一套着色器与属性布局，只是换一张纹理、换一个模型矩阵。
         */
        /*
         * 控制条：独立层提交成功时这里留空（2026-10-09）——面板已按原始像素交给
         * 系统合成器，这里再画一份等于又画进眼缓冲、被降采样糊一次。
         * **独立层没建起来时仍走这条老路**：上一版把这段删掉，层一出问题控制条
         * 就整个消失（父亲实测），不再重犯。
         */
        if (!c.osdLayer.submitted && (gLayerMask.load() & 16) != 0 &&
            c.osdVisible.load() && c.osdTex != 0 && c.osdHasFrame.load()) {
            /*
             * 只给控制条开 alpha 混合（父亲 2026-10-06：「叠了两层，下层没有倒圆角」）：
             * Java 侧把控制条窗口背景清成透明，圆角外 alpha=0，这里混合后透出影院背景。
             * 上一版把这个 enable 放在全局，结果视频层也被混合成半透明 ——
             * 父亲随即报「视频屏幕像蒙了一层纱」，所以改成只在控制条这一段开。
             */
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            const float th = kOsdTiltDeg * 3.14159265358979f / 180.f;
            XrPosef osdPose{};
            /*
             * 控制条的高度必须与命中侧同源（2026-10-28 父亲实测）。
             *
             * 命中侧（nativeGetOsdPlace）一直按 gOsdCenterY.load() + 眼高 算，渲染这两处却只用
             * gOsdCenterY.load() —— 站着按圆圈把眼高抬起来之后，可点的范围升上去了、画出来的控制条
             * 还留在原处，于是"光点穿过控制条不亮，往上挪一点才亮"。
             */
            osdPose.position = {0.f, gOsdCenterY.load() + panelLift(), -kOsdDistance};
            osdPose.orientation = {sinf(th * 0.5f), 0.f, 0.f, cosf(th * 0.5f)};
            const Mat4 osdModel = poseScaleModel(osdPose, kOsdWidth, kOsdHeight, 1.f);
            const Mat4 osdMvp = multiply(multiply(proj, view4), osdModel);
            glUniformMatrix4fv(c.mvpLoc, 1, GL_FALSE, osdMvp.m);
            if (c.circleLoc >= 0) glUniform1i(c.circleLoc, 0);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, c.osdTex);
            glUniform1i(c.texLoc, 0);
            glUniform1i(c.useTexLoc, 1);
            if (c.expandLoc >= 0) glUniform1i(c.expandLoc, 0);   // 控制条按全范围画，不拉
            if (c.downLoc >= 0) glUniform1i(c.downLoc, 0);       // 控制条不做降采样
            glUniform4f(c.colorLoc, 1.f, 1.f, 1.f, 1.f);
            glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *) 0);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                                  (void *) (3 * sizeof(float)));
            glDrawArrays(GL_TRIANGLES, 0, 6);
            glDisableVertexAttribArray(0);
            glDisableVertexAttribArray(1);
            glDisable(GL_BLEND);
        }

        /*
         * 展开菜单（2026-10-06 父亲定）：与控制条同一套画法，只是一块更大的透明面板，
         * 架在控制条正上方。卡片画在面板哪儿由 Java 侧决定（两面板等宽，坐标直接对齐）。
         */
        /*
         * 片名 logo 的 GL 场景绘制已删（2026-10-07 00:55）：
         * 它和视频层里那份叠加，父亲实测「肉眼可见至少两层 logo」。
         * logo 现在只画在视频层的合成图里（renderQuadLayer 的 videoLayerPass 分支）。
         */

        /* 菜单同上（2026-10-09）：独立层提交成功就留空，没建起来仍走这条老路 */
        if (!c.menuLayer.submitted && (gLayerMask.load() & 32) != 0 &&
            c.menuVisible.load() && c.menuTex != 0 && c.menuHasFrame.load()) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            const float mth = kMenuTiltDeg * 3.14159265358979f / 180.f;
            float mcx, mcy, mcz, mnx, mny, mnz, mux, muy, muz, mvx, mvy, mvz;
            menuBasis(&mcx, &mcy, &mcz, &mnx, &mny, &mnz, &mux, &muy, &muz, &mvx, &mvy, &mvz);
            XrPosef menuPose{};
            menuPose.position = {mcx, mcy, mcz};
            menuPose.orientation = {sinf(mth * 0.5f), 0.f, 0.f, cosf(mth * 0.5f)};
            const Mat4 menuModel = poseScaleModel(menuPose, kMenuWidth, kMenuHeight, 1.f);
            const Mat4 menuMvp = multiply(multiply(proj, view4), menuModel);
            glUniformMatrix4fv(c.mvpLoc, 1, GL_FALSE, menuMvp.m);
            if (c.circleLoc >= 0) glUniform1i(c.circleLoc, 0);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, c.menuTex);
            glUniform1i(c.texLoc, 0);
            glUniform1i(c.useTexLoc, 1);
            if (c.expandLoc >= 0) glUniform1i(c.expandLoc, 0);
            if (c.downLoc >= 0) glUniform1i(c.downLoc, 0);
            glUniform4f(c.colorLoc, 1.f, 1.f, 1.f, 1.f);
            glBindBuffer(GL_ARRAY_BUFFER, c.vbo);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *) 0);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                                  (void *) (3 * sizeof(float)));
            glDrawArrays(GL_TRIANGLES, 0, 6);
            glDisableVertexAttribArray(0);
            glDisableVertexAttribArray(1);
            glDisable(GL_BLEND);
        }
    }

    /*
     * 手柄射线 + 光点 —— 按官方 PICO Native OpenXR SDK 的做法来（不再靠试）：
     *
     *   · 指向：aim 姿态把本地 -Z 旋转出来（SampleCollisionDetector.cpp）
     *   · 长度：射线打到面板就用命中距离；没打到用官方默认的 100m
     *     （AndroidOpenXrProgram::HandleCollisionDetection 里 distance = 100.0f）
     *   · 形状：圆锥（TruncatedCone::GenerateRayMeshAtDefaultRadius）
     *     缩放 (0.001, 0.001, 距离) —— AndroidOpenXrProgram::UpdateRay
     *   · 光点：只在**射线打到面板**时出现，画成圆点（父亲 2026-10-05 定的规范：
     *     指到空处只有光线、没有光点）
     */
    /*
     * 手柄动没动（父亲 2026-10-07）：角度变 1° 以上、或位置挪 1cm 以上就算在动。
     * 5 秒没有这种变化 → 这条激光收起来，省得举着手不动时一道光杵在画面里；
     * 一动立刻恢复。
     */
    for (int h = 0; h < 2; h++) {
        if (!c.aimValid[h]) continue;
        const double nowAim = nowMs();
        if (!c.aimPoseInit[h]) {
            c.aimPoseInit[h] = true;
            c.aimLastPose[h] = c.aimPose[h];
            c.aimLastMoveMs[h] = nowAim;
            continue;
        }
        const XrPosef &cur = c.aimPose[h];
        const XrPosef &ref = c.aimLastPose[h];
        const float ddx = cur.position.x - ref.position.x;
        const float ddy = cur.position.y - ref.position.y;
        const float ddz = cur.position.z - ref.position.z;
        const float moved = std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
        float dot = cur.orientation.x * ref.orientation.x +
                    cur.orientation.y * ref.orientation.y +
                    cur.orientation.z * ref.orientation.z +
                    cur.orientation.w * ref.orientation.w;
        dot = std::fabs(dot);
        if (dot > 1.0f) dot = 1.0f;
        const float turned = 2.0f * std::acos(dot) * 57.29578f;   // 度
        if (moved > 0.01f || turned > 1.0f) {
            c.aimLastMoveMs[h] = nowAim;
            c.aimLastPose[h] = cur;
        }
    }

    if (c.program != 0 && c.mvpLoc >= 0 && c.rayVbo != 0) {
        const float kRayNear = 0.001f;    // 近端半径 1mm（官方 handScale 的 x/y 分量）
        const float kNoHitDistance = 100.f;
        const float kDotSize = 0.011f;    // 光点直径 1.1cm（父亲 2026-10-06：再小一半）

        for (int h = 0; h < 2; h++) {
            if (!c.aimValid[h]) continue;
            // 放着不动超过 5 秒 → 这条激光（连同光点）先收起来（父亲 2026-10-07）
            if (nowMs() - c.aimLastMoveMs[h] > 5000.0) continue;

            /*
             * 射线打到哪就在哪收住，并在那块面上画光点。
             *
             * 父亲 2026-10-06：**银幕**上要有光点，**控制条上的二级/三级菜单**也要有。
             * 四块面依次比距离，取最近的那块：
             *   ① 海报墙（左前方）  ② 银幕（正前方）  ③ 控制条  ④ 菜单面板（架在控制条上方）
             */
            float rayLength = kNoHitDistance;   // 没打中就射 100m（官方默认）
            float dotT = -1.f;
            int dotKind = 0;                    // 1=平面屏（海报墙/银幕）2=控制条 3=菜单
            ScreenPlacement dotPlace = panelPlacement(c);

            // ① 海报墙（收起时不参与）
            {
                const ScreenPlacement place = panelPlacement(c);
                float t = 0.f, u = 0.f, v = 0.f, hx = 0.f, hy = 0.f, hz = 0.f;
                if (c.panelShown.load() &&
                    rayHitsPlacement(c.aimPose[h], place, &t, &u, &v, &hx, &hy, &hz) && t > 0.f) {
                    rayLength = t; dotT = t; dotKind = 1; dotPlace = place;
                }
            }
            // ② 银幕（播放画面那块屏，收起时它也在，但没画面就别抢光点）
            {
                const ScreenPlacement front = frontScreen(c);
                float t = 0.f, u = 0.f, v = 0.f, hx = 0.f, hy = 0.f, hz = 0.f;
                if (rayHitsPlacement(c.aimPose[h], front, &t, &u, &v, &hx, &hy, &hz) &&
                    t > 0.f && t < rayLength) {
                    rayLength = t; dotT = t; dotKind = 1; dotPlace = front;
                }
            }
            // ③ 控制条
            {
                float t = 0.f, u = 0.f, v = 0.f;
                if (c.osdVisible.load() && c.osdTex != 0 && c.osdHasFrame.load() &&
                    rayHitsOsd(c, c.aimPose[h], &t, &u, &v) && t > 0.f && t < rayLength) {
                    rayLength = t; dotT = t; dotKind = 2;
                }
            }
            // ④ 菜单面板（离人最近的一块，通常最后赢）
            {
                float t = 0.f, u = 0.f, v = 0.f;
                if (c.menuVisible.load() && c.menuTex != 0 && c.menuHasFrame.load() &&
                    rayHitsMenu(c, c.aimPose[h], &t, &u, &v) && t > 0.f && t < rayLength) {
                    rayLength = t; dotT = t; dotKind = 3;
                }
            }

            // 光线：从手柄沿指向射出
            /*
             * 光柱截面粗细要按**银幕距离**等比缩放（2026-10-09）。
             *
             * kRayNear = 1mm 是"照抄官方 handScale 的 x/y 分量"，当年银幕在 3.2 米外时
             * 勉强够看（约 0.37 像素，靠抗锯齿显形）。父亲把银幕按 IMAX 几何挪到 15 米外
             * 之后，同样的 1 毫米只剩 0.08 像素 —— **光柱会直接消失**。
             * 这里按 (银幕距离 / 参考距离) 放大，保证头显里看到的粗细与以前一致
             * （也就是保持角粗细不变，这跟银幕放多远无关）。
             */
            const float kRayRefDistance = 3.2f;   // 参考距离：光柱原来按 3.2 米调的粗细
            const float rayThick = kRayNear * gRayScale.load() *
                fmaxf(0.5f, gScreenDistance.load() / kRayRefDistance);
            const Mat4 rayModel = poseScaleModel(c.aimPose[h], rayThick, rayThick, rayLength);
            drawMesh(c, c.rayVbo, c.rayVertexCount,
                     multiply(multiply(proj, view4), rayModel),
                     0.25f, 1.f, 0.35f, false);   // 绿光柱（父亲 2026-10-13：白色在网页上不明显，改绿）

            /*
             * 光点：贴在命中点上，朝眼睛方向抬几毫米（避免和面抢像素）。
             * 姿态跟着那块面的朝向走：斜的屏/控制条/菜单，光点也斜着贴上去。
             */
            if (dotKind != 0 && dotT > 0.f) {
                float dx = 0.f, dy = 0.f, dz = 0.f;
                aimDirection(c.aimPose[h], &dx, &dy, &dz);
                float nx = 0.f, ny = 0.f, nz = 1.f;
                XrQuaternionf rot{0.f, 0.f, 0.f, 1.f};
                if (dotKind == 1) {
                    // 平面屏可能斜着（海报墙在左边、朝右前方）：光点跟着屏的朝向转
                    const float pth = dotPlace.yawDeg * 3.14159265358979f / 180.f;
                    nx = sinf(pth); ny = 0.f; nz = cosf(pth);
                    rot = {0.f, sinf(pth * 0.5f), 0.f, cosf(pth * 0.5f)};
                } else {
                    float bx = 0.f, by = 0.f, bz = 0.f, bnx = 0.f, bny = 0.f, bnz = 0.f;
                    float bux = 0.f, buy = 0.f, buz = 0.f, bvx = 0.f, bvy = 0.f, bvz = 0.f;
                    if (dotKind == 2) {
                        osdBasis(&bx, &by, &bz, &bnx, &bny, &bnz,
                                 &bux, &buy, &buz, &bvx, &bvy, &bvz);
                    } else {
                        menuBasis(&bx, &by, &bz, &bnx, &bny, &bnz,
                                  &bux, &buy, &buz, &bvx, &bvy, &bvz);
                    }
                    nx = bnx; ny = bny; nz = bnz;
                    const float tth = (dotKind == 2 ? kOsdTiltDeg : kMenuTiltDeg) *
                                      3.14159265358979f / 180.f;
                    rot = {sinf(tth * 0.5f), 0.f, 0.f, cosf(tth * 0.5f)};
                }
                XrPosef dotPose{};
                dotPose.position = {
                        c.aimPose[h].position.x + dx * dotT + nx * 0.006f,
                        c.aimPose[h].position.y + dy * dotT + ny * 0.006f,
                        c.aimPose[h].position.z + dz * dotT + nz * 0.006f,
                };
                dotPose.orientation = rot;
                /*
                 * 光点大小按**命中距离**缩放（2026-10-09）。
                 *
                 * kDotSize = 1.1cm 是固定"米"尺寸，当年按银幕 3.2 米外调定的；
                 * 银幕挪到 15 米外后，1.1cm 只剩 0.87 像素 —— 光点会看不见。
                 * 只对**银幕**（dotKind==1）按距离等比放大，保持角大小与以前一致；
                 * 控制条（0.85 m）与菜单（0.92 m）是近场，按老样子不动，
                 * 免得把父亲已经调好的近场手感改掉。
                 */
                const float dotScale =
                        (dotKind == 1) ? fmaxf(0.5f, dotT / 3.2f) : 1.f;
                const Mat4 dotModel = poseScaleModel(dotPose, kDotSize * dotScale,
                                                     kDotSize * dotScale, 1.f);
                drawMesh(c, c.vbo, 6, multiply(multiply(proj, view4), dotModel),
                         0.25f, 1.f, 0.35f, true);   // 绿光点（父亲 2026-10-13：白色在网页上不明显）
            }

        }
    }

    // 画完必须解绑 FBO，否则下一只眼/下一帧会画进同一个附件
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    /*
     * 交回图像前必须把 GL 命令推进命令流（父亲 2026-10-08 报「整个场景横向黑纹」）。
     *
     * GL 命令是异步的：画进 FBO 之后如果直接 xrReleaseSwapchainImage，
     * 运行时有几率在命令还没执行完时就把这块图拿去合成 —— 表现就是整幅画面
     * 出现上下漂移的横向撕裂。OpenXR 用 GL 的标准做法就是 release 前 glFlush()。
     */
    if (gSyncMode.load() == 1) {
        glFinish();
    } else {
        glFlush();
    }

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult rr = api.ReleaseSwapchainImage(eye.handle, &ri);
    if (XR_FAILED(rr)) {
        LOGE("交回图失败（眼 %d）：%d", eyeIndex, (int) rr);
        return false;
    }
    return true;
}

/* ===================== 视频独立合成层（父亲 2026-10-06） ===================== */

/** 单位矩阵（全屏四边形的顶点已经是 NDC 坐标，不再需要任何变换） */
Mat4 identityMat() {
    Mat4 m{};
    m.m[0] = 1.f;
    m.m[5] = 1.f;
    m.m[10] = 1.f;
    m.m[15] = 1.f;
    return m;
}

/** 全屏四边形（pos 3 分量 + uv 2 分量，与主着色器的顶点布局一致） */
void ensureVideoLayerQuad(VrContext &c) {
    if (c.videoLayerVao != 0) return;
    /*
     * 顶点约定与单位方块保持一致：v=0 在图像顶部、v=1 在底部。
     * 反过来写的话视频会上下颠倒（这层是我们自己新起的一条渲染路径，不能想当然）。
     */
    const float verts[] = {
            -1.f, -1.f, 0.f, 0.f, 1.f,
            1.f, -1.f, 0.f, 1.f, 1.f,
            -1.f, 1.f, 0.f, 0.f, 0.f,
            1.f, 1.f, 0.f, 1.f, 0.f,
    };
    glGenVertexArrays(1, &c.videoLayerVao);
    glGenBuffers(1, &c.videoLayerVbo);
    glBindVertexArray(c.videoLayerVao);
    glBindBuffer(GL_ARRAY_BUFFER, c.videoLayerVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *) 0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          (void *) (3 * sizeof(float)));
    glBindVertexArray(0);
}

/**
 * 建（或按新尺寸重建）视频层的交换链。
 *
 * 尺寸就用视频的真实分辨率（上限 4K）—— 这是这条路的全部意义：视频以原始尺寸
 * 交给系统合成器，缩到面板那一步由它做，我们不再先缩一次。
 */
bool buildQuadLayer(VrContext &c, VideoLayerBuf &L, int32_t w, int32_t h,
                    const char *what) {
    /*
     * 重建判据带上中间缓冲宽度：warp_scale 改了要重建成新尺寸，
     * 否则上采样会按旧步长取样，边缘权重错位。
     */
    const float wantScale = gWarpScale.load();
    const bool wantLowRes = wantScale > 0.f && wantScale < 0.999f;
    const int32_t wantSrcW = wantLowRes
            ? std::max(16, (int32_t) ((float) w * wantScale))
            : 0;
    if (L.built && L.width == w && L.height == h && L.srcW == wantSrcW) return true;

    if (L.handle != XR_NULL_HANDLE) {
        /*
         * 必须先删帧缓冲，再销毁交换链（2026-11-14 实测泄漏）：
         * 每个 FBO 都把交换链的纹理挂在颜色附着点上，FBO 还在时那张纹理不会被回收
         * —— 表现就是每次切清晰度泄漏一整块 4K 纹理（实测一次 +103MB，切两次就崩）。
         */
        for (GLuint fb : L.fbos) {
            if (fb) glDeleteFramebuffers(1, &fb);
        }
        L.fbos.clear();
        api.DestroySwapchain(L.handle);
        L.handle = XR_NULL_HANDLE;
        L.built = false;
        L.images.clear();
    }

    /*
     * 格式先按 sRGB 试（与主画面输出一致：我们在着色器里已经把值转成线性，
     * 由运行时再编码回 sRGB）；不支持就退回普通 8 位。
     */
    /* force_rgba8：只试 GL_RGBA8，跳过 sRGB（2026-10-09 诊断开关） */
    const int64_t candidates[2] = {GL_SRGB8_ALPHA8, GL_RGBA8};
    const int candN = (gForceRgba8.load() != 0) ? 1 : 2;
    bool created = false;
    /* 记下实际用上的格式：中间缓冲必须与交换链同格式，否则采样再写入会被二次编码 */
    int64_t usedFmt = GL_RGBA8;
    for (int ci = 0; ci < candN; ci++) {
        const int64_t fmt = candidates[gForceRgba8.load() != 0 ? 1 : ci];
        XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sci.arraySize = 1;
        sci.mipCount = 1;
        sci.faceCount = 1;
        sci.format = fmt;
        sci.width = w;
        sci.height = h;
        sci.sampleCount = 1;
        sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        if (XR_SUCCEEDED(api.CreateSwapchain(c.session, &sci, &L.handle))) {
            created = true;
            usedFmt = fmt;
            break;
        }
        L.handle = XR_NULL_HANDLE;
    }
    if (!created) {
        LOGE("%s交换链创建失败（%dx%d），这一版仍走老路", what, w, h);
        return false;
    }

    uint32_t imgCount = 0;
    api.EnumerateSwapchainImages(L.handle, 0, &imgCount, nullptr);
    if (imgCount == 0) {
        LOGE("%s交换链没有可用图像", what);
        api.DestroySwapchain(L.handle);
        L.handle = XR_NULL_HANDLE;
        return false;
    }
    L.images.assign(imgCount, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    if (XR_FAILED(api.EnumerateSwapchainImages(
                L.handle, imgCount, &imgCount,
                reinterpret_cast<XrSwapchainImageBaseHeader *>(L.images.data())))) {
        LOGE("%s图像枚举失败", what);
        api.DestroySwapchain(L.handle);
        L.handle = XR_NULL_HANDLE;
        return false;
    }
    L.fbos.assign(imgCount, 0);
    L.writtenIdx.assign(imgCount, 0);   // 一张都没写过
    for (uint32_t k = 0; k < imgCount; k++) {
        glGenFramebuffers(1, &L.fbos[k]);
        glBindFramebuffer(GL_FRAMEBUFFER, L.fbos[k]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               static_cast<GLuint>(L.images[k].image), 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            LOGE("%s FBO 不完整（图 %u）", what, k);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            api.DestroySwapchain(L.handle);
            L.handle = XR_NULL_HANDLE;
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    /*
     * 中间缓冲：warp_scale < 1 时先把视差 Warp 画进这块更小的纹理。
     * 格式必须跟交换链一致 —— 着色器已经输出编码后的值，若中间缓冲用线性格式，
     * 采样再写进 sRGB 交换链会被硬件二次编码，画面整体变暗。
     */
    if (L.srcTex) { glDeleteTextures(1, &L.srcTex); L.srcTex = 0; }
    if (L.srcFbo) { glDeleteFramebuffers(1, &L.srcFbo); L.srcFbo = 0; }
    L.srcW = 0;
    L.srcH = 0;
    const float ws = gWarpScale.load();
    if (ws > 0.f && ws < 0.999f) {
        L.srcW = (int32_t) ((float) w * ws);
        L.srcH = (int32_t) ((float) h * ws);
        if (L.srcW < 16) L.srcW = 16;
        if (L.srcH < 16) L.srcH = 16;
        glGenTextures(1, &L.srcTex);
        glBindTexture(GL_TEXTURE_2D, L.srcTex);
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint) usedFmt, L.srcW, L.srcH, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &L.srcFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, L.srcFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, L.srcTex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            LOGE("%s 中间缓冲不完整（%dx%d），退回全分辨率 warp", what, L.srcW, L.srcH);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &L.srcFbo);
            L.srcFbo = 0;
            glDeleteTextures(1, &L.srcTex);
            L.srcTex = 0;
            L.srcW = 0;
            L.srcH = 0;
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            VLOGI("%s 中间缓冲 %dx%d（warp 缩放 %.2f，上采样回 %dx%d）",
                  what, L.srcW, L.srcH, (double) ws, w, h);
        }
    }
    L.width = w;
    L.height = h;
    L.built = true;
    VLOGI("%s独立层已就绪：%dx%d，%u 张图（缩放交给系统合成器）", what, w, h, imgCount);
    return true;
}

/**
 * 把当前视频帧搬进视频层缓冲。
 *
 * 1:1 原样拷贝，只带我们自己的画面调整（亮度/对比度/饱和度/锐度/色温），
 * 不做降采样 —— 缩放由系统合成器在面板分辨率上完成，这是清晰度的关键。
 */
/**
 * 把一张 OES 纹理叠进「视频合成层」里（父亲 2026-10-06 晚）。
 *
 * 为什么必须画在这一层：视频走的是**独立合成层**，它在我们的 GL 画面之上 ——
 * 之前弹幕与片名 logo 画在主画面里，等于画在视频背后，整块被盖住，所以看不见。
 * 这里趁视频刚画完、还没 release，把两块内容叠到同一张图上。
 *
 * @param cx,cy 归一化中心（-1…1，0 是正中央）
 * @param sx,sy 占整层的宽高比例（1 = 铺满）
 */
void drawOverlayIntoVideoLayer(VrContext &c, GLuint tex,
                               float cx, float cy, float sx, float sy) {
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    const Mat4 m = translateScale(cx, cy, 0.f, sx, sy);
    glUniformMatrix4fv(c.mvpLoc, 1, GL_FALSE, m.m);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glUniform1i(c.texLoc, 0);
    glUniform1i(c.useTexLoc, 1);
    if (c.expandLoc >= 0) glUniform1i(c.expandLoc, 0);
    if (c.downLoc >= 0) glUniform1i(c.downLoc, 0);
    glUniform4f(c.colorLoc, 1.f, 1.f, 1.f, 1.f);
    // 叠加层不做画面调整：亮度/对比度/饱和度/锐度只作用于视频本身
    if (c.brightLoc >= 0) glUniform1f(c.brightLoc, 0.f);
    if (c.contrastLoc >= 0) glUniform1f(c.contrastLoc, 1.f);
    if (c.satLoc >= 0) glUniform1f(c.satLoc, 1.f);
    if (c.sharpenLoc >= 0) glUniform1f(c.sharpenLoc, 0.f);
    if (c.tempLoc >= 0) glUniform1f(c.tempLoc, 0.f);
    if (c.texelLoc >= 0) glUniform2f(c.texelLoc, c.texelX.load(), c.texelY.load());
    if (c.jitterLoc >= 0) glUniform1f(c.jitterLoc, 0.f);
    glBindVertexArray(c.videoLayerVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glDisable(GL_BLEND);
}

/**
 * 取一张"可以安全写"的交换链图像：acquire + wait，并按 OpenXR 规范处理超时。
 *
 * 2026-10-09 修（定位黑纹时发现的协议违规）：
 *
 *  `XR_TIMEOUT_EXPIRED` 是**正值 1**，而 `XR_FAILED()` 只判负值。原来写成
 *  `if (XR_FAILED(WaitSwapchainImage(...)))` → 超时被当成"成功"，代码继续
 *  往一张**没等到所有权**的图里写，末尾照常 release。合成器可能正在读这张图
 *  → 画面被半途改写 → 横向撕裂/黑纹。而且超时分支不执行，
 *  跳过计数永远是 0，日志把证据也吞了。
 *
 * 正确语义（规范要求）：超时后这张图**仍处于 acquired 状态**，
 * 应用不能写、也不能把它 release 掉，只能**继续等待同一张图**直到成功。
 * 所以这里超时后改用无限等待 —— 会真实反映"到底卡了多久"（计进等交换链耗时），
 * 而不是假装成功往下画。
 *
 * 返回 true 时 outIdx 是一张已完成 wait、可以写的图；false 表示本帧放弃该层。
 */
bool acquireWritableImage(VrContext &c, VideoLayerBuf &L, uint32_t *outIdx,
                          bool videoLayerPass) {
    (void) c;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    if (XR_FAILED(api.AcquireSwapchainImage(L.handle, &ai, &idx))) {
        gSwapWaitError.fetch_add(1);
        return false;
    }
    if (idx >= L.fbos.size()) {
        /* acquire 成功但索引异常：必须把它还回去，否则交换链状态被卡死 */
        gSwapWaitError.fetch_add(1);
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        api.ReleaseSwapchainImage(L.handle, &ri);
        return false;
    }

    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    /*
     * 原来写的是无限等待（父亲 2026-10-08 定案）：
     * 系统合成器没准备好这块图时，渲染线程就卡在这里等，一卡就 10~30ms，
     * 帧率从 72 掉到 50，头一转动就抖。
     * 改成 4ms（一帧预算的三分之一）：超时跳过这一帧的图层提交，场景照常跑。
     */
    wi.timeout = (XrDuration) (gSwapWaitTimeoutMs.load() * 1000000);
    const auto t0 = std::chrono::steady_clock::now();
    XrResult wr = api.WaitSwapchainImage(L.handle, &wi);

    if (wr == XR_TIMEOUT_EXPIRED) {
        /*
         * 真的超时了 —— 这一句以前永远走不到（被 XR_FAILED 漏掉）。
         * 计数 + 继续等同一张图（规范要求，不能 release）。
         */
        gSwapWaitTimeout.fetch_add(1);
        wi.timeout = XR_INFINITE_DURATION;
        wr = api.WaitSwapchainImage(L.handle, &wi);
    }

    gSwapWaitMs += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();

    if (XR_FAILED(wr)) {
        gSwapWaitError.fetch_add(1);
        if (videoLayerPass) {
            gVideoLayerSkipCount.fetch_add(1);
        } else {
            gOtherLayerSkipCount.fetch_add(1);
        }
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        api.ReleaseSwapchainImage(L.handle, &ri);
        return false;
    }
    gSwapWaitOk.fetch_add(1);
    *outIdx = idx;
    return true;
}

/**
 * 深度图纹理（实时 2D→3D，2026-11-01）。
 *
 * S1 阶段先建一张**静态假深度**，只为验证管线：两条交换链 + 逐眼视差 + 图层数是否超限。
 * 真深度由 TFLite 推理产出（S3），接上后这里只负责按推理结果重传纹理。
 *
 * 假深度做成斜向正弦条纹而不是左右渐变：渐变在画面中轴上视差恒为 0，一眼看不出效果；
 * 条纹能让整幅画面都出现左右眼差异，装机时"有没有生效"一望即知。
 */
/** 渲染线程取 JNIEnv（只 attach 一次，之后这个线程一直有效） */
static JNIEnv *depthJniEnv(VrContext &c) {
    static thread_local JNIEnv *env = nullptr;
    if (env != nullptr) return env;
    if (c.jvm == nullptr) return nullptr;
    JavaVMAttachArgs args{JNI_VERSION_1_6, nullptr, nullptr};
    if (c.jvm->AttachCurrentThread(&env, &args) != JNI_OK) env = nullptr;
    return env;
}

/** 释放一张离屏目标（上下文销毁前、或重建失败时调） */
void releaseTarget(RenderTarget &t) {
    if (t.fbo != 0) glDeleteFramebuffers(1, &t.fbo);
    if (t.tex != 0) glDeleteTextures(1, &t.tex);
    t.fbo = 0;
    t.tex = 0;
    t.w = 0;
    t.h = 0;
}

/**
 * 建（或按新尺寸重建）一张离屏目标；失败返回 false，调用方据此关掉整条功能。
 */
/**
 * 只建纹理、不建离屏目标：给计算程序直写的图用。
 * 单通道浮点(R32F)能不能当"渲染目标"取决于设备扩展，与"能不能被计算程序写"是两件事；
 * 走 ensureTarget 会做帧缓冲完整性检查，那边一不支持整张图就建不出来（实测深度分辨率 0x0、配对 0）。
 */
bool ensureImageTexture(RenderTarget &t, int w, int h, GLint internalFormat) {
    if (t.tex != 0 && t.w == w && t.h == h && t.fmt == internalFormat) return true;
    releaseTarget(t);
    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (tex == 0) return false;
    glBindTexture(GL_TEXTURE_2D, tex);
    /* 必须用不可变存储：这张图要被 glBindImageTexture 挂成着色器图像、
     * 由计算程序按像素直写。GLES 3.1 规定图像单元只能用于不可变存储的纹理
     *（Khronos glBindImageTexture 页；ARM 的 compute 教程同一条），用
     * glTexImage2D 建的普通纹理绑定会报 GL_INVALID_OPERATION，随后的写入
     * 全部被丢弃，且不产生新的错误 —— 表现为“不报错但整张图是零”。 */
    glTexStorage2D(GL_TEXTURE_2D, 1, internalFormat, w, h);
    const float zero = 0.f;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RED, GL_FLOAT, &zero);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    t.tex = tex;
    t.w = w;
    t.h = h;
    t.fmt = internalFormat;
    t.fbo = 0;
    return true;
}

bool ensureTarget(RenderTarget &t, int w, int h, GLint internalFormat, bool linear) {
    if (t.tex != 0 && t.w == w && t.h == h && t.fmt == internalFormat) return true;
    if (t.fbo != 0) {
        glDeleteFramebuffers(1, &t.fbo);
        t.fbo = 0;
    }
    if (t.tex != 0) {
        glDeleteTextures(1, &t.tex);
        t.tex = 0;
    }
    t.w = 0;
    t.h = 0;
    glGenTextures(1, &t.tex);
    if (t.tex == 0) return false;
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, w, h, 0,
                 internalFormat == GL_R8 ? GL_RED : GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &t.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
    const GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (t.fbo == 0 || st != GL_FRAMEBUFFER_COMPLETE) {
        LOGE("离屏目标 %dx%d 不完整（0x%x），关掉用到它的功能", w, h, (unsigned) st);
        releaseTarget(t);
        return false;
    }
    t.w = w;
    t.h = h;
    t.fmt = internalFormat;
    return true;
}

/**
 * 1×1 占位纹理。
 *
 * 采样器不用时也必须绑一张完整纹理到它的单元上：单元空着（或连带别的采样器的纹理）
 * 时 Adreno 会在 draw 时判非法、整次绘制被丢掉，症状是整层黑掉。这张纹理一个像素，
 * 随便采都不会出内容。
 */
bool ensurePlaceholder(VrContext &c) {
    if (c.placeholderTex != 0) return true;
    const unsigned char px[4] = {0, 0, 0, 255};
    glGenTextures(1, &c.placeholderTex);
    if (c.placeholderTex == 0) return false;
    glBindTexture(GL_TEXTURE_2D, c.placeholderTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

/**
 * 把这一帧的画面缩到模型输入尺寸读回 CPU，交给 Kotlin 侧推理。
 *
 * 为什么单独一趟：画面在 GPU 上（实时路径是 OES 外部纹理、环形缓冲路径是槽里的
 * 2D 副本），CPU 读不到，必须先画进自己的帧缓冲再 glReadPixels。尺寸就是模型输入
 * 尺寸（256x256），读回 256KB 左右。
 *
 * seq 是这次抓帧属于环形缓冲里的哪一帧（-1 = 实时路径）。它跟着推理结果回到原生，
 * 让深度落在**它自己那一帧**的槽上 —— 装错槽就是用别人的深度变形这一帧。
 */
/*
 * 抓帧的异步读回槽。
 *
 * 同步 glReadPixels 等的是"整条 GL 流水线排空"，不只是拷 256KB —— GPU 队列里
 * 前几帧的活没干完，这一拷就把 CPU 一起按在那里等（实测平均 8ms、峰值 35ms）。
 * 改成先读进 PBO、下一帧靠 fence 问一句"好了没"，CPU 就不再被阻塞。
 */
struct DepthGrabSlot {
    GLuint pbo = 0;
    GLsync fence = nullptr;
    long long seq = -1;
    int w = 0, h = 0;
    bool inFlight = false;
};
static DepthGrabSlot gGrabSlots[3];
static int gGrabWrite = 0;

/** 把已经读进 PBO 的帧取出来投给深度模型 —— 没就绪就跳过，绝不等待 */
static void fetchDepthGrab(VrContext &c) {
    for (int i = 0; i < 3; i++) {
        DepthGrabSlot &g = gGrabSlots[i];
        if (!g.inFlight || g.fence == nullptr) continue;
        const GLenum st = glClientWaitSync(g.fence, 0, 0);
        if (st == GL_TIMEOUT_EXPIRED) continue;   // GPU 还没画完，下一帧再看
        glDeleteSync(g.fence);
        g.fence = nullptr;
        g.inFlight = false;
        if (st != GL_ALREADY_SIGNALED && st != GL_CONDITION_SATISFIED) continue;
        const size_t bytes = (size_t) g.w * g.h * 4;
        glBindBuffer(GL_PIXEL_PACK_BUFFER, g.pbo);
        void *ptr = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr) bytes,
                                     GL_MAP_READ_BIT);
        if (ptr == nullptr) {
            /* Adreno 上映射一张仍在被写的 PBO 会返回空指针且不报 GL 错误 */
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            continue;
        }
        if (c.depthGrabPixels.size() != bytes) c.depthGrabPixels.assign(bytes, 0);
        memcpy(c.depthGrabPixels.data(), ptr, bytes);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        if (c.depthGrabW != g.w || c.depthGrabH != g.h) {
            c.depthGrabW = g.w;
            c.depthGrabH = g.h;
        }
        /* 低分彩色按帧号回填到对应环槽：深度上采样要用"这一帧"的颜色做引导 */
        for (size_t k = 0; k < c.ringSlots.size(); k++) {
            if (c.ringSlots[k].hasFrame && c.ringSlots[k].seq == g.seq) {
                c.ringSlots[k].lowColor = c.depthGrabPixels;
                break;
            }
        }
        JNIEnv *env = depthJniEnv(c);
        if (env == nullptr || gDepthSink == nullptr) continue;
        const jsize n = (jsize) bytes;
        jbyteArray arr = env->NewByteArray(n);
        if (arr == nullptr) continue;
        env->SetByteArrayRegion(arr, 0, n, (const jbyte *) c.depthGrabPixels.data());
        env->CallVoidMethod(gDepthSink, gDepthSubmit, arr, (jint) g.w, (jint) g.h,
                            (jlong) g.seq);
        env->DeleteLocalRef(arr);
    }
}

bool grabDepthFrame(VrContext &c, GLuint srcTex, bool webCrop, bool fromSlot, long long seq) {
    const int W = gDepthInputW.load();
    const int H = gDepthInputH.load();
    if (W <= 0 || H <= 0 || srcTex == 0 || gDepthSink == nullptr) return false;

    static const char *vs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos.xy, 0.0, 1.0); }
)";
    static const char *fs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
in vec2 vUv;
uniform %SAMPLER% uTexture;
uniform vec2 uUvScale;
uniform vec2 uUvBias;
out vec4 oColor;
void main() {
    oColor = vec4(texture(uTexture, vUv * uUvScale + uUvBias).rgb, 1.0);
}
)";
    GLuint &prog = fromSlot ? c.depthGrabProg2d : c.depthGrabProg;
    GLint &scaleLoc = fromSlot ? c.depthGrabUvScaleLoc2d : c.depthGrabUvScaleLoc;
    GLint &biasLoc = fromSlot ? c.depthGrabUvBiasLoc2d : c.depthGrabUvBiasLoc;
    if (prog == 0) {
        prog = buildProgramWithSampler(vs, fs, fromSlot ? "sampler2D" : "samplerExternalOES");
        if (prog == 0) {
            VLOGI("2D→3D：抓帧着色器建不起来，深度不可用");
            gDepthInputW.store(0);
            return false;
        }
        scaleLoc = glGetUniformLocation(prog, "uUvScale");
        biasLoc = glGetUniformLocation(prog, "uUvBias");
        glUseProgram(prog);
        glUniform1i(glGetUniformLocation(prog, "uTexture"), 0);
    }
    if (c.depthGrabFbo == 0 || c.depthGrabW != W || c.depthGrabH != H) {
        if (c.depthGrabFbo != 0) glDeleteFramebuffers(1, &c.depthGrabFbo);
        if (c.depthGrabTex != 0) glDeleteTextures(1, &c.depthGrabTex);
        c.depthGrabFbo = 0;
        glGenTextures(1, &c.depthGrabTex);
        glBindTexture(GL_TEXTURE_2D, c.depthGrabTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glGenFramebuffers(1, &c.depthGrabFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, c.depthGrabFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               c.depthGrabTex, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        c.depthGrabW = W;
        c.depthGrabH = H;
        c.depthGrabPixels.assign((size_t) W * H * 4, 0);
        for (int i = 0; i < 3; i++) {
            DepthGrabSlot &g = gGrabSlots[i];
            if (g.fence) { glDeleteSync(g.fence); g.fence = nullptr; }
            if (g.pbo == 0) glGenBuffers(1, &g.pbo);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, g.pbo);
            glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr) ((size_t) W * H * 4),
                         nullptr, GL_STREAM_READ);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            g.inFlight = false;
            g.seq = -1;
        }
        VLOGI("2D→3D：抓帧缓冲 %dx%d 与 3 个异步读回槽就绪", W, H);
    }
    ensureVideoLayerQuad(c);

    /* 离屏前面保存、出来恢复：外面的绘制顺序依赖视口与 FBO 绑定 */
    GLint prevFbo = 0;
    GLint prevViewport[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_VIEWPORT, prevViewport);

    glBindFramebuffer(GL_FRAMEBUFFER, c.depthGrabFbo);
    glViewport(0, 0, W, H);
    glUseProgram(prog);
    if (scaleLoc >= 0) {
        glUniform2f(scaleLoc, webCrop ? gWebUvW.load() : 1.f, webCrop ? gWebUvH.load() : 1.f);
    }
    if (biasLoc >= 0) {
        glUniform2f(biasLoc, webCrop ? gWebUvX.load() : 0.f, webCrop ? gWebUvY.load() : 0.f);
    }
    glActiveTexture(GL_TEXTURE0);
    if (fromSlot) {
        glBindTexture(GL_TEXTURE_2D, srcTex);
    } else {
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, srcTex);
    }
    glBindVertexArray(c.videoLayerVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    /*
     * 同步读回：这里要等 GPU 把前面排队的活干完才拿得到像素。计时留着是为了回答
     * "要不要改成异步读回（PBO）"——那套改造会额外押后一到两帧，只有读回本身超过
     * 5 ms 才值得。口径是 CPU 侧墙钟（含等 GPU），每 60 次打一行。
     */
    /*
     * 读进 PBO 就返回：最后一个参数是缓冲内偏移 0，不是指针。
     * 真的取像素放到 fetchDepthGrab()，那时 fence 早就好了，CPU 不再空等。
     */
    DepthGrabSlot &slot = gGrabSlots[gGrabWrite];
    if (slot.pbo == 0) {
        glGenBuffers(1, &slot.pbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo);
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr) ((size_t) W * H * 4), nullptr,
                     GL_STREAM_READ);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    const double readT0 = nowMs();
    if (localZeroCopy() && depthGlPipeGlEnsure()) {
        /* S2：不再读回内存，直接把这帧（已在 depthGrabTex 里，正好是模型输入尺寸）写进输入 SSBO */
        depthGlPipeScaleFrame(c.depthGrabTex);
        gPipeGrabSeq.store(seq);    /* 记下这是哪一帧，深度回来时要贴回同一槽 */
        depthGlPipeNotifyFrame();   /* S4：告诉推理线程"这一帧可以算了" */
    } else {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, slot.pbo);
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, (void *) 0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    if (slot.fence) { glDeleteSync(slot.fence); slot.fence = nullptr; }
    slot.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    slot.seq = seq;
    slot.w = W;
    slot.h = H;
    slot.inFlight = true;
    gGrabWrite = (gGrabWrite + 1) % 3;
    const double readMs = nowMs() - readT0;
    glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    {
        static long long sGrabs = 0;
        static double sReadSum = 0.0, sReadMax = 0.0;
        sGrabs++;
        sReadSum += readMs;
        if (readMs > sReadMax) sReadMax = readMs;
        if (sGrabs % 60 == 0) {
            VLOGI("2D→3D 抓帧：%dx%d 投递 PBO 平均 %.2f ms 最大 %.2f ms（异步，不再等 GPU）",
                  W, H, sReadSum / 60.0, sReadMax);
            sReadSum = 0.0;
            sReadMax = 0.0;
        }
    }
    return true;
}

/**
 * 这一帧要不要抓深度。
 *
 * 主判据是帧号（每 depthEveryN() 个新视频帧一次），DepthRay 在同机型上也是这个节奏。
 * gDepthMsFloor（stereo_interval）只是毫秒下限，用来兜住"帧率很高、按帧数算仍然太密"的片源，
 * 0 表示纯按帧数。
 */
bool depthGrabDue(VrContext &c) {
    if (gDepthSink == nullptr || gDepthInputW.load() <= 0) return false;
    const int msFloor = gDepthMsFloor.load();
    if (msFloor > 0 && c.depthLastGrabMs > 0 &&
        nowMs() - (double) c.depthLastGrabMs < (double) msFloor) {
        return false;
    }
    return c.depthFrameTick > 0 && ((c.depthFrameTick - 1) % depthEveryN()) == 0;
}

/**
 * 遮挡预计算（照 DepthRay 的 offsets 那趟移植）。
 *
 * 逐列沿扫描线算：每只眼把这一列的深度往前推，看它落在哪个位置；同一位置若有更近的
 * 表面抢在前面，就标记为"空洞"（本眼看这里其实看不到东西）。warp 时按这张表决定
 * 是直接采样还是走补洞分支。
 * 输出 RGBA8：R = 左眼偏移、G = 右眼偏移（都编码成 0..1）、B/A = 左右眼空洞标记。
 *
 * depthTex 是这一帧自己的深度（实时路径用共享深度图，环形缓冲路径用槽里的那份），
 * 结果固定写进 c.offsets —— 同一时刻只有一帧在上屏。
 */
void renderOffsets(VrContext &c, GLuint depthTex, int srcW, int srcH, int outW, int outH,
                   RenderTarget &dst, bool srcIsR8) {
    if (depthTex == 0 || srcW <= 0 || srcH <= 0 || outW <= 0 || outH <= 0) return;
    const double occlT0 = nowMs();

    if (c.offsetsProg == 0) {
        static const char *vs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos.xy, 0.0, 1.0); }
)";
        static const char *fs = R"(#version 300 es
precision highp float;
uniform sampler2D uDepth;
uniform vec2 uSrcSize;      // 深度图尺寸（源）
uniform vec2 uOutSize;      // 偏移表尺寸（输出），比源细或粗都行
uniform int uSrcR;          // 1 = 源是 R8（取 .r），0 = 源是 RGBA（取 .a）
uniform float uDispTexels;
uniform float uConvergence;
uniform float uFeather;     // 羽化半径，单位是源像素
uniform float uStretch;     // 背景修正权重 0..1，0 = 关（纯偏移）
uniform float uEdgeThr;     // 真边缘判据：3x3 动态范围阈值（源深度单位）
out vec4 fragColor;

/* 源像素坐标（可以是小数）：偏移表比深度图细时，同一行上的采样点更密 */
uniform int uDepthManual;

float depthAt(vec2 sp) {
    vec2 uv = (sp + 0.5) / uSrcSize;
    if (uDepthManual == 1) {
        /* 浮点深度没有硬件过滤：四次 texelFetch 手算双线性 */
        vec2 ds = uSrcSize;
        vec2 p = sp;
        ivec2 b0 = ivec2(floor(p));
        vec2 f = p - vec2(b0);
        ivec2 lim = ivec2(ds) - 1;
        float v00 = texelFetch(uDepth, clamp(b0, ivec2(0), lim), 0).r;
        float v10 = texelFetch(uDepth, clamp(b0 + ivec2(1,0), ivec2(0), lim), 0).r;
        float v01 = texelFetch(uDepth, clamp(b0 + ivec2(0,1), ivec2(0), lim), 0).r;
        float v11 = texelFetch(uDepth, clamp(b0 + ivec2(1,1), ivec2(0), lim), 0).r;
        return mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);
    }
    vec4 t = texture(uDepth, uv);
    return uSrcR == 1 ? t.r : t.a;
}

/*
 * 3x3 动态范围：这个小方块里最大深度与最小深度之差。
 * 与方向无关 —— 横边、竖边、斜边、弯边都会让方块里同时出现前景和背景。
 */
float depthRangeAt(vec2 sp) {
    float mn = 1.0;
    float mx = 0.0;
    for (int j = -1; j <= 1; j++) {
        for (int i = -1; i <= 1; i++) {
            float d = depthAt(sp + vec2(float(i), float(j)));
            mn = min(mn, d);
            mx = max(mx, d);
        }
    }
    return mx - mn;
}

/*
 * 真边缘：本点有断口，且四邻域里至少两处也有断口（噪点四周是平的）。
 * 判定放在偏移表这趟做 —— 每帧只跑一次，比在 warp 里按眼逐像素算便宜一倍多。
 */
bool depthEdgeAt(vec2 sp) {
    if (depthRangeAt(sp) <= uEdgeThr) return false;
    int hits = 0;
    if (depthRangeAt(sp + vec2(1.0, 0.0)) > uEdgeThr) hits++;
    if (depthRangeAt(sp - vec2(1.0, 0.0)) > uEdgeThr) hits++;
    if (depthRangeAt(sp + vec2(0.0, 1.0)) > uEdgeThr) hits++;
    if (depthRangeAt(sp - vec2(0.0, 1.0)) > uEdgeThr) hits++;
    return hits >= 2;
}

void main() {
    /*
     * 输出像素映射回源坐标。这一步是"边缘加密"的落点：偏移表分辨率高于深度图时，
     * 每个输出像素落在源像素之间的不同位置，边缘附近的偏移不再是一块一块的方块，
     * 平坦区域依旧靠双线性铺开，等于在平坦处稀疏、在细节处变密。
     */
    vec2 sp = (gl_FragCoord.xy + 0.5) * uSrcSize / uOutSize;
    int reach = int(ceil(abs(uDispTexels) * max(uConvergence, 1.0 - uConvergence))) + 2;
    vec2 result = vec2(0.0);
    vec2 holes = vec2(0.0);
    /* 深度断口 + 连续性只判一次，两眼共用；不在真边缘上的洞不标记，warp 就不会去补 */
    /* uEdgeThr <= 0 = 关掉边缘门控，整趟判定都不跑（A/B 用，回到没有门控的老行为） */
    bool edgeOK = (uEdgeThr > 0.0) ? depthEdgeAt(sp) : true;
    for (int eye = 0; eye < 2; eye++) {
        float disp = (eye == 0) ? uDispTexels : -uDispTexels;
        float here = depthAt(sp);
        float bestD = -1.0;
        float bestOff = -disp * (here - uConvergence);
        float pd = depthAt(vec2(clamp(sp.x - float(reach), 0.0, uSrcSize.x - 1.0), sp.y));
        float pe = float(-reach) + disp * (pd - uConvergence);
        for (int t = -reach + 1; t <= reach; t++) {
            float cd = depthAt(vec2(clamp(sp.x + float(t), 0.0, uSrcSize.x - 1.0), sp.y));
            float ce = float(t) + disp * (cd - uConvergence);
            float span = ce - pe;
            if (pe * ce <= 0.0 && abs(span) > 1e-6) {
                float f = clamp(-pe / span, 0.0, 1.0);
                float rd = pd + f * (cd - pd);
                if (rd > bestD) {
                    bestD = rd;
                    bestOff = float(t - 1) + f;
                }
            }
            pd = cd;
            pe = ce;
        }
        result[eye] = bestOff;
        holes[eye] = (bestD < 0.0 && edgeOK) ? 1.0 : 0.0;
        /*
         * 局部液化：这一只眼在这一行出现空洞时，继续往两侧多找一段羽化范围，
         * 把"能覆盖本像素的背景样本"按距离衰减加权，混进偏移里。
         */
        if (uStretch > 0.001 && uFeather >= 1.0 && holes[eye] > 0.5) {
            int fr = int(min(uFeather, 64.0));
            float wsum = 0.0;
            float osum = 0.0;
            for (int s = -1; s <= 1; s += 2) {
                for (int t = reach + 1; t <= reach + fr; t++) {
                    float xx = clamp(sp.x + float(s * t), 0.0, uSrcSize.x - 1.0);
                    float cd = depthAt(vec2(xx, sp.y));
                    float ce = float(s * t) + disp * (cd - uConvergence);
                    if (abs(ce) > 1.5) continue;
                    float w = 1.0 - float(t - reach) / float(fr + 1);
                    wsum += w;
                    osum += w * float(s * t);
                }
            }
            if (wsum > 0.0) {
                bestOff = mix(bestOff, osum / wsum, uStretch);
                holes[eye] = 0.0;
            }
        }
    }
    fragColor = vec4(result / (2.0 * float(reach)) + 0.5, holes);
}
)";
        c.offsetsProg = buildProgramFrom(vs, fs);
        if (c.offsetsProg == 0) {
            VLOGI("2D→3D：遮挡预计算着色器建不起来，退回直接采样");
            return;
        }
        c.offsetsSamplerLoc = glGetUniformLocation(c.offsetsProg, "uDepth");
        c.offsetsDispLoc = glGetUniformLocation(c.offsetsProg, "uDispTexels");
        c.offsetsSrcLoc = glGetUniformLocation(c.offsetsProg, "uSrcSize");
        c.offsetsOutLoc = glGetUniformLocation(c.offsetsProg, "uOutSize");
        c.offsetsSrcRLoc = glGetUniformLocation(c.offsetsProg, "uSrcR");
        c.offsetsManualLoc = glGetUniformLocation(c.offsetsProg, "uDepthManual");
        c.offsetsConvLoc = glGetUniformLocation(c.offsetsProg, "uConvergence");
        c.offsetsFeatherLoc = glGetUniformLocation(c.offsetsProg, "uFeather");
        c.offsetsStretchLoc = glGetUniformLocation(c.offsetsProg, "uStretch");
        c.offsetsEdgeThrLoc = glGetUniformLocation(c.offsetsProg, "uEdgeThr");
        glUseProgram(c.offsetsProg);
        if (c.offsetsSamplerLoc >= 0) glUniform1i(c.offsetsSamplerLoc, 2);
    }
    /*
     * 遮挡表必须线性过滤：它存的是"偏移量"而不是"标签"，相邻像素之间插值才有意义。
     * 用最近邻时，256 宽的深度图铺到 2560 宽的画面就是十像素一块的方块，
     * 立体偏移跟着一块一块跳 —— 这是"边缘发虚、偶尔扭曲"的另一半来源。
     */
    if (!ensureTarget(dst, outW, outH, GL_RGBA8, true)) return;

    GLint prevFbo = 0;
    GLint prevViewport[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_VIEWPORT, prevViewport);

    glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
    glViewport(0, 0, outW, outH);
    glUseProgram(c.offsetsProg);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, depthTex);
    glActiveTexture(GL_TEXTURE0);
    if (c.offsetsDispLoc >= 0) glUniform1f(c.offsetsDispLoc, c.depthDisp * (float) srcW);
    if (c.offsetsSrcLoc >= 0) glUniform2f(c.offsetsSrcLoc, (float) srcW, (float) srcH);
    if (c.offsetsOutLoc >= 0) glUniform2f(c.offsetsOutLoc, (float) outW, (float) outH);
    if (c.offsetsSrcRLoc >= 0) glUniform1i(c.offsetsSrcRLoc, srcIsR8 ? 1 : 0);
    if (c.offsetsManualLoc >= 0) glUniform1i(c.offsetsManualLoc, gDepthPrecision.load() > 0 ? 1 : 0);
    if (c.offsetsConvLoc >= 0) glUniform1f(c.offsetsConvLoc, c.depthConv);
    /* 羽化按每眼 1920 源宽折算成深度图像素，和参考实现同一个口径 */
    if (c.offsetsFeatherLoc >= 0) {
        glUniform1f(c.offsetsFeatherLoc, gStereoFeather.load() * (float) srcW / 1920.f);
    }
    if (c.offsetsStretchLoc >= 0) glUniform1f(c.offsetsStretchLoc, gStereoStretch.load());
    if (c.offsetsEdgeThrLoc >= 0) glUniform1f(c.offsetsEdgeThrLoc, gStereoEdgeThr.load());
    ensureVideoLayerQuad(c);
    glBindVertexArray(c.videoLayerVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);

    /*
     * A/B 对账：这是链路里最贵的 GPU pass，每 60 次打一行，行里带档位与理论采样量，
     * 切档前后直接对比数字，不用靠感觉。
     *
     * 计时口径是 **CPU 提交耗时**（含驱动排队），不是 GPU 执行时间：GPU 打满时队列
     * 堵住，这段会一起变长，所以拿它比 A/B 的相对差异可信；报绝对 GPU 耗时会偏小。
     */
    {
        static long long sCalls = 0;
        static double sMsSum = 0.0;
        static double sMsMax = 0.0;
        const double ms = nowMs() - occlT0;
        sCalls++;
        sMsSum += ms;
        if (ms > sMsMax) sMsMax = ms;
        if (sCalls % 60 == 0) {
            const int reach = (int) ceilf(fabsf(c.depthDisp * (float) srcW) *
                                          (c.depthConv > 1.f - c.depthConv
                                                   ? c.depthConv : 1.f - c.depthConv)) + 2;
            const double taps = (double) outW * (double) outH * 2.0 * (double) (2 * reach - 1);
            VLOGI("2D→3D 遮挡表：输出 %dx%d（源 %dx%d，降 %d 档）reach=%d 约 %.2f 亿次采样/次"
                  "｜最近 60 次 平均 %.2f ms 最大 %.2f ms",
                  outW, outH, srcW, srcH, stereoOcclDiv(), reach, taps / 1e8,
                  sMsSum / 60.0, sMsMax);
            sMsSum = 0.0;
            sMsMax = 0.0;
        }
    }
}

/**
 * 深度上采样（颜色引导，照 DepthRay 第 10 段着色器）。
 *
 * 为什么必须有这一步：模型只在 256x256 上出深度，直接双线性放大到 1080P 时，
 * 深度边缘会糊过物体轮廓 —— 左右眼按这个糊边去错位，物体边上就会出现一条
 * "接不上"的缝，也就是"边缘发虚"。
 *
 * 三种模式（stereo_up_mode）：
 *  · 1 引导（默认）：5×5 窗口内对「低分亮度 / 低分深度」做加权线性回归，再把斜率
 *    用到全分辨率亮度上 —— 深度沿画面的亮暗边界展开，边缘贴住真实轮廓；
 *  · 2 双边：只有颜色相近的邻点参与加权，比回归便宜、但边界处更容易漏；
 *  · 0 双线性：A/B 对照用，能一眼看出引导值不值这次全屏 pass。
 *
 * 只在深度更新时跑一次，不是每帧。guideOes / guide2d 二者只取其一：实时路径的引导
 * 画面是 OES 视频纹理，环形缓冲路径是槽里那一帧的 2D 副本 —— 两条路各用一套程序，
 * 采样器类型不能混。
 */
void renderDepthUpsample(VrContext &c, GLuint depthTex, GLuint guideOes, GLuint guide2d,
                         bool webCrop, int w, int h, RenderTarget &dst) {
    const bool useOes = guideOes != 0;
    if (depthTex == 0 || (guideOes == 0 && guide2d == 0)) return;
    if (w < 64 || h < 64) return;
    UpsamplePipe &pipe = useOes ? c.upOes : c.up2d;

    if (pipe.prog == 0) {
        static const char *vs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos.xy, 0.0, 1.0); }
)";
        static const char *fs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
in vec2 vUv;
uniform sampler2D uDepth;              // RGBA：RGB = 同一帧的低分辨率画面，A = 深度
uniform %SAMPLER% uColor;              // 高分辨率画面（引导）
uniform vec2 uUvScale;
uniform vec2 uUvBias;
uniform int uUpMode;                   // 0 = 双线性（对照） 1 = 引导（默认） 2 = 双边
uniform int uSrcR;                     // 1 = 源是 R32F/R8（取 .r），0 = 源是 RGBA（取 .a）
uniform float uSharp;                  // 分层锐化强度 0..1
uniform float uEdgeSigma;              // 引导回归的正则项 σe
uniform float uSigmaR;                 // 双边模式的色差 σr
out vec4 oColor;
const float SIGMA_S = 1.5;
const float FLAT = 0.05;
float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
void main() {
    vec2 dsize = vec2(textureSize(uDepth, 0));
    if (uUpMode == 0) {
        /* 双线性放大：只拿来对照"引导到底有没有用"，边缘会糊过真实轮廓 */
        oColor = vec4(uSrcR == 1 ? texture(uDepth, vUv).r : texture(uDepth, vUv).a);
        return;
    }
    vec3 hi = texture(uColor, vUv * uUvScale + uUvBias).rgb;
    vec2 lp = vUv * dsize - 0.5;
    ivec2 base = ivec2(floor(lp));
    float gh = luma(hi);
    float sw = 0.0, sg = 0.0, sd = 0.0, sgg = 0.0, sgd = 0.0;
    float num = 0.0, den = 0.0;
    float dlo = 1.0, dhi = 0.0;
    for (int dy = -2; dy <= 2; dy++) {
        for (int dx = -2; dx <= 2; dx++) {
            ivec2 q = clamp(base + ivec2(dx, dy), ivec2(0), ivec2(dsize) - 1);
            vec4 s = texelFetch(uDepth, q, 0);
            vec2 off = vec2(q) - lp;
            float ws = exp(-dot(off, off) / (2.0 * SIGMA_S * SIGMA_S));
            if (uUpMode == 1) {
                /*
                 * 引导：在 (低分亮度, 低分深度) 上做加权线性回归，再把斜率用到
                 * 全分辨率亮度上。画面亮→暗的边界处斜率大，深度沿这条边界展开，
                 * 于是深度边缘贴住真实轮廓而不是糊成一片。
                 */
                /* 低分引导色：老管道的深度图里前三通道就是同一帧的低分画面，直接用；
                 * 新管道（uSrcR=1）那张图只有深度、没有画面，改从本槽的画面纹理取
                 *（同一 uv 映射），否则引导读到的是空，回归算不出权重。 */
                float g = (uSrcR == 1) ? luma(texture(uColor, vUv * uUvScale + uUvBias).rgb) : luma(s.rgb);
                float sv = (uSrcR == 1) ? s.r : s.a;
                sw += ws;
                sg += ws * g;
                sd += ws * sv;
                sgg += ws * g * g;
                sgd += ws * g * sv;
            } else {
                /* 双边：权重 = 空间高斯 × 与高分辨率像素的色差高斯，只信颜色相近的邻点 */
                /* 双边模式同样不能用深度图里不存在的画面通道当色差基准 */
                vec3 cd = hi - ((uSrcR == 1) ? texture(uColor, vUv * uUvScale + uUvBias).rgb : s.rgb);
                float w = ws * exp(-dot(cd, cd) / (2.0 * uSigmaR * uSigmaR));
                num += w * ((uSrcR == 1) ? s.r : s.a);
                den += w;
            }
            float sv2 = (uSrcR == 1) ? s.r : s.a;
            dlo = min(dlo, sv2);
            dhi = max(dhi, sv2);
        }
    }
    float d;
    if (uUpMode == 1) {
        float inv = 1.0 / max(sw, 1e-6);
        float mg = sg * inv;
        float md = sd * inv;
        float varG = max(sgg * inv - mg * mg, 0.0);
        float covGD = sgd * inv - mg * md;
        float a = covGD / (varG + max(uEdgeSigma * uEdgeSigma, 1e-6));
        d = clamp(md + a * (gh - mg), dlo, dhi);
    } else {
        d = num / max(den, 1e-6);
    }
    /*
     * 分层锐化：把窗口内的深度按 S 曲线推向两端，前后景分层更干脆。
     * 窗口跨度小于 FLAT 视为平坦面，不动它 —— 平坦面上推只会放大噪声，
     * 单帧噪声在立体画面里就是画面边缘的麻点。
     */
    float span = dhi - dlo;
    if (uSharp > 0.0 && span >= FLAT) {
        float u = clamp((d - dlo) / max(span, 1e-6), 0.0, 1.0);
        d = mix(d, dlo + span / (1.0 + exp(-24.0 * (u - 0.5))), uSharp);
    }
    oColor = vec4(d);
}
)";
        pipe.prog = buildProgramWithSampler(vs, fs, useOes ? "samplerExternalOES" : "sampler2D");
        if (pipe.prog == 0) {
            VLOGI("2D→3D：深度上采样着色器建不起来，退回直接放大");
            return;
        }
        pipe.depthLoc = glGetUniformLocation(pipe.prog, "uDepth");
        pipe.colorLoc = glGetUniformLocation(pipe.prog, "uColor");
        pipe.uvScaleLoc = glGetUniformLocation(pipe.prog, "uUvScale");
        pipe.uvBiasLoc = glGetUniformLocation(pipe.prog, "uUvBias");
        pipe.upModeLoc = glGetUniformLocation(pipe.prog, "uUpMode");
        pipe.sharpLoc = glGetUniformLocation(pipe.prog, "uSharp");
        pipe.edgeSigmaLoc = glGetUniformLocation(pipe.prog, "uEdgeSigma");
        pipe.sigmaRLoc = glGetUniformLocation(pipe.prog, "uSigmaR");
        glUseProgram(pipe.prog);
        if (pipe.depthLoc >= 0) glUniform1i(pipe.depthLoc, 2);
        if (pipe.colorLoc >= 0) glUniform1i(pipe.colorLoc, 0);
    }
    if (!ensureTarget(dst, w, h, GL_R8, true)) return;
    ensureVideoLayerQuad(c);

    GLint prevFbo = 0;
    GLint prevViewport[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_VIEWPORT, prevViewport);

    glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
    glViewport(0, 0, w, h);
    glUseProgram(pipe.prog);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, depthTex);
    glActiveTexture(GL_TEXTURE0);
    if (useOes) {
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, guideOes);
    } else {
        glBindTexture(GL_TEXTURE_2D, guide2d);
    }
    if (pipe.uvScaleLoc >= 0) {
        glUniform2f(pipe.uvScaleLoc, webCrop ? gWebUvW.load() : 1.f,
                    webCrop ? gWebUvH.load() : 1.f);
    }
    if (pipe.uvBiasLoc >= 0) {
        glUniform2f(pipe.uvBiasLoc, webCrop ? gWebUvX.load() : 0.f,
                    webCrop ? gWebUvY.load() : 0.f);
    }
    if (pipe.upModeLoc >= 0) glUniform1i(pipe.upModeLoc, gStereoUpMode.load());
    {
        GLint srcr = glGetUniformLocation(pipe.prog, "uSrcR");
        if (srcr >= 0) glUniform1i(srcr, localZeroCopy() ? 1 : 0);
    }
    if (pipe.sharpLoc >= 0) glUniform1f(pipe.sharpLoc, gStereoSharp.load());
    if (pipe.edgeSigmaLoc >= 0) glUniform1f(pipe.edgeSigmaLoc, gStereoEdgeSigma.load());
    if (pipe.sigmaRLoc >= 0) glUniform1f(pipe.sigmaRLoc, 0.12f);
    glBindVertexArray(c.videoLayerVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    c.depthUpDirty = false;
}

/**
 * 把一份深度打包成 RGBA8 传进目标纹理（RGB = 这一帧的低分画面，A = 深度）。
 *
 * 为什么把颜色也塞进同一张纹理：引导放大要拿低分辨率的颜色和高分辨率画面比亮度。
 * 颜色必须属于同一帧 —— 拿别的帧的颜色当引导，深度边缘会贴到错的地方。
 */
/**
 * 浮点/半浮点深度上传（16 位或 32 位来源）。
 *
 * 与 8 位那条的区别：不再打包低分颜色（引导上采样那条路只在 8 位档用），
 * 行序与取反规则保持一致 —— 翻行是 2026-11-26 定案的，任何精度都必须翻。
 */
bool uploadDepthFloatToTarget(RenderTarget &t, const std::vector<float> &depth, int w, int h,
                              int precision) {
    if (w <= 0 || h <= 0 || depth.size() != (size_t) w * h) return false;
    const GLint fmt = precision >= 2 ? GL_R32F : GL_R16F;
    /* 半浮点/浮点没有硬件线性过滤，采样侧手算双线性（uDepthManual=1） */
    if (!ensureTarget(t, w, h, fmt, false)) return false;
    const bool invert = gDepthInvert.load() != 0;
    const bool flip = true;   // 与 8 位那条一致：抓帧第 0 行是画面底部，必须翻
    std::vector<float> out((size_t) w * h);
    for (int y = 0; y < h; y++) {
        const int sy = flip ? (h - 1 - y) : y;
        for (int x = 0; x < w; x++) {
            const float v = depth[(size_t) sy * w + x];
            out[(size_t) y * w + x] = invert ? (1.f - v) : v;
        }
    }
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_FLOAT, out.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

bool uploadDepthToTarget(RenderTarget &t, const std::vector<unsigned char> &depth, int w, int h,
                         const std::vector<unsigned char> &lowColor) {
    if (w <= 0 || h <= 0 || depth.size() != (size_t) w * h) return false;
    if (!ensureTarget(t, w, h, GL_RGBA8, true)) return false;
    const bool haveColor = lowColor.size() == (size_t) w * h * 4;
    /*
     * 深度方向在这里一次定死（depth_invert），纹理里永远是「越大越远」。
     *
     * 不能在着色器里各读各的取反：上采样那趟取反、补洞的最小值搜索不取反、
     * 遮挡表那趟又不取反，三处约定不一致时补洞就会取到前景，边缘冒出亮条。
     */
    const bool invert = gDepthInvert.load() != 0;
    std::vector<unsigned char> rgba((size_t) w * h * 4);
    /*
     * 翻行：抓帧读回的第 0 行是画面**底部**（FBO 底），而深度纹理按 v 采样、v=0 是画面
     * **顶部**。不翻的话整幅深度上下颠倒 —— 银幕灰度图人形头朝下，立体层里斜向/尖角物体
     * 会镜像出一条水渍状斜带（竹竿成 X、三角成倒三角）。2026-11-26 父亲实测定案。
     */
    for (int y = 0; y < h; y++) {
        const int sy = h - 1 - y;
        for (int x = 0; x < w; x++) {
            const size_t i = (size_t) y * w + x;
            const size_t src = (size_t) sy * w + x;
            rgba[i * 4 + 0] = haveColor ? lowColor[src * 4 + 0] : 128;
            rgba[i * 4 + 1] = haveColor ? lowColor[src * 4 + 1] : 128;
            rgba[i * 4 + 2] = haveColor ? lowColor[src * 4 + 2] : 128;
            rgba[i * 4 + 3] = invert ? (unsigned char) (255 - depth[src]) : depth[src];
        }
    }
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

/**
 * 取走 Kotlin 侧算好的深度。
 *
 * seq >= 0 的是环形缓冲里某一帧的结果（必须落进那一槽），seq < 0 的是实时路径的。
 * 两条路互不串用：给实时路径喂一份"旧帧的深度"，正是边缘错位的来源。
 */
bool takeDepthResultF(std::vector<float> &out, int *w, int *h, long long *seq) {
    if (!gDepthFreshF.load()) return false;
    std::lock_guard<std::mutex> lk(gDepthMutex);
    out.swap(gDepthStageF);
    *w = gDepthStageW.load();
    *h = gDepthStageH.load();
    *seq = gDepthStageSeq.load();
    gDepthFreshF.store(false);
    return true;
}

bool takeDepthResult(std::vector<unsigned char> &out, int *w, int *h, long long *seq) {
    if (!gDepthFresh.load()) return false;
    std::lock_guard<std::mutex> lk(gDepthMutex);
    out.swap(gDepthStage);
    *w = gDepthStageW.load();
    *h = gDepthStageH.load();
    *seq = gDepthStageSeq.load();
    gDepthFresh.store(false);
    return true;
}

/** 实时路径：把刚到的深度传到共享深度图，交给后面两趟（遮挡表 + 引导上采样） */
void uploadDepthIfFresh(VrContext &c) {
    {
        std::vector<float> fb;
        int fw = 0, fh = 0;
        long long fseq = -1;
        if (takeDepthResultF(fb, &fw, &fh, &fseq)) {
            if (fseq < 0 && uploadDepthFloatToTarget(c.depth, fb, fw, fh,
                                                     gDepthPrecision.load())) {
                c.depthUpDirty = true;
            }
            return;
        }
    }
    std::vector<unsigned char> buf;
    int w = 0;
    int h = 0;
    long long seq = -1;
    if (!takeDepthResult(buf, &w, &h, &seq)) return;
    if (seq >= 0) return;    // 环里的结果，环那条路自己收
    if (localZeroCopy() && c.depth.tex != 0) {
        /* S3：深度结果不回内存，直接从模型输出 SSBO 写成深度纹理 */
        depthGlPipeDepthToTexture(c.depth.tex, c.depth.w, c.depth.h, gDepthInvert.load());
        c.depthUpDirty = true;
    } else if (uploadDepthToTarget(c.depth, buf, w, h, c.depthGrabPixels)) {
        c.depthUpDirty = true;
    }
}

void ensureDepthTexture(VrContext &c) {
    if (c.depth.tex != 0) return;
    constexpr int W = 256;
    constexpr int H = 144;
    std::vector<unsigned char> px((size_t) W * H);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const float u = (float) x / (float) (W - 1);
            const float v = (float) y / (float) (H - 1);
            const float d = 0.5f + 0.45f * sinf(u * 6.2831853f * 1.5f + v * 2.f);
            px[(size_t) y * W + x] = (unsigned char) (fminf(fmaxf(d, 0.f), 1.f) * 255.f);
        }
    }
    if (!ensureTarget(c.depth, W, H, GL_RGBA8, true)) return;
    std::vector<unsigned char> rgba;
    rgba.reserve((size_t) W * H * 4);
    for (int i = 0; i < W * H; i++) {
        rgba.push_back(128);
        rgba.push_back(128);
        rgba.push_back(128);
        rgba.push_back(px[(size_t) i]);
    }
    glBindTexture(GL_TEXTURE_2D, c.depth.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    VLOGI("2D→3D：深度图就绪（假深度 %dx%d，仅用于验证管线）", W, H);
}

/*
 * ============================ 画面环形缓冲（stereo_ring） ============================
 *
 * 干什么：把每一帧画面拷进槽里，晚 delayMs 再上屏；深度按帧序号回到它自己那一槽。
 *
 * 为什么：推理要几十毫秒，而"深度用最近一次结果"意味着上屏的深度图比画面晚好几帧 ——
 * 动态场景里物体边缘就会朝反方向错开。配对（画面与深度同一帧）是「边缘不错位」的
 * 正解，比把推理再提速更根本。
 *
 * 兜底：建环失败、显存不足、纹理不完整，一律整功能关闭并退回实时路径。画面照常出，
 * 绝不因为配对做不成而黑屏。
 */

/**
 * 环里放几个槽：照 DepthRay 的算法。
 *
 * 它的规则是「按 126.5MB 像素预算算能用几槽，1080p 及以下固定 5 槽」——
 * 4K 一槽 33MB 得 4 槽（它的日志：4 slots at 3840x2160, 126 MB），1080p 一槽 8MB
 * 本可以放 15 槽，但没有意义：延迟再长只是多等，所以封在 5 槽。
 * 槽数直接决定环能装多长的延迟，写死会在大分辨率上把延迟截断。
 */
int ringSlotCount(int w, int h) {
    const long long px = (long long) w * h;
    if (px <= 0) return 0;
    if (px > 11063296LL) return 0;            // 4K 以上不建环（一槽 33MB，显存吃不消）
    const int budgeted = (int) (132710400LL / (px * 4));
    /*
     * 1080p 及以下给到 12 槽：一槽约 6MB，12 槽 72MB。
     * 槽数决定环能装多长的延迟 —— 深度推理一次要 100ms 上下，5 槽只装得下
     * 4 个帧间隔（约 56ms），配不上就只能整片关掉逐帧配对（2026-11-01 实测：
     * 环建起来了却因为装不下而关死）。
     */
    /*
     * 12 槽：一槽约 6MB，共 72MB。试过加到 16 槽（96MB），
     * 头显那边内存直接被压满、报 OutOfMemory 崩掉，退回来。
     */
    if (px <= 5636096LL) return 12;
    return budgeted;
}

/**
 * 报一次"这一帧为什么没建环"。同一个原因只报一次（环每帧都会问一遍）。
 *
 * 为什么要一个**不挂 log_verbose 开关**的日志：环整条链在此之前只有"建起来之后"的日志，
 * 建不起来的那几种原因一旦静默，装机时只能在诊断行里看到「环=0」，无从下手。
 * 环是不是建起来，是排查立体效果的第一分叉点，这条证据不能因为开关没开就丢。
 */
void ringSkip(VrContext &c, int code, const char *why) {
    if (c.ringSkipCode == code) return;
    c.ringSkipCode = code;
    LOGI_RAW("环形缓冲：跳过（原因：%s）", why);
}

void releaseRing(VrContext &c) {
    for (RingSlot &s : c.ringSlots) {
        releaseTarget(s.color);
        releaseTarget(s.depth);
        s.lowColor.clear();
    }
    c.ringSlots.clear();
    releaseTarget(c.ringOffsets);
    releaseTarget(c.ringUp);
    c.ringCount = 0;
    c.ringW = 0;
    c.ringH = 0;
    c.ringNext = 0;
    c.ringActive = false;
    c.ringArtifactsSeq = -1;
    c.ringArtifactsLowW = 0;
}

/** 清空环（seek / 换片）：槽里的旧画面绝不能再上屏 */
void flushRing(VrContext &c) {
    for (RingSlot &s : c.ringSlots) {
        s.hasFrame = false;
        s.depthReady = false;
        s.seq = -1;
        s.tsMs = 0;
        s.depthMs = 0;
        s.lowColor.clear();
    }
    c.ringNext = 0;
    c.ringArtifactsSeq = -1;
    c.ringLastPushMs = 0;
    VLOGI("环形缓冲：已清空（跳转或换片，等深度重新追上）");
}

/**
 * 建 / 重建环形缓冲。返回 false 表示这次用不了环，调用方走实时路径。
 *
 * ringOffForFile 是「这一片不需要再试了」：只在明确不该建环的情况下置位，
 * 之后同一片不再反复建环拆环（每建一次就是几十 MB 的显存抖动）。
 */
bool ensureRing(VrContext &c, int w, int h) {
    if (c.ringFailed) {
        ringSkip(c, 1, "槽拷贝链路建不起来，本进程已整功能关闭（失败原因见那条日志）");
        return false;
    }
    if (w > 0 && h > 0 && c.ringFailedW == w && c.ringFailedH == h) {
        ringSkip(c, 8, "这个尺寸建不起来过（像素超限或显存不够），换分辨率才再试");
        return false;
    }
    if (c.ringOffForFile) {
        ringSkip(c, 2, "这一片的延迟超过环能装的长度（DepthRay 的 zero age off），不再配对");
        return false;
    }
    if (c.ringActive && c.ringW == w && c.ringH == h) {
        c.ringSkipCode = 0;
        return true;
    }
    releaseRing(c);
    const int n = ringSlotCount(w, h);
    if (n < 2) {
        /*
         * 1 槽装不下任何延迟（环能装的延迟 = (槽数-1) 个帧间隔），2 槽起才有意义。
         * 照 DepthRay 的规则，像素数没超上限就按预算算几槽，算得出几槽就建几槽 ——
         * 不额外要求"至少 3 槽"，那是自己加的紧箍咒。
         */
        ringSkip(c, 3, (w <= 0 || h <= 0)
                              ? "画面尺寸无效（还没拿到视频分辨率）"
                              : "像素数超过 11,063,296（约 4K 以上不建环，一槽 33MB 显存吃不消）");
        c.ringFailedW = w;
        c.ringFailedH = h;
        return false;
    }
    if (c.ringCopyProg == 0) {
        static const char *vs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos.xy, 0.0, 1.0); }
)";
        static const char *fs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
in vec2 vUv;
uniform samplerExternalOES uTexture;
out vec4 oColor;
void main() { oColor = vec4(texture(uTexture, vUv).rgb, 1.0); }
)";
        c.ringCopyProg = buildProgramFrom(vs, fs);
        if (c.ringCopyProg == 0) {
            ringSkip(c, 4, "槽拷贝着色器建不起来（OES→2D 那一趟链接失败，见上面的着色器报错）");
            c.ringFailed = true;
            return false;
        }
        c.ringCopyTexLoc = glGetUniformLocation(c.ringCopyProg, "uTexture");
        glUseProgram(c.ringCopyProg);
        if (c.ringCopyTexLoc >= 0) glUniform1i(c.ringCopyTexLoc, 0);
    }
    c.ringSlots.resize((size_t) n);
    for (int i = 0; i < n; i++) {
        if (!ensureTarget(c.ringSlots[(size_t) i].color, w, h, GL_RGBA8, true)) {
            ringSkip(c, 5, "槽纹理或帧缓冲建不起来（显存不足，见上面的离屏目标报错）");
            releaseRing(c);
            c.ringFailedW = w;
            c.ringFailedH = h;
            return false;
        }
    }
    c.ringW = w;
    c.ringH = h;
    c.ringCount = n;
    c.ringNext = 0;
    c.ringActive = true;
    c.ringArtifactsSeq = -1;
    c.ringDelayUpdatedMs = 0;
    c.ringLateMs.clear();
    /*
     * 起播先按 55ms 种一个延迟（DepthRay 在同一台机器上量到的值），
     * 攒够 8 个样本后一秒内改成实测 p90 —— 开头那一秒不至于一直显示最新帧、深度却还是旧的。
     */
    /*
     * 起始就按"深度大概晚一百多毫秒"给，别从 55 毫秒起步。
     * 自适应要攒够 8 个样本才动（约一秒），这之前画面全是平面，
     * 观感就是"打开 3D 要碰运气"。
     */
    c.ringDelayMs = 140.f;
    c.ringFrameMs = 0.f;
    c.ringLastPushMs = 0;
    const long long mb = (long long) n * w * h * 4 / (1024 * 1024);
    c.ringSkipCode = 0;
    c.ringFailedW = 0;
    c.ringFailedH = 0;
    LOGI_RAW("环形缓冲：%d 槽 每槽 %dx%d 共 %lldMB（延迟按深度迟到的 p90 自适应）", n, w, h, mb);
    return true;
}

/**
 * 把这一帧画面拷进下一个槽，并从**这一槽的副本**抓低分图提交推理。
 *
 * 抓帧必须用槽里的副本，不能用解码器纹理：解码器纹理下一帧就被换掉了，推理要的却是
 * "这一帧"；用解码器纹理抓，深度就成了后面某一帧的，配对白做。
 */
/*
 * 三维播放时给"画面进槽"加一道节流（2026-11-13 父亲拍板：不追 72 帧，优先配对率）。
 *
 * 配对率的天花板 = 画面帧间隔 ÷ 深度耗时。深度一次约 50ms，72Hz 下帧间隔 14ms，
 * 上限只有 28%，实测 16% 已经贴着上限 —— 这也是画面里"同一深度裂成两块"的接缝来源。
 * 把进槽节奏限到 30 帧（间隔 33ms），上限提到 66%，画面帧才有机会配到自己的深度。
 *
 * 只节流"进槽"，渲染仍是 72Hz、头动照常跟手；中间那些帧复用槽里已有的画面。
 */
static long long gRingPushLastMs = 0;
static bool ringPushDue(VrContext &c) {
    if (gStereo3d.load() == 0) return true;          // 2D 不节流
    const double now = (double) nowMs();
    const double gapMs = 1000.0 / 30.0;              // 30 帧
    if (gRingPushLastMs != 0 && (now - (double) gRingPushLastMs) < gapMs) return false;
    gRingPushLastMs = (long long) now;
    return true;
}

void pushRingFrame(VrContext &c, GLuint oesSrc) {
    RingSlot &s = c.ringSlots[(size_t) c.ringNext];
    c.ringNext = (c.ringNext + 1) % c.ringCount;
    const double now = nowMs();
    if (c.ringLastPushMs > 0) {
        const float dt = (float) (now - (double) c.ringLastPushMs);
        if (dt > 1.f && dt < 200.f) {
            c.ringFrameMs = c.ringFrameMs > 1.f ? c.ringFrameMs * 0.8f + dt * 0.2f : dt;
        }
    }
    c.ringLastPushMs = (long long) now;

    GLint prevFbo = 0;
    GLint prevViewport[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_VIEWPORT, prevViewport);

    glBindFramebuffer(GL_FRAMEBUFFER, s.color.fbo);
    glViewport(0, 0, s.color.w, s.color.h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    /*
     * 槽里存的就是视频层那张纹理的原样内容：显示、抓帧、引导上采样三处都按满幅取，
     * 与直采路径看的是同一幅画面。
     */
    glUseProgram(c.ringCopyProg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, oesSrc);
    ensureVideoLayerQuad(c);
    glBindVertexArray(c.videoLayerVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);

    s.seq = ++c.ringSeq;
    s.tsMs = (long long) now;
    s.hasFrame = true;
    s.depthReady = false;
    s.depthMs = 0;
    c.ringStatPushed++;

    /*
     * 抓帧按帧号节流（每 depthEveryN() 帧一次），不是每帧都抓：CPU 推理占四个核，
     * 每帧都抓会把渲染线程的读回和整机解码一起拖慢。没抓的那两槽不带深度，
     * 上屏时沿用最近一次的深度图（见 buildRingArtifacts 的调用处）。
     */
    if (depthGrabDue(c)) {
        c.depthLastGrabMs = (long long) now;
        /* 像素是异步读回来的，低分彩色由 fetchDepthGrab 按同一帧号回填 */
        if (!grabDepthFrame(c, s.color.tex, false, true, s.seq)) {
            s.lowColor.clear();
        }
    } else {
        s.lowColor.clear();
    }
}

/** 收下环里的深度结果（按帧序号落槽），并记下这一帧的迟到量 */
void applyRingDepth(VrContext &c) {
    if (localZeroCopy()) {
        /* 显存直写：深度 40~60 毫秒才更新一次，只有推理产出新结果时才写一次；
         * 写入用"全屏四边形 + 片元着色器"，RGB=这一帧的低分画面（引导用）、A=深度。
         * 行序：目标 v=0 是顶部，模型输出与输入画面都是顶行在前，所以这里不翻。 */
        static int lastSeq = -1;
        const int seqNow = depthGlPipeOutSeq();
        if (seqNow == lastSeq) return;
        lastSeq = seqNow;
        if (!depthGlPipeGlEnsure()) return;
        const long long want = gPipeGrabSeq.load();
        for (RingSlot &s2 : c.ringSlots) {
            if (!s2.hasFrame || s2.seq != want) continue;
            /* 固定按 512×288 重建，与老管道 uploadDepthToTarget 完全一致：
             * 早先改成"只在没有时建"，理由是避免和上采样抢尺寸 —— 那个判断是错的
             *（读回版每次都重建，画面完全正常）。 */
            /* 照 4XVR：单通道 R32F + 计算程序直写，不绑帧缓冲（不存在同图既读又写） */
            if (!ensureImageTexture(s2.depth, 512, 288, GL_R32F)) return;
            static GLuint lastDepthTex = 0;
            /* 区间用当帧的 2%/98% 分位（推理线程每 20 次刷新一次），不再写死。
             * 写死的那对数（0.05~0.10）与实际分布（约 0.002~0.11）差得太远，
             * 绝大多数像素被压成 0 或 1，深度图退化成二值。 */
            float spanLo = 0.f, spanHi = 1.f;
            depthGlPipeGetSpan(&spanLo, &spanHi);
            depthGlPipeNormDepth(s2.depth.tex, lastDepthTex, spanLo, spanHi, 0.85f, gDepthInvert.load(),
                                 lastDepthTex == 0 ? 1 : 0);
            depthGlPipeProbeTexture(s2.depth.tex, "环主路");
            lastDepthTex = s2.depth.tex;
            s2.depthReady = true;
            s2.depthMs = (long long) nowMs();
            c.ringLateMs.push_back((float) (s2.depthMs - s2.tsMs));
            if (c.ringLateMs.size() > 64) c.ringLateMs.erase(c.ringLateMs.begin());
            static int pipeLog = 0;
            if (++pipeLog % 60 == 0) {
                LOGI_RAW("新管线(直写)：深度已写入槽 %lld（%dx%d），刷新 %d 次",
                         (long long) s2.seq, s2.depth.w, s2.depth.h, pipeLog);
            }
            break;
        }
        /* 兜底（照老管道）：深度迟到、原帧已被顶掉时，补给"最新还没有深度"的那一帧，
         * 宁可深度旧一点，也不要让画面退回平面 —— 否则运动镜头就是重影。 */
        RingSlot *newest = nullptr;
        for (RingSlot &s2 : c.ringSlots) {
            if (!s2.hasFrame || s2.depthReady) continue;
            if (newest == nullptr || s2.tsMs > newest->tsMs) newest = &s2;
        }
        if (newest != nullptr) {
            if (!ensureImageTexture(newest->depth, 512, 288, GL_R32F)) return;
            static GLuint lastDepthTex2 = 0;
            float spanLo2 = 0.f, spanHi2 = 1.f;
            depthGlPipeGetSpan(&spanLo2, &spanHi2);
            depthGlPipeNormDepth(newest->depth.tex, lastDepthTex2, spanLo2, spanHi2, 0.85f, gDepthInvert.load(),
                                 lastDepthTex2 == 0 ? 1 : 0);
            depthGlPipeProbeTexture(newest->depth.tex, "环兜底");
            lastDepthTex2 = newest->depth.tex;
            newest->depthReady = true;
            newest->depthMs = (long long) nowMs();
        }
        return;
    }
    {
        std::vector<float> fb;
        int fw = 0, fh = 0;
        long long fseq = -1;
        if (takeDepthResultF(fb, &fw, &fh, &fseq)) {
            for (RingSlot &s2 : c.ringSlots) {
                if (!s2.hasFrame || s2.seq != fseq) continue;
                if (!uploadDepthFloatToTarget(s2.depth, fb, fw, fh, gDepthPrecision.load())) return;
                s2.depthReady = true;
                s2.depthMs = (long long) nowMs();
                c.ringLateMs.push_back((float) (s2.depthMs - s2.tsMs));
                if (c.ringLateMs.size() > 64) c.ringLateMs.erase(c.ringLateMs.begin());
                return;
            }
            c.ringStatStale++;
            return;
        }
    }
    std::vector<unsigned char> buf;
    int w = 0;
    int h = 0;
    long long seq = -1;
    if (!takeDepthResult(buf, &w, &h, &seq)) return;
    if (seq < 0) {
        c.ringStatStale++;
        return;
    }
    for (RingSlot &s : c.ringSlots) {
        if (!s.hasFrame || s.seq != seq) continue;
        if (!uploadDepthToTarget(s.depth, buf, w, h, s.lowColor)) return;
        s.depthReady = true;
        s.depthMs = (long long) nowMs();
        c.ringLateMs.push_back((float) (s.depthMs - s.tsMs));
        /* 样本 64：分位数要稳，样本太少一次慢推理就把延迟顶高（DepthRay 也用 64） */
        if (c.ringLateMs.size() > 64) c.ringLateMs.erase(c.ringLateMs.begin());
        return;
    }
    /*
     * 迟到超过环能装的范围（远程推理 200 毫秒、环只有一百多毫秒）：那一槽早被顶掉了。
     * 这时候整片出平面比用一张旧深度更糟 —— 观感是"3D 时有时无、快进后半天不出来"。
     * 退一步把这张深度给最新的、还没有深度的那一槽，等于用上一帧的立体垫着，
     * 画面继续更新、深度略旧（DepthRay 在环满时也是这么放的）。
     */
    RingSlot *newest = nullptr;
    for (RingSlot &s : c.ringSlots) {
        if (!s.hasFrame || s.depthReady) continue;
        if (newest == nullptr || s.tsMs > newest->tsMs) newest = &s;
    }
    if (newest != nullptr &&
        uploadDepthToTarget(newest->depth, buf, w, h, newest->lowColor)) {
        newest->depthReady = true;
        newest->depthMs = (long long) nowMs();
        c.ringStatStale++;
        return;
    }
    c.ringStatStale++;   // 那一槽已经被新画面顶掉了
}

/**
 * 延迟自适应：深度迟到量的 90 分位数（样本 64）+ 一小段 render lead，每秒重算一次。
 *
 * 取 p90 而不是最大值：延迟要盖住慢的那几次推理，否则总有几帧的深度赶不上、只能出平面；
 * 用最大值又会被一次异常推理永久抬高。DepthRay 的日志口径就是
 * 「maps up %.1f ms after their frame was due at the 90th percentile of 64, render lead %.1f ms」。
 *
 * render lead = 从深度到站到那一帧真正上屏之间还要走的一帧（提交与合成），
 * 按 DepthRay 的「80 percent of the player's vsync」上限折算，取 0.8 个帧间隔。
 * 环装不下这个延迟时按环的上限截断，不整片关掉：关掉就等于退回"深度永远是最新那张"，
 * 边缘错位立刻回来。截断的代价是画面早放一点，深度仍然逐帧配对。
 */
void updateRingDelay(VrContext &c) {
    const double now = nowMs();
    if (now - (double) c.ringDelayUpdatedMs < 1000.0) return;
    c.ringDelayUpdatedMs = (long long) now;
    if (c.ringLateMs.size() < 8) return;
    std::vector<float> v = c.ringLateMs;
    std::sort(v.begin(), v.end());
    const float p90 = v[(size_t) ((float) (v.size() - 1) * 0.90f)];
    const float frameMs = c.ringFrameMs > 1.f ? c.ringFrameMs : (1000.f / 90.f);
    /* 补偿上限 80% 一个显示周期（面板 90Hz），再大就等于让画面白等 */
    constexpr float kVsyncMs = 1000.f / 90.f;
    const float leadMs = fminf(0.8f * frameMs, 0.8f * kVsyncMs);
    const float wanted = fminf(200.f, p90 + leadMs);
    /* 环能装下的延迟 = (槽数 - 1) 个帧间隔：最后一槽推进去之后就没有"更晚的帧"了 */
    const float ringSpan = (float) (c.ringCount - 1) * frameMs;
    /*
     * 环装不下想要的延迟时，按环能装的上限截断，而不是整片关掉。
     *
     * DepthRay 的原文里环满了就是"early with the ring full"——画面早放一点，
     * 深度仍然逐帧配对；关掉逐帧配对等于退回"深度永远是最新那张"，
     * 边缘错位立刻回来（2026-11-01 父亲实测：环建起来了但立体没改善）。
     */
    /*
     * 手动指定延迟：远程推理的迟到是"网络 + 推理"两段固定开销，
     * 自动 p90 在配对稀疏时估不准，直接给一个能盖住它的值最省事。
     */
    const float ov = gRingDelayOverride.load();
    if (ov > 1.f) {
        c.ringDelayMs = ov < ringSpan ? ov : ringSpan;
        return;
    }
    if (wanted > ringSpan) {
        static double lastClampLogMs = 0;
        if (now - lastClampLogMs > 5000.0) {
            lastClampLogMs = now;
            LOGI_RAW("环形缓冲：延迟按环上限截断（想要 %.0fms，%d 槽装得下 %.0fms，%.1f fps）",
                     (double) wanted, c.ringCount, (double) ringSpan, (double) (1000.f / frameMs));
        }
        c.ringDelayMs = ringSpan;
        return;
    }
    if (fabsf(wanted - c.ringDelayMs) > 1.f) {
        VLOGI("环形缓冲：延迟 %.0fms（深度迟到 p90=%.0fms，样本 %d，render lead %.1fms，"
              "槽 %d，环装得下 %.0fms）",
             (double) wanted, (double) p90, (int) v.size(), (double) leadMs, c.ringCount,
             (double) ringSpan);
    }
    c.ringDelayMs = wanted;
}

/**
 * 选这一帧上屏的槽：时间戳不晚于 now − 延迟的最新那一槽。
 *
 * 必须是"最新"那一槽，不能退去挑深度已就绪的更老槽 —— 推理是每 3 帧一次，
 * 按深度就绪挑就等于每 3 帧才换一次画面，观感是掉到三分之一的帧率。
 * 中间两帧的画面照常更新，深度沿用最近一次（见选槽之后那段）。
 */
int pickRingSlot(VrContext &c) {
    const double due = nowMs() - (double) c.ringDelayMs;
    int newestDue = -1;
    int oldest = -1;
    for (int i = 0; i < c.ringCount; i++) {
        const RingSlot &s = c.ringSlots[(size_t) i];
        if (!s.hasFrame) continue;
        if (oldest < 0 || s.tsMs < c.ringSlots[(size_t) oldest].tsMs) oldest = i;
        if ((double) s.tsMs > due) continue;
        if (newestDue < 0 || s.tsMs > c.ringSlots[(size_t) newestDue].tsMs) newestDue = i;
    }
    if (newestDue < 0) {
        /* 刚起播 / 刚跳转：还没攒够延迟那么久，先拿最老的那一槽顶上 */
        c.ringStatShort++;
        return oldest;
    }
    return newestDue;
}

/**
 * 给显示槽算遮挡表与上采样深度。
 *
 * 只在换槽（或视差参数被改）时重算一次 —— 同一槽会被连续显示好几帧。
 * 引导画面必须用**这一槽自己的画面**，深度边缘才贴得住这一帧的轮廓。
 */
void buildRingArtifacts(VrContext &c, RingSlot &s, int upW, int upH) {
    if (!s.depthReady || s.depth.tex == 0) return;
    const bool sameSeq = c.ringArtifactsSeq == s.seq;
    const bool sameDisp = fabsf(c.ringArtifactsDisp - c.depthDisp) < 1e-6f &&
                          fabsf(c.ringArtifactsConv - c.depthConv) < 1e-6f;
    /* 上采样参数一改也要重算：否则要等到下一次换片才看到效果，调参等于没生效 */
    const bool sameUp = c.ringArtifactsUpMode == gStereoUpMode.load() &&
                        fabsf(c.ringArtifactsSharp - gStereoSharp.load()) < 1e-4f &&
                        fabsf(c.ringArtifactsSigma - gStereoEdgeSigma.load()) < 1e-5f &&
                        fabsf(c.ringArtifactsStretch - gStereoStretch.load()) < 1e-4f &&
                        fabsf(c.ringArtifactsFeather - gStereoFeather.load()) < 1e-3f &&
                        c.ringArtifactsDense == gStereoEdgeDense.load() &&
                        c.ringArtifactsOcclDiv == stereoOcclDiv();
    if (sameSeq && sameDisp && sameUp) return;
    /*
     * 顺序要紧：先做边缘保持上采样，再用**上采样后的全分辨率深度**算偏移表。
     * 偏移表输出半分辨率，横向采样点比原来的低分深度密一倍，边缘处的偏移
     * 不再是一格一格的方块；平坦区域靠双线性铺开，等于自动在细节处加密。
     *
     * 输出尺寸再由 stereo_occl_div 降档：那趟是这条链路里最贵的 pass（每像素每眼扫
     * 2·reach+1 步），降半档采样量就到四分之一。偏移表按 UV 采样，与自身分辨率解耦，
     * 所以降档只影响偏移精度、不影响对齐。
     */
    const int div = stereoOcclDiv();
    const bool dense = gStereoEdgeDense.load() == 1;
    static int upCalls = 0;
    if (++upCalls % 60 == 1) {
        LOGE("上采样诊断：第 %d 次进入（槽 seq=%lld，源 %dx%d → %dx%d，模式 %d）", upCalls,
             (long long) s.seq, s.depth.w, s.depth.h, upW, upH, gStereoUpMode.load());
    }
    renderDepthUpsample(c, s.depth.tex, 0, s.color.tex, false, upW, upH, c.ringUp);
    depthGlPipeProbeTexture(c.ringUp.tex, "上采样输出");
    const int srcW = dense ? upW : s.depth.w;
    const int srcH = dense ? upH : s.depth.h;
    renderOffsets(c, dense ? c.ringUp.tex : s.depth.tex, srcW, srcH,
                  std::max(64, srcW / div), std::max(36, srcH / div),
                  c.ringOffsets, dense);
    c.ringArtifactsSeq = s.seq;
    c.ringArtifactsLowW = dense ? upW : s.depth.w;
    c.ringArtifactsDisp = c.depthDisp;
    c.ringArtifactsConv = c.depthConv;
    c.ringArtifactsUpMode = gStereoUpMode.load();
    c.ringArtifactsSharp = gStereoSharp.load();
    c.ringArtifactsSigma = gStereoEdgeSigma.load();
    c.ringArtifactsStretch = gStereoStretch.load();
    c.ringArtifactsFeather = gStereoFeather.load();
    c.ringArtifactsDense = gStereoEdgeDense.load();
    c.ringArtifactsOcclDiv = div;
}

/** 全屏 2D 拷贝程序（视频层缓存的交付用；采样器固定 sampler2D） */
GLuint ensureCopy2dProg() {
    if (gCopy2dProg != 0) return gCopy2dProg;
    static const char *vs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos.xy, 0.0, 1.0); }
)";
    static const char *fs = R"(#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uSrc;
out vec4 oColor;
void main() {
    /* 缓存是普通 2D 纹理（v=0 在底部），而顶点里的 vUv 按"v=0 在顶部"给，必须翻一次 */
    oColor = vec4(texture(uSrc, vec2(vUv.x, 1.0 - vUv.y)).rgb, 1.0);
}
)";
    gCopy2dProg = buildProgramFrom(vs, fs);
    if (gCopy2dProg == 0) {
        LOGE("拷贝着色器建不起来，视频帧复用停用");
        return 0;
    }
    gCopy2dLoc = glGetUniformLocation(gCopy2dProg, "uSrc");
    glUseProgram(gCopy2dProg);
    if (gCopy2dLoc >= 0) glUniform1i(gCopy2dLoc, 0);
    glUseProgram(0);
    return gCopy2dProg;
}

/** 保证视频层缓存与目标同尺寸（尺寸变了就重建） */
bool ensureVideoCache(VideoWarpCache &vc, int32_t w, int32_t h, GLint fmt) {
    if (vc.tex != 0 && vc.w == w && vc.h == h) return true;
    if (vc.tex) { glDeleteTextures(1, &vc.tex); vc.tex = 0; }
    if (vc.fbo) { glDeleteFramebuffers(1, &vc.fbo); vc.fbo = 0; }
    glGenTextures(1, &vc.tex);
    glBindTexture(GL_TEXTURE_2D, vc.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &vc.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, vc.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, vc.tex, 0);
    const bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (!ok) {
        if (vc.fbo) glDeleteFramebuffers(1, &vc.fbo);
        if (vc.tex) glDeleteTextures(1, &vc.tex);
        vc.fbo = 0;
        vc.tex = 0;
        vc.w = vc.h = 0;
        vc.key = -1;
        LOGE("视频层缓存建不起来（%dx%d），退回每帧重算", w, h);
        return false;
    }
    vc.w = w;
    vc.h = h;
    vc.key = -1;
    VLOGI("视频层缓存就绪 %dx%d（同一视频帧只算一次 warp）", w, h);
    return true;
}

/**
 * 边缘感知上采样程序（Warp 输出缩放的配套一趟）。
 *
 * 不复用主着色器：主程序有两种采样器版本（OES 外部纹理 / 普通 2D），
 * 0 号单元上绑的是 2D 纹理而程序声明 samplerExternalOES 时，驱动整次绘制作废
 * （整层黑）—— 这是本项目踩过的坑。这里采样器固定 sampler2D。
 *
 * 权重 = 空间双线性 × 深度一致性：跨深度边界的邻点按 |ΔD| 指数衰减被压掉，
 * 于是前景/背景交界只吃同侧样本，轮廓不会糊成一条斜坡。
 */
GLuint ensureWarpUpsampleProgram() {
    static GLuint prog = 0;
    static GLint srcLoc = -1, texelLoc = -1, sigmaLoc = -1;
    if (prog != 0) return prog;
    static const char *vs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos.xy, 0.0, 1.0); }
)";
    static const char *fs = R"(#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uSrc;
uniform vec2 uSrcTexel;
uniform float uEdgeSigma;
out vec4 oColor;
void main() {
    /*
     * 中间缓冲是普通 2D 纹理，v=0 在底部；而顶点里的 vUv 是按"v=0 在顶部"给的
     * （视频 OES 纹理的约定）。不翻这一步，放大回去的画面会上下颠倒。
     */
    vec2 uv = vec2(vUv.x, 1.0 - vUv.y);
    vec2 p = uv / uSrcTexel - 0.5;
    vec2 b = (floor(p) + 0.5) * uSrcTexel;
    vec2 f = fract(p);
    vec3 c00 = texture(uSrc, b + vec2(-0.5, -0.5) * uSrcTexel).rgb;
    vec3 c10 = texture(uSrc, b + vec2(0.5, -0.5) * uSrcTexel).rgb;
    vec3 c01 = texture(uSrc, b + vec2(-0.5, 0.5) * uSrcTexel).rgb;
    vec3 c11 = texture(uSrc, b + vec2(0.5, 0.5) * uSrcTexel).rgb;
    float w00 = (1.0 - f.x) * (1.0 - f.y);
    float w10 = f.x * (1.0 - f.y);
    float w01 = (1.0 - f.x) * f.y;
    float w11 = f.x * f.y;
    /*
     * 边缘判据用画面亮度而不是深度图：深度是 256×256 的低分辨率模型产物，
     * 放大到像素级本身就是糊的，拿它判边反而把轮廓拉歪；亮度差在轮廓处
     * 一定存在，且不需要额外的纹理采样（每像素固定 4 次，纹理单元不再爆）。
     */
    if (uEdgeSigma > 0.0) {
        vec3 lu = vec3(0.2126, 0.7152, 0.0722);
        float lb = dot(c00 * w00 + c10 * w10 + c01 * w01 + c11 * w11, lu);
        float s = 1.0 / uEdgeSigma;
        w00 *= exp(-abs(dot(c00, lu) - lb) * s);
        w10 *= exp(-abs(dot(c10, lu) - lb) * s);
        w01 *= exp(-abs(dot(c01, lu) - lb) * s);
        w11 *= exp(-abs(dot(c11, lu) - lb) * s);
    }
    float ws = w00 + w10 + w01 + w11;
    if (ws < 1e-5) { oColor = vec4(c00, 1.0); return; }
    oColor = vec4((c00 * w00 + c10 * w10 + c01 * w01 + c11 * w11) / ws, 1.0);
}
)";
    prog = buildProgramFrom(vs, fs);
    if (prog == 0) {
        LOGE("上采样着色器编译失败，warp 缩放退回全分辨率");
        return 0;
    }
    srcLoc = glGetUniformLocation(prog, "uSrc");
    texelLoc = glGetUniformLocation(prog, "uSrcTexel");
    sigmaLoc = glGetUniformLocation(prog, "uEdgeSigma");
    glUseProgram(prog);
    if (srcLoc >= 0) glUniform1i(srcLoc, 0);
    glUseProgram(0);
    VLOGI("上采样着色器就绪（亮度引导，每像素 4 次采样）");
    return prog;
}

/*
 * 内容变了就把交换链每张图都写成新内容（连画几张），之后内容不变才能安全跳过。
 * 任何一张没写成（acquire 失败）→ 关掉跳过，退回每帧照画，避免出现旧内容导致的抖动。
 */
bool renderQuadLayer(VrContext &c, VideoLayerBuf &L, GLuint tex,
                     bool videoLayerPass, bool skipDrawIfWritten = false,
                     int eyeIndex = -1, const StereoSrc *src = nullptr) {
    // 视频层铺满整块、不透明；弹幕层是一层透明浮层，清屏必须透明，
    // 否则它会变成一块黑板把视频整个盖住（父亲 2026-10-06 晚实测现象）。
    if (!L.built || tex == 0 || c.program == 0) return false;
    /*
     * 环里那一帧的画面是普通 2D 纹理，只能用带延迟画面的那版程序；
     * 其余图层（海报墙、控制条、菜单、弹幕）永远走原版程序 —— 原版里根本没有这个采样器，
     * 也就不可能因为多出来的采样器单元把整层画黑。
     */
    ensurePlaceholder(c);   // 不做视差的绘制也要给采样器单元一个合法绑定
    const bool delayed = src != nullptr && src->colorTex != 0 && c.ringProg != 0;
    const GLuint prog = delayed ? c.ringProg : c.program;
    const QuadLocs &u = delayed ? c.ringU : c.quadU;

    uint32_t idx = 0;
    if (!acquireWritableImage(c, L, &idx, videoLayerPass)) return false;

    /*
     * 内容没换新帧就跳过重画（2026-10-14 父亲定：海报墙挂在墙上不动也在每帧重画）。
     *
     * 这一帧仍然 acquire 一张图并交回运行时（合规），该张图**上一次写的内容**原样留下 ——
     * 内容本来就没变，视觉完全一致；省掉的是 clear + 整张 blit 那段 GPU 工作。
     * 从没写过内容的图不能跳（会显示空白），所以先查 writtenIdx。
     */
    if (skipDrawIfWritten && idx < L.writtenIdx.size() && L.writtenIdx[idx]) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (XR_FAILED(api.ReleaseSwapchainImage(L.handle, &ri))) return false;
        L.index = idx;
        return true;
    }
    if (idx < L.writtenIdx.size()) L.writtenIdx[idx] = 1;

    ensureVideoLayerQuad(c);

    /*
     * Warp 输出缩放：视差 Warp 先画进低分辨率中间缓冲，再由边缘感知上采样放大进交换链。
     *
     * 三个前提缺一不可：只对视频层、只在 3D 打开时、且中间缓冲建好了。
     * 3D 关闭时必须走全分辨率直通 —— 2D 的清晰度不许被 3D 的实现方式污染，
     * 这是父亲立过的硬规矩。
     */
    const bool lowResWarp = videoLayerPass && gStereo3d.load() != 0 &&
                            L.srcFbo != 0 && L.srcW > 0 && L.srcH > 0;

    /*
     * 视频层缓存：同一个视频帧只算一次 warp。
     *
     * 判断"这个画面算过没有"不能用渲染帧号 —— 屏幕 72 帧、视频 24 帧，三次里有两次
     * 是同一张画面。用视频帧序号当键，命中时只做一次全屏拷贝；没命中才跑完整 warp，
     * 结果留在缓存里供随后的两次屏幕帧复用。
     * 视差/汇聚这些参数变了也要作废，否则改了参数画面不跟着变。
     */
    const bool useVCache = videoLayerPass && gStereo3d.load() != 0 && prog != 0;
    VideoWarpCache &vc = gVCache[eyeIndex > 0 ? 1 : 0];
    bool cacheHit = false;
    long long vKey = -1;
    if (useVCache) {
        const long long dispKey = (long long) (c.depthDisp * 100000.f) +
                                  (long long) (c.depthConv * 100000.f);
        if (ensureVideoCache(vc, L.width, L.height, GL_RGBA8)) {
            vKey = gVideoFrameSeq.load();
            cacheHit = (vc.key == vKey && vc.dispKey == dispKey);
            vc.dispKey = dispKey;
        }
    }
    if (cacheHit && ensureCopy2dProg() != 0) {
        /* 命中：把缓存原样拷进这一张交换链图，跳过整套视差计算 */
        glBindFramebuffer(GL_FRAMEBUFFER, L.fbos[idx]);
        glViewport(0, 0, L.width, L.height);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(gCopy2dProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, vc.tex);
        if (gCopy2dLoc >= 0) glUniform1i(gCopy2dLoc, 0);
        glBindVertexArray(c.videoLayerVao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (gSyncMode.load() == 1) {
            glFinish();
        } else {
            glFlush();
        }
        XrSwapchainImageReleaseInfo cri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (XR_FAILED(api.ReleaseSwapchainImage(L.handle, &cri))) return false;
        L.index = idx;
        return true;
    }

    glBindFramebuffer(GL_FRAMEBUFFER,
                      lowResWarp ? L.srcFbo : (useVCache ? vc.fbo : L.fbos[idx]));
    glViewport(0, 0, lowResWarp ? L.srcW : L.width, lowResWarp ? L.srcH : L.height);
    /*
     * GL 状态显式清零（2026-10-09，ChatGPT 复查时指出）：
     *
     * 原来只关了深度和混合，没碰 GL_SCISSOR_TEST / GL_STENCIL_TEST / glColorMask。
     * 这几个状态都会**限制写入区域** —— 前面眼缓冲或界面 pass 留下的裁剪/写掩码
     * 一旦泄漏到这里，glClear 与 glDrawArrays 就只作用在一部分区域上，
     * 交换链里剩下的区域保留旧内容 → 表现为横条状的"没更新"。
     * 上下文是我们自己的，但**不能依赖"上一个 pass 应该恢复了状态"这种隐含约定**。
     */
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.f, 0.f, 0.f, videoLayerPass ? 1.f : 0.f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(prog);
    const Mat4 id = identityMat();
    glUniformMatrix4fv(u.mvp, 1, GL_FALSE, id.m);
    /*
     * 0 号单元永远绑实时画面（OES 外部纹理），4 号单元才是环里那一帧的 2D 副本。
     *
     * 为什么 0 号也必须绑对类型：B0B_RING 版程序里有两种采样器（uTexture 是 OES、
     * uDelayedTex 是 2D），即使这一帧走的是 uDelayedTex，驱动在 draw 时仍会校验
     * 两个采样器各自的单元绑定类型 —— 单元上绑错类型就整次绘制作废（整层黑）。
     */
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glUniform1i(u.tex, 0);
    glUniform1i(u.useTex, 1);
    if (u.circle >= 0) glUniform1i(u.circle, 0);
    if (u.expand >= 0) glUniform1i(u.expand, 0);
    if (u.down >= 0) glUniform1i(u.down, 0);   // 这一层不缩，不做降采样
    glUniform4f(u.color, 1.f, 1.f, 1.f, 1.f);
    /* 固定测试图只在"视频层"这一路开（2026-10-09 诊断开关） */
    if (u.testPattern >= 0) {
        glUniform1i(u.testPattern, (videoLayerPass && gTestPattern.load() != 0) ? 1 : 0);
        if (u.rawVideo >= 0) glUniform1i(u.rawVideo, (videoLayerPass && gRawVideo.load() != 0) ? 1 : 0);
    }
    /* 画面调整值与主画面保持一致；no_postfx 时全部回中性（排除画质分支） */
    const bool fxOff = gNoPostfx.load() != 0;
    if (u.bright >= 0) glUniform1f(u.bright, fxOff ? 0.f : c.brightness.load());
    if (u.contrast >= 0) glUniform1f(u.contrast, fxOff ? 1.f : c.contrast.load());
    if (u.sat >= 0) glUniform1f(u.sat, fxOff ? 1.f : c.saturation.load());
    if (u.sharpen >= 0) glUniform1f(u.sharpen, fxOff ? 0.f : c.sharpen.load());
    if (u.temp >= 0) glUniform1f(u.temp, fxOff ? 0.f : c.temperature.load());
    /*
     * 杜比还原：开关与每帧参数（2026-11-16）。
     *
     * 这里原来**没有**上传这两项 —— 只有诊断探测那条路传过，所以着色器里的还原分支
     * 在主画面上从来没进过，颜色必然偏紫。参数由自管解码从码流里解出来写文件，
     * dvLoadFromFile 按 mtime 判断要不要重读。
     */
    doviProbeShared();
    /*
     * 取样对照（2026-11-24）：dump_raw=1 时，alpha 按轮次分别携带「上色前」的 R/G/B。
     * alpha 在视频层不参与合成，所以这样带值不影响显示。
     */
    const int rawPreCh = (gDumpRaw.load() != 0) ? (1 + (gDumpRawDone.load() % 3)) : 0;
    if (u.dumpRawPre >= 0) glUniform1i(u.dumpRawPre, rawPreCh);
    if (u.dvReshape >= 0 && u.dvParams >= 0) {
        /*
         * 判据只看「有没有参数」和「开关开没开」。
         *
         * 不要再要求 g_doviReady —— 那是内核全局符号那条老通道的标志，改成文件交接
         * 之后它根本取不到（内核那边没有导出或符号不可见），一要求就等于把还原
         * 永远关着。实测证据：日志早就打出「杜比参数已接通（文件）：版本=2 通道=3」，
         * 参数一直在，却被这个条件挡在门外。
         */
        /* 版本 1 = 客户端自管解码写的（只有曲线）；版本 2 = 内核写的（曲线后面还带两份矩阵） */
        /*
         * 这里原来是**第二套判据**：比日志那处多一个 gDvFileValid。
         * 于是清表（把文件标记失效）之后，上色每帧都把 dvReshape 写成 0 → 旧画面立刻变紫，
         * 而日志那边显示"生效=1"，两边对不上（豆豆 2026-11-21 找到的真凶）。
         * 现在与日志同一口径：只看开关、数据流、有没有参数。
         * 且**只在状态变化时写** uniform —— 否则每帧无条件写会把
         * "取不到参数就什么都不改"的设计直接架空。
         */
        const bool dvOn = videoLayerPass && gDvRendererReshape.load() != 0 && gDvStreamActive.load() != 0 &&
                          g_doviFlat && g_doviFlat[0] >= 0.5f && g_doviFlat[0] < 2.5f;
        const int nowReshape = dvOn ? 1 : 0;
        /*
         * 每趟都写，不做"只在变化时写"的缓存。
         *
         * 原因：本函数会按 delayed 在 c.ringProg 与 c.program 两套程序之间切换，
         * 而 uniform 是**按 program 保存**的 —— 用一个共享的"上次值"记录，切换 program 后
         * 必然出现"以为没变化、其实这趟还没设"的情况，面板/海报墙就沿用了视频层那套颜色处理。
         * 一次 glUniform1i 的开销可以忽略，正确性优先（豆豆 2026-11-21 定位）。
         */
        glUniform1i(u.dvReshape, nowReshape);
        if (u.hdr10 >= 0) {
            glUniform1i(u.hdr10, (videoLayerPass && gHdr10Active.load() != 0) ? 1 : 0);
        }
        if (u.hdr10Knee >= 0) glUniform1f(u.hdr10Knee, gHdr10Knee.load());
        if (u.hdr10Peak >= 0) glUniform1f(u.hdr10Peak, gHdr10Peak.load());
        if (u.hdr10Exposure >= 0) glUniform1f(u.hdr10Exposure, gHdr10Exposure.load());
        if (u.hdr10Gamma >= 0) glUniform1f(u.hdr10Gamma, gHdr10Gamma.load());
        if (u.dvWhite >= 0) glUniform1f(u.dvWhite, gDoviWhite.load());
        if (u.dvKnee >= 0) glUniform1f(u.dvKnee, gDoviKnee.load());
        if (u.dvGamma >= 0) glUniform1f(u.dvGamma, gDoviGamma.load());
        if (u.hdr10Gain >= 0) {
            static float hdr10Gain = -1.f;
            if (hdr10Gain < 0.f) {
                const char *g = getenv("B0B_HDR10_GAIN");
                /* 默认 1：纹理里已经是完整 PQ 码值，再乘 4 会整幅顶白（.15 核显实测） */
                hdr10Gain = g ? (float) atof(g) : 1.f;
                if (hdr10Gain <= 0.f) hdr10Gain = 1.f;
                LOGI_RAW("HDR10 纹理增益 → %.2f", hdr10Gain);
            }
            glUniform1f(u.hdr10Gain, hdr10Gain);
        }
        /*
         * 参数也每趟写：uniform 是按 program 保存的，"看起来持久、其实这一趟还没设"的假设
         * 正是出过的坑。128 个 float 的上传开销可忽略。
         */
        if (u.dvParams >= 0) {
            static const GLfloat zeroDv[128] = {0.f};
            glUniform1fv(u.dvParams, 128, dvOn ? (const GLfloat *) g_doviFlat : zeroDv);
        }
    }
    if (u.texel >= 0) glUniform2f(u.texel, c.texelX.load(), c.texelY.load());
    if (u.jitter >= 0) {
        if (gNoJitter.load() != 0) {
            glUniform1f(u.jitter, 0.f);
        } else {
            static uint32_t layerJitter = 0;
            glUniform1f(u.jitter, (float) (layerJitter++ % 64u) * 1.7f);
        }
    }
    /*
     * 实时 2D→3D：深度图挂 1 号单元（0 号是画面，不能抢），
     * eyeIndex 0=左眼 −1 倍视差、1=右眼 +1 倍；eyeIndex < 0 表示这一路不做视差
     * （单层模式，或海报墙/弹幕这类非视频层）。
     *
     * 采样器单元必须在每次绘制前**无条件**指定：采样器默认落在 0 号单元，而 0 号上
     * 绑的是另一种采样器类型，Adreno 会判非法、整层画不出来 —— r1116 的"海报墙全黑、
     * 控制条没内容"和遮挡表那次都是这个坑。不用时必须绑 1×1 占位纹理，单元不能空着。
     */
    if (u.depthTex >= 0) glUniform1i(u.depthTex, 1);
    if (u.offsets >= 0) glUniform1i(u.offsets, 3);
    if (u.useDelayed >= 0) glUniform1i(u.useDelayed, delayed ? 1 : 0);
    if (u.delayed >= 0) {
        /* uDelayedTex 只有 B0B_RING 版有，而那一版一定是带着环里那一帧来画的 */
        glUniform1i(u.delayed, 4);
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, src->colorTex);
        glActiveTexture(GL_TEXTURE0);
    }
    if (u.depthOn >= 0) {
        /*
         * 视差用哪份深度：环启用时必须是**这一槽自己的**（src->depthTex/offsetsTex），
         * 实时路径用共享的深度图与遮挡表。两者绝不混用 —— 混用就是错位。
         */
        const GLuint depthTex = delayed ? src->depthTex : c.depthUp.tex;
        const GLuint offsetsTex = delayed ? src->offsetsTex : c.offsets.tex;
        const bool wantParallax =
                delayed ? src->parallax : (c.depthOn && c.depthFresh && c.depth.tex != 0);
        /* 遮挡表还没算出来就先不做视差：拿不到遮挡表时采样偏移是错的 */
        const bool useDepth = wantParallax && depthTex != 0 && offsetsTex != 0 && eyeIndex >= 0;
        if (useDepth) {
            const int lowW = delayed && src->lowW > 0
                                     ? src->lowW
                                     : ((gStereoEdgeDense.load() == 1 && c.depthUp.w > 0)
                                            ? c.depthUp.w
                                            : c.depth.w);
            const int frameW = delayed && src->frameW > 0
                                       ? src->frameW
                                       : (c.depthUp.w > 0 ? c.depthUp.w : c.depth.w);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, depthTex);
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, offsetsTex);
            glActiveTexture(GL_TEXTURE0);
            glUniform1i(u.depthOn, 1);
            if (u.eyeSign >= 0) glUniform1f(u.eyeSign, eyeIndex == 1 ? 1.f : -1.f);
            if (u.disp >= 0) glUniform1f(u.disp, c.depthDisp);
            if (u.conv >= 0) glUniform1f(u.conv, c.depthConv);
            if (u.depthFade >= 0) glUniform1f(u.depthFade, c.depthFade);
            /* 遮挡表与单位换算（DepthRay 的 warp 按低分辨率像素计视差） */
            if (u.dispTexels >= 0) glUniform1f(u.dispTexels, c.depthDisp * (float) lowW);
            if (u.lowResW >= 0) glUniform1f(u.lowResW, (float) lowW);
            if (u.frameW >= 0) glUniform1f(u.frameW, (float) frameW);
            /*
             * 采样边界内缩量随视差自适应：内缩 = 最大视差 + 2 像素。
             *
             * 视差是 UV 常量（c.depthDisp 就是"最大视差占画面宽度的比例"），所以内缩
             * 直接取它，再补两个像素的余量给牛顿迭代的修正量。内缩小于视差时，
             * 立体偏移会把采样点推出画面边界，着色器只能钳住 —— 钳住的那一列就是
             * 拉长的竖条，也就是父测看到的"边缘扭曲"。
             */
            if (u.srcInset >= 0) {
                const float inset = fmaxf(0.0005f, fminf(0.25f,
                        fabsf(c.depthDisp) + 2.f / (float) (frameW > 0 ? frameW : 1)));
                glUniform1f(u.srcInset, inset);
            }
            if (u.eyeIndex >= 0) glUniform1f(u.eyeIndex, eyeIndex == 1 ? 1.f : 0.f);
            if (u.occl >= 0) glUniform1i(u.occl, gStereoOccl.load());
            if (u.fill >= 0) glUniform1i(u.fill, gStereoFill.load());
            if (u.smoothRead >= 0) glUniform1i(u.smoothRead, gStereoSmooth.load());
            if (u.depthManual >= 0) glUniform1i(u.depthManual, gDepthPrecision.load() > 0 ? 1 : 0);
            if (u.newton >= 0) {
                const int n = gStereoNewton.load();
                glUniform1i(u.newton, n < 0 ? 0 : (n > 2 ? 2 : n));
            }
            if (u.fillPx >= 0) glUniform1f(u.fillPx, gStereoFillPx.load());
            if (u.fillPick >= 0) glUniform1i(u.fillPick, gStereoFillPick.load());
            if (u.showDepth >= 0) glUniform1i(u.showDepth, gStereoShowDepth.load());
            if (u.edgeThr >= 0) glUniform1f(u.edgeThr, gStereoEdgeThr.load());
            if (u.edgeColorThr >= 0) glUniform1f(u.edgeColorThr, gStereoEdgeColorThr.load());
        } else {
            glUniform1i(u.depthOn, 0);
            /*
             * 这一帧不做视差，但采样器单元不能空着：空单元（或绑着别的采样器类型的纹理）
             * 会让 Adreno 判整次绘制非法 —— 整层黑掉。绑 1×1 占位纹理，类型对、内容不采。
             */
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, c.placeholderTex);
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, c.placeholderTex);
            glActiveTexture(GL_TEXTURE0);
        }
    }

    /*
     * 采样窗口每趟都要显式写成默认值 (1,1)/(0,0)。
     *
     * 这两只以前只在程序初始化时设过一次：那时靠"uniform 按 program 保存"活着。
     * HDR10 播放会切到另一套 program，新程序上它们是 GLSL 默认 0 ——
     * 于是 uv 变换成 (0,0)，整幅画面都去采纹理的同一个角，画面全黑。
     * 实测证据（2026-11-24）：源纹理自身均值 0.34~0.46（探针 C），
     * 而主着色器"上色前"读到 0（探针 A）。
     */
    {
        /*
         * 一次性诊断：把"这一趟到底用哪份着色器、采样窗口是多少、有没有改读环形缓冲、
         * 纹理绑在哪个单元"全部打出来。用来区分三种可能：
         *   ① 用了环版着色器且改读空环纹理（useDelayed=1）
         *   ② 采样窗口是 0（uv 变换成 0,0，整幅只采一个角）
         *   ③ 纹理单元被换（oesBind0 != tex）
         */
        static int progChkDone = 0;
        if (progChkDone < 4 && videoLayerPass) {
            GLfloat sc[2] = {-999.f, -999.f}, bi[2] = {-999.f, -999.f};
            if (u.uvScale >= 0) glGetUniformfv(prog, u.uvScale, sc);
            if (u.uvBias >= 0) glGetUniformfv(prog, u.uvBias, bi);
            GLint useDelayed = -1, texUnit = -1;
            const GLint dl = glGetUniformLocation(prog, "uUseDelayed");
            if (dl >= 0) glGetUniformiv(prog, dl, &useDelayed);
            const GLint tl = glGetUniformLocation(prog, "uTexture");
            if (tl >= 0) glGetUniformiv(prog, tl, &texUnit);
            GLint bindOes = 0;
            glActiveTexture(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &bindOes);
            /* 主程序内部各开关的实际值：决定"采不采纹理、走哪条公式分支" */
            GLint vUseTex = -9, vHdr10 = -9, vDv = -9, vDown = -9, vTest = -9, vDepthOn = -9;
            GLint vRawVideo = -9;
            GLfloat vInset = -9.f, vGain = -9.f;
            {
                GLint l;
                l = glGetUniformLocation(prog, "uUseTexture");
                if (l >= 0) glGetUniformiv(prog, l, &vUseTex);
                l = glGetUniformLocation(prog, "uHdr10");
                if (l >= 0) glGetUniformiv(prog, l, &vHdr10);
                l = glGetUniformLocation(prog, "uDvReshape");
                if (l >= 0) glGetUniformiv(prog, l, &vDv);
                l = glGetUniformLocation(prog, "uDownsample");
                if (l >= 0) glGetUniformiv(prog, l, &vDown);
                l = glGetUniformLocation(prog, "uTestPattern");
                if (l >= 0) glGetUniformiv(prog, l, &vTest);
                l = glGetUniformLocation(prog, "uDepthOn");
                if (l >= 0) glGetUniformiv(prog, l, &vDepthOn);
                l = glGetUniformLocation(prog, "uSrcInset");
                if (l >= 0) glGetUniformfv(prog, l, &vInset);
                l = glGetUniformLocation(prog, "uRawVideo");
                if (l >= 0) glGetUniformiv(prog, l, &vRawVideo);
                else vRawVideo = -1;
                l = glGetUniformLocation(prog, "uHdr10Gain");
                if (l >= 0) glGetUniformfv(prog, l, &vGain);
                else vGain = (GLfloat) l;   /* 负数：location 本身，说明取不到 */
                LOGI_RAW("UALOC|rawVideoLoc=%d|gainLoc=%d",
                         glGetUniformLocation(prog, "uRawVideo"), l);
            }
            GLint dv0 = -9;
            {
                const GLint l = glGetUniformLocation(prog, "uDv");
                if (l >= 0) {
                    GLfloat dv[1] = {-9.f};
                    glGetUniformfv(prog, l, dv);
                    dv0 = (GLint) dv[0];
                }
            }
            LOGI_RAW("PROGCHK|prog=%u|main=%u|ring=%u|scale=%.3f,%.3f|bias=%.3f,%.3f"
                     "|useDelayed=%d|uTexUnit=%d|oesBind0=%u|tex=%u|locScale=%d"
                     "|useTex=%d|hdr10=%d|dvReshape=%d|dv0=%d|down=%d|test=%d|depthOn=%d"
                     "|srcInset=%.4f|gain=%.2f|rawVideo=%d",
                     (unsigned) prog, (unsigned) c.program, (unsigned) c.ringProg,
                     sc[0], sc[1], bi[0], bi[1], useDelayed, texUnit,
                     (unsigned) bindOes, (unsigned) tex, u.uvScale,
                     vUseTex, vHdr10, vDv, dv0, vDown, vTest, vDepthOn, vInset, vGain, vRawVideo);
            progChkDone++;
        }
        if (u.uvScale >= 0) glUniform2f(u.uvScale, 1.f, 1.f);
        if (u.uvBias >= 0) glUniform2f(u.uvBias, 0.f, 0.f);
    }

    /*
     * 纹理绑定紧贴绘制做一次。
     *
     * 原来只在函数前段绑一次（8391），到真正 glDrawArrays 之间隔了 260 多行，
     * 中间任何一处改绑都会让这一趟采到别的纹理 —— 表现正是"同一张纹理，
     * 直通程序能读到、主程序采到 0"（2026-11-24 实测）。
     */
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glBindVertexArray(c.videoLayerVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);

    /*
     * 边缘感知上采样：把刚画好的低分辨率 warp 结果放大进交换链。
     *
     * 画面调整、色域、锐化都已在前一趟做完，这一趟只加权放大，所以不用主程序
     * （主程序有两种采样器版本，绑 2D 纹理配 OES 声明会整层画不出来）。
     */
    if (lowResWarp) {
        const GLuint upProg = ensureWarpUpsampleProgram();
        if (upProg != 0) {
            static GLint upTexel = -1, upSigma = -1;
            if (upTexel < 0) {
                upTexel = glGetUniformLocation(upProg, "uSrcTexel");
                upSigma = glGetUniformLocation(upProg, "uEdgeSigma");
            }
            glBindFramebuffer(GL_FRAMEBUFFER, useVCache ? vc.fbo : L.fbos[idx]);
            glViewport(0, 0, L.width, L.height);
            glUseProgram(upProg);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, L.srcTex);
            if (upTexel >= 0) {
                glUniform2f(upTexel, 1.f / (float) L.srcW, 1.f / (float) L.srcH);
            }
            if (upSigma >= 0) glUniform1f(upSigma, gWarpEdgeSigma.load());
            glBindVertexArray(c.videoLayerVao);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glBindVertexArray(0);
            glUseProgram(prog);
        }
    }

    /*
     * 有缓存时，warp（或上采样）的结果这会儿在 vc.fbo 里：拷进当次 acquire 的
     * 交换链图，并记下"这一视频帧已经算过"，后面的两次屏幕帧就能直接命中。
     */
    if (useVCache && vc.tex != 0 && ensureCopy2dProg() != 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, L.fbos[idx]);
        glViewport(0, 0, L.width, L.height);
        glUseProgram(gCopy2dProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, vc.tex);
        if (gCopy2dLoc >= 0) glUniform1i(gCopy2dLoc, 0);
        glBindVertexArray(c.videoLayerVao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(0);
        glUseProgram(prog);
        vc.key = vKey;
    }

    /*
     * 片名 logo 叠在视频之上（同一张合成图里）—— 父亲定的：logo 与视频一层。
     * 弹幕则改走独立合成层（见渲染循环），这里只在弹幕层建不起来时兜底，
     * 免得弹幕整个消失。
     */
    if (videoLayerPass && (gLayerMask.load() & 2) != 0 && !c.danmakuLayer.submitted &&
        c.danmakuVisible.load() && c.danmakuTex != 0 && c.danmakuHasFrame.load()) {
        drawOverlayIntoVideoLayer(c, c.danmakuTex, 0.f, 0.f, 1.f, 1.f);
    }
    /*
     * 视频层里的 logo 叠加已停用（父亲 2026-10-07 01:49 定稿）：
     * logo 改画到弹幕层画布的左上角（DanmakuSurfacePainter 的 logoBitmapProvider），
     * 且最后画、压在弹幕上面 —— 视频/弹幕/字幕/logo 各归各位，不重叠。
     */
    if (false && videoLayerPass && c.logoVisible.load() && c.logoTex != 0 && c.logoHasFrame.load()) {
        /*
         * 银幕左上角：宽 7.3%、距左 2.5%、距顶 2.8%，比例与电视版一致。
         *
         * 宽高比只按 logo 面板自身算（512×220）—— 原来多乘了一次画面比例，
         * 高度被拉大 2.4 倍、图纵向拉长（父亲 2026-10-06 晚日志实测发现）。
         */
        const float lwFrac = 0.073f;
        const float lhFrac = lwFrac * (220.f / 512.f);
        const float lcx = -1.f + 2.f * 0.025f + lwFrac * 0.5f;
        const float lcy = 1.f - 2.f * 0.028f - lhFrac * 0.5f;
        static int logoDrawLogTick = 0;
        if ((logoDrawLogTick++ % 90) == 0) {
            VLOGI("logo 画进视频层：中心(%.3f, %.3f) 尺寸(%.3f, %.3f) 目标缓冲 %dx%d",
                 lcx, lcy, lwFrac, lhFrac, L.width, L.height);
        }
        drawOverlayIntoVideoLayer(c, c.logoTex, lcx, lcy, lwFrac, lhFrac);
    }

    /*
     * 取样导出：回答一个问题 —— 黑是"上色公式算黑的"，还是"图里本来就有内容、只是没送到屏幕上"。
     * 调参 dump_raw=1 生效。
     *
     * 只在「HDR10 上色真正生效」且「画的是视频层」时采，每 90 帧采一次、共 5 次。
     * 之前是无条件采一次：起播前渲染循环先画一帧空画面，那时 hdr10 开关还是 0、
     * 纹理里也没有内容，于是这一次采样永远落在"上色之前 + 空画面"上，读回值恒为全黑
     * （2026-11-24 两次实测 RAWSTAT|hdr10=0|raw=0|max=0.0078），回答不了这个问题。
     */
    /*
     * 取样节奏（父亲 2026-11-24 定）：采三组，组内相邻帧分别带 R / G / B（同一画面），
     * 组与组之间隔约 10 秒 —— 起播初期可能还在等关键帧，隔十秒再采能把"当时到底有没有画面"分开看。
     */
    if (gDumpRaw.load() != 0 && videoLayerPass && gHdr10Active.load() != 0 &&
        gDumpRawDone.load() < 9) {
        static int rawTick = 0;
        static int rawLastTick = -1000000;
        ++rawTick;
        const int rawDone = gDumpRawDone.load();
        const bool rawGroupStart = (rawDone % 3) == 0;
        /* 72Hz 下 720 帧 ≈ 10 秒；组内隔 3 帧（画面几乎没变） */
        const int rawNeed = rawGroupStart ? (rawLastTick < 0 ? 0 : 720) : 3;
        if (rawTick - rawLastTick >= rawNeed) {
            rawLastTick = rawTick;
            gDumpRawDone.fetch_add(1);

            /*
             * 采样点 C：源纹理本身（链路第 4 步）。
             * 目的：把「帧有没有进纹理」和「上色/贴图环节采样到空」分开。
             * 做法：用只读直通程序把源纹理画进 64×64 小图，回读 9 点 —— 与上色无关。
             * 每组只做一次；做完把 FBO / 视口 / 程序交还给视频层。
             */
            if (rawGroupStart) {
                /*
                 * 用**主着色器本身**、按这一趟的真实参数画到 64×64 小图再读回。
                 *
                 * 为什么必须这样：解码器交的是外部纹理，CPU 读不了，只能"画一次再读"。
                 * 之前的 C 探针用的是自写直通程序，只能证明"纹理有内容"，
                 * 回答不了"主着色器这一趟到底拿到什么"。这里程序、采样窗口、
                 * 是否改读环形缓冲、纹理绑定全部与真正上屏时一模一样 ——
                 * 读出来是黑，就是主着色器这一趟真的采到黑的，不用再猜。
                 */
                {
                    static GLuint mpFbo = 0, mpTex = 0;
                    const int MW = 64;
                    if (mpFbo == 0) {
                        glGenTextures(1, &mpTex);
                        glBindTexture(GL_TEXTURE_2D, mpTex);
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, MW, MW, 0, GL_RGBA,
                                     GL_UNSIGNED_BYTE, nullptr);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        glGenFramebuffers(1, &mpFbo);
                        glBindFramebuffer(GL_FRAMEBUFFER, mpFbo);
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                               GL_TEXTURE_2D, mpTex, 0);
                    } else {
                        glBindFramebuffer(GL_FRAMEBUFFER, mpFbo);
                    }
                    {
                        const GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
                        if (st != GL_FRAMEBUFFER_COMPLETE) {
                            LOGI_RAW("MAINPROBE|小图不完整 status=0x%x（读数不可信）", (unsigned) st);
                        }
                    }
                    glViewport(0, 0, MW, MW);
                    /* 先填 50% 灰：画不上时读到的就是 0.5，而不是"看起来像全黑"的 0 */
                    glClearColor(0.5f, 0.5f, 0.5f, 1.f);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glUseProgram(prog);
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
                    glBindVertexArray(c.videoLayerVao);
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    glBindVertexArray(0);
                    float mSum = 0.f;
                    int mMax = 0;
                    for (int jj = 0; jj < 3; ++jj) {
                        for (int ii = 0; ii < 3; ++ii) {
                            unsigned char c4[4] = {0, 0, 0, 0};
                            const int px = (int) ((ii + 0.5f) * MW / 3);
                            const int py = (int) ((jj + 0.5f) * MW / 3);
                            glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c4);
                            int mm = c4[0] > c4[1] ? (c4[0] > c4[2] ? c4[0] : c4[2])
                                                   : (c4[1] > c4[2] ? c4[1] : c4[2]);
                            mSum += mm / 255.f;
                            if (mm > mMax) mMax = mm;
                        }
                    }
                    /* 活跃 uniform 清单：设备上这份程序到底有哪些 uniform（豆豆指出 gain=-9 是哨兵） */
                    {
                        GLint n = 0, maxLen = 0;
                        glGetProgramiv(prog, GL_ACTIVE_UNIFORMS, &n);
                        std::string names;
                        for (int i = 0; i < n; ++i) {
                            char nm[64] = {0};
                            GLsizei len = 0;
                            GLint sz = 0;
                            GLenum type = 0;
                            glGetActiveUniform(prog, (GLuint) i, sizeof(nm), &len, &sz, &type, nm);
                            names += nm;
                            names += ";";
                        }
                        LOGI_RAW("ACTIVEUNI|n=%d|%s", n, names.c_str());
                    }
                    LOGI_RAW("MAINPROBE|grp=%d|prog=%u|main=%u|ring=%u|mean=%.4f|max=%.4f|tex=%u",
                             (gDumpRawDone.load() - 1) / 3 + 1, (unsigned) prog,
                             (unsigned) c.program, (unsigned) c.ringProg,
                             mSum / 9.f, mMax / 255.f, (unsigned) tex);
                    /* 恢复必须回到**本次画的这张**：L.index 要到最后才更新，用它会读上一帧 */
                    glBindFramebuffer(GL_FRAMEBUFFER, L.fbos[idx]);
                    glViewport(0, 0, L.width, L.height);
                    glUseProgram(prog);
                }
                static GLuint srcProbeProg = 0;
                static GLuint srcProbeFbo = 0;
                static GLuint srcProbeTex = 0;
                static const char *pvs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = vec4(aPos.xy, 0.0, 1.0); }
)";
                static const char *pfs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
in vec2 vUv;
uniform samplerExternalOES uTexture;
out vec4 oColor;
void main() { oColor = vec4(texture(uTexture, vUv).rgb, 1.0); }
)";
                if (srcProbeProg == 0) {
                    srcProbeProg = buildProgramWithSampler(pvs, pfs, "samplerExternalOES");
                    if (srcProbeProg != 0) {
                        glUseProgram(srcProbeProg);
                        glUniform1i(glGetUniformLocation(srcProbeProg, "uTexture"), 0);
                    }
                }
                if (srcProbeProg != 0) {
                    const int SW = 64;
                    if (srcProbeFbo == 0) {
                        glGenTextures(1, &srcProbeTex);
                        glBindTexture(GL_TEXTURE_2D, srcProbeTex);
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SW, SW, 0, GL_RGBA,
                                     GL_UNSIGNED_BYTE, nullptr);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        glGenFramebuffers(1, &srcProbeFbo);
                        glBindFramebuffer(GL_FRAMEBUFFER, srcProbeFbo);
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                               GL_TEXTURE_2D, srcProbeTex, 0);
                    } else {
                        glBindFramebuffer(GL_FRAMEBUFFER, srcProbeFbo);
                    }
                    glViewport(0, 0, SW, SW);
                    glUseProgram(srcProbeProg);
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
                    glBindVertexArray(c.videoLayerVao);
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    glBindVertexArray(0);
                    float pSum = 0.f;
                    int pMax = 0;
                    for (int jj = 0; jj < 3; ++jj) {
                        for (int ii = 0; ii < 3; ++ii) {
                            unsigned char c4[4] = {0, 0, 0, 0};
                            const int px = (int) ((ii + 0.5f) * SW / 3);
                            const int py = (int) ((jj + 0.5f) * SW / 3);
                            glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c4);
                            int mm = c4[0] > c4[1] ? (c4[0] > c4[2] ? c4[0] : c4[2])
                                                   : (c4[1] > c4[2] ? c4[1] : c4[2]);
                            pSum += mm / 255.f;
                            if (mm > pMax) pMax = mm;
                        }
                    }
                    LOGI_RAW("RAWSRC|grp=%d|texUpd=%d|mean=%.4f|max=%.4f|tex=%u|glErr=0x%x",
                             (gDumpRawDone.load() - 1) / 3 + 1, gVideoTexUpdates.load(),
                             pSum / 9.f, pMax / 255.f, (unsigned) tex,
                             (unsigned) glGetError());
                    /* 恢复必须回到**本次画的这张**：L.index 要到最后才更新，用它会读上一帧 */
                    glBindFramebuffer(GL_FRAMEBUFFER, L.fbos[idx]);
                    glViewport(0, 0, L.width, L.height);
                    glUseProgram(prog);
                }
            }
            const int gw = 3, gh = 3;
            float sum = 0.f;
            int mx = 0;
            float preSum = 0.f;
            int preMax = 0;
            for (int jj = 0; jj < gh; ++jj) {
                for (int ii = 0; ii < gw; ++ii) {
                    int xx = (int) ((ii + 0.5f) * L.width / gw);
                    int yy = (int) ((jj + 0.5f) * L.height / gh);
                    unsigned char c4[4] = {0, 0, 0, 0};
                    glReadPixels(xx, yy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c4);
                    int mm = c4[0] > c4[1] ? (c4[0] > c4[2] ? c4[0] : c4[2]) : (c4[1] > c4[2] ? c4[1] : c4[2]);
                    sum += mm / 255.f;
                    if (mm > mx) mx = mm;
                    /* alpha = 上色前该通道的纹理值（R/G/B 按轮次），与 RGB（上色后）成对读 */
                    preSum += c4[3] / 255.f;
                    if (c4[3] > preMax) preMax = c4[3];
                    LOGI_RAW("RAWDOT|%d|out=%d,%d,%d|pre%s=%d", jj * gw + ii,
                             c4[0], c4[1], c4[2],
                             rawPreCh == 1 ? "R" : (rawPreCh == 2 ? "G" : "B"), c4[3]);
                }
            }
            LOGI_RAW("RAWSTAT|n=%d|grp=%d|ch=%s|hdr10=%d|raw=%d|texUpd=%d|out=%.4f/%.4f|pre=%.4f/%.4f|vp=%dx%d|glErr=0x%x",
                     gDumpRawDone.load(), (gDumpRawDone.load() - 1) / 3 + 1,
                     rawPreCh == 1 ? "R" : (rawPreCh == 2 ? "G" : "B"),
                     gHdr10Active.load(), gRawVideo.load(), gVideoTexUpdates.load(),
                     sum / (gw * gh), mx / 255.f,
                     preSum / (gw * gh), preMax / 255.f,
                     L.width, L.height, (unsigned) glGetError());
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    /*
     * 交回图像前必须把 GL 命令推进命令流（父亲 2026-10-08 报「整个场景横向黑纹」）。
     *
     * GL 命令是异步的：画进 FBO 之后如果直接 xrReleaseSwapchainImage，
     * 运行时有几率在命令还没执行完时就把这块图拿去合成 —— 表现就是整幅画面
     * 出现上下漂移的横向撕裂。OpenXR 用 GL 的标准做法就是 release 前 glFlush()。
     */
    if (gSyncMode.load() == 1) {
        glFinish();
    } else {
        glFlush();
    }

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(api.ReleaseSwapchainImage(L.handle, &ri))) return false;
    L.index = idx;
    return true;
}

static void prefillLayerImages(VrContext &c, VideoLayerBuf &L, GLuint tex,
                               bool videoLayerPass, bool *preferSkip) {
    /* 新内容至少要先写进一张图，否则这一帧屏幕上还是旧内容 */
    if (!renderQuadLayer(c, L, tex, videoLayerPass)) { *preferSkip = false; return; }
    bool allWritten = false;
    for (int pass = 0; pass < 8; ++pass) {
        allWritten = !L.writtenIdx.empty();
        for (size_t i = 0; i < L.writtenIdx.size(); ++i) {
            if (!L.writtenIdx[i]) { allWritten = false; break; }
        }
        if (allWritten) break;
        if (!renderQuadLayer(c, L, tex, videoLayerPass)) break;
    }
    *preferSkip = allWritten;
}



/**
 * 把视频层刷成纯黑并提交（换片清屏，父亲 2026-10-07 实测）。
 *
 * 为什么不能只"停提交"：PICO 的合成器在某个 quad layer 这一帧缺席时，会把
 * 上一次提交的内容留在屏幕上（防闪烁）—— 实测现象就是"换了片，银幕上还是上一部
 * 的画面，一直留到新片出画面"。所以等待期间这一层照旧提交，只是内容刷成黑的。
 */
bool fillVideoLayerBlack(VrContext &c, VideoLayerBuf &L) {
    if (!L.built || c.program == 0) return false;
    uint32_t idx = 0;
    if (!acquireWritableImage(c, L, &idx, true)) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, L.fbos[idx]);
    glViewport(0, 0, L.width, L.height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.f, 0.f, 0.f, 1.f);   // 不透明黑
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    /*
     * 交回图像前必须把 GL 命令推进命令流（父亲 2026-10-08 报「整个场景横向黑纹」）。
     *
     * GL 命令是异步的：画进 FBO 之后如果直接 xrReleaseSwapchainImage，
     * 运行时有几率在命令还没执行完时就把这块图拿去合成 —— 表现就是整幅画面
     * 出现上下漂移的横向撕裂。OpenXR 用 GL 的标准做法就是 release 前 glFlush()。
     */
    if (gSyncMode.load() == 1) {
        glFinish();
    } else {
        glFlush();
    }

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(api.ReleaseSwapchainImage(L.handle, &ri))) return false;
    L.index = idx;
    return true;
}

/**
 * 空屏层：未播放时正前方那块暗色银幕（2026-10-09）。
 *
 * 就是 fillVideoLayerBlack 的语义 —— 刷成不透明纯黑再提交。纯黑对色彩空间
 * 不敏感（0 在 sRGB 与线性下都是 0），所以不必担心交换链格式带来的色差。
 * 单独包一层是为了让日志与跳过计数指向「空屏」，不和视频层混在一起。
 */
bool renderBlankScreenLayer(VrContext &c, VideoLayerBuf &L) {
    return fillVideoLayerBlack(c, L);
}

void frameLoop(VrContext &c) {
    /*
     * 图层结构（run 95 实机崩溃后按官方示例重写）：
     *
     * 崩溃栈显示 #02/#04 落在 libb0bvr.so、#01/#00 落在 XRRuntime，
     * Cause: null pointer dereference。
     * 原来的写法把 projViews / layer 建在进入循环之前，并且用
     * `reinterpret_cast<const XrCompositionLayerBaseHeader *const *>(&layer)`
     * 取单元素数组地址 —— 这个取址方式与运行时对图层数组的读取方式不一致，
     * 运行时拿到无效指针就崩在它自己的图层处理里。
     *
     * 现在按官方示例（hello_xr）的写法：
     *  - 每帧把视图结构与图层结构都重置为带 type 的干净值；
     *  - 用真正的指针数组 layerPtrs 交给 xrEndFrame；
     *  - 只在 LocateViews 真的成功、且每只眼都取到图时才提交图层。
     */
    std::vector<XrView> views(c.viewConfigs.size(), {XR_TYPE_VIEW});
    std::vector<XrCompositionLayerProjectionView> projViews(c.viewConfigs.size());
    for (auto &pv : projViews) pv = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};

    /* 影厅图层（最底下那层）的视图数组 */
    std::vector<XrCompositionLayerProjectionView> cinemaViews(c.viewConfigs.size());
    for (auto &cv : cinemaViews) cv = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
    XrCompositionLayerProjection cinemaProj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    uint32_t cinemaViewCount = 0;
    bool cinemaLayerOk = false;

    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.space = c.localSpace;
    layer.viewCount = (uint32_t) projViews.size();
    layer.views = projViews.data();
    /*
     * 投影层按源透明度混合：视频改走独立图层后，我们这层在银幕位置是透明的，
     * 不声明这个标志的话运行时会把透明区当黑色，视频就被一块黑板盖住了。
     */
    layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;

    /*
     * 视频独立合成层（父亲 2026-10-06 定的方向）：
     * 视频以原始分辨率交给系统合成器，缩放到面板那一步由它做，不再经过我们的画面缓冲。
     * 位置与朝向跟我们的银幕完全一致，否则画面会和边框、控制条错位。
     */
    XrCompositionLayerQuad videoQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    videoQuad.space = c.localSpace;
    videoQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    videoQuad.layerFlags = 0;
    /*
     * 右眼那一路（实时 2D→3D，2026-11-01）：位置/朝向/尺寸与 videoQuad 完全一致，
     * 只有交换链和 eyeVisibility 不同。两只眼各自看到自己那张图，深度感由此而来。
     * 不启用 2D→3D 时这一层不提交，videoQuad 仍是 BOTH。
     */
    XrCompositionLayerQuad videoQuadR{XR_TYPE_COMPOSITION_LAYER_QUAD};
    videoQuadR.space = c.localSpace;
    videoQuadR.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
    videoQuadR.layerFlags = 0;
    /*
     * 视频层增强（2026-10-14）：超采样 / 锐化 / 超分辨率交给系统合成器做。
     * 必须和 videoQuad 同生命周期（都建在循环外），每帧只改 flags —— 建在循环里
     * 会让 next 指向已经出栈的结构体，运行时读到脏内存。
     * 视频层的交换链是视频原分辨率（我们只处理到 1280 宽），却被放大到几米宽的
     * 银幕上显示，放大这一步正是超分辨率最有价值的地方。
     */
    XrLayerSettingsPICO videoLayerSettings{XR_TYPE_LAYER_SETTINGS_PICO};
    videoLayerSettings.next = nullptr;
    videoLayerSettings.layerFlags = 0;

    /*
     * 弹幕独立合成层（父亲 2026-10-06 晚定）：摆在银幕前方一点点，与视频层
     * 分开。提交顺序上放在视频之后，保证叠在画面之上；就算顺序反了，它离眼睛
     * 更近，深度上也压过去。
     */
    XrCompositionLayerQuad danmakuQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    danmakuQuad.space = c.localSpace;
    danmakuQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    // 按源透明度混合：不声明的话运行时会把这层当不透明黑板，视频被盖住
    danmakuQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;

    /*
     * 海报墙独立合成层（2026-10-09）：不透明（底色由 Compose 画好），提交顺序
     * 放在视频层之后、弹幕层之前（海报墙是左侧独立屏幕，弹幕压在前方视频上）。
     */
    XrCompositionLayerQuad panelQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    panelQuad.space = c.localSpace;
    panelQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    panelQuad.layerFlags = 0;

    /*
     * 空屏层（2026-10-09）：未播放时正前方那块暗色银幕，不透明 quad。
     * 排在视频层的位置（海报墙之下）。
     */
    XrCompositionLayerQuad blankQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    blankQuad.space = c.localSpace;
    blankQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    blankQuad.layerFlags = 0;

    /*
     * 控制条 / 菜单独立层（2026-10-09）：都是透明面板（圆角外、菜单卡片外透明），
     * 必须声明按源 alpha 混合，否则运行时会当成不透明黑板。
     */
    XrCompositionLayerQuad osdQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    osdQuad.space = c.localSpace;
    osdQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    osdQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;

    XrCompositionLayerQuad menuQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    menuQuad.space = c.localSpace;
    menuQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    menuQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;

    /*
     * 12 个槽位：原 8 个之外，2D→3D 打开时视频层拆成左/右两条，多占一个。
     * PICO 对合成层数有上限，超出会被 xrEndFrame 拒绝（日志 gLastLayerCount 可查）。
     */
    const XrCompositionLayerBaseHeader *layerPtrs[12] = {
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

    int loggedFrames = 0;
    /* 自适应分辨率上报节流（每 90 帧一次）与注视点等级变更检测 */
    int adaptiveFrameCounter = 0;
    int foveationAppliedLevel = -1;
    /*
     * 帧时间统计（父亲 2026-10-08：「头一转动场景就抖」）。
     *
     * 抖大概率是渲染没跟上 90Hz 的刷新（11ms 一帧）：渲染超时的帧交给系统
     * 做预测投影，静止时看不出，头一转动就抖。
     * 每 3 秒打一行：渲染耗时（BeginFrame 之后到 EndFrame）的平均 / 最大，
     * 以及本周期内有多少帧超过 11ms。
     */
    double statAccumMs = 0.0;
    int statFrames = 0;
    double statMaxMs = 0.0;
    int statOver = 0;
    auto statLast = std::chrono::steady_clock::now();
    /*
     * 分阶段统计（父亲 2026-10-08 晚）：只知道"帧只有 50~62"不够，
     * 要分清时间花在视频层（取帧 + 绘制 + 等交换链）、界面层、双眼渲染，
     * 还是收尾（图层组装 + xrEndFrame 等合成器）。各自留平均与峰值。
     */
    double statVideoMs = 0.0, statVideoMax = 0.0;
    double statUiMs = 0.0, statUiMax = 0.0;
    double statEyesMs = 0.0, statEyesMax = 0.0;
    double statEndMs = 0.0, statEndMax = 0.0;
    double statPeriodMs = 0.0, statPeriodMax = 0.0;
    auto statPrevFrameStart = std::chrono::steady_clock::now();
    while (!gRequestStop) {
        pumpEvents(c);
        if (gRequestStop) break;

        if (!c.sessionRunning) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        /*
         * 帧调度诊断（2026-10-09，ChatGPT 复查建议）：
         * 实测帧周期在 11.5~50.2ms 之间乱跳，但我们自己每帧只渲染 0.9ms。
         * 光看 xrBeginFrame 的调用间隔不足以判断"是运行时在节流，还是我们在别处阻塞"——
         * 必须记录 xrWaitFrame 的耗时、运行时给的 predictedDisplayPeriod，
         * 以及相邻 predictedDisplayTime 之差。三者一比就能分开：
         *   · predictedDisplayPeriod ≈ 11.11ms 且 waitFrame 很快 → 运行时节奏正常，帧间隔变大是我们自己的问题
         *   · predictedDisplayPeriod 本身就变大 → 运行时（合成器）在降速，属于外部节流
         */
        const auto waitFrameT0 = std::chrono::steady_clock::now();
        if (XR_FAILED(api.WaitFrame(c.session, &fwi, &fs))) {
            LOGE("xrWaitFrame 失败，退出循环");
            break;
        }
        const double waitFrameMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - waitFrameT0).count();
        {
            static XrTime prevPredicted = 0;
            const double periodMs = (double) fs.predictedDisplayPeriod / 1000000.0;
            const double deltaMs = prevPredicted ? (double) (fs.predictedDisplayTime - prevPredicted) / 1000000.0 : 0.0;
            prevPredicted = fs.predictedDisplayTime;
            static double accWait = 0.0, accPeriod = 0.0, accDelta = 0.0;
            static int accN = 0;
            static double lastLog = 0.0;
            accWait += waitFrameMs; accPeriod += periodMs; accDelta += deltaMs; accN++;
            if (nowMs() - lastLog > 3000.0 && accN > 0) {
                VLOGI("帧调度：%d 帧｜xrWaitFrame 均 %.2fms｜预测周期均 %.2fms（应为 11.11）"
                     "｜预测显示时刻间隔均 %.2fms",
                     accN, accWait / accN, accPeriod / accN, accDelta / accN);
                accWait = accPeriod = accDelta = 0.0;
                accN = 0;
                lastLog = nowMs();
            }
        }
        XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
        api.BeginFrame(c.session, &fbi);
        /*
         * 先收上一轮的抓帧结果：这时候 GPU 早画完了，取像素不花等待时间；
         * 放在帧首是为了让它早于本帧的任何 GL 提交，绝不挡后面的活。
         */
        if (gDepthSink != nullptr) fetchDepthGrab(c);
        const auto frameStart = std::chrono::steady_clock::now();
        auto tVideo = frameStart;
        auto tUi = frameStart;
        auto tEyes = frameStart;
        /* GPU 分段计时：视频层（帧开头 → tVideo）、界面（tVideo → tUi）、双眼（tUi → tEyes） */
        gGpuVideo.begin();

        /*
         * 取面板新一帧。必须在渲染线程做（与面板纹理同一个 GL 上下文），
         * 且要在画之前 —— 否则贴上去的永远是上一帧。
         */
        if (c.panelActive.load() && gPanelUpdate != nullptr) {
            if (gFinishBeforeTexUpdate.load() != 0) glFinish();
            gPanelUpdate();
        }

        /*
         * 网页面取帧（父亲 2026-10-13）：银幕在放网页时，网页面这块离屏画面
         * 每帧都要取新帧，否则银幕上是定格的第一帧。
         */
        if ((c.screenShowsWeb.load() || c.webKeepSampling.load()) && gWebUpdate != nullptr) {
            gWebUpdate();
        }

        // 播放画面：同样必须在渲染线程取帧（与视频纹理同一个 GL 上下文）
        if (c.videoActive.load() && gVideoUpdate != nullptr) {
            /*
             * 关键（2026-10-09）：必须在 updateTexImage **之前**等 GPU 把上一帧的
             * 采样做完 —— updateTexImage 会把上一张缓冲还给生产者，还早了就会被改写。
             */
            if (gFinishBeforeTexUpdate.load() != 0) glFinish();
            gVideoUpdate();
            gVideoTexUpdates.fetch_add(1);
            /* 跳转后抽干积压帧：每次抽 4 帧，直到没人再请求 */
            if (gVideoDrainReq.load() != 0) {
                int n = gVideoDrainReq.exchange(0);
                if (n > 0) {
                    int drained = 0;
                    for (int i = 0; i < n; i++) {
                        gVideoUpdate();
                        gVideoTexUpdates.fetch_add(1);
                        drained++;
                    }
                    LOGI_RAW("跳转后抽干积压帧：取 %d 次（是否还有新帧由下一帧判断）", drained);
                }
            }
        }

        /*
         * 视频独立层：每帧把刚取到的帧原样搬进它自己的缓冲。
         * 尺寸取视频真实分辨率（上限 4K），缩放交给系统合成器做 —— 这是清晰度的关键。
         * 建不起来（运行时不支持）就退回老路，功能不受影响。
         */
        c.videoLayer.submitted = false;
        c.videoLayerR.submitted = false;   /* 右眼那一路每帧重置，否则停播后还会提交旧图 */
        /*
         * 注意（2026-10-07 回退）：这里**不能**在"没有帧"时改走别的绘制路径。
         * 之前试过"照旧提交、把内容刷黑"来清屏，结果视频层提交直接失效
         * （日志里 `视频层=0`），于是投影层盖在弹幕层之上 —— 弹幕和片名 logo
         * 全被压到画面背后。清屏另想办法，这一段的路径保持原样。
         */
        /*
         * 银幕的画面来源：默认是影片纹理；网页全屏时改成面板纹理（父亲 2026-10-13）。
         * 面板固定 1920×1080（与 PanelLayer 的常量一致），尺寸也按面板来 ——
         * 不能沿用 texelX/texelY，那是上一部影片的尺寸，会串味。
         */
        const bool panelOnScreen = c.screenShowsPanel.load() && c.panelActive.load() &&
                                   c.panelHasFrame.load() && c.panelTex != 0;
        /*
         * 银幕放网页（父亲 2026-10-13）：网页面固定 1920×1080（与 PanelLayer 常量一致），
         * 尺寸按它来，不能沿用上一部影片的 texelX/texelY。
         * 注意这里**不设 videoActive**：网页在大银幕上时应用不是"播放中"状态，
         * 否则点击/摇杆全被播放器语义吃掉，网页就操作不了了（父亲报的第 1 个问题）。
         */
        const bool webOnScreen = c.screenShowsWeb.load() && c.webTex != 0 &&
                                 c.webHasFrame.load();
        const bool videoFrameReady = c.videoHasFrame.load() && c.videoTex != 0;
        const bool screenSourced = webOnScreen || panelOnScreen || videoFrameReady;
        if ((gLayerMask.load() & 1) != 0 && c.videoLayerOk &&
            (c.videoActive.load() || webOnScreen) && screenSourced) {
            int32_t vw = (webOnScreen || panelOnScreen)
                             ? (int32_t) kPanelPxW
                             : (int32_t) lroundf(1.f / fmaxf(1e-6f, c.texelX.load()));
            int32_t vh = (webOnScreen || panelOnScreen)
                             ? (int32_t) kPanelPxH
                             : (int32_t) lroundf(1.f / fmaxf(1e-6f, c.texelY.load()));
            /* 宽度上限读全局（默认 4096，可调）：只有这一处定义，别的分支都引用它 */
            const int32_t kMaxVideoW = gVideoMaxW.load();
            constexpr int32_t kMaxVideoH = 2160;
            int32_t capW = kMaxVideoW;
            /* video_layer_max_w：把视频层交换链压到指定宽度（0 = 按视频原分辨率）。
             * 用来验证"4K 大图层是否本身就是问题"（2026-10-09 诊断开关）。 */
            int32_t userCap = gVideoLayerMaxW.load();
            /*
             * 3D 时把视频层压到每眼 2560 宽（DepthRay：video eye 2560x1440 capped from
             * 3840x2160 for the DIBR chain），高度按同一比例缩。
             *
             * 这是唯一为 3D 引入的分辨率上限，只写在 3D 分支里：3D 关掉时 userCap 原样
             * 取调参值（默认 0），视频层回到片源原分辨率，2D 清晰度一点不受影响。
             */
            /*
             * 2D 按片源原分辨率出图层（父亲 2026-11-24 定）。
             *
             * 曾经为了省 GPU 把它压到「每眼宽度」：那么做的前提是画面走内核那条链、
             * 超出就掉帧出黑纹。现在画面走自管解码，这条前提不成立，清晰度不再人为压低 ——
             * 片源多少就出多少，只有调参 video_surface_w 显式给了值才按那个值。
             */
            if (userCap <= 0 && gStereo3d.load() != 0) userCap = kStereo3dEyeW;
            if (userCap > 0) capW = userCap;
            /* 3D 时再压一道每眼上限：两条链同时跑，像素量是 2D 的两倍 */
            if (gStereo3d.load() != 0) {
                const int eyeW = gStereoEyeW.load();
                if (eyeW > 0 && capW > eyeW) capW = eyeW;
            }
            if (vw > capW || vh > kMaxVideoH) {
                const float k = fminf((float) capW / (float) vw,
                                      (float) kMaxVideoH / (float) vh);
                vw = (int32_t) ((float) vw * k);
                vh = (int32_t) ((float) vh * k);
            }
            /* 76：Warp 输出缩放改由视频层的低分辨率中间缓冲承担（见 VideoLayerBuf::srcTex），
             * 交换链始终保持全分辨率 —— 交给系统合成器的必须是最清晰的那一版。 */
            if (vw >= 64 && vh >= 64 && buildQuadLayer(c, c.videoLayer, vw, vh, "视频层")) {
                /* 这一对数才是"大屏幕上真实的清晰度"：控制条括号外必须读它，不能从菜单推算 */
                gVideoLayerRealW.store(vw);
                gVideoLayerRealH.store(vh);
                const GLuint screenSrc = webOnScreen
                                             ? c.webTex
                                             : (panelOnScreen ? c.panelTex : c.videoTex);
                /*
                 * 2D→3D：左右眼各画一条交换链。任一条建不起来就当场退回单层，
                 * 不能让"立体没做成"变成"画面没了"。
                 */
                bool stereo = false;
                /*
                 * 深度超过 1.2 秒没更新就不做立体：说明正在跳转、换集或解码卡住，
                 * 拿旧深度去变形新画面只会错位，宁可短暂退回平面。
                 */
                const long long dAge = nowMs() - gDepthStampMs.load();
                /*
                 * 开关只决定"要不要抓帧"，新鲜度只决定"要不要拿它变形"。
                 * 两者混在一起会死锁：从没抓过帧 → 深度永远是旧的 → 永远不抓。
                 */
                c.depthOn = gStereo3d.load() != 0 && c.videoLayerROk;
                /*
                 * 3D 关掉时把整条深度链的显存与状态一起放掉：环、深度图、遮挡表、上采样
                 * 都不再参与。这里不解引用任何东西，也不改分辨率 —— 上面的 cap 判断已经
                 * 回到调参原值，2D 走的就是引入 3D 之前那条路径。
                 * 重新打开 3D 时这些资源按需重建，代价只有一次分配。
                 */
                if (!c.depthOn) {
                    if (c.ringActive) {
                        releaseRing(c);
                        c.ringOffForFile = false;   // 下次开 3D 重新给这一片一次机会
                    }
                    releaseTarget(c.depthUp);
                    releaseTarget(c.offsets);
                    releaseTarget(c.depth);
                    c.depthUpDirty = true;
                }
                c.depthFresh = c.depthOn && dAge < 1200;
                /* 视差是 UV 常量（见 gStereoDisp 的说明），与银幕尺寸/距离无关 */
                c.depthDisp = gStereoDisp.load();
                c.depthConv = gStereoConv.load();
                c.depthFade = gStereoFade.load();

                /*
                 * 深度上采样目标宽度：按每眼 2560 铺满（DepthRay 的 DIBR 链路就是这个宽度）。
                 *
                 * 深度图本身只有 256 见方，上采样一次是廉价的全屏 pass；铺得越宽，
                 * 后面按"每像素视差"采样时越不容易在物体边缘插到糊掉的深度 ——
                 * 父测的"边缘发糊、白点"有一半来自深度分辨率不够。
                 * 高度一律按画面比例算：比例错了，采样坐标会整体歪斜。
                 */
                const int upW0 = vw > kDepthUpW ? kDepthUpW : vw;
                const int upH0 = (int) lroundf((float) upW0 * (float) vh / (float) vw);

                /*
                 * 画面来源这一帧要不要进槽：只在真来了新帧时推进，否则 72Hz 的渲染
                 * 会把同一帧重复拷三次，环被同一帧占满，延迟的粒度变成"三帧一跳"。
                 */
                bool panelNew = false;
                const bool newSourceFrame = webOnScreen
                                                    ? gWebFrameChanged.exchange(false)
                                                    : (panelOnScreen
                                                               ? (panelNew = gPanelFrameChanged.exchange(false))
                                                               : gVideoFrameChanged.exchange(false));
                gPanelContentNew = panelNew;
                if (newSourceFrame) gVideoFrameSeq.fetch_add(1);
                /*
                 * 深度的帧号只在新画面到时推进：抓帧节奏按视频帧数算，不按渲染帧数。
                 * 在 3 的整数倍处回绕，取模的判断因此永远成立。
                 */
                if (newSourceFrame) {
                    c.depthFrameTick = (c.depthFrameTick + 1) % (depthEveryN() * 1024);
                }

                StereoSrc src;
                bool ringShown = false;
                if (c.depthOn) {
                    ensureDepthTexture(c);
                    if (gRingFlush.exchange(0) != 0) flushRing(c);
                    /*
                     * 环要不要建：三道门，每道门都要留下依据（ringSkip 同一原因只报一次，不刷屏）。
                     * 这里以前只有"建起来了"的日志，三道门里有两道静默，排查时只能看到
                     * 诊断行里一个「环=0」。
                     */
                    const bool ringSwitch = gStereoRing.load() != 0;
                    if (!ringSwitch && c.ringActive) {
                        /* 调参把开关拨回 0：立刻释放显存，画面回到直采路径 */
                        releaseRing(c);
                        LOGI_RAW("环形缓冲：已关闭（stereo_ring=0），画面回到直采");
                    }
                    if (!ringSwitch) {
                        ringSkip(c, 6, "stereo_ring=0（调参文件把开关关了）");
                    } else if (c.ringProg == 0) {
                        ringSkip(c, 7, "带延迟画面的着色器没建起来（初始化时链接失败，见着色器报错）");
                    } else if (ensureRing(c, vw, vh)) {
                        if (c.videoLayerR.handle == XR_NULL_HANDLE &&
                            !buildQuadLayer(c, c.videoLayerR, vw, vh, "视频层(右眼)")) {
                            VLOGI("2D→3D：右眼图层建不起来，退回单层");
                            c.videoLayerROk = false;
                            c.depthOn = false;
                            releaseRing(c);
                        }
                    }
                    if (c.depthOn && c.ringActive) {
                        /* ---- 环形缓冲路径：画面与深度都来自同一个槽 ---- */
                        if (newSourceFrame && ringPushDue(c)) pushRingFrame(c, screenSrc);
                        applyRingDepth(c);
                        updateRingDelay(c);
                        const int shown = pickRingSlot(c);
                        if (shown >= 0) {
                            RingSlot &slot = c.ringSlots[(size_t) shown];
                            src.colorTex = slot.color.tex;
                            /*
                             * 这一槽自己的深度到了就用它自己的（帧与深度严格同帧）。
                             * 推理是每 3 帧一次，中间两槽没有自己的深度 —— 那时沿用最近
                             * 一次算出来的那一套（画面照常更新，深度最多旧 2 帧），
                             * 否则中间两帧只能出平面，观感就是立体一帧一帧地闪。
                             */
                            if (slot.depthReady) buildRingArtifacts(c, slot, upW0, upH0);
                            /* 偏移表是按上采样后的全分辨率深度算的，换算宽度必须跟着它走 */
                            src.lowW = c.ringArtifactsLowW > 0 ? c.ringArtifactsLowW : slot.depth.w;
                            if (c.ringArtifactsSeq >= 0 && c.ringUp.tex != 0 &&
                                c.ringOffsets.tex != 0) {
                                src.depthTex = c.ringUp.tex;
                                src.offsetsTex = c.ringOffsets.tex;
                                src.frameW = c.ringUp.w;
                                src.parallax = true;
                            }
                            ringShown = true;
                            static long long lastRingLog = 0;
                            const long long nowR = (long long) nowMs();
                            if (nowR - lastRingLog >= 3000) {
                                lastRingLog = nowR;
                                VLOGI("环形缓冲：延迟 %.0fms 槽 %d 已在屏 帧龄 %lldms 深度就绪=%d"
                                      "｜推 %lld 帧 配对 %lld 沿用 %lld 平面 %lld 过期 %lld 不够长 %lld",
                                      (double) c.ringDelayMs, shown,
                                      (long long) (nowR - slot.tsMs), slot.depthReady ? 1 : 0,
                                      c.ringStatPushed, c.ringStatPaired, c.ringStatReuse,
                                      c.ringStatFlat, c.ringStatStale, c.ringStatShort);
                            }
                            if (slot.depthReady) {
                                c.ringStatPaired++;
                            } else if (src.parallax) {
                                c.ringStatReuse++;
                            } else {
                                c.ringStatFlat++;
                            }
                        } else {
                            /* 一帧都还没进环（刚开播）：这一帧先按平面出画 */
                            c.ringStatShort++;
                        }
                    }
                    if (!c.ringActive) {
                        /* ---- 实时路径：与环启用前完全一致 ---- */
                        uploadDepthIfFresh(c);
                        if (c.depthUpDirty && c.depth.tex != 0 && gDepthPrecision.load() == 0) {
                            renderDepthUpsample(c, c.depth.tex, screenSrc, 0, webOnScreen,
                                                upW0, upH0, c.depthUp);
                            /*
                             * 遮挡表输出尺寸按 stereo_occl_div 降档：这趟每像素每眼
                             * 沿扫描线扫 2·reach+1 步，降半档就把采样量砍到四分之一。
                             */
                            const int div = stereoOcclDiv();
                            if (gStereoEdgeDense.load() == 1) {
                                renderOffsets(c, c.depthUp.tex, c.depthUp.w, c.depthUp.h,
                                              std::max(64, c.depthUp.w / div),
                                              std::max(36, c.depthUp.h / div), c.offsets, true);
                            } else {
                                renderOffsets(c, c.depth.tex, c.depth.w, c.depth.h,
                                              std::max(64, c.depth.w / div),
                                              std::max(36, c.depth.h / div), c.offsets, false);
                            }
                        }
                        /*
                         * 抓帧节奏按帧号（每 depthEveryN() 个新视频帧一次），
                         * 不是按毫秒：片源帧率一变，固定毫秒就能抓到几个相同的帧。
                         */
                        if (newSourceFrame && depthGrabDue(c)) {
                            c.depthLastGrabMs = (long long) nowMs();
                            grabDepthFrame(c, screenSrc, webOnScreen, false, -1);
                        }
                    }
                    if (c.depthOn && c.videoLayerROk &&
                        buildQuadLayer(c, c.videoLayerR, vw, vh, "视频层(右眼)")) {
                        const StereoSrc *srcPtr = ringShown ? &src : nullptr;
                        const bool okL = renderQuadLayer(c, c.videoLayer, screenSrc, true, false, 0,
                                                         srcPtr);
                        const bool okR = renderQuadLayer(c, c.videoLayerR, screenSrc, true, false, 1,
                                                         srcPtr);
                        c.videoLayer.submitted = okL;
                        c.videoLayerR.submitted = okL && okR;
                        stereo = true;
                    } else {
                        c.videoLayerROk = false;
                        c.depthOn = false;
                        VLOGI("2D→3D：右眼图层建不起来，退回单层");
                    }
                }
                if (!stereo) {
                    c.videoLayerR.submitted = false;
                    const StereoSrc *srcPtr = ringShown ? &src : nullptr;
                    c.videoLayer.submitted = renderQuadLayer(c, c.videoLayer, screenSrc, true, false,
                                                             -1, srcPtr);
                }
                {
                    static long long lastDiagMs = 0;
                    const long long nowD = (long long) nowMs();
                    if (nowD - lastDiagMs >= 1000) {
                        lastDiagMs = nowD;
                        /*
                         * 偏移表 / 上采样报**当前真正在用的那一份**（父亲 2026-11-07）。
                         *
                         * 环形缓冲启用时着色器读槽内那套（ringUp / ringOffsets），
                         * 而这里原来固定报 c.offsets / c.depthUp —— 两者在环路径根本不建，
                         * 日志于是永远写「偏移表=0 上采样=0」，看着像没开，实际在跑，
                         * 排查时会把方向带偏。
                         */
                        const GLuint diagOffsets = c.ringActive ? c.ringOffsets.tex : c.offsets.tex;
                        const GLuint diagDepthUp = c.ringActive ? c.ringUp.tex : c.depthUp.tex;
                        VLOGI("3D 诊断：开关=%d 环=%d 左层=%d 深度图=%d 偏移表=%d 上采样=%d"
                              " 深度龄=%lldms 视差=%.4f 每眼=%dx%d 上采样目标=%dx%d"
                              " 深度分辨率=%dx%d｜环开关=%d 环程序=%d 环跳过码=%d 环槽=%d",
                              gStereo3d.load(), c.ringActive ? 1 : 0, c.videoLayerROk ? 1 : 0,
                              c.depth.tex != 0 ? 1 : 0, diagOffsets != 0 ? 1 : 0,
                              diagDepthUp != 0 ? 1 : 0, dAge, (double) c.depthDisp,
                              vw, vh, upW0, upH0,
                              c.ringActive ? c.ringUp.w : c.depthUp.w,
                              c.ringActive ? c.ringUp.h : c.depthUp.h,
                              gStereoRing.load(), c.ringProg != 0 ? 1 : 0,
                              c.ringSkipCode, c.ringCount);
                    }
                }
            }
        }

        /*
         * 空屏层（2026-10-09，2026-10-09 晚扩条件）。
         *
         * 原来只在「海报墙正走独立层」时提交 —— 那天修的是"暗色银幕压住海报墙"。
         * 父亲当天又报同源的第二例：「屏幕黑时展开控制条菜单，菜单被黑屏盖住」。
         * 根子一模一样：投影层（眼缓冲）永远是最后一个提交 = 最上面，
         * 而 renderEye 在"没视频、也不在等待期"时会把那块不透明暗色银幕画进投影层 ——
         * 它是 26 米宽的大 quad，屏幕空间上正好压住近场那排控制条与菜单。
         *
         * 所以条件不再绑定海报墙：只要"没视频、也不在等待期"，空屏一律走独立层
         * （独立层排在视频层的位置 = 最下面），投影层那条分支自然留空。
         * 层次最终为：空屏 < 弹幕 < 海报墙 < 控制条 < 菜单 < 光柱。
         */
        {
            /*
             * 一次性状态行：视频层有没有提交、空屏层有没有顶上去。
             * 父亲 2026-11-24 报「退出 App 的一瞬间才看到画面」——那正是空屏层撤掉的时刻；
             * 视频层没提交 + 空屏层顶着 = 画面被空屏盖住。
             */
            static int stateTick = 0;
            if ((stateTick++ % 60) == 0) {
                LOGI_RAW("LAYERSTATE|videoSub=%d|videoFrame=%d|blankSub=%d|spinner=%d",
                         c.videoLayer.submitted ? 1 : 0, c.videoHasFrame.load() ? 1 : 0,
                         c.blankLayer.submitted ? 1 : 0, c.spinnerWanted.load() ? 1 : 0);
            }
        }
        c.blankLayer.submitted = false;
        if (c.blankLayerOk &&
            !c.videoLayer.submitted && !c.spinnerWanted.load()) {
            if (buildQuadLayer(c, c.blankLayer, 64, 64, "空屏")) {
                c.blankLayer.submitted = renderBlankScreenLayer(c, c.blankLayer);
            }
        }

        /*
         * 弹幕独立层：与视频层同一套机制，尺寸取弹幕面板的像素尺寸。
         * 先渲染它，视频层才知道要不要兜底把弹幕画回自己身上。
         */
        c.danmakuLayer.submitted = false;
        gGpuVideo.end();
        tVideo = std::chrono::steady_clock::now();
        gGpuUi.begin();

        if ((gLayerMask.load() & 2) != 0 && c.danmakuLayerOk && c.danmakuVisible.load() &&
            c.danmakuHasFrame.load() &&
            c.danmakuTex != 0) {
            static int danmakuLogTick = 0;
            if ((danmakuLogTick++ % 180) == 0) {
                VLOGI("弹幕层：有帧=%d 开关=%d 已建=%d",
                     c.danmakuHasFrame.load() ? 1 : 0, c.danmakuVisible.load() ? 1 : 0,
                     c.danmakuLayer.built ? 1 : 0);
            }
            // 画布尺寸随影片比例（Java 推来，见 nativeSetDanmakuCanvas）；
            // buildQuadLayer 自带「尺寸变了就重建」，所以这里只读数值。
            const int32_t dmPxW = c.danmakuPxW.load();
            const int32_t dmPxH = c.danmakuPxH.load();
            if (buildQuadLayer(c, c.danmakuLayer, dmPxW, dmPxH, "弹幕层")) {
                c.danmakuLayer.submitted =
                        renderQuadLayer(c, c.danmakuLayer, c.danmakuTex, false);
            }
        }

        // 片名 logo：每秒报一次状态，定位"没画在视频上"（父亲 2026-10-06 晚）
        static int logoLogTick = 0;
        if ((logoLogTick++ % 90) == 0) {
            VLOGI("片名 logo 状态 → 层可用=%d 开关=%d 有帧=%d 纹理=%u 视频层=%d 视频帧=%d",
                 c.logoTex != 0 ? 1 : 0, c.logoVisible.load() ? 1 : 0,
                 c.logoHasFrame.load() ? 1 : 0, (unsigned) c.logoTex,
                 c.videoLayer.submitted ? 1 : 0, c.videoHasFrame.load() ? 1 : 0);
        }

        // 控制条：近场小面板，每帧取一次（与面板/视频同一套 SurfaceTexture 机制）
        if (c.osdVisible.load() && gOsdUpdate != nullptr) {
            if (gFinishBeforeTexUpdate.load() != 0) glFinish();
            gOsdUpdate();
        }

        // 展开菜单：架在控制条正上方的透明面板，同样每帧取一次
        if (c.menuVisible.load() && gMenuUpdate != nullptr) {
            if (gFinishBeforeTexUpdate.load() != 0) glFinish();
            gMenuUpdate();
        }
        if (c.danmakuVisible.load() && gDanmakuUpdate != nullptr) {
            if (gFinishBeforeTexUpdate.load() != 0) glFinish();
            gDanmakuUpdate();
        }
        if ((gLayerMask.load() & 4) != 0 && c.logoVisible.load() && gLogoUpdate != nullptr) {
            gLogoUpdate();
        }

        /*
         * 海报墙独立合成层渲染（2026-10-09）：纹理在 renderEye 之前 updateTexImage
         * 过了，这里按纹理原始像素（1920×1080）拷进自己的交换链，交给系统合成器。
         * 摆位跟随父在运行时拖动的海报墙位置（panelPlacement）。
         * 海报墙是 UI 面板，不走 layer_mask 门控。
         */
        c.panelLayer.submitted = false;
        if (c.panelLayerOk && (gLayerMask.load() & 8) != 0 && c.panelActive.load() &&
            c.panelShown.load() && c.panelHasFrame.load() && c.panelTex != 0) {
            if (buildQuadLayer(c, c.panelLayer, 1920, 1080, "海报墙")) {
                /*
                 * 2026-10-14 **撤销**"内容没变就跳过重画"：父亲装上实测——海报墙会抖动。
                 *
                 * 原因：交换链是多张图轮转的，跳过绘制后 acquire 到的那张内容与上一帧
                 * 提交的并非同一张，各图之间内容有差异时，肉眼就是抖动。
                 * 相关零件（gPanelFrameChanged / skipDrawIfWritten / writtenIdx）保留备用，
                 * 这里不再启用 —— 要重返这条优化，得先做"一次写满所有交换链图"的预填。
                 */
                if (gPanelReuse.load() == 0) {
                    /* 开关关掉：回到每帧照画（复用出问题时用这一档） */
                    c.panelLayer.submitted = renderQuadLayer(c, c.panelLayer, c.panelTex, false);
                } else if (gPanelContentNew || !gPanelPreferSkip) {
                    /* 有新内容（或上一次没写满）：连画几张把交换链每张图都写成新内容 */
                    prefillLayerImages(c, c.panelLayer, c.panelTex, false, &gPanelPreferSkip);
                    c.panelLayer.submitted = true;
                } else {
                    /* 内容没变：只 acquire 一张原样交回，省掉整张 blit */
                    c.panelLayer.submitted =
                            renderQuadLayer(c, c.panelLayer, c.panelTex, false, true);
                }
            }
        }

        /*
         * 控制条 / 菜单独立合成层（2026-10-09 第二次实做）。
         *
         * 走弹幕层那条**已验证**的拷贝路径（renderQuadLayer 的 videoLayerPass=false）：
         * 清成透明 → 关混合 → 原样拷贝，alpha 原样带过去，混合交给系统合成器。
         * 上次失败就是因为拷贝时开了混合，纹理 alpha 若是 0 会被混成全透明。
         *
         * 纹理刚在上面 updateTexImage 过，这里按面板原始像素尺寸建层。
         * 层建不起来或提交失败时 submitted 保持 false，renderEye 会自动退回绘制。
         */
        c.osdLayer.submitted = false;
        if (c.osdLayerOk && (gLayerMask.load() & 16) != 0 && c.osdVisible.load() &&
            c.osdHasFrame.load() && c.osdTex != 0) {
            if (buildQuadLayer(c, c.osdLayer, (int32_t) kOsdPxW, (int32_t) kOsdPxH, "控制条")) {
                c.osdLayer.submitted = renderQuadLayer(c, c.osdLayer, c.osdTex, false);
            }
        }
        c.menuLayer.submitted = false;
        if (c.menuLayerOk && (gLayerMask.load() & 32) != 0 && c.menuVisible.load() &&
            c.menuHasFrame.load() && c.menuTex != 0) {
            if (buildQuadLayer(c, c.menuLayer, (int32_t) kMenuPxW, (int32_t) kMenuPxH, "菜单")) {
                c.menuLayer.submitted = renderQuadLayer(c, c.menuLayer, c.menuTex, false);
            }
        }

        // 手柄状态（诊断阶段：变化即打日志，先看清 PICO 到底发哪些事件）
        c.frameDisplayTime = fs.predictedDisplayTime;
        gGpuUi.end();
        tUi = std::chrono::steady_clock::now();
        gGpuEnd.begin();   /* 双眼渲染段 */
        syncInput(c);
        pushInput(c);   // 光柱指向 / 扳机 / 摇杆 / B 键 → Java（VR 模式的输入通道）
        if (c.aimValid[0] || c.aimValid[1]) {
            static int aimLog = 0;
            if (aimLog < 6) {
                const XrPosef &p0 = c.aimValid[0] ? c.aimPose[0] : c.aimPose[1];
                VLOGI("手柄指向可用：pos=(%.2f, %.2f, %.2f) 朝向=(%.2f, %.2f, %.2f, %.2f)",
                     p0.position.x, p0.position.y, p0.position.z,
                     p0.orientation.x, p0.orientation.y, p0.orientation.z, p0.orientation.w);
                aimLog++;
            }
        }

        bool rendered = false;
        /*
         * 眼缓冲也一并跳过（2026-10-09 诊断）：`hide_projection=1` 时既然不提交投影层，
         * 就不必渲染它。目的：把我们自己的 GPU 负载压到接近零，用来验证
         * 「GPU 每帧超支 → 每帧迟到 → 系统变形补偿 → 画面横条」这条机制。
         * 副作用：光柱/光标消失（它们在投影层里），属预期。
         */
        const bool skipEyes = (gHideProjection.load() != 0);
        if (fs.shouldRender && c.sessionRunning && skipEyes) {
            rendered = true;   // 仍有 quad 层要提交
        } else if (fs.shouldRender && c.sessionRunning) {
            XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
            vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            vli.displayTime = fs.predictedDisplayTime;
            vli.space = c.localSpace;
            XrViewState vs{XR_TYPE_VIEW_STATE};
            uint32_t viewCount = 0;
            const XrResult lr = api.LocateViews(
                    c.session, &vli, &vs, (uint32_t) views.size(), &viewCount, views.data());
            /*
             * 必须确认视图状态有效（XR_VIEW_STATE_ORIENTATION_VALID_BIT /
             * POSITION_VALID_BIT），否则 pose 里的数据可能是垃圾，
             * 拿它去算 MVP 会得到 NaN 矩阵。
             */
            const bool viewsValid =
                    XR_SUCCEEDED(lr) && viewCount == c.viewConfigs.size() &&
                    (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0 &&
                    (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) != 0;
            if (viewsValid) {
                /* 观影位锚点 + 防穿越（2026-10-10）：在渲染之前算好，所有图层用同一组值 */
                updateViewerAnchor(views[0].pose);
                bool eyesOk = true;
                for (uint32_t i = 0; i < viewCount; i++) {
                    if (!renderEye(c, (int) i, views[i])) {
                        eyesOk = false;
                        break;
                    }
                    projViews[i].pose = views[i].pose;
                    projViews[i].fov = views[i].fov;
                    projViews[i].subImage.swapchain = c.eyes[i].handle;
                    projViews[i].subImage.imageRect.offset = {0, 0};
                    projViews[i].subImage.imageRect.extent = {c.eyes[i].width, c.eyes[i].height};
                }
                /*
                 * 影厅图层（最底下那层）：单独渲染，与上面那层互不遮挡（父亲 2026-10-10）。
                 * 失败就整帧不提交这一层，不影响别的图层。
                 */
                cinemaLayerOk = false;
                /* 渲染比例改了就按新尺寸重建（调参文件改完一秒内生效，不用重装） */
                if (gCinemaLayerMode.load() != 0 && gCinemaOn.load() != 0 &&
                    fabsf(c.cinemaScaleUsed - gCinemaScale.load()) > 0.001f) {
                    createCinemaSwapchains(c, gCinemaScale.load());
                }
                {
                    static double lastGate = 0.0;
                    if (nowMs() - lastGate > 3000.0) {
                        lastGate = nowMs();
                        VLOGI("影厅图层闸门：eyesOk=%d 交换链=%d 几何=%d 开关=%d",
                             eyesOk, c.cinemaEyesOk, gCinemaReady.load(), gCinemaOn.load());
                    }
                }
                if (eyesOk && c.cinemaEyesOk && gCinemaLayerMode.load() != 0 &&
                    gCinemaReady.load() && gCinemaOn.load() != 0) {
                    bool cinemaOk = true;
                    for (uint32_t i = 0; i < viewCount; i++) {
                        if (!renderCinemaEye(c, (int) i, views[i])) {
                            cinemaOk = false;
                            break;
                        }
                        cinemaViews[i].pose = views[i].pose;
                        cinemaViews[i].fov = views[i].fov;
                        cinemaViews[i].subImage.swapchain = c.cinemaEyes[i].handle;
                        cinemaViews[i].subImage.imageRect.offset = {0, 0};
                        cinemaViews[i].subImage.imageRect.extent = {c.cinemaEyes[i].width,
                                                                    c.cinemaEyes[i].height};
                    }
                    cinemaLayerOk = cinemaOk;
                    cinemaViewCount = viewCount;
                    if (cinemaOk) {
                        static bool firstCinemaLogged = false;
                        if (!firstCinemaLogged) {
                            firstCinemaLogged = true;
                            VLOGI("影厅图层首帧已画：%ux%u × %u 眼",
                                 (unsigned) c.cinemaEyes[0].width,
                                 (unsigned) c.cinemaEyes[0].height, viewCount);
                        }
                    }
                }
                gGpuEnd.end();       /* 双眼渲染段结束 */
                tEyes = std::chrono::steady_clock::now();
                rendered = eyesOk;
                if (rendered && loggedFrames < 3) {
                    VLOGI("已渲染第 %d 帧（%u 眼）", loggedFrames + 1, viewCount);
                    loggedFrames++;
                }
            } else if (loggedFrames < 3) {
                VLOGI("本帧跳过：LocateViews=%d 视图数=%u 状态位=0x%x",
                     (int) lr, viewCount, (unsigned) vs.viewStateFlags);
            }
        }

        XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
        fei.displayTime = fs.predictedDisplayTime;
        fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;

        /*
         * 图层顺序：视频层在下，我们的界面层在上 —— 控制条、转圈要压在画面上。
         * 视频层没有内容（没开播、还没出帧、或运行时拒绝）时只提交界面层。
         */
        uint32_t layerCount = 0;
        /* 哪些面板"人在背面"（bit0 海报墙 / bit1 控制条 / bit2 菜单）：回推给界面层做镜像+蒙层 */
        int backMask = 0;
        /*
         * 影厅第一个提交 = 最底下那层（OpenXR 按数组顺序合成，先提交的在下）。
         * 上面才是视频、弹幕、海报墙、控制条、菜单，最后是画光柱的那层投影层。
         */
        if (rendered && cinemaLayerOk && cinemaViewCount == c.viewConfigs.size()) {
            cinemaProj.space = c.localSpace;
            cinemaProj.viewCount = cinemaViewCount;
            cinemaProj.views = cinemaViews.data();
            cinemaProj.layerFlags = 0;   // 不透明：影厅是背景
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&cinemaProj);
        }
        if (rendered && c.videoLayer.submitted) {
            const ScreenPlacement sp = frontScreen(c);
            const float hy = sp.yawDeg * 3.14159265358979f / 360.f;
            const float hp = sp.pitchDeg * 3.14159265358979f / 360.f;
            const float sy2 = sinf(hy), cy2 = cosf(hy);
            const float sp2 = sinf(hp), cp2 = cosf(hp);
            videoQuad.pose.position = {sp.cx, sp.cy, sp.cz};
            videoQuad.pose.orientation = {cy2 * sp2, sy2 * cp2, -sy2 * sp2, cy2 * cp2};
            videoQuad.size = {sp.width, sp.width / fmaxf(0.1f, sp.aspect)};
            videoQuad.subImage.swapchain = c.videoLayer.handle;
            videoQuad.subImage.imageRect.offset = {0, 0};
            videoQuad.subImage.imageRect.extent = {c.videoLayer.width, c.videoLayer.height};
            videoQuad.subImage.imageArrayIndex = 0;
            /* 每帧按配置刷新视频层增强模式（同一层只能开一种，见 pico_ext.h 头注释） */
            const XrLayerSettingsFlagsPICO boost = layerBoostFlags(gLayerBoost.load());
            if (gExtLayerSettings.load() != 0 && boost != 0) {
                videoLayerSettings.layerFlags = boost;
                videoQuad.next = &videoLayerSettings;
            } else {
                videoQuad.next = nullptr;
            }
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&videoQuad);
            /*
             * 右眼那一路（2D→3D 生效时才有）：与左眼同位置同尺寸，只对右眼可见。
             * 左眼那层的 eyeVisibility 必须同时改成 LEFT_BIT，否则左眼会看到两张图
             * 叠在一起 —— 叠出来的效果是"重影"，比不做立体更糟。
             */
            if (c.videoLayerR.submitted) {
                videoQuad.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
                videoQuadR.pose = videoQuad.pose;
                videoQuadR.size = videoQuad.size;
                videoQuadR.subImage.swapchain = c.videoLayerR.handle;
                videoQuadR.subImage.imageRect.offset = {0, 0};
                videoQuadR.subImage.imageRect.extent = {c.videoLayerR.width, c.videoLayerR.height};
                videoQuadR.subImage.imageArrayIndex = 0;
                videoQuadR.next = videoQuad.next;
                layerPtrs[layerCount++] =
                        reinterpret_cast<const XrCompositionLayerBaseHeader *>(&videoQuadR);
            } else {
                videoQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            }
        }
        /*
         * 空屏层提交（2026-10-09）：与视频层同一个位置与朝向，未播放时顶上。
         * 二者互斥（有视频就不提交空屏）。
         */
        if (rendered && c.blankLayer.submitted) {
            const ScreenPlacement sp = frontScreen(c);
            const float hy = sp.yawDeg * 3.14159265358979f / 360.f;
            const float hp = sp.pitchDeg * 3.14159265358979f / 360.f;
            const float sy2 = sinf(hy), cy2 = cosf(hy);
            const float sp2 = sinf(hp), cp2 = cosf(hp);
            blankQuad.pose.position = {sp.cx, sp.cy, sp.cz};
            blankQuad.pose.orientation = {cy2 * sp2, sy2 * cp2, -sy2 * sp2, cy2 * cp2};
            blankQuad.size = {sp.width, sp.width / fmaxf(0.1f, sp.aspect)};
            blankQuad.subImage.swapchain = c.blankLayer.handle;
            blankQuad.subImage.imageRect.offset = {0, 0};
            blankQuad.subImage.imageRect.extent = {c.blankLayer.width, c.blankLayer.height};
            blankQuad.subImage.imageArrayIndex = 0;
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&blankQuad);
        }
        /*
         * 海报墙独立合成层提交（2026-10-09 父亲实测修正层次）：
         * 摆位跟随运行时拖动（panelPlacement），不透明 quad。
         *
         * **必须放在弹幕层之后**：父亲实测——不播放时（黑屏/等待期）弹幕层是一块
         * 黑幕，它提交在最后就把海报墙整个盖住。海报墙原来画在眼缓冲（最顶层），
         * 层次本来就比视频/弹幕高，改独立层后要维持同样的高低关系。
         * 只留手柄光柱（投影层）压在它上面，点击才不会失灵。
         */
        static int danmakuSubmitLogTick = 0;
        if ((danmakuSubmitLogTick++ % 180) == 0) {
            VLOGI("弹幕层提交：已提交=%d 缓冲=%dx%d 已建=%d",
                 c.danmakuLayer.submitted ? 1 : 0, c.danmakuLayer.width,
                 c.danmakuLayer.height, c.danmakuLayer.built ? 1 : 0);
        }
        if (rendered && c.danmakuLayer.submitted) {
            const ScreenPlacement sp = frontScreen(c);
            const float hy = sp.yawDeg * 3.14159265358979f / 360.f;
            const float hp = sp.pitchDeg * 3.14159265358979f / 360.f;
            const float sy2 = sinf(hy), cy2 = cosf(hy);
            const float sp2 = sinf(hp), cp2 = cosf(hp);
            danmakuQuad.pose.position = {sp.cx, sp.cy, sp.cz + kDanmakuNearer};
            danmakuQuad.pose.orientation = {cy2 * sp2, sy2 * cp2, -sy2 * sp2, cy2 * cp2};
            const float dw = sp.width * kDanmakuScale;
            danmakuQuad.size = {dw, dw / fmaxf(0.1f, sp.aspect)};
            danmakuQuad.subImage.swapchain = c.danmakuLayer.handle;
            danmakuQuad.subImage.imageRect.offset = {0, 0};
            danmakuQuad.subImage.imageRect.extent = {c.danmakuLayer.width,
                                                     c.danmakuLayer.height};
            danmakuQuad.subImage.imageArrayIndex = 0;
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&danmakuQuad);
        }
        /* 海报墙压在视频与弹幕之上（见上方注释），只让投影层的光柱盖过它 */
        if (rendered && c.panelLayer.submitted) {
            const ScreenPlacement sp = panelPlacement(c);
            panelQuad.pose.position = {sp.cx, sp.cy, sp.cz};
            quadOrientation(sp.yawDeg, sp.pitchDeg, sp.cx, sp.cy, sp.cz,
                            &panelQuad.pose.orientation);
            if (viewerBehindPanel(sp.yawDeg, sp.pitchDeg, sp.cx, sp.cy, sp.cz)) backMask |= 1;
            panelQuad.size = {sp.width, sp.width / fmaxf(0.1f, sp.aspect)};
            panelQuad.subImage.swapchain = c.panelLayer.handle;
            panelQuad.subImage.imageRect.offset = {0, 0};
            panelQuad.subImage.imageRect.extent = {c.panelLayer.width,
                                                   c.panelLayer.height};
            panelQuad.subImage.imageArrayIndex = 0;
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&panelQuad);
        }
        /*
         * 控制条与菜单（2026-10-09）：都是近场面板（0.85m 一排），比海报墙更靠近
         * 观影者，所以排在海报墙之后提交（画面在上）。原型里它们画在投影层
         * （最上面、压过海报墙），这里维持同样的高低关系。
         * 光柱在投影层、始终最上，扣扳机点按钮才不会失灵。
         */
        if (rendered && c.osdLayer.submitted) {
            /* 位置恒固定（父亲 2026-10-12：控制条不许跟着走动变位置） */
            const float ocx = viewerOffsetX();
            /* 同上：与 nativeGetOsdPlace 同一套高度，别再各算一份 */
            const float ocy = gOsdCenterY.load() + panelLift();
            const float ocz = -kOsdDistance + viewerOffsetZ();
            osdQuad.pose.position = {ocx, ocy, ocz};
            quadOrientation(0.f, kOsdTiltDeg, ocx, ocy, ocz, &osdQuad.pose.orientation);
            if (viewerBehindPanel(0.f, kOsdTiltDeg, ocx, ocy, ocz)) backMask |= 2;
            osdQuad.size = {kOsdWidth, kOsdHeight};
            osdQuad.subImage.swapchain = c.osdLayer.handle;
            osdQuad.subImage.imageRect.offset = {0, 0};
            osdQuad.subImage.imageRect.extent = {c.osdLayer.width, c.osdLayer.height};
            osdQuad.subImage.imageArrayIndex = 0;
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&osdQuad);
        }
        if (rendered && c.menuLayer.submitted) {
            float mcx, mcy, mcz, mnx, mny, mnz, mux, muy, muz, mvx, mvy, mvz;
            menuBasis(&mcx, &mcy, &mcz, &mnx, &mny, &mnz, &mux, &muy, &muz, &mvx, &mvy, &mvz);
            /* 位置在 menuBasis 里统一算，这里只摆位（恒固定，不跟走动） */
            menuQuad.pose.position = {mcx, mcy, mcz};
            quadOrientation(0.f, kMenuTiltDeg, mcx, mcy, mcz, &menuQuad.pose.orientation);
            if (viewerBehindPanel(0.f, kMenuTiltDeg, mcx, mcy, mcz)) backMask |= 4;
            menuQuad.size = {kMenuWidth, kMenuHeight};
            menuQuad.subImage.swapchain = c.menuLayer.handle;
            menuQuad.subImage.imageRect.offset = {0, 0};
            menuQuad.subImage.imageRect.extent = {c.menuLayer.width, c.menuLayer.height};
            menuQuad.subImage.imageArrayIndex = 0;
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&menuQuad);
        }
        /* 背面状态记下来，由 pushInput 回推给界面层（那里有 JNIEnv）。 */
        gPanelBackMask.store(backMask);
        /* 投影层可关（2026-10-09 诊断开关）：验证"黑纹是否必须有投影层参与"。
         * 关掉后只剩 quad 层 —— 注意此时光柱/光标也会一起消失，属预期。 */
        if (rendered && gHideProjection.load() == 0) {
            layerPtrs[layerCount++] =
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer);
        }
        gLastLayerCount.store((int) layerCount);
        fei.layerCount = layerCount;
        fei.layers = layerCount > 0 ? layerPtrs : nullptr;
        const XrResult endRes = api.EndFrame(c.session, &fei);
        /* S1：每 60 帧用空缓冲跑一次，确认同上下文下能稳定推理并给耗时 */
        {
            static int frameTick = 0;
            if (++frameTick % 60 == 0) {
                /* 模型可能在播放开始后才由 Kotlin 交过来，这里每 60 帧再看一眼待加载标记；
                 * 拿到模型后改用"独立推理线程 + 共享上下文"，不再在本线程跑推理（实测本线程 69ms） */
                if (depthGlPipeWarmupIfPending()) {
                    /* 先把两块 SSBO 建好，推理线程一启动就能拿到（此前是反过来，结果线程等不到缓冲就退了） */
                    if (depthGlPipeGlEnsure()) depthGlPipeStartShared();
                }
            }
        }

        /*
         * 自适应分辨率（2026-10-14）：把当前渲染分辨率与偏好交给运行时，运行时回一份
         * 建议值。这一版只上报 + 记录（建议值变化才打日志）—— 按建议值动态重建交换链
         * 要连带重建 FBO 与深度附件，风险高，等看到实机建议值再决定要不要做。
         */
        if (gExtAdaptiveRes.load() != 0 && api.UpdateAdaptiveResolutionPICO != nullptr &&
            !c.eyes.empty()) {
            adaptiveFrameCounter++;
            if ((adaptiveFrameCounter % 90) == 1) {
                XrExtent2Di cur{c.eyes[0].width, c.eyes[0].height};
                XrExtent2Di last{0, 0};
                const int mode = gAdaptiveRes.load();
                const XrAdaptiveResolutionSettingPICO setting =
                        (mode >= 3) ? XR_ADAPTIVE_RESOLUTION_SETTING_POWER_SAVING_PICO
                                    : ((mode == 2) ? XR_ADAPTIVE_RESOLUTION_SETTING_BALANCED_PICO
                                                   : XR_ADAPTIVE_RESOLUTION_SETTING_HIGH_QUALITY_PICO);
                const XrResult ar =
                        api.UpdateAdaptiveResolutionPICO(c.session, setting, cur, &last);
                if (XR_SUCCEEDED(ar)) {
                    if (last.width != gAdaptiveLastW.load() ||
                        last.height != gAdaptiveLastH.load()) {
                        VLOGI("自适应分辨率：档 %d，当前 %dx%d，运行时建议 %dx%d",
                             mode, cur.width, cur.height, last.width, last.height);
                        gAdaptiveLastW.store(last.width);
                        gAdaptiveLastH.store(last.height);
                    }
                } else {
                    LOGW("自适应分辨率：调用失败（xrResult=%d）", (int) ar);
                }
            }
        }

        /* 注视点等级戴着改了 → 重建 profile 并重新应用（渲染线程内，安全） */
        if (gExtFoveation.load() != 0 && gFoveationLevel.load() != foveationAppliedLevel) {
            foveationAppliedLevel = gFoveationLevel.load();
            setupFoveation(c);
        }

        /* 帧时间统计（见循环上方的注释） */
        {
            const auto now = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(now - frameStart).count();
            const double videoMs =
                    std::chrono::duration<double, std::milli>(tVideo - frameStart).count();
            const double uiMs = std::chrono::duration<double, std::milli>(tUi - tVideo).count();
            const double eyesMs = std::chrono::duration<double, std::milli>(tEyes - tUi).count();
            const double endMs = std::chrono::duration<double, std::milli>(now - tEyes).count();
            const double periodMs =
                    std::chrono::duration<double, std::milli>(frameStart - statPrevFrameStart).count();
            statPrevFrameStart = frameStart;
            statAccumMs += ms;
            statMaxMs = fmax(statMaxMs, ms);
            statVideoMs += videoMs; statVideoMax = fmax(statVideoMax, videoMs);
            statUiMs += uiMs; statUiMax = fmax(statUiMax, uiMs);
            statEyesMs += eyesMs; statEyesMax = fmax(statEyesMax, eyesMs);
            statEndMs += endMs; statEndMax = fmax(statEndMax, endMs);
            statPeriodMs += periodMs; statPeriodMax = fmax(statPeriodMax, periodMs);
            statFrames++;
            if (ms > 11.0) statOver++;
            if (std::chrono::duration<double, std::milli>(now - statLast).count() > 3000.0 &&
                statFrames > 0) {
                const double n = (double) statFrames;
                /* 提前 return 的帧会让某段没闭合：先补齐，再读回已完成的结果 */
                gGpuVideo.end(); gGpuUi.end(); gGpuEnd.end();
                gGpuVideo.drainAll(); gGpuUi.drainAll(); gGpuEnd.drainAll();
                gGpuVideo.logOnce("视频层"); gGpuUi.logOnce("界面"); gGpuEnd.logOnce("双眼");
                VLOGI("帧统计（均/峰 毫秒）：周期 %.1f/%.1f 视频 %.1f/%.1f 界面 %.1f/%.1f "
                     "双眼 %.1f/%.1f 收尾 %.1f/%.1f | 帧 %.1f/%.1f，%.0f 帧里 %d 帧超 11ms，"
                     "等交换链平均 %.2f｜当前参数 超采样 %.2f 超时 %dms 掩码 0x%x"
                     "｜跳过提交 眼 %d 视频层 %d 其他层 %d｜同步档 %d 刷新率档 %d"
                     "｜等图 成功 %d 超时 %d 眼超时 %d 错误 %d｜提交图层数 %d",
                     statPeriodMs / n, statPeriodMax,
                     statVideoMs / n, statVideoMax,
                     statUiMs / n, statUiMax,
                     statEyesMs / n, statEyesMax,
                     statEndMs / n, statEndMax,
                     statAccumMs / n, statMaxMs, n, statOver, gSwapWaitMs / n,
                     (double) gSuperSample.load(), gSwapWaitTimeoutMs.load(),
                     gLayerMask.load(),
                     gEyeSkipCount.load(), gVideoLayerSkipCount.load(),
                     gOtherLayerSkipCount.load(), gSyncMode.load(), gRefreshHz.load(),
                     gSwapWaitOk.load(), gSwapWaitTimeout.load(), gEyeWaitTimeout.load(),
                     gSwapWaitError.load(), gLastLayerCount.load());
                statAccumMs = 0.0;
                statMaxMs = 0.0;
                statVideoMs = statVideoMax = 0.0;
                statUiMs = statUiMax = 0.0;
                statEyesMs = statEyesMax = 0.0;
                statEndMs = statEndMax = 0.0;
                statPeriodMs = statPeriodMax = 0.0;
                statFrames = 0;
                statOver = 0;
                gSwapWaitMs = 0.0;
                gEyeSkipCount.store(0);
                gVideoLayerSkipCount.store(0);
                gOtherLayerSkipCount.store(0);
                gSwapWaitOk.store(0);
                gSwapWaitTimeout.store(0);
                gEyeWaitTimeout.store(0);
                gSwapWaitError.store(0);
                statLast = now;
            }
        }
        if (XR_FAILED(endRes) && c.videoLayer.submitted) {
            /*
             * 运行时不接受独立视频层：永久退回老路（画进我们自己的画面），
             * 否则每帧都会失败、画面直接黑掉。
             */
            LOGE("提交独立视频层失败（xrResult=%d），退回老路", (int) endRes);
            c.videoLayerOk = false;
            c.videoLayer.submitted = false;
        }
        if (XR_FAILED(endRes) && c.danmakuLayer.submitted) {
            LOGE("提交独立弹幕层失败（xrResult=%d），退回老路（画进视频层）", (int) endRes);
            c.danmakuLayerOk = false;
            c.danmakuLayer.submitted = false;
        }
        if (XR_FAILED(endRes) && c.panelLayer.submitted) {
            /*
             * 运行时不接受海报墙独立层：永久关掉它，renderEye 会自动退回
             * 「画进眼缓冲」的老路（判据是 panelLayer.built）。
             */
            LOGE("提交海报墙独立层失败（xrResult=%d），退回画进眼缓冲", (int) endRes);
            c.panelLayerOk = false;
            c.panelLayer.submitted = false;
            c.panelLayer.built = false;
        }
        if (XR_FAILED(endRes) && c.blankLayer.submitted) {
            /* 空屏层不被接受：永久关掉，暗色银幕自动退回画进眼缓冲的老路 */
            LOGE("提交空屏层失败（xrResult=%d），退回画进眼缓冲", (int) endRes);
            c.blankLayerOk = false;
            c.blankLayer.submitted = false;
        }
        if (XR_FAILED(endRes) && c.osdLayer.submitted) {
            /* 控制条层不被接受：永久关掉，自动退回画进眼缓冲（面板不会消失） */
            LOGE("提交控制条独立层失败（xrResult=%d），退回画进眼缓冲", (int) endRes);
            c.osdLayerOk = false;
            c.osdLayer.submitted = false;
        }
        if (XR_FAILED(endRes) && c.menuLayer.submitted) {
            LOGE("提交菜单独立层失败（xrResult=%d），退回画进眼缓冲", (int) endRes);
            c.menuLayerOk = false;
            c.menuLayer.submitted = false;
        }
    }
    VLOGI("渲染循环结束");
}

void teardown(VrContext &c) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (auto &eye: c.eyes) {
        for (GLuint fbo: eye.fbos) if (fbo) glDeleteFramebuffers(1, &fbo);
        if (eye.handle != XR_NULL_HANDLE) api.DestroySwapchain(eye.handle);
    }
    c.eyes.clear();
    if (c.vbo) glDeleteBuffers(1, &c.vbo);
    if (c.rayVbo) glDeleteBuffers(1, &c.rayVbo);
    if (c.triVbo) glDeleteBuffers(1, &c.triVbo);
    if (c.program) glDeleteProgram(c.program);
    if (c.ringProg) glDeleteProgram(c.ringProg);
    if (c.ringCopyProg) glDeleteProgram(c.ringCopyProg);
    if (c.offsetsProg) glDeleteProgram(c.offsetsProg);
    if (c.upOes.prog) glDeleteProgram(c.upOes.prog);
    if (c.up2d.prog) glDeleteProgram(c.up2d.prog);
    if (c.depthGrabProg) glDeleteProgram(c.depthGrabProg);
    if (c.depthGrabProg2d) glDeleteProgram(c.depthGrabProg2d);
    releaseRing(c);
    releaseTarget(c.depth);
    releaseTarget(c.depthUp);
    releaseTarget(c.offsets);
    if (c.placeholderTex) glDeleteTextures(1, &c.placeholderTex);
    c.placeholderTex = 0;
    if (c.localSpace != XR_NULL_HANDLE) xrDestroySpace(c.localSpace);
    if (c.session != XR_NULL_HANDLE) api.DestroySession(c.session);
    if (c.instance != XR_NULL_HANDLE) xrDestroyInstance(c.instance);
    if (c.eglDisplay != EGL_NO_DISPLAY) {
        eglMakeCurrent(c.eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (c.eglSurface != EGL_NO_SURFACE) eglDestroySurface(c.eglDisplay, c.eglSurface);
        if (c.eglContext != EGL_NO_CONTEXT) eglDestroyContext(c.eglDisplay, c.eglContext);
        eglTerminate(c.eglDisplay);
    }
    c.eglDisplay = EGL_NO_DISPLAY;
    c.eglContext = EGL_NO_CONTEXT;
    c.eglSurface = EGL_NO_SURFACE;
    c.instance = XR_NULL_HANDLE;
    c.session = XR_NULL_HANDLE;
    c.localSpace = XR_NULL_HANDLE;
}

/** 建三张画面纹理（实现放在文件末尾，渲染线程启动时调用） */
bool createOesSources(VrContext &c);

void renderThreadMain() {
    VrContext &c = g;
    VLOGI("VR 渲染线程启动");

    do {
        if (!initializeLoader(c)) break;
        if (!createInstance(c)) break;
        if (!initEgl(c)) break;

        XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
        sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        if (XR_FAILED(api.GetSystem(c.instance, &sgi, &c.systemId))) {
            LOGE("xrGetSystem 失败（设备没有 VR 运行时？）");
            break;
        }

        uint32_t count = 0;
        if (XR_FAILED(api.EnumerateViewConfigurationViews(
                c.instance, c.systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count,
                nullptr)) || count == 0) {
            LOGE("取不到视图配置");
            break;
        }
        c.viewConfigs.resize(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
        api.EnumerateViewConfigurationViews(c.instance, c.systemId,
                                            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count,
                                            &count, c.viewConfigs.data());
        VLOGI("视图数 = %u", count);

        if (!createSession(c)) break;
        if (!setupInput(c)) LOGW("手柄输入不可用，继续渲染（诊断阶段先保画面）");
        if (!createSwapchains(c)) break;
        setupFoveation(c);

        /*
         * 三张画面纹理：**必须在 EGL 上下文就绪之后、本线程里建**（2026-10-05 晚修）。
         * 建好立刻推给 Java 侧的界面层（面板 / 播放画面 / 控制条）。
         */
        if (!createOesSources(c)) LOGW("画面纹理没建起来，VR 里只会看到底色");

        c.program = buildProgram();
        /*
         * 影厅环境（父亲 2026-10-10）：着色器 + 默认座位一起就位。
         * 几何本身由 Java 侧把 assets 里的 cinema.b0bcin 拷出来后再喊 nativeLoadCinema
         * （native 层读不到 assets，只有文件路径）。
         */
        gCinemaProgram = buildCinemaProgram();
        gCinemaMvpLoc = glGetUniformLocation(gCinemaProgram, "uMvp");
        gCinemaModelLoc = glGetUniformLocation(gCinemaProgram, "uModel");
        gCinemaScreenPosLoc = glGetUniformLocation(gCinemaProgram, "uScreenPos");
        gCinemaTintLoc = glGetUniformLocation(gCinemaProgram, "uScreenTint");
        gCinemaGlowLoc = glGetUniformLocation(gCinemaProgram, "uScreenGlow");
        gCinemaAmbientLoc = glGetUniformLocation(gCinemaProgram, "uAmbient");
        gCinemaEyeLoc = glGetUniformLocation(gCinemaProgram, "uEye");
        gCinemaEnvLoc = glGetUniformLocation(gCinemaProgram, "uEnv");
        gCinemaEnvStrengthLoc = glGetUniformLocation(gCinemaProgram, "uEnvStrength");
        gCinemaBrightLoc = glGetUniformLocation(gCinemaProgram, "uBright");
        gCinemaSeatTexLoc = glGetUniformLocation(gCinemaProgram, "uSeatTex");
        gCinemaSeatTexOnLoc = glGetUniformLocation(gCinemaProgram, "uSeatTexOn");
        gCinemaSeatBandZLoc = glGetUniformLocation(gCinemaProgram, "uSeatBandZ");
        uploadSeatTexture();
        applySeat(gSeat.load());
        /* 影厅几何 + 环境光贴图：路径由 Java 侧给（assets 已拷到应用目录） */
        if (!gEnvAssetPath.empty()) loadEnvAsset(gEnvAssetPath.c_str());
        if (!gCinemaAssetPath.empty() && loadCinemaAsset(gCinemaAssetPath.c_str())) {
            /*
             * 影厅单独占一层（0.75 倍分辨率：暗场细节看不太出来，省下的 GPU 给正片）。
             * 建失败就退回"画进主投影层"的老路（会糊住面板，但至少看得到影厅）。
             */
            createCinemaSwapchains(c, gCinemaScale.load());
        }
        fillQuadLocs(c.program, c.quadU);
        c.mvpLoc = c.quadU.mvp;
        c.colorLoc = c.quadU.color;
        c.useTexLoc = c.quadU.useTex;
        c.texLoc = c.quadU.tex;
        c.uvScaleLoc = c.quadU.uvScale;
        c.uvBiasLoc = c.quadU.uvBias;
        if (c.uvScaleLoc >= 0) glUniform2f(c.uvScaleLoc, 1.f, 1.f);
        if (c.uvBiasLoc >= 0) glUniform2f(c.uvBiasLoc, 0.f, 0.f);
        c.depthTexLoc = c.quadU.depthTex;
        c.depthOnLoc = c.quadU.depthOn;
        c.convLoc = c.quadU.conv;
        c.depthFadeLoc = c.quadU.depthFade;
        c.circleLoc = c.quadU.circle;
        c.expandLoc = c.quadU.expand;
        c.brightLoc = c.quadU.bright;
        c.contrastLoc = c.quadU.contrast;
        c.satLoc = c.quadU.sat;
        c.sharpenLoc = c.quadU.sharpen;
        c.tempLoc = c.quadU.temp;
        c.texelLoc = c.quadU.texel;
        c.screenStepLoc = c.quadU.screenStep;
        c.downLoc = c.quadU.down;
        c.jitterLoc = c.quadU.jitter;
        c.testPatternLoc = c.quadU.testPattern;
        c.rawVideoLoc = c.quadU.rawVideo;
        c.dvReshapeLoc = c.quadU.dvReshape;
        c.dvParamsLoc = c.quadU.dvParams;
        /*
         * 带延迟画面的那版程序：只给视频层用。建不起来就把 stereo_ring 关死，
         * 环那条路一帧都不走（画面回到现在的直采路径）。
         */
        ensurePlaceholder(c);
        c.ringProg = buildRingProgram();
        if (c.ringProg != 0) {
            fillQuadLocs(c.ringProg, c.ringU);
            glUseProgram(c.ringProg);
            /* 采样窗口默认满幅：这两个 uniform 不写就是 (0,0)，采样会缩成一个像素 */
            if (c.ringU.uvScale >= 0) glUniform2f(c.ringU.uvScale, 1.f, 1.f);
            if (c.ringU.uvBias >= 0) glUniform2f(c.ringU.uvBias, 0.f, 0.f);
            if (c.ringU.delayed >= 0) glUniform1i(c.ringU.delayed, 4);
            if (c.ringU.depthTex >= 0) glUniform1i(c.ringU.depthTex, 1);
            if (c.ringU.offsets >= 0) glUniform1i(c.ringU.offsets, 3);
        } else {
            /*
             * 这一条必须是 LOGE（不挂 log_verbose）：它在渲染线程初始化时打，
             * 那时 Kotlin 侧还没把调参文件（含 log_verbose）送进来，用 VLOGI 就永远
             * 看不到 —— 结果就是"环永远建不起来，日志里一条都没有"。
             */
            LOGE("环形缓冲：带延迟画面的着色器建不起来，stereo_ring 整功能关闭（画面照常出，"
                 "立体退回实时路径）");
        }
        makeQuadBuffers(c);
        makeRayBuffer(c);
        makeTriBuffer(c);
        VLOGI("GL 资源就绪（program=%u）", c.program);

        frameLoop(c);
    } while (false);

    teardown(c);
    // 建纹理时把渲染线程附加到了 JVM（之后每帧都要回调 Java），退出前摘掉
    if (c.jvm != nullptr) c.jvm->DetachCurrentThread();
    VLOGI("VR 渲染线程结束");
}

/** 建一张 OES 外部纹理（用的是**当前** GL 上下文，所以必须在渲染线程调） */
GLuint genOesTexture() {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (tex == 0) return 0;
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    return tex;
}

/**
 * 把 SurfaceTexture 挂到这张纹理上，并装好「每帧取帧 + 首帧判定」。
 * 返回全局引用（调用方保存/释放）；失败返回 nullptr。
 */
jobject makeOesSurface(JNIEnv *env, GLuint tex, std::function<void()> &out,
                       std::atomic<bool> &hasFrame, const char *what,
                       bool notifyFirstFrame = false,
                       std::atomic<bool> *outChanged = nullptr) {
    jclass stClass = env->FindClass("android/graphics/SurfaceTexture");
    if (stClass == nullptr) {
        LOGE("%s：找不到 SurfaceTexture 类", what);
        return nullptr;
    }
    jmethodID ctor = env->GetMethodID(stClass, "<init>", "(I)V");
    jmethodID updateTexImage = env->GetMethodID(stClass, "updateTexImage", "()V");
    jmethodID getTimestamp = env->GetMethodID(stClass, "getTimestamp", "()J");
    if (ctor == nullptr || updateTexImage == nullptr) {
        LOGE("%s：SurfaceTexture 方法缺失", what);
        return nullptr;
    }
    jobject local = env->NewObject(stClass, ctor, (jint) tex);
    if (local == nullptr) {
        LOGE("%s：SurfaceTexture 创建失败", what);
        return nullptr;
    }

    hasFrame = false;
    auto *globalRef = env->NewGlobalRef(local);
    env->DeleteLocalRef(local);   // 原生线程的局部引用不会自动回收，自己删掉
    auto lastTs = std::make_shared<jlong>(-1);
    out = [globalRef, updateTexImage, getTimestamp, &hasFrame, what, notifyFirstFrame,
           outChanged, lastTs]() {
        JNIEnv *e = nullptr;
        if (g.jvm == nullptr) return;
        if (g.jvm->GetEnv(reinterpret_cast<void **>(&e), JNI_VERSION_1_6) != JNI_OK ||
            e == nullptr) {
            return;
        }
        e->CallVoidMethod(globalRef, updateTexImage);
        clearJavaException(e, what);
        /*
         * 面板内容换没换新帧（2026-10-14）：SurfaceTexture 的 timestamp 只在真来了
         * 新帧时才变，没新帧时重复查拿到的是同一个值 —— 拿它当"内容变了"的判据，
         * 静止挂在墙上的海报墙就不必每帧重画整张图。
         */
        if (outChanged != nullptr && getTimestamp != nullptr) {
            const jlong tsNow = e->CallLongMethod(globalRef, getTimestamp);
            clearJavaException(e, "getTimestamp(换帧检测)");
            if (tsNow != *lastTs) {
                *lastTs = tsNow;
                if (outChanged != nullptr) outChanged->store(true);
                /* 视频那一路：记下当前显示帧的片源时间（纳秒 → 微秒）+ 递增序号。
                 * 参数按这个时间取，才不会整段延迟（2026-11-21）。 */
                if (notifyFirstFrame) {
                    gVideoFramePtsNs.store(tsNow);
                    const int64_t seq = g.videoFrameSeq.fetch_add(1) + 1;
                    if (seq % 60 == 0) {
                        /* 走 INFO：VLOGI 受 gLogVerbose 控制、默认关，实测一行都不出来 */
                        LOGI_RAW("显示帧对账|序号=%lld|pts=%.3f|ts=%lld",
                                 (long long) seq, (double) (tsNow / 1000) / 1e6,
                                 (long long) tsNow);
                    }
                }
            }
        }
        if (!hasFrame.load() && getTimestamp != nullptr) {
            const jlong ts = e->CallLongMethod(globalRef, getTimestamp);
            clearJavaException(e, "getTimestamp");
            /*
             * 只有**新的一帧**才算首帧（父亲 2026-10-07 实测）。
             *
             * 换片后 105 毫秒就报"首帧到位"，而那个 timestamp 与上一部完全相同 ——
             * 那是 ExoPlayer 释放后残留在 Surface 里的旧帧。一旦把它当成新片第一帧，
             * 黑幕 / 转圈 / 片名提示就会刚亮起就被收掉，肉眼等于"没出现"。
             */
            const bool staleFrame =
                    notifyFirstFrame && ts > 0 && ts == g.lastVideoFrameTs;
            if (ts > 0 && !staleFrame) {
                if (notifyFirstFrame) g.lastVideoFrameTs = ts;
                hasFrame = true;
                VLOGI("%s首帧到位（timestamp=%lld）—— 可以画了", what, (long long) ts);
                /*
                 * 视频画面**第一次真正到纹理层**：通知 Java 侧可以收黑幕了。
                 *
                 * 换片等待期的黑幕 / 转圈必须等这个信号 —— ExoPlayer 自己报的
                 * onRenderedFirstFrame 会早那么一点点（帧还没被我们取进纹理），
                 * 黑幕一收就露出下一层里残留的上一部画面（父亲 2026-10-07：
                 * 「后面的旧图像和弹幕没被收走，只是被前面的盖住了」）。
                 */
                if (notifyFirstFrame && g.inputSink != nullptr &&
                    g.sinkVideoFrame != nullptr) {
                    e->CallVoidMethod(g.inputSink, g.sinkVideoFrame);
                    clearJavaException(e, "视频首帧回调");
                }
            }
        }
    };
    return globalRef;
}

/** 把已经建好的三张画面推给 Java 侧（注册回调时补推也走这里） */
void pushTexturesToJava(VrContext &c, JNIEnv *env) {
    if (env == nullptr || c.textureSink == nullptr || c.sinkTexture == nullptr) return;
    // 编号必须与 Java 侧 VrNative.TEXTURE_* 常量一致
    struct Item {
        jobject st;
        jint kind;
        const char *what;
    };
    const Item items[] = {
        {c.panelSt, 0, "面板"},
        {c.videoSt, 1, "播放画面"},
        {c.osdSt, 2, "控制条"},
        {c.menuSt, 3, "展开菜单"},
        {c.danmakuSt, 4, "弹幕层"},
        {c.logoSt, 5, "片名 logo"},
        {c.webSt, 6, "网页面"},
    };
    int pushed = 0;
    for (const Item &it : items) {
        if (it.st == nullptr) continue;
        env->CallVoidMethod(c.textureSink, c.sinkTexture, it.kind, it.st);
        clearJavaException(env, it.what);
        pushed++;
    }
    VLOGI("画面纹理已推给界面层：%d 块（面板/播放画面/控制条/菜单/弹幕/片名 logo）", pushed);
}

/**
 * 在渲染线程（VR 自己的 EGL 上下文）里建三张画面纹理。
 *
 * 这是 2026-10-05 晚修的关键：纹理必须建在**用它的那个上下文**里。
 * 之前建在 Java 那条 GL 线程的上下文，VR 侧按同一个编号取到的是另一张纹理，
 * 三块屏因此互相串画面（控制条贴视频 / 播放屏贴控制条）。
 */
bool createOesSources(VrContext &c) {
    JNIEnv *env = nullptr;
    if (c.jvm == nullptr) return false;
    if (c.jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK ||
        env == nullptr) {
        if (c.jvm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
            LOGE("建画面纹理：渲染线程附加 JVM 失败");
            return false;
        }
        VLOGI("建画面纹理：渲染线程已附加到 JVM（不摘除，之后每帧要回调 Java）");
    }

    c.panelTex = genOesTexture();
    c.videoTex = genOesTexture();
    c.osdTex = genOesTexture();
    c.menuTex = genOesTexture();
    c.danmakuTex = genOesTexture();
    c.logoTex = genOesTexture();
    c.webTex = genOesTexture();
    if (c.panelTex == 0 || c.videoTex == 0 || c.osdTex == 0 || c.menuTex == 0 ||
        c.danmakuTex == 0 || c.logoTex == 0 || c.webTex == 0) {
        LOGE("建画面纹理失败：panel=%u video=%u osd=%u menu=%u danmaku=%u logo=%u web=%u",
             c.panelTex, c.videoTex, c.osdTex, c.menuTex, c.danmakuTex, c.logoTex, c.webTex);
        return false;
    }

    c.panelSt = makeOesSurface(env, c.panelTex, gPanelUpdate, c.panelHasFrame, "面板",
                               false, &gPanelFrameChanged);
    c.videoSt = makeOesSurface(env, c.videoTex, gVideoUpdate, c.videoHasFrame, "播放画面", true,
                               &gVideoFrameChanged);
    c.osdSt = makeOesSurface(env, c.osdTex, gOsdUpdate, c.osdHasFrame, "控制条");
    c.menuSt = makeOesSurface(env, c.menuTex, gMenuUpdate, c.menuHasFrame, "展开菜单");
    c.danmakuSt = makeOesSurface(env, c.danmakuTex, gDanmakuUpdate, c.danmakuHasFrame, "弹幕");
    c.logoSt = makeOesSurface(env, c.logoTex, gLogoUpdate, c.logoHasFrame, "片名 logo");
    c.webSt = makeOesSurface(env, c.webTex, gWebUpdate, c.webHasFrame, "网页面", false,
                             &gWebFrameChanged);
    if (c.panelSt == nullptr || c.videoSt == nullptr || c.osdSt == nullptr ||
        c.menuSt == nullptr || c.danmakuSt == nullptr || c.logoSt == nullptr ||
        c.webSt == nullptr) {
        LOGE("画面纹理不完整，VR 贴图不可用");
        return false;
    }

    c.panelActive = false;
    c.videoActive = false;
    c.osdVisible = false;
    c.menuVisible = false;
    c.danmakuVisible = false;
    c.logoVisible = false;
    VLOGI("六张画面纹理已在本渲染线程的上下文里创建：panel=%u video=%u osd=%u menu=%u "
         "danmaku=%u logo=%u",
         c.panelTex, c.videoTex, c.osdTex, c.menuTex, c.danmakuTex, c.logoTex);

    pushTexturesToJava(c, env);
    return true;
}

}  // namespace

// ---------------------------------------------------------------- JNI 入口
extern "C" JNIEXPORT jboolean JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeStartVr(JNIEnv *env, jobject /* this */,
                                                 jobject activity) {
    if (gRunning) {
        VLOGI("VR 会话已在运行");
        return JNI_TRUE;
    }
    env->GetJavaVM(&g.jvm);
    g.activity = env->NewGlobalRef(activity);
    gRequestStop = false;
    gRunning = true;
    gThread = std::thread(renderThreadMain);
    return JNI_TRUE;
}

/** 界面开始往面板 Surface 上画了，可以贴纹理了 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetPanelActive(JNIEnv *env, jobject /* this */,
                                                       jboolean active) {
    g.panelActive = (active == JNI_TRUE);
    VLOGI("面板激活状态 → %s", g.panelActive.load() ? "true" : "false");
}


/**
 * 银幕画面来源（父亲 2026-10-13）：true = 显示面板那块画面（网页全屏时用），
 * false = 显示影片画面。面板纹理由界面层持续更新，这里只切换取样对象。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetScreenPanel(JNIEnv *env, jobject /* this */,
                                                       jboolean on) {
    g.screenShowsPanel = (on == JNI_TRUE);
    VLOGI("银幕画面来源 → %s", on == JNI_TRUE ? "面板（网页全屏）" : "影片");
}


/**
 * 银幕放网页（父亲 2026-10-13 定）。
 *
 * true = 银幕取样"网页面"那块离屏纹理，网页在大银幕上照常可点可滚；
 * false = 网页面关掉（网页被一部 Emby 片子顶掉时直接销毁，不留后台）。
 * 它优先于 screenShowsPanel：两者同时为真时按网页算。
 */
/**
 * 网页面收起来时仍然取帧（2026-10-18）。
 *
 * 网页面的纹理没人取帧 → 生产端缓冲队列堵死 → 页面冻住、分片不再来。
 * 攒分片接管播放时要一直把它吃空，所以跟"上不上银幕"分成两个开关。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetWebKeepSampling(JNIEnv *env, jobject /* this */,
                                                            jboolean on) {
    g.webKeepSampling = (on == JNI_TRUE);
    VLOGI("网页面后台取帧 → %s", on == JNI_TRUE ? "开" : "关");
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetScreenWeb(JNIEnv *env, jobject /* this */,
                                                     jboolean on) {
    g.screenShowsWeb = (on == JNI_TRUE);
    if (!g.screenShowsWeb.load()) g.webHasFrame = false;   // 关掉后不留旧帧
    VLOGI("银幕画面来源 → %s", on == JNI_TRUE ? "网页" : "（网页面已关）");
}


/** 是否正在播放：true 时贴视频纹理、收起面板，false 时回到面板 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetVideoActive(JNIEnv *env, jobject /* this */,
                                                       jboolean active) {
    g.videoActive = (active == JNI_TRUE);
    /*
     * 不管开播还是停播，都把"出过帧"的标记清掉（父亲 2026-10-05 要求换片先清屏）：
     *  · 开播 → 等这一部自己的第一帧，上一部的旧帧不会先闪一下
     *  · 停播 → 银幕立刻清空，不留上一部的画面
     * 清掉之后到第一帧到位之间，银幕上显示转圈提示（见 drawSpinner）。
     */
    g.videoHasFrame = false;
    /* 换片/开播/停播：环里的旧画面一律作废，交给渲染线程下一帧清 */
    gRingFlush.store(1);
    // 记下开播时刻：转圈延迟一拍才出现，看起来是"先清屏、再显示加载箭头"
    g.videoActiveAtMs = nowMs();
    /*
     * 播放画面时切 72Hz（学 PICO 自带播放器）：视频 24/25fps，72 是它的整数倍，
     * 画面不抖，而且每帧多出的时间可以换成更高的渲染分辨率。停播回 90Hz。
     */
    if (g.requestRefreshRate != nullptr && g.session != XR_NULL_HANDLE) {
        const int fixed = gRefreshHz.load();
        const float hz = fixed > 0 ? (float) fixed : (g.videoActive.load() ? 72.f : 90.f);
        const XrResult rr = g.requestRefreshRate(g.session, hz);
        VLOGI("刷新率 → %.0fHz（结果 %d，档位 %d）", (double) hz, (int) rr, fixed);
    }
    VLOGI("播放画面状态 → %s", g.videoActive.load() ? "true" : "false");
}

/**
 * 换片 / 首播等待期：让银幕转圈（父亲 2026-10-07）。
 *
 * 与 nativeSetVideoActive 是两条独立通道：换片时银幕已经清空（videoActive=false），
 * 这时候仍然要显示转圈，所以由 Java 侧显式开关这个标志。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetSpinnerWanted(JNIEnv *env, jobject /* this */,
                                                          jboolean wanted) {
    const bool w = (wanted == JNI_TRUE);
    if (w && !g.spinnerWanted.load()) {
        // 空一拍再出转圈：看起来是"先清屏、再显示加载箭头"（父亲 2026-10-06 定）
        g.videoActiveAtMs = nowMs();
    }
    g.spinnerWanted = w;
    /* 立幕/收幕必须留痕（豆豆 2026-11-24）：黑幕没收时靠它看出是谁、在什么时候立的 */
    LOGI_RAW("SPINNER|wanted=%d|from=%s", w ? 1 : 0, w ? "设置" : "撤销");
    VLOGI("银幕转圈 → %s", w ? "等第一帧（转圈）" : "收起");
}


/** 控制条显示/隐藏（播放中扣扳机切换，由 Java 侧决定） */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetOsdVisible(JNIEnv *env, jobject /* this */,
                                                      jboolean visible) {
    g.osdVisible = (visible == JNI_TRUE);
    VLOGI("控制条状态 → %s", g.osdVisible.load() ? "显示" : "隐藏");
}

/** 展开菜单显示/隐藏（控制条上的按钮点开菜单时由 Java 侧决定） */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetMenuVisible(JNIEnv *env, jobject /* this */,
                                                       jboolean visible) {
    g.menuVisible = (visible == JNI_TRUE);
    VLOGI("展开菜单状态 → %s", g.menuVisible.load() ? "显示" : "隐藏");
}

/**
 * 菜单卡片实际占的那块矩形（归一化 0…1，左 / 上 / 右 / 下，相对整块菜单面板）。
 *
 * 界面层量好卡片位置后上报；光柱落在矩形外（透明区）时射线直接穿过去，
 * 继续打到后面的控制条 / 银幕上（父亲 2026-10-06）。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetMenuHitRect(JNIEnv * /* env */, jobject /* this */,
                                                       jfloat l, jfloat t, jfloat r, jfloat b) {
    g.menuHitL = l;
    g.menuHitT = t;
    g.menuHitR = r;
    g.menuHitB = b;
}

/** 弹幕层显隐（父亲 2026-10-06：弹幕要接进来） */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDanmakuVisible(JNIEnv * /* env */, jobject /* this */,
                                                          jboolean visible) {
    g.danmakuVisible = (visible == JNI_TRUE);
    VLOGI("弹幕层状态 → %s", g.danmakuVisible.load() ? "显示" : "隐藏");
}

/** 片名 logo 显隐（播放中出现，停止后收起） */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetLogoVisible(JNIEnv * /* env */, jobject /* this */,
                                                       jboolean visible) {
    g.logoVisible = (visible == JNI_TRUE);
    VLOGI("片名 logo 状态 → %s", g.logoVisible.load() ? "显示" : "隐藏");
}

/** 海报墙显示/隐藏（控制条上的「选片」按钮切换，由 Java 侧决定） */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetPanelShown(JNIEnv *env, jobject /* this */,
                                                       jboolean shown) {
    g.panelShown = (shown == JNI_TRUE);
    VLOGI("海报墙状态 → %s", g.panelShown.load() ? "摆出来" : "收起");
}

/*
 * 海报墙的摆放（位置 / 朝向 / 宽度）读写。
 *
 * 父亲 2026-10-06 晚：调好的海报墙位置要记住，下次打开 APP 还原到原处。
 * Java 侧退出时读一次存本地，启动时读回来。
 */
extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeGetPanelPlace(JNIEnv *env, jobject /* this */) {
    jfloatArray out = env->NewFloatArray(6);
    if (out == nullptr) return nullptr;
    const jfloat v[6] = {
        /* 与渲染同源：渲染时海报墙 Y 也加了眼高偏移，命中算的就是这块平面的实际位置 */
        g.panelPosX.load(), g.panelPosY.load() + panelLift(), g.panelPosZ.load(),
        g.panelYawDeg.load(), g.panelPitchDeg.load(), g.panelWidth.load(),
    };
    env->SetFloatArrayRegion(out, 0, 6, v);
    return out;
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetPanelPlace(JNIEnv *env, jobject /* this */,
                                                       jfloat x, jfloat y, jfloat z,
                                                       jfloat yaw, jfloat pitch,
                                                       jfloat width) {
    g.panelPosX = x;
    g.panelPosY = y;
    g.panelPosZ = z;
    g.panelYawDeg = yaw;
    g.panelPitchDeg = pitch;
    g.panelWidth = fminf(kPanelMaxWidth, fmaxf(kPanelMinWidth, width));
    VLOGI("海报墙：还原到 (%.2f, %.2f, %.2f) 朝向 %.0f°/%.0f° 宽 %.2f 米",
         (double) x, (double) y, (double) z, (double) yaw, (double) pitch, (double) width);
}

/**
 * 片子的宽高比变了 → 银幕高度跟着变。
 *
 * 父亲 2026-10-06：「有些片子长宽比不对」—— 银幕原来固定 16:9，2.35:1 或 4:3 的
 * 片子贴上去就被拉伸。ExoPlayer 报出真实尺寸后由 Java 侧推过来。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetVideoAspect(JNIEnv *env, jobject /* this */,
                                                        jfloat aspect) {
    if (aspect > 0.2f && aspect < 6.f) {
        g.videoAspect = aspect;
        VLOGI("视频比例 → %.3f", (double) aspect);
    }
}

/**
 * 网页里那块视频画面（父亲 2026-10-15）。
 *
 * Java 侧每 250ms 从网页读一次"正在播的视频画面在视口里占哪一块"（x/y/w/h 归一化 0~1）
 * 和视频的真实比例报过来；没在播或读不到时 aspect 传 0。
 *
 * 原生这边：网页在大银幕上时，银幕按这个比例变宽（宽银幕就能像播片一样顶满墙宽）、
 * 并且只采纹理里这一块（网页播放器留的黑边不带上银幕）。aspect = 0 时全部退回老路。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetWebVideoRect(JNIEnv *env, jobject /* this */,
                                                         jfloat x, jfloat y, jfloat w, jfloat h,
                                                         jfloat aspect) {
    if (aspect <= 0.01f) {
        gWebUvX.store(0.f);
        gWebUvY.store(0.f);
        gWebUvW.store(1.f);
        gWebUvH.store(1.f);
        if (gWebAspect.exchange(0.f) != 0.f) VLOGI("网页视频画面 → 没了，银幕回到整张");
        return;
    }
    /* 兜一下：矩形必须落在画布内、且不能是空块（网页读数偶尔会给出 0 宽） */
    const float cx = fminf(fmaxf(x, 0.f), 0.999f);
    const float cy = fminf(fmaxf(y, 0.f), 0.999f);
    const float cw = fminf(fmaxf(w, 0.02f), 1.f - cx);
    const float ch = fminf(fmaxf(h, 0.02f), 1.f - cy);
    gWebUvX.store(cx);
    gWebUvY.store(cy);
    gWebUvW.store(cw);
    gWebUvH.store(ch);
    const float old = gWebAspect.exchange(aspect);
    /* 只在明显变化时打日志，免得每 250ms 刷屏 */
    if (fabsf(old - aspect) > 0.02f) {
        VLOGI("网页视频画面：比例 %.3f · 画面块 x=%.3f y=%.3f w=%.3f h=%.3f", (double) aspect,
             (double) cx, (double) cy, (double) cw, (double) ch);
    }
}

/**
 * 弹幕画布尺寸（Java 侧按影片比例算好推过来，父亲 2026-10-07）。
 *
 * 只改数值不碰 GL：buildQuadLayer 下一帧发现尺寸不同会自己销毁旧交换链重建，
 * 而 OES 纹理与 SurfaceTexture 都留着 —— Java 那边只管改缓冲尺寸继续画。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDanmakuCanvas(JNIEnv * /* env */, jobject /* this */,
                                                         jint w, jint h) {
    if (w >= 256 && w <= 8192 && h >= 256 && h <= 8192) {
        g.danmakuPxW = (int32_t) w;
        g.danmakuPxH = (int32_t) h;
        VLOGI("弹幕画布 → %dx%d", (int) w, (int) h);
    }
}

/**
 * 画面调整（父亲 2026-10-06：「画面太亮」→「调图像的功能都加上」→ 亮度/对比度/饱和度/锐度…）。
 *
 * 调好后把日志里最后那组数值抄成默认值，再把这些调节入口撤掉（父亲定的流程）。
 * 各项含义：亮度/对比度/饱和度 1.0 = 原样；锐度 0 = 不锐化；色温 -1 冷 … +1 暖。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetImageAdjust(JNIEnv *env, jobject /* this */,
                                                        jfloat brightness, jfloat contrast,
                                                        jfloat saturation, jfloat sharpen,
                                                        jfloat temperature) {
    if (brightness > 0.2f && brightness < 2.f) g.brightness.store(brightness);
    if (contrast > 0.2f && contrast < 2.f) g.contrast.store(contrast);
    if (saturation > 0.f && saturation < 2.f) g.saturation.store(saturation);
    if (sharpen >= 0.f && sharpen < 3.f) g.sharpen.store(sharpen);
    if (temperature > -1.f && temperature < 1.f) g.temperature.store(temperature);
    VLOGI("画面调整 → 亮度 %.2f 对比度 %.2f 饱和度 %.2f 锐度 %.2f 色温 %+.2f",
         (double) g.brightness.load(), (double) g.contrast.load(),
         (double) g.saturation.load(), (double) g.sharpen.load(),
         (double) g.temperature.load());
}

/**
 * 运行时可调参数入口（父亲 2026-10-08）。
 *
 * key：1=超采样倍数 2=等交换链超时毫秒 3=层掩码（bit0 视频层 / bit1 弹幕层 / bit2 logo）
 * 参数由界面层从 vr-tuning.txt 读出后调用；见 VrTuning.kt。
 */
/*
 * 实时 2D→3D 的深度链路（2026-11-01）：
 *   原生渲染线程 → 抓帧 → DepthEngine.submitFrame（Kotlin 后台推理）
 *   → VrNative.pushDepth（回原生暂存）→ 渲染线程上传成纹理
 * 推理放在 Kotlin 侧，原生不链 TensorFlow Lite 的库。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDepthSink(JNIEnv *env, jobject /* this */,
                                                      jobject sink) {
    if (gDepthSink != nullptr) {
        env->DeleteGlobalRef(gDepthSink);
        gDepthSink = nullptr;
    }
    gDepthSubmit = nullptr;
    gDepthSetActive = nullptr;
    if (sink == nullptr) return;
    gDepthSink = env->NewGlobalRef(sink);
    jclass k = env->GetObjectClass(sink);
    gDepthSubmit = env->GetMethodID(k, "submitFrame", "([BIIJ)V");
    gDepthSetActive = env->GetMethodID(k, "setActive", "(Z)V");
    env->DeleteLocalRef(k);
    if (gDepthSubmit == nullptr) {
        env->DeleteGlobalRef(gDepthSink);
        gDepthSink = nullptr;
        return;
    }
    /*
     * 挂上就把当前的 3D 开关告诉推理侧：挂之前调参可能已经把它打开（或关着），
     * 不通知的话推理侧只能等下一次调参变化，开着 3D 却没有推理线程。
     */
    if (gDepthSetActive != nullptr) {
        env->CallVoidMethod(gDepthSink, gDepthSetActive, (jboolean) (gStereo3d.load() != 0));
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDepthInputSize(JNIEnv * /* env */,
                                                           jobject /* this */, jint w, jint h) {
    gDepthInputW.store(w > 0 ? w : 0);
    gDepthInputH.store(h > 0 ? h : 0);
    VLOGI("深度链路：模型输入 %dx%d", w, h);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativePushDepthF32(JNIEnv *env, jobject /* this */,
                                                      jfloatArray data, jint w, jint h,
                                                      jlong seq, jint precision) {
    if (data == nullptr || w <= 0 || h <= 0) return;
    const jsize n = env->GetArrayLength(data);
    if (n != (jsize) (w * h)) return;
    std::vector<float> tmp((size_t) n);
    env->GetFloatArrayRegion(data, 0, n, tmp.data());
    {
        std::lock_guard<std::mutex> lk(gDepthMutex);
        gDepthStageF.swap(tmp);
        gDepthStageW.store(w);
        gDepthStageH.store(h);
        gDepthStageSeq.store((long long) seq);
        gDepthPrecision.store(precision >= 2 ? 2 : 1);
        gDepthFreshF.store(true);
    }
    gDepthStampMs.store(nowMs());
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativePushDepth(JNIEnv *env, jobject /* this */,
                                                   jbyteArray data, jint w, jint h,
                                                   jlong seq) {
    if (data == nullptr || w <= 0 || h <= 0) return;
    const jsize n = env->GetArrayLength(data);
    if (n != (jsize) (w * h)) return;
    std::vector<unsigned char> tmp((size_t) n);
    env->GetByteArrayRegion(data, 0, n, (jbyte *) tmp.data());
    {
        std::lock_guard<std::mutex> lk(gDepthMutex);
        gDepthStage.swap(tmp);
        gDepthStageW.store(w);
        gDepthStageH.store(h);
        gDepthStageSeq.store((long long) seq);
        gDepthPrecision.store(0);
    }
    gDepthFresh.store(true);
    gDepthStampMs.store(nowMs());
}

/**
 * 跳转 / 换片：清空环形缓冲（VrNative.notifySeek）。
 *
 * 不在这里直接动 GL —— 渲染线程正持有上下文，从调用者线程碰它等于两个线程同时用
 * 一个上下文。只置标志，渲染线程下一帧自己清。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeNotifySeek(JNIEnv * /* env */, jobject /* this */) {
    gRingFlush.store(1);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetTuning(JNIEnv *env, jobject /* this */,
                                                   jint key, jfloat value) {
    switch (key) {
        /*
         * 实时 2D→3D（2026-11-01）：44 开关 / 45 视差强度 / 46 零视差平面 / 47 边缘淡出。
         * 视差强度按整幅画面宽度算（UV 单位），默认 0.006。
         *
         * 这个开关是整条 3D 链路的唯一判据：渲染侧用它决定要不要拆左右眼、要不要抓帧，
         * 推理侧（DepthEngine.setActive）用它决定要不要养那四个推理线程。2D 播放时
         * 两边都不参与，路径与引入 3D 之前完全一致。
         */
        case 44: {
            const bool on = value >= 1.f;
            gStereo3d.store(on ? 1 : 0);
            if (gDepthSink != nullptr && gDepthSetActive != nullptr) {
                env->CallVoidMethod(gDepthSink, gDepthSetActive, (jboolean) on);
            }
            VLOGI("调参 → 实时 2D→3D %s", on ? "开（视频层拆左右眼）" : "关（推理线程收工）");
            break;
        }
        case 45: {
            /* 两种写法都认：直接写 UV（0.006），或写千分位整数（6 = 0.006 = 标准档） */
            const float uv = value > 1.f ? value / 1000.f : value;
            if (uv >= 0.f && uv <= 0.08f) {
                gStereoDisp.store(uv);
                VLOGI("调参 → 3D 视差强度 %.4f（%s）", (double) uv,
                      fabsf(uv - kStereoDispComfort) < 1e-4f ? "舒适档"
                      : (fabsf(uv - kStereoDispStandard) < 1e-4f ? "标准档" : "自定义"));
            }
            break;
        }
        case 46:
            if (value >= 0.f && value <= 1.f) {
                gStereoConv.store(value);
                VLOGI("调参 → 3D 零视差平面 %.2f", (double) value);
            }
            break;
        case 47:
            if (value >= 0.f && value <= 0.3f) {
                gStereoFade.store(value);
                VLOGI("调参 → 3D 边缘淡出 %.3f", (double) value);
            }
            break;
        /* 48 = 深度图方向：1 = 模型输出越大越近，用之前取反（纹理里一律"越大越远"） */
        case 48:
            gDepthInvert.store(value >= 1.f ? 1 : 0);
            VLOGI("调参 → 深度方向 %s", value >= 1.f ? "取反（模型输出越大越近）"
                                                    : "原样（模型输出越大越远）");
            break;
        /* 49 = 画面环形缓冲开关 */
        case 49:
            gStereoRing.store(value >= 1.f ? 1 : 0);
            VLOGI("调参 → 画面环形缓冲 %s", (int) value ? "开（画面延后与深度配对）" : "关（直采）");
            break;
        /*
         * 60 = 深度节奏：每几个新视频帧算一次深度（1~6，默认 3）。
         * 调到 1 是逐帧算，代价是与解码渲染抢 CPU；调到 4~6 省 CPU 但深度更旧。
         */
        case 60:
            if (value >= 1.f && value <= 6.f) {
                gDepthEveryN.store((int) value);
                VLOGI("调参 → 深度节奏 每 %d 帧一次", (int) value);
            }
            break;
        /* 局部液化（2026-11-02 照 tachi 的 SBS 实现）：出现空洞时把附近背景稍微拉过来 */
        case 61:
            if (value >= 0.f && value <= 1.f) {
                gStereoStretch.store(value);
                VLOGI("调参 → 局部液化拉伸 %.2f（0 = 关，退回纯偏移）", (double) value);
            }
            break;
        case 62:
            if (value >= 0.f && value <= 300.f) {
                gStereoFeather.store(value);
                VLOGI("调参 → 局部液化羽化 %.0f px（按每眼 1920 源宽折算）", (double) value);
            }
            break;
        /* 64 = 边缘加密（1 = 开，0 = 关）：运行时切换，下一秒重算偏移表 */
        /*
         * 65：远程批量推理一批几帧（1~10）。客户端按这个值组批，
         * 原生侧只记下来，诊断行里能对账。
         */
        case 65: {
            const int n65 = (int) value;
            if (n65 >= 1 && n65 <= 10) gDepthRemoteBatch.store(n65);
            return;
        }
        case 64:
            if (value >= 0.f && value <= 1.f) {
                gStereoEdgeDense.store(value >= 0.5f ? 1 : 0);
                VLOGI("调参 → 边缘加密 %s", value >= 0.5f ? "开（偏移表全分辨率）" : "关（低分深度）");
            }
            break;
        /*
         * 66 = 遮挡表降档（1/2/4）。这趟是链路里最贵的 GPU pass，降半档采样量到四分之一；
         * 切档后每 60 次会打一行"遮挡表"统计，直接对比输出尺寸与耗时。
         */
        /* 81 = 银幕显示深度图（1 = 开）。抓设备真实深度用，不动变形逻辑 */
        case 81:
            if (value >= 0.f && value <= 1.f) {
                gStereoShowDepth.store(value >= 0.5f ? 1 : 0);
                VLOGI("调参 → 银幕显示深度图 %s", value >= 0.5f ? "开" : "关");
            }
            break;
        case 82: {
            /* 远程深度：开了就走"上传进图"那条老写入路，本地零拷贝推理停掉，
             * 免得两路同时往同一张深度图里写。远程那侧靠 Kotlin 的 DepthEngine。 */
            const bool remote = value >= 0.5f;
            gDepthRemote.store(remote ? 1 : 0);
            VLOGI("调参 → 深度计算 %s", remote ? "点 15 远程（本地零拷贝推理停）" : "头显本地");
            break;
        }
        case 66: {
            const int d = (int) value;
            gStereoOcclDiv.store(d >= 4 ? 4 : (d >= 2 ? 2 : 1));
            VLOGI("调参 → 遮挡表降 %d 档（输出宽高各 /%d，采样量 /%d）",
                  gStereoOcclDiv.load(), gStereoOcclDiv.load(), gStereoOcclDiv.load() * gStereoOcclDiv.load());
            return;
        }
        /*
         * 67 = 牛顿修正轮数（0~2）。配合 stereo_smooth 决定每像素每眼采几次深度：
         * 三次插值(4) + 两轮修正(12) = 13 次；关插值 + 一轮 = 7 次；关插值 + 零轮 = 5 次。
         */
        case 67: {
            const int n = (int) value;
            gStereoNewton.store(n < 0 ? 0 : (n > 2 ? 2 : n));
            const int smooth = gStereoSmooth.load();
            const int taps = 1 + (smooth == 1 ? 4 : 1) + gStereoNewton.load() * (smooth == 1 ? 6 : 3);
            VLOGI("调参 → 牛顿修正 %d 轮（深度读取 %s）→ 正常像素每眼约 %d 次采样",
                  gStereoNewton.load(), smooth == 1 ? "三次插值" : "双线性", taps);
            return;
        }
        /* 68 = 补洞搜索半径（画面像素，默认 24）：洞宽≈视差量，半径要够跨过洞，但别越界啃到前景 */
        case 68: {
            const float px = value;
            gStereoFillPx.store(px < 2.f ? 2.f : (px > 96.f ? 96.f : px));
            VLOGI("调参 → 补洞搜索半径 %.0f 画面像素（%s）", gStereoFillPx.load(),
                  gStereoFillPick.load() == 1 ? "就近取紧邻背景" : "全范围取最远");
            return;
        }
        /* 69 = 补洞取层策略：1 = 就近取紧邻背景（默认），0 = 全范围内取最远（对照） */
        case 69: {
            gStereoFillPick.store((int) value < 0 ? 0 : ((int) value > 3 ? 3 : (int) value));
            VLOGI("调参 → 补洞取层 %s（半径 %.0f 画面像素）",
                  gStereoFillPick.load() == 1 ? "就近取紧邻背景" : "全范围取最远",
                  gStereoFillPx.load());
            return;
        }
        /* 71 = 真边缘判据的深度断口阈值（3×3 动态范围，默认 0.08）：越大越保守，补洞越少 */
        case 71: {
            const float t = value;
            gStereoEdgeThr.store(t < 0.002f ? 0.002f : (t > 0.5f ? 0.5f : t));
            VLOGI("调参 → 真边缘深度阈值 %.3f（越大越保守，补洞越少）", gStereoEdgeThr.load());
            return;
        }
        /* 72 = 真边缘判据的两侧颜色差阈值（默认 0.06）：越大越保守，同色跳变不算边缘 */
        case 72: {
            const float t = value;
            gStereoEdgeColorThr.store(t < 0.002f ? 0.002f : (t > 1.f ? 1.f : t));
            VLOGI("调参 → 真边缘颜色差阈值 %.3f（越大越保守）", gStereoEdgeColorThr.load());
            return;
        }
        /* 75 = 面板复用开关（1=内容不变就不重画，默认；0=每帧照画） */
        case 75:
            gPanelReuse.store(value >= 0.5f ? 1 : 0);
            VLOGI("调参 → 面板复用 %d（0 = 每帧照画）", gPanelReuse.load());
            return;
        /* 76 = Warp 输出缩放（1.0 = 全分辨率；<1 = 视差 Warp 只在这么多像素上算） */
        case 76:
            if (value >= 0.4f && value <= 1.0f) {
                gWarpScale.store(value);
                VLOGI("调参 → warp 缩放 %.2f（视差计算按此比例降采样）", (double) value);
            }
            return;
        /* 80 = 视频层宽度绝对上限（默认 4096；DCI 4K 是 4096 宽） */
        case 80:
            if (value >= 640.f && value <= 8192.f) {
                gVideoMaxW.store((int) value);
                VLOGI("调参 → 视频层宽度绝对上限 %d", (int) value);
            }
            return;
        /* 79 = 3D 每眼宽度上限（0 = 不限制；实测 1920 稳 72，3840 掉到 22 帧） */
        case 79:
            if (value >= 0.f && value <= 3840.f) {
                gStereoEyeW.store((int) value);
                VLOGI("调参 → 3D 每眼宽度上限 %d", (int) value);
            }
            return;
        /* 78 = 影厅图层渲染比例（0.4~1.0；越小越省填充，画质影响肉眼几乎看不出） */
        case 78:
            if (value >= 0.4f && value <= 1.0f) {
                gCinemaScale.store(value);
                VLOGI("调参 → 影厅渲染比例 %.2f（下次渲染按新尺寸重建交换链）",
                      (double) value);
            }
            return;
        /* 77 = 上采样的深度差惩罚强度（0 = 纯双线性，越大边缘越硬） */
        case 77:
            if (value >= 0.f && value <= 0.5f) {
                gWarpEdgeSigma.store(value);
                VLOGI("调参 → 上采样边缘强度 %.3f", (double) value);
            }
            return;
        /* 63 = 环延迟强制值（毫秒，0 = 按迟到自动算）：远程推理的迟到是固定开销，手动压住 */
        case 63:
            if (value >= 0.f && value <= 1000.f) {
                gRingDelayOverride.store(value);
                VLOGI("调参 → 环形缓冲延迟强制 %.0fms（0 = 自动）", (double) value);
            }
            break;
        /*
         * 51 = 抓帧的毫秒下限（0 = 纯按帧数，每 3 帧一次）。
         * 主判据是帧数；这一项只在片源帧率特别高、按帧数算仍然太密时才用得上。
         */
        case 51:
            if (value >= 0.f && value <= 1000.f) {
                gDepthMsFloor.store((int) value);
                VLOGI("调参 → 深度抓帧毫秒下限 %dms（0 = 纯按帧数，每 3 帧一次）", (int) value);
            }
            break;
        /*
         * 52~57 = 立体画质的六个开关。默认值就是 DepthRay 那一套；拨到对照档
         * 是为了回答"这一步到底有没有用"，不是为了长期跑在对照档上。
         */
        case 52:
            if (value >= 0.f && value <= 2.f) {
                gStereoUpMode.store((int) value);
                VLOGI("调参 → 深度上采样 %s", (int) value == 0 ? "双线性（对照）"
                                                 : ((int) value == 2 ? "双边引导" : "颜色引导"));
            }
            break;
        case 53:
            if (value >= 0.f && value <= 1.f) {
                gStereoSharp.store(value);
                VLOGI("调参 → 分层锐化 %.2f", (double) value);
            }
            break;
        case 54:
            if (value > 0.f && value <= 0.5f) {
                gStereoEdgeSigma.store(value);
                VLOGI("调参 → 引导正则 σe %.3f", (double) value);
            }
            break;
        case 55:
            gStereoFill.store(value >= 1.f ? 1 : 0);
            VLOGI("调参 → 空洞填充 %s", value >= 1.f ? "开（沿扫描线找背景补）" : "关（洞按偏移表走）");
            break;
        case 56:
            gStereoOccl.store(value >= 1.f ? 1 : 0);
            VLOGI("调参 → 遮挡表 %s", value >= 1.f ? "用（预计算偏移）" : "不用（逐像素现算）");
            break;
        case 57:
            gStereoSmooth.store(value >= 1.f ? 1 : 0);
            VLOGI("调参 → 深度读取 %s", value >= 1.f ? "三次插值" : "双线性（对照）");
            break;
        /* 排查日志开关（2026-10-30）：0 = 只留关键日志，1 = 输出全部排查日志 */
        case 43:
            gLogVerbose.store(value >= 1.f ? 1 : 0);
            VLOGI("调参 → 排查日志 %s", value >= 1.f ? "全开" : "只在关键处输出");
            break;
        /* 控制条高度（2026-10-30 父亲要求：设备上改，不用再编译） */
        case 40:
            if (value >= -2.f && value <= 0.5f) {
                gOsdCenterY.store(value);
                VLOGI("调参 → 控制条高度：眼睛下方 %.2f 米", (double) -value);
            }
            break;
        /* 走动判据：一秒累积路程阈值（米） */
        case 41:
            if (value >= 0.03f && value <= 1.0f) {
                gWalkPathM.store(value);
                VLOGI("调参 → 走动判据：一秒累积 %.2f 米以上算在走", (double) value);
            }
            break;
        /* 走动判据：停走后多久内的重新居中算噪声（毫秒） */
        case 42:
            if (value >= 100.f && value <= 5000.f) {
                gWalkStillMs.store(value);
                VLOGI("调参 → 走动判据：停走后 %.0f 毫秒内的重新居中当噪声", (double) value);
            }
            break;
        /* PICO 官方合成层能力（2026-10-14 父亲定：1、2、3 都做） */
        case 29:
            if (value >= 0.f && value <= 7.f) {
                gLayerBoost.store((int) value);
                VLOGI("调参 → 视频层增强 %d（0关 1超采样 2超采样高 3锐化 4锐化高 5自适应锐化 "
                     "6自适应锐化高 7超分辨率）", (int) value);
            }
            break;
        case 30:
            if (value >= 0.f && value <= 3.f) {
                gFoveationLevel.store((int) value);
                VLOGI("调参 → 固定注视点渲染 等级 %d（0关 1低 2中 3高，下帧生效）", (int) value);
            }
            break;
        case 32:
            /* 地面坡度（每往前走 1 米视线降多少米）：0 = 平地；0.35 = 影厅实测坡度 */
            if (value >= -0.5f && value <= 1.0f) {
                gFloorSlope.store(value);
                VLOGI("调参 → 地面坡度 %.2f（每走 1 米视线变化 %.2f 米）", (double) value, (double) value);
            }
            break;
        case 31:
            if (value >= 0.f && value <= 3.f) {
                gAdaptiveRes.store((int) value);
                VLOGI("调参 → 自适应分辨率 档 %d（0关 1高画质 2平衡 3省电）", (int) value);
            }
            break;
        case 1:
            if (value >= 0.6f && value <= 2.0f) {
                gSuperSample.store(value);
                VLOGI("调参 → 渲染超采样 %.2f 倍（下次起播生效）", (double) value);
            }
            break;
        case 2:
            if (value >= 0.f && value <= 50.f) {
                gSwapWaitTimeoutMs.store((int) value);
                VLOGI("调参 → 等交换链超时 %d 毫秒", (int) value);
            }
            break;
        case 3:
            gLayerMask.store((int) value);
            /*
             * 层掩码扩展（2026-10-09，图层阶梯实验用）：现在是 6 位，
             * 每一位关掉一个图层 —— **层不提交、也不退回画进眼缓冲**（彻底不画），
             * 这样"减少合成图层数"的实验才是干净的对照。
             *   bit0 视频层 · bit1 弹幕层 · bit2 片名logo
             *   bit3 海报墙 · bit4 控制条 · bit5 菜单
             * 默认 0x3F 全开。投影层（眼缓冲）是必交层，无法关闭。
             */
            VLOGI("调参 → 层掩码 0x%x（视频=%d 弹幕=%d logo=%d 海报墙=%d 控制条=%d 菜单=%d）",
                 (int) value,
                 (int) value & 1, ((int) value >> 1) & 1, ((int) value >> 2) & 1,
                 ((int) value >> 3) & 1, ((int) value >> 4) & 1, ((int) value >> 5) & 1);
            break;
        case 5: {
            const int hz = (int) value;
            gRefreshHz.store(hz);
            if (g.requestRefreshRate != nullptr && g.session != XR_NULL_HANDLE) {
                const float want = hz > 0 ? (float) hz
                                          : (g.videoActive.load() ? 72.f : 90.f);
                const XrResult rr = g.requestRefreshRate(g.session, want);
                VLOGI("调参 → 刷新率档 %d，立即请求 %.0fHz（结果 %d）", hz, (double) want,
                     (int) rr);
            } else {
                VLOGI("调参 → 刷新率档 %d（运行时未就绪，下次生效）", hz);
            }
            break;
        }
        case 4:
            gSyncMode.store((int) value);
            VLOGI("调参 → 交回图像同步档 %d（0=glFlush 1=glFinish）", (int) value);
            break;
        /*
         * 6..12：黑纹诊断开关（2026-10-09 父亲要求"多给参数就能多做实验"）。
         * 每一档都对应 ChatGPT 复盘里一个判定性实验，改文件即生效、不用重编。
         */
        case 6:
            gHideProjection.store((int) value);
            VLOGI("调参 → 投影层 %s（关掉后只剩 quad 层）",
                 (int) value ? "不提交" : "提交");
            break;
        case 7:
            gTestPattern.store((int) value);
            VLOGI("调参 → 固定测试图 %s（切断 mpv/MediaCodec/SurfaceTexture 输入链）",
                 (int) value ? "开" : "关");
            break;
        case 8:
            gVideoLayerMaxW.store((int) value);
            VLOGI("调参 → 视频层宽度上限 %d（0=按视频原分辨率；下次重建生效）", (int) value);
            break;
        case 9:
            gNoDownsample.store((int) value);
            VLOGI("调参 → 视频降采样分支 %s", (int) value ? "关（只做单次采样）" : "开");
            break;
        case 10:
            gNoJitter.store((int) value);
            VLOGI("调参 → 抖动 %s", (int) value ? "固定（排除逐帧变化输入）" : "逐帧变化");
            break;
        case 11:
            gForceRgba8.store((int) value);
            VLOGI("调参 → 视频层交换链格式 %s（下次重建生效）",
                 (int) value ? "强制 GL_RGBA8" : "优先 sRGB");
            break;
        case 12:
            gNoPostfx.store((int) value);
            VLOGI("调参 → 画质增强 %s", (int) value ? "全关" : "开");
            break;
        case 13:
            gFinishBeforeTexUpdate.store((int) value);
            VLOGI("调参 → 取帧前先 glFinish %s（防外部纹理缓冲被提前回收）",
                 (int) value ? "开" : "关");
            break;
        case 14:
            if (value >= 1.f && value <= 40.f) {
                gScreenWidth.store(value);
                const float dist = gScreenDistance.load();
                VLOGI("调参 → 银幕宽 %.2f 米（距离 %.2f 米，水平视角 %.1f°）",
                     (double) value, (double) dist,
                     (double) (2.0 * atan((value * 0.5) / dist) * 180.0 / 3.14159265358979));
            }
            break;
        case 15:
            if (value >= 1.f && value <= 40.f) {
                gScreenDistance.store(value);
                const float w = gScreenWidth.load();
                VLOGI("调参 → 银幕距离 %.2f 米（宽 %.2f 米，水平视角 %.1f°）",
                     (double) value, (double) w,
                     (double) (2.0 * atan((w * 0.5) / value) * 180.0 / 3.14159265358979));
            }
            break;
        case 16:
            if (value >= 0.05f && value <= 3.f) {
                gRayScale.store(value);
                VLOGI("调参 → 光柱粗细倍率 %.2f（1.0 = 银幕 3.2 米时代同样的角粗细）",
                     (double) value);
            }
            break;
        case 17:
            /* 选座（父亲 2026-10-10 17:35）：0 = 近排（第 1 排）· 1 = 中排（第 3 排）· 2 = 远排（第 6 排） */
            applySeat((int) value);
            break;
        case 20:
            /* 影厅环境开关（出问题时一键回黑背景，不用重装） */
            gCinemaOn.store(value >= 0.5f ? 1 : 0);
            VLOGI("调参 → 影厅环境 %s", gCinemaOn.load() ? "开" : "关（只剩黑背景）");
            break;
        case 21:
            if (value >= 0.f && value <= 0.5f) {
                gCinemaAmbient.store(value);
                VLOGI("调参 → 影厅底光 %.3f", (double) value);
            }
            break;
        case 22:
            /* 影院 HDRI 环境光强度（父亲 2026-10-10：灯光用下载的那套全景图） */
            if (value >= 0.f && value <= 12.f) {
                gEnvStrength.store(value);
                VLOGI("调参 → 影院环境光强度 %.2f", (double) value);
            }
            break;
        case 27:
            /* 座椅高度（米，正 = 椅子相对人抬高） */
            if (value >= -0.6f && value <= 0.6f) {
                gSeatUp.store(value);
                VLOGI("调参 → 座椅高度 %+.3f 米（厅整体上移；座垫在眼睛下方 %.2f 米）",
                     (double) value, (double) (0.72f - value + 0.23f));
            }
            break;
        case 28:
            /* 座椅前后（米，正 = 人往椅子前部坐） */
            if (value >= -0.8f && value <= 0.8f) {
                gSeatFwd.store(value);
                VLOGI("调参 → 座椅前后 %+.3f 米（正数 = 往前坐）", (double) value);
            }
            break;
        case 26:
            /* 银幕竖直微调（米）：影厅对好之后按父亲观感微调 */
            if (value >= -2.f && value <= 2.f) {
                gScreenUp.store(value);
                VLOGI("调参 → 银幕竖直微调 %+.2f 米（影厅银幕中心 %.2f）", (double) value,
                     (double) hallScreenCenterY());
            }
            break;
        case 25:
            /* 影厅画在哪一层（1 = 独立底层 / 0 = 主投影层，对照用） */
            gCinemaLayerMode.store(value >= 0.5f ? 1 : 0);
            VLOGI("调参 → 影厅图层模式 %d（1=独立底层 0=主投影层）", gCinemaLayerMode.load());
            break;
        case 24:
            /*
             * 影厅环境亮度条（父亲 2026-10-10「用亮度条操作」「调影厅环境光线」）：
             * 一条 0~1 的滑块，同时带动「影院 HDRI 环境光强度」和「底光」——
             * 银幕那块画面光不跟着变（画面亮度是影片自己的事，另有画面调整那一套）。
             */
            if (value >= 0.f && value <= 1.f) {
                /*
                 * 归零就真全黑（父亲 2026-10-10：「调到 0 的时候影厅没有全黑」）：
                 * 原来最左端还留着底光 0.02 + 环境光 0.30，所以黑不下去。
                 * 现在三项（底光 / 环境光 / 画面照亮影厅的那份）一起随亮度条走。
                 */
                gCinemaBright.store(value);
                /* 父亲 2026-10-11 00:11：最亮档再砍一半（底光 0.10→0.05、环境光 5.0→2.5） */
                gCinemaAmbient.store(0.05f * value);
                gEnvStrength.store(2.5f * value);
                VLOGI("调参 → 影厅环境亮度条 %.2f（环境光 %.2f / 底光 %.3f）", (double) value,
                     (double) gEnvStrength.load(), (double) gCinemaAmbient.load());
            }
            break;
        case 23:
            /* 坐姿眼高（米）：父亲是坐着看电影，地面到眼睛的距离 */
            if (value >= 0.7f && value <= 1.9f) {
                gCinemaEyeHeight.store(value);
                VLOGI("调参 → 坐姿眼高 %.2f 米（影厅跟着挪 %.2f 米）", (double) value,
                     (double) (1.65f - value));
            }
            break;
        case 18:
            /* 防穿越：离银幕最近允许多少米（父亲 2026-10-10：可以走近银幕，不许穿过） */
            if (value >= 0.3f && value <= 5.f) {
                gMinScreenGap.store(value);
                VLOGI("调参 → 最近离银幕 %.2f 米（再走近，整个场景会跟着往远处推）", (double) value);
            }
            break;
        case 19:
            /* 控制条/菜单/海报墙是否跟随观影位（1 = 跟，0 = 固定在世界里） */
            /*
             * 恒关（父亲 2026-10-12）：控制条/海报墙**不许**跟着走动改变位置。
             * 参数保留但不再生效 —— 之前它能在设备上把跟随打开，父亲一走动就撞上
             * "面板跟着走"，这次直接从源头掐掉：谁来都打不开。
             */
            gFollowViewer.store(0);
            (void) value;
            VLOGI("调参 → 控制条跟随观影位 恒关（父亲 2026-10-12：位置不许随走动变）");
            break;
        default:
            VLOGI("调参 → 未知参数 key=%d（忽略）", (int) key);
            break;
    }
}

/*
 * 影厅资源路径（父亲 2026-10-10）：Java 侧先把 assets 里的两个文件拷到应用私有目录，
 * 再在起 VR 之前把路径塞进来。真正的读盘/上传在渲染线程里做（GL 上下文就绪之后）。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetAssetPaths(JNIEnv *env, jobject /* this */,
                                                       jstring cinemaPath,
                                                       jstring envPath) {
    if (cinemaPath != nullptr) {
        const char *p = env->GetStringUTFChars(cinemaPath, nullptr);
        if (p != nullptr) {
            gCinemaAssetPath = p;
            env->ReleaseStringUTFChars(cinemaPath, p);
        }
    }
    if (envPath != nullptr) {
        const char *p = env->GetStringUTFChars(envPath, nullptr);
        if (p != nullptr) {
            gEnvAssetPath = p;
            env->ReleaseStringUTFChars(envPath, p);
        }
    }
    VLOGI("影厅资源路径：几何=%s 环境光=%s", gCinemaAssetPath.c_str(), gEnvAssetPath.c_str());
}

/**
 * 座椅布纹像素（Java 侧用 BitmapFactory 解码 PNG，避免 native 里再带一套图像解码）。
 * 真正的 GL 上传在渲染线程里做（uploadSeatTexture），这里只存下来。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetSeatTexture(JNIEnv *env, jobject /* this */,
                                                        jintArray pixels, jint w, jint h) {
    if (pixels == nullptr || w <= 0 || h <= 0) return;
    const jsize n = env->GetArrayLength(pixels);
    if (n < w * h) return;
    jint *buf = env->GetIntArrayElements(pixels, nullptr);
    if (buf == nullptr) return;
    gSeatTexPixels.resize((size_t) w * h * 4);
    for (jsize i = 0; i < w * h; i++) {
        const jint p = buf[i];                       // ARGB (Android Bitmap)
        gSeatTexPixels[i * 4 + 0] = (unsigned char) ((p >> 16) & 0xFF);
        gSeatTexPixels[i * 4 + 1] = (unsigned char) ((p >> 8) & 0xFF);
        gSeatTexPixels[i * 4 + 2] = (unsigned char) (p & 0xFF);
        gSeatTexPixels[i * 4 + 3] = (unsigned char) ((p >> 24) & 0xFF);
    }
    env->ReleaseIntArrayElements(pixels, buf, JNI_ABORT);
    gSeatTexW = w;
    gSeatTexH = h;
    VLOGI("座椅布纹像素已收到：%dx%d（等渲染线程上传）", w, h);
}

/** 选座（0 近 / 1 中 / 2 远）：控制条上点一下就换排 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetSeat(JNIEnv *env, jobject /* this */, jint seat) {
    (void) env;
    applySeat((int) seat);
}

/** 视频纹理尺寸（锐化的邻域步长要用真实像素）*/
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetVideoSize(JNIEnv *env, jobject /* this */,
                                                      jint width, jint height) {
    if (width > 0 && height > 0) {
        g.texelX.store(1.f / (float) width);
        g.texelY.store(1.f / (float) height);
    }
}

/**
 * 按播放路径设置「视频独立层宽度上限」（2026-10-09 父亲要求区分）。
 *
 * 两条路的 GPU 预算完全不同：
 *   · 内核路径（杜比视界 Profile 5）：杜比还原链很贵，实测视频处理宽度 1664 时
 *     GPU 涨到 15ms 超出预算 → 只能给 1280。
 *   · 系统播放器路径（Profile 8.x 等）：实测只要 1.8~2.4ms，完全吃得下更大的层。
 * 所以由 Java 侧在起播时按实际路径下发，而不是全局一个值。
 */
extern "C" JNIEXPORT jint JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeVideoLayerWidth(JNIEnv * /* env */, jobject /* this */) {
    return (jint) gVideoLayerRealW.load();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeVideoLayerHeight(JNIEnv * /* env */, jobject /* this */) {
    return (jint) gVideoLayerRealH.load();
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetVideoLayerMaxW(JNIEnv *env, jobject /* this */,
                                                           jint width) {
    (void) env;
    if (width > 0) {
        gVideoLayerMaxW.store((int) width);
        VLOGI("调参 → 视频层宽度上限 %d（按播放路径下发）", (int) width);
    }
}

/**
 * 注册 VR 输入回调（Java 侧实现 VrNative.InputSink）。
 *
 * 渲染线程每帧把光柱指向 / 扳机 / 摇杆 / B 键回推过去。持有全局引用，
 * 传 null 表示注销；重复注册会替换旧的。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeAttachInputSink(JNIEnv *env, jobject /* this */,
                                                        jobject sink) {
    if (g.inputSink != nullptr) {
        env->DeleteGlobalRef(g.inputSink);
        g.inputSink = nullptr;
    }
    g.sinkPointer = g.sinkClick = g.sinkStick = g.sinkBack = nullptr;
    g.sinkOsdPointer = g.sinkOsdClick = g.sinkToggleOsd = nullptr;
    g.sinkTriggerState = nullptr;
    g.sinkMenuPointer = g.sinkMenuClick = nullptr;
    g.sinkVideoFrame = nullptr;
    if (sink == nullptr) {
        VLOGI("VR 输入回调已注销");
        return;
    }
    g.inputSink = env->NewGlobalRef(sink);
    jclass cls = env->GetObjectClass(sink);
    g.sinkPointer = env->GetMethodID(cls, "onPointer", "(FF)V");
    g.sinkClick = env->GetMethodID(cls, "onClick", "(FF)V");
    g.sinkStick = env->GetMethodID(cls, "onStick", "(FFFF)V");
    g.sinkWebClick = env->GetMethodID(cls, "onWebClick", "(FF)V");
    g.sinkWebStick = env->GetMethodID(cls, "onWebStick", "(FFFF)V");
    g.sinkWebHover = env->GetMethodID(cls, "onWebHover", "(FF)V");
    g.sinkOsdPointer = env->GetMethodID(cls, "onOsdPointer", "(FFZ)V");
    g.sinkOsdClick = env->GetMethodID(cls, "onOsdClick", "(FF)V");
    g.sinkToggleOsd = env->GetMethodID(cls, "onToggleOsd", "()V");
    g.sinkMenuPointer = env->GetMethodID(cls, "onMenuPointer", "(FFZ)V");
    g.sinkMenuClick = env->GetMethodID(cls, "onMenuClick", "(FF)V");
    g.sinkTriggerState = env->GetMethodID(cls, "onTriggerState", "(Z)V");
    /* (Z)V：B 键回调带上"光柱是否落在银幕上"（2026-10-17 父亲定，见上面 B 键那一段） */
    g.sinkBack = env->GetMethodID(cls, "onBack", "(Z)V");
    g.sinkPanelFocus = env->GetMethodID(cls, "onPanelFocus", "(Z)V");
    g.sinkPanelBack = env->GetMethodID(cls, "onPanelBackMask", "(I)V");
    // 视频画面首次到纹理层（换片等待期的黑幕 / 转圈等这个信号才收）
    g.sinkVideoFrame = env->GetMethodID(cls, "onVideoFrameReady", "()V");
    env->DeleteLocalRef(cls);
    VLOGI("VR 输入回调已注册（指针=%d 点击=%d 摇杆=%d 返回=%d 控制条=%d/%d 开关=%d 面板焦点=%d "
         "菜单=%d/%d）",
         g.sinkPointer != nullptr ? 1 : 0, g.sinkClick != nullptr ? 1 : 0,
         g.sinkStick != nullptr ? 1 : 0, g.sinkBack != nullptr ? 1 : 0,
         g.sinkOsdPointer != nullptr ? 1 : 0, g.sinkOsdClick != nullptr ? 1 : 0,
         g.sinkToggleOsd != nullptr ? 1 : 0, g.sinkPanelFocus != nullptr ? 1 : 0,
         g.sinkMenuPointer != nullptr ? 1 : 0, g.sinkMenuClick != nullptr ? 1 : 0);
}

/*
 * 注册纹理回调（Java 侧实现 VrNative.TextureSink）。
 *
 * 三张画面纹理由渲染线程在自己的上下文里建，建好从这里推给界面层；
 * 如果 Java 注册得晚（纹理已经建好），立刻补推一次，避免"建好了没人接"。
 */
extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeAttachTextureSink(JNIEnv *env, jobject /* this */,
                                                           jobject sink) {
    if (g.textureSink != nullptr) {
        env->DeleteGlobalRef(g.textureSink);
        g.textureSink = nullptr;
    }
    g.sinkTexture = nullptr;
    if (sink == nullptr) {
        VLOGI("纹理回调已注销");
        return;
    }
    g.textureSink = env->NewGlobalRef(sink);
    jclass cls = env->GetObjectClass(sink);
    g.sinkTexture = env->GetMethodID(cls, "onTexture",
                                     "(ILandroid/graphics/SurfaceTexture;)V");
    env->DeleteLocalRef(cls);
    VLOGI("纹理回调已注册（统一通道 onTexture=%d）", g.sinkTexture != nullptr ? 1 : 0);

    if (g.panelSt != nullptr) pushTexturesToJava(g, env);
}

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeStopVr(JNIEnv *env, jobject /* this */) {
    if (!gRunning) return;
    gRequestStop = true;
    if (gThread.joinable()) gThread.join();
    gRunning = false;
    if (g.activity != nullptr) {
        env->DeleteGlobalRef(g.activity);
        g.activity = nullptr;
    }
    VLOGI("VR 会话已停止");
}
