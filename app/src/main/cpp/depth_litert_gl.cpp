// LiteRT C API 直连 + 显卡缓冲（GL SSBO）零拷贝推理 —— 自检用。
//
// 为什么单独写这一支：Java 侧的 CompiledModel 只暴露内存缓冲，每帧都要把画面
// 缩到模型尺寸读回 CPU 再喂进去，算完再传回来。4XVR 走的是 LiteRT 的 C 接口，
// 用 LiteRtCreateTensorBufferFromGlBuffer 直接把显卡缓冲当模型输入/输出，中间
// 不经过内存（反编译符号：LiteRtCreateTensorBufferFromGlBuffer /
// LiteRtEnvironmentSupportsClGlInterop / LiteRtGetCompiledModelInputBufferRequirements）。
//
// 这里只做自检：建一个独立 EGL 上下文，用 GL SSBO 跑 N 次推理并计时，
// 结果写日志。不接播放管线，失败不影响正常播放。
//
// 结构体与函数指针按 LiteRT 2.4 的公开 C 头文件（litert/c/*.h）声明，
// 故意不把上游头文件搬进仓库：这里只用得到少量 ABI，上游 include 链变动频繁。
// 尺寸断言照上游 static_assert（LiteRtRankedTensorType 72 字节、LiteRtLayout 68）。

#include <jni.h>
#include <dlfcn.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <GLES3/gl31.h>  // SSBO（GL_SHADER_STORAGE_BUFFER）是 ES 3.1 才有；ES 3.0 头里没有

#include <atomic>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#define TAG_GL "B0BEmbyVR-GLDepth"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG_GL, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG_GL, __VA_ARGS__)

namespace {

using LiteRtStatus = int;
using LiteRtEnvironment = void*;
using LiteRtModel = void*;
using LiteRtOptions = void*;
using LiteRtCompiledModel = void*;
using LiteRtTensorBuffer = void*;
using LiteRtTensorBufferRequirements = void*;
using LiteRtSignature = void*;
using LiteRtTensor = void*;
using LiteRtParamIndex = size_t;
using LiteRtGLenum = unsigned int;
using LiteRtGLuint = unsigned int;
using LiteRtGlBufferDeallocator = void (*)(void*);
using LiteRtGpuOptions = void*;
using LiteRtOpaqueOptions = void*;

constexpr int kLiteRtSuccess = 0;
constexpr int kLiteRtHwAccelGpu = 1 << 1;

// 与 litert/c/litert_layout.h 的 LiteRtLayout 二进制一致（68 字节）
struct LiteRtLayoutAbi {
  unsigned int rank : 7;
  unsigned int has_strides : 1;
  int32_t dimensions[8];
  uint32_t strides[8];
};

// 与 litert/c/litert_model_types.h 的 LiteRtRankedTensorType 一致（72 字节）
struct LiteRtRankedTensorTypeAbi {
  int32_t element_type;
  LiteRtLayoutAbi layout;
};
// 依据 litert/c/litert_environment_options.h(v2.4.0)：LiteRtEnvOption{tag, LiteRtAny}，
// 24 字节；tag 6=EglDisplay、7=EglContext（kLiteRtEnvOptionTagEglDisplay/EglContext）。
struct LiteRtAnyAbi {
  union {
    int64_t i64;
    void* ptr;
    double f64;
  } value;
  uint64_t padding;
};
struct LiteRtEnvOptionAbi {
  int32_t tag;
  int32_t padding;
  LiteRtAnyAbi value;
};
static_assert(sizeof(LiteRtAnyAbi) == 16, "LiteRtAny ABI mismatch");
static_assert(sizeof(LiteRtEnvOptionAbi) == 24, "LiteRtEnvOption ABI mismatch");

static_assert(sizeof(LiteRtLayoutAbi) == 68, "LiteRtLayout ABI mismatch");
static_assert(sizeof(LiteRtRankedTensorTypeAbi) == 72, "LiteRtRankedTensorType ABI mismatch");

struct LiteRtApi {
  void* handle = nullptr;

  LiteRtStatus (*createEnvironment)(int num_options, const LiteRtEnvOptionAbi* options,
                                    LiteRtEnvironment* env) = nullptr;
  void (*destroyEnvironment)(LiteRtEnvironment env) = nullptr;
  LiteRtStatus (*supportsClGlInterop)(LiteRtEnvironment env, bool* supported) = nullptr;
  LiteRtStatus (*createOptions)(LiteRtOptions* options) = nullptr;
  void (*destroyOptions)(LiteRtOptions options) = nullptr;
  LiteRtStatus (*setHwAccelerators)(LiteRtOptions options, int accelerators) = nullptr;
  LiteRtStatus (*createModelFromBuffer)(LiteRtEnvironment env, const void* addr, size_t size, LiteRtModel* model) = nullptr;
  void (*destroyModel)(LiteRtModel model) = nullptr;
  LiteRtStatus (*createCompiledModel)(LiteRtEnvironment env, LiteRtModel model, LiteRtOptions options,
                                      LiteRtCompiledModel* compiled) = nullptr;
  void (*destroyCompiledModel)(LiteRtCompiledModel compiled) = nullptr;
  LiteRtStatus (*isNonCpuFullyAccelerated)(LiteRtCompiledModel compiled, bool* value) = nullptr;
  LiteRtStatus (*getNumModelSignatures)(LiteRtModel model, LiteRtParamIndex* count) = nullptr;
  LiteRtStatus (*getModelSignature)(LiteRtModel model, LiteRtParamIndex index, LiteRtSignature* signature) = nullptr;
  LiteRtStatus (*getSignatureInputTensor)(LiteRtSignature signature, LiteRtParamIndex index, LiteRtTensor* tensor) = nullptr;
  LiteRtStatus (*getSignatureOutputTensor)(LiteRtSignature signature, LiteRtParamIndex index, LiteRtTensor* tensor) = nullptr;
  LiteRtStatus (*getRankedTensorType)(LiteRtTensor tensor, LiteRtRankedTensorTypeAbi* type) = nullptr;
  // 依据 litert_compiled_model.h(v2.4.0)：参数为 (compiled, signature_index, tensor_index, reqs)，无 env
  LiteRtStatus (*getInputBufferRequirements)(LiteRtCompiledModel compiled, LiteRtParamIndex signature_index,
                                             LiteRtParamIndex tensor_index,
                                             LiteRtTensorBufferRequirements* reqs) = nullptr;
  LiteRtStatus (*getOutputBufferRequirements)(LiteRtCompiledModel compiled, LiteRtParamIndex signature_index,
                                              LiteRtParamIndex tensor_index,
                                              LiteRtTensorBufferRequirements* reqs) = nullptr;
  LiteRtStatus (*getRequirementsBufferSize)(LiteRtTensorBufferRequirements reqs, size_t* size) = nullptr;
  void (*destroyRequirements)(LiteRtTensorBufferRequirements reqs) = nullptr;
  LiteRtStatus (*createTensorBufferFromGlBuffer)(LiteRtEnvironment env, const LiteRtRankedTensorTypeAbi* type,
                                                 LiteRtGLenum target, LiteRtGLuint id, size_t size, size_t offset,
                                                 LiteRtGlBufferDeallocator deallocator, LiteRtTensorBuffer* buffer) = nullptr;
  void (*destroyTensorBuffer)(LiteRtTensorBuffer buffer) = nullptr;
  // 2.4 的 C 接口没有单独 set/get 缓冲：输入输出缓冲在 run 时一起给
  LiteRtStatus (*run)(LiteRtCompiledModel compiled, LiteRtParamIndex signature_index, size_t num_input_buffers,
                      LiteRtTensorBuffer* input_buffers, size_t num_output_buffers,
                      LiteRtTensorBuffer* output_buffers) = nullptr;
};

template <typename T>
bool bind(void* handle, T& fn, const char* name) {
  fn = reinterpret_cast<T>(dlsym(handle, name));
  if (fn == nullptr) {
    LOGE("LiteRT 符号缺失: %s", name);
    return false;
  }
  return true;
}

bool loadApi(LiteRtApi& api) {
  api.handle = dlopen("libLiteRt.so", RTLD_NOW | RTLD_GLOBAL);
  if (api.handle == nullptr) {
    LOGE("dlopen libLiteRt.so 失败: %s", dlerror());
    return false;
  }
  bool ok = true;
  ok &= bind(api.handle, api.createEnvironment, "LiteRtCreateEnvironment");
  ok &= bind(api.handle, api.destroyEnvironment, "LiteRtDestroyEnvironment");
  ok &= bind(api.handle, api.supportsClGlInterop, "LiteRtEnvironmentSupportsClGlInterop");
  ok &= bind(api.handle, api.createOptions, "LiteRtCreateOptions");
  ok &= bind(api.handle, api.destroyOptions, "LiteRtDestroyOptions");
  ok &= bind(api.handle, api.setHwAccelerators, "LiteRtSetOptionsHardwareAccelerators");
  ok &= bind(api.handle, api.createModelFromBuffer, "LiteRtCreateModelFromBuffer");
  ok &= bind(api.handle, api.destroyModel, "LiteRtDestroyModel");
  ok &= bind(api.handle, api.createCompiledModel, "LiteRtCreateCompiledModel");
  ok &= bind(api.handle, api.destroyCompiledModel, "LiteRtDestroyCompiledModel");
  ok &= bind(api.handle, api.isNonCpuFullyAccelerated, "LiteRtCompiledModelIsNonCpuFullyAccelerated");
  ok &= bind(api.handle, api.getNumModelSignatures, "LiteRtGetNumModelSignatures");
  ok &= bind(api.handle, api.getModelSignature, "LiteRtGetModelSignature");
  ok &= bind(api.handle, api.getSignatureInputTensor, "LiteRtGetSignatureInputTensorByIndex");
  ok &= bind(api.handle, api.getSignatureOutputTensor, "LiteRtGetSignatureOutputTensorByIndex");
  ok &= bind(api.handle, api.getRankedTensorType, "LiteRtGetRankedTensorType");
  ok &= bind(api.handle, api.getInputBufferRequirements, "LiteRtGetCompiledModelInputBufferRequirements");
  ok &= bind(api.handle, api.getOutputBufferRequirements, "LiteRtGetCompiledModelOutputBufferRequirements");
  ok &= bind(api.handle, api.getRequirementsBufferSize, "LiteRtGetTensorBufferRequirementsBufferSize");
  ok &= bind(api.handle, api.destroyRequirements, "LiteRtDestroyTensorBufferRequirements");
  ok &= bind(api.handle, api.createTensorBufferFromGlBuffer, "LiteRtCreateTensorBufferFromGlBuffer");
  ok &= bind(api.handle, api.destroyTensorBuffer, "LiteRtDestroyTensorBuffer");
  ok &= bind(api.handle, api.run, "LiteRtRunCompiledModel");
  return ok;
}

// 独立 EGL 上下文：自检不依赖渲染线程，避免把没验证的代码塞进播放链路。
struct EglContext {
  EGLDisplay display = EGL_NO_DISPLAY;
  EGLContext context = EGL_NO_CONTEXT;
  EGLSurface surface = EGL_NO_SURFACE;

  bool create() {
    display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY) return false;
    EGLint major = 0, minor = 0;
    if (!eglInitialize(display, &major, &minor)) return false;
    const EGLint cfgAttrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                               EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                               EGL_NONE};
    EGLConfig config = nullptr;
    EGLint num = 0;
    if (!eglChooseConfig(display, cfgAttrs, &config, 1, &num) || num < 1) return false;
    const EGLint surfAttrs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    surface = eglCreatePbufferSurface(display, config, surfAttrs);
    if (surface == EGL_NO_SURFACE) return false;
    const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttrs);
    if (context == EGL_NO_CONTEXT) return false;
    return eglMakeCurrent(display, surface, surface, context) == EGL_TRUE;
  }

  void destroy() {
    if (display != EGL_NO_DISPLAY) {
      eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
      if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
      eglTerminate(display);
    }
    display = EGL_NO_DISPLAY;
    context = EGL_NO_CONTEXT;
    surface = EGL_NO_SURFACE;
  }
};

std::string gLastResult;

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeDepthGlSelfTest(JNIEnv* env, jobject /*thiz*/,
                                                          jbyteArray modelBytes, jint iterations) {
  gLastResult.clear();
  if (modelBytes == nullptr) return env->NewStringUTF("模型数据为空");
  const jsize len = env->GetArrayLength(modelBytes);
  std::vector<uint8_t> model(static_cast<size_t>(len));
  env->GetByteArrayRegion(modelBytes, 0, len, reinterpret_cast<jbyte*>(model.data()));

  LiteRtApi api;
  if (!loadApi(api)) return env->NewStringUTF("LiteRT 库加载失败（见日志）");

  EglContext egl;
  if (!egl.create()) return env->NewStringUTF("EGL 上下文创建失败");

  char out[512];
  LiteRtEnvironment lrtEnv = nullptr;
  LiteRtOptions options = nullptr;
  LiteRtModel lrtModel = nullptr;
  LiteRtCompiledModel compiled = nullptr;
  LiteRtTensorBuffer inBuf = nullptr;
  LiteRtTensorBuffer outBuf = nullptr;
  LiteRtTensorBufferRequirements inReqs = nullptr;
  LiteRtTensorBufferRequirements outReqs = nullptr;
  GLuint inBo = 0, outBo = 0;
  int frames = 0;
  double totalMs = 0.0;

  do {
    // 创建环境时把我们的 EGL 显示/上下文交给 LiteRT：GPU 加速库据此建立 OpenCL 与 OpenGL
    // 的共享（ClGlInterop）。不传这两个，显卡缓冲就交不进模型。
    LiteRtEnvOptionAbi envOpts[2] = {};
    envOpts[0].tag = 6;  // kLiteRtEnvOptionTagEglDisplay
    envOpts[0].value.value.ptr = reinterpret_cast<void*>(egl.display);
    envOpts[1].tag = 7;  // kLiteRtEnvOptionTagEglContext
    envOpts[1].value.value.ptr = reinterpret_cast<void*>(egl.context);
    const int stEnv = api.createEnvironment(2, envOpts, &lrtEnv);
    if (stEnv != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "环境创建失败（%d）", stEnv);
      break;
    }
    bool interop = false;
    const int stInterop = api.supportsClGlInterop(lrtEnv, &interop);
    LOGI("环境：create=%d interopQuery=%d interop=%d", stEnv, stInterop, interop ? 1 : 0);

    if (api.createOptions(&options) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "选项创建失败");
      break;
    }
    const int stHw = api.setHwAccelerators(options, kLiteRtHwAccelGpu);
    LOGI("硬件加速：GPU 请求=%d", stHw);
    if (api.createModelFromBuffer(lrtEnv, model.data(), model.size(), &lrtModel) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "模型加载失败");
      break;
    }
    if (api.createCompiledModel(lrtEnv, lrtModel, options, &compiled) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "模型编译失败");
      break;
    }
    bool fullyAccel = false;
    api.isNonCpuFullyAccelerated(compiled, &fullyAccel);

    // 输入张量类型（element_type + 形状）与缓冲需求
    LiteRtParamIndex sigCount = 0;
    if (api.getNumModelSignatures(lrtModel, &sigCount) != kLiteRtSuccess || sigCount == 0) {
      snprintf(out, sizeof(out), "模型没有签名（非 SavedModel 导出）");
      break;
    }
    LiteRtSignature sig = nullptr;
    if (api.getModelSignature(lrtModel, 0, &sig) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "取签名失败");
      break;
    }
    LiteRtTensor inTensor = nullptr, outTensor = nullptr;
    LiteRtRankedTensorTypeAbi inType{}, outType{};
    if (api.getSignatureInputTensor(sig, 0, &inTensor) != kLiteRtSuccess ||
        api.getRankedTensorType(inTensor, &inType) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "取输入张量类型失败");
      break;
    }
    if (api.getSignatureOutputTensor(sig, 0, &outTensor) != kLiteRtSuccess ||
        api.getRankedTensorType(outTensor, &outType) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "取输出张量类型失败");
      break;
    }
    const int stInReq = api.getInputBufferRequirements(compiled, 0, 0, &inReqs);
    const int stOutReq = api.getOutputBufferRequirements(compiled, 0, 0, &outReqs);
    bool fully = false;
    api.isNonCpuFullyAccelerated(compiled, &fully);
    LOGI("编译结果：inReq=%d outReq=%d 全速加速=%d", stInReq, stOutReq, fully ? 1 : 0);
    if (stInReq != kLiteRtSuccess || inReqs == nullptr) {
      snprintf(out, sizeof(out), "取输入缓冲需求失败（%d，全速加速=%d interop=%d）", stInReq, fully ? 1 : 0,
               interop ? 1 : 0);
      break;
    }
    size_t inBytes = 0, outBytes = 0;
    api.getRequirementsBufferSize(inReqs, &inBytes);
    if (outReqs != nullptr) api.getRequirementsBufferSize(outReqs, &outBytes);
    if (inBytes == 0) inBytes = 512 * 288 * 4;
    if (outBytes == 0) outBytes = 512 * 288 * 4;

    // 输入/输出都放在显卡上：SSBO 交给 LiteRT 当张量缓冲
    glGenBuffers(1, &inBo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, inBo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(inBytes), nullptr, GL_DYNAMIC_DRAW);
    glGenBuffers(1, &outBo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, outBo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(outBytes), nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    if (api.createTensorBufferFromGlBuffer(lrtEnv, &inType, GL_SHADER_STORAGE_BUFFER, inBo, inBytes, 0, nullptr,
                                           &inBuf) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "输入 GL 缓冲绑定失败（interop=%d）", interop ? 1 : 0);
      break;
    }
    if (api.createTensorBufferFromGlBuffer(lrtEnv, &outType, GL_SHADER_STORAGE_BUFFER, outBo, outBytes, 0, nullptr,
                                           &outBuf) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "输出 GL 缓冲绑定失败（interop=%d）", interop ? 1 : 0);
      break;
    }

    const int runs = iterations > 0 ? iterations : 10;
    for (int i = 0; i < runs; ++i) {
      const auto t0 = std::chrono::steady_clock::now();
      LiteRtTensorBuffer inputs[1] = {inBuf};
      LiteRtTensorBuffer outputs[1] = {outBuf};
      const int st = api.run(compiled, 0, 1, inputs, 1, outputs);
      const auto t1 = std::chrono::steady_clock::now();
      if (st != kLiteRtSuccess) {
        snprintf(out, sizeof(out), "第 %d 次推理返回 %d", i, st);
        frames = 0;
        break;
      }
      totalMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
      ++frames;
    }
    if (frames > 0) {
      snprintf(out, sizeof(out),
               "显卡缓冲推理：%d 次 平均 %.1f ms｜CL/GL 互通=%d 全速加速=%d｜输入 %zu B 输出 %zu B", frames,
               totalMs / frames, interop ? 1 : 0, fullyAccel ? 1 : 0, inBytes, outBytes);
    }
  } while (false);

  if (inBuf != nullptr) api.destroyTensorBuffer(inBuf);
  if (outBuf != nullptr) api.destroyTensorBuffer(outBuf);
  if (inReqs != nullptr) api.destroyRequirements(inReqs);
  if (outReqs != nullptr) api.destroyRequirements(outReqs);
  if (compiled != nullptr) api.destroyCompiledModel(compiled);
  if (lrtModel != nullptr) api.destroyModel(lrtModel);
  if (options != nullptr) api.destroyOptions(options);
  if (lrtEnv != nullptr) api.destroyEnvironment(lrtEnv);
  // EGL 上下文与 GL 缓冲故意不销毁：LiteRT 的 GPU 环境会长期持有这个上下文，
  // 销毁后它内部的线程再访问就会 SIGSEGV（2026-11-30 实机三次崩溃，render thread / GC 线程）。
  // 自检只跑一次，进程退出时随进程回收，代价是几 MB 浪费。

  gLastResult = out;
  LOGI("%s", out);
  return env->NewStringUTF(out);
}

// ============================================================================
// S1：在渲染线程自己的 EGL 上下文里常驻一套 LiteRT 环境。
//
// 为什么单独一段：自检那套是独立上下文，跑完就崩渲染线程（2026-11-30 三次 SIGSEGV）。
// 这里改成"就在渲染上下文里建、在里面跑"，不另起上下文；先用空缓冲验证稳定性与耗时，
// 通过后再把画面零拷贝接进输入（施工图 S2）。
// ============================================================================
namespace {

std::vector<uint8_t> gPipeModel;      // 待加载模型（Kotlin 传入）
std::atomic<bool> gPipePending{false};
LiteRtEnvironment gPipeEnv = nullptr;
LiteRtCompiledModel gPipeCompiled = nullptr;
LiteRtTensorBuffer gPipeIn = nullptr;
LiteRtTensorBuffer gPipeOut = nullptr;
GLuint gPipeInBo = 0;
GLuint gPipeOutBo = 0;
std::atomic<int> gPipeFrames{0};

}  // namespace

extern "C" void depthGlPipePrepare(const void* data, size_t size) {
  if (data == nullptr || size == 0) return;
  gPipeModel.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
  gPipePending.store(true);
}

// 由渲染线程在 EGL 上下文当前时调用；返回 true 表示环境已就绪。
extern "C" bool depthGlPipeWarmupIfPending() {
  if (!gPipePending.load()) return gPipeCompiled != nullptr;
  gPipePending.store(false);

  LiteRtApi api;
  if (!loadApi(api)) {
    LOGE("S1：LiteRT 库加载失败");
    return false;
  }

  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLContext ctx = eglGetCurrentContext();
  if (dpy == EGL_NO_DISPLAY || ctx == EGL_NO_CONTEXT) {
    LOGE("S1：当前线程没有 EGL 上下文，跳过");
    return false;
  }

  LiteRtEnvOptionAbi envOpts[2] = {};
  envOpts[0].tag = 6;
  envOpts[0].value.value.ptr = reinterpret_cast<void*>(dpy);
  envOpts[1].tag = 7;
  envOpts[1].value.value.ptr = reinterpret_cast<void*>(ctx);
  if (api.createEnvironment(2, envOpts, &gPipeEnv) != kLiteRtSuccess) {
    LOGE("S1：环境创建失败");
    return false;
  }
  bool interop = false;
  api.supportsClGlInterop(gPipeEnv, &interop);

  LiteRtOptions options = nullptr;
  api.createOptions(&options);
  api.setHwAccelerators(options, kLiteRtHwAccelGpu);
  LiteRtModel model = nullptr;
  api.createModelFromBuffer(gPipeEnv, gPipeModel.data(), gPipeModel.size(), &model);
  if (api.createCompiledModel(gPipeEnv, model, options, &gPipeCompiled) != kLiteRtSuccess) {
    LOGE("S1：模型编译失败");
    return false;
  }
  api.destroyModel(model);
  api.destroyOptions(options);
  bool fully = false;
  api.isNonCpuFullyAccelerated(gPipeCompiled, &fully);

  LiteRtTensorBufferRequirements inReqs = nullptr, outReqs = nullptr;
  if (api.getInputBufferRequirements(gPipeCompiled, 0, 0, &inReqs) != kLiteRtSuccess ||
      api.getOutputBufferRequirements(gPipeCompiled, 0, 0, &outReqs) != kLiteRtSuccess) {
    LOGE("S1：取缓冲需求失败");
    return false;
  }
  size_t inBytes = 0, outBytes = 0;
  api.getRequirementsBufferSize(inReqs, &inBytes);
  api.getRequirementsBufferSize(outReqs, &outBytes);

  LiteRtSignature sig = nullptr;
  LiteRtTensor inTensor = nullptr, outTensor = nullptr;
  LiteRtRankedTensorTypeAbi inType{}, outType{};
  LiteRtModel model2 = nullptr;
  api.createModelFromBuffer(gPipeEnv, gPipeModel.data(), gPipeModel.size(), &model2);
  api.getModelSignature(model2, 0, &sig);
  api.getSignatureInputTensor(sig, 0, &inTensor);
  api.getRankedTensorType(inTensor, &inType);
  api.getSignatureOutputTensor(sig, 0, &outTensor);
  api.getRankedTensorType(outTensor, &outType);
  api.destroyModel(model2);

  glGenBuffers(1, &gPipeInBo);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, gPipeInBo);
  glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(inBytes), nullptr, GL_DYNAMIC_DRAW);
  glGenBuffers(1, &gPipeOutBo);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, gPipeOutBo);
  glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(outBytes), nullptr, GL_DYNAMIC_DRAW);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

  if (api.createTensorBufferFromGlBuffer(gPipeEnv, &inType, GL_SHADER_STORAGE_BUFFER, gPipeInBo, inBytes, 0,
                                         nullptr, &gPipeIn) != kLiteRtSuccess ||
      api.createTensorBufferFromGlBuffer(gPipeEnv, &outType, GL_SHADER_STORAGE_BUFFER, gPipeOutBo, outBytes, 0,
                                         nullptr, &gPipeOut) != kLiteRtSuccess) {
    LOGE("S1：GL 缓冲绑定失败（interop=%d）", interop ? 1 : 0);
    return false;
  }
  LOGI("S1 就绪：interop=%d 全速加速=%d 输入 %zu B 输出 %zu B（渲染线程上下文）", interop ? 1 : 0, fully ? 1 : 0,
       inBytes, outBytes);
  return true;
}

// 渲染线程每 N 帧调一次：跑一次推理并打耗时（暂不接画面，输入是空缓冲）。
extern "C" void depthGlPipeTick() {
  static LiteRtApi api;
  static bool apiLoaded = false;
  if (!apiLoaded) {
    if (!loadApi(api)) return;
    apiLoaded = true;
  }
  if (gPipeCompiled == nullptr || gPipeIn == nullptr || gPipeOut == nullptr) return;
  const auto t0 = std::chrono::steady_clock::now();
  LiteRtTensorBuffer ins[1] = {gPipeIn};
  LiteRtTensorBuffer outs[1] = {gPipeOut};
  const int st = api.run(gPipeCompiled, 0, 1, ins, 1, outs);
  const auto t1 = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  const int n = gPipeFrames.fetch_add(1) + 1;
  if (n % 20 == 0) {
    LOGI("S1 计时：第 %d 次 %.1f ms（返回 %d）", n, ms, st);
  }
}


extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeDepthGlWarmup(JNIEnv* env, jobject /*thiz*/, jbyteArray modelBytes) {
  if (modelBytes == nullptr) return;
  const jsize len = env->GetArrayLength(modelBytes);
  std::vector<uint8_t> tmp(static_cast<size_t>(len));
  env->GetByteArrayRegion(modelBytes, 0, len, reinterpret_cast<jbyte*>(tmp.data()));
  depthGlPipePrepare(tmp.data(), tmp.size());
  LOGI("S1：模型已交给渲染线程（%d B）", (int) len);
}

// ============================================================================
// S1b：推理改用独立线程 + 与渲染共享的 EGL 上下文。
//
// 为什么不是"就在渲染上下文里跑"：实测同步跑一次 69.3 ms，比独立跑（28 ms）慢一倍多，
// 因为和画面抢同一块显卡（2026-11-30 18:28）。共享上下文的意义是：缓冲对象两边都能看见，
// 但提交推理在另一条线程，不阻塞交帧。
// ============================================================================
namespace {

std::atomic<bool> gSharedStartRequested{false};
std::atomic<bool> gSharedReady{false};
std::atomic<int> gFramePending{0};   // 渲染线程置，推理线程消费：有新画面才算一次
std::atomic<int> gOutSeq{0};         // 推理线程每出一帧结果 +1（渲染侧据此决定是否读回）
constexpr int kPipeInW = 256;   // 模型输入/输出宽（256 档为方形）
constexpr int kPipeInH = 256;
std::atomic<float> gPipeSpanLo{0.f};   // 模型输出 2% 分位
std::atomic<float> gPipeSpanHi{1.f};   // 模型输出 98% 分位
std::atomic<int> gSharedFrames{0};

/* 前置声明：定义在文件末尾（S2/S3 那一节），这里先用 */
extern "C" void depthGlPipeBuffers(unsigned int* inBo, unsigned int* outBo);
extern "C" void depthGlPipeSetSpan(float lo, float hi);

void sharedInferLoop(EGLDisplay dpy, EGLContext ctx, EGLSurface surf) {
  if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
    LOGE("S1b：推理线程 makeCurrent 失败");
    return;
  }
  LiteRtApi api;
  if (!loadApi(api)) {
    LOGE("S1b：LiteRT 库加载失败");
    return;
  }
  LiteRtEnvOptionAbi envOpts[2] = {};
  envOpts[0].tag = 6;
  envOpts[0].value.value.ptr = reinterpret_cast<void*>(dpy);
  envOpts[1].tag = 7;
  envOpts[1].value.value.ptr = reinterpret_cast<void*>(ctx);
  LiteRtEnvironment env = nullptr;
  if (api.createEnvironment(2, envOpts, &env) != kLiteRtSuccess) {
    LOGE("S1b：环境创建失败");
    return;
  }
  bool interop = false;
  api.supportsClGlInterop(env, &interop);

  LiteRtOptions options = nullptr;
  api.createOptions(&options);
  api.setHwAccelerators(options, kLiteRtHwAccelGpu);
  LiteRtModel model = nullptr;
  if (api.createModelFromBuffer(env, gPipeModel.data(), gPipeModel.size(), &model) != kLiteRtSuccess) {
    LOGE("S1b：模型加载失败");
    return;
  }
  LiteRtCompiledModel compiled = nullptr;
  if (api.createCompiledModel(env, model, options, &compiled) != kLiteRtSuccess) {
    LOGE("S1b：模型编译失败");
    return;
  }
  bool fully = false;
  api.isNonCpuFullyAccelerated(compiled, &fully);

  LiteRtTensorBufferRequirements inReqs = nullptr, outReqs = nullptr;
  api.getInputBufferRequirements(compiled, 0, 0, &inReqs);
  api.getOutputBufferRequirements(compiled, 0, 0, &outReqs);
  size_t inBytes = 0, outBytes = 0;
  api.getRequirementsBufferSize(inReqs, &inBytes);
  api.getRequirementsBufferSize(outReqs, &outBytes);

  LiteRtSignature sig = nullptr;
  LiteRtTensor inTensor = nullptr, outTensor = nullptr;
  LiteRtRankedTensorTypeAbi inType{}, outType{};
  api.getModelSignature(model, 0, &sig);
  api.getSignatureInputTensor(sig, 0, &inTensor);
  api.getRankedTensorType(inTensor, &inType);
  api.getSignatureOutputTensor(sig, 0, &outTensor);
  api.getRankedTensorType(outTensor, &outType);

  /* S2/S3：直接用渲染线程建好的两块 SSBO（共享上下文可见），不再自己新建 */
  GLuint inBo = 0, outBo = 0;
  for (int i = 0; i < 150 && (inBo == 0 || outBo == 0); i++) {
    depthGlPipeBuffers(&inBo, &outBo);
    if (inBo == 0 || outBo == 0) std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  if (inBo == 0 || outBo == 0) {
    LOGE("S1b：渲染侧 SSBO 还没建好，放弃");
    return;
  }

  LiteRtTensorBuffer inBuf = nullptr, outBuf = nullptr;
  if (api.createTensorBufferFromGlBuffer(env, &inType, GL_SHADER_STORAGE_BUFFER, inBo, inBytes, 0, nullptr, &inBuf) !=
          kLiteRtSuccess ||
      api.createTensorBufferFromGlBuffer(env, &outType, GL_SHADER_STORAGE_BUFFER, outBo, outBytes, 0, nullptr,
                                         &outBuf) != kLiteRtSuccess) {
    LOGE("S1b：GL 缓冲绑定失败（interop=%d）", interop ? 1 : 0);
    return;
  }
  LOGI("S1b 就绪：interop=%d 全速加速=%d 输入 %zu B 输出 %zu B（独立线程 + 共享上下文）", interop ? 1 : 0,
       fully ? 1 : 0, inBytes, outBytes);
  gSharedReady.store(true);

  /* 输出值域统计：模型给的是未拉伸的原始值（实测只落在 0.05~0.10），
   * 直接显示几乎全黑，所以要按 2%/98% 分位拉满（与老路 DepthEngine 的处理一致）。 */
  std::vector<float> outHost((size_t) (kPipeInW * kPipeInH));

  LiteRtTensorBuffer ins[1] = {inBuf};
  LiteRtTensorBuffer outs[1] = {outBuf};
  double sum = 0.0;
  for (;;) {
    /* S4：等"有新画面"再算 —— 与画面同频比盲跑更省显存，也更贴近实际需要 */
    if (gFramePending.exchange(0) == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      continue;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const int st = api.run(compiled, 0, 1, ins, 1, outs);
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    sum += ms;
    const int n = gSharedFrames.fetch_add(1) + 1;
    gOutSeq.fetch_add(1);
    if (n % 20 == 0) {
      LOGI("S1b 计时：第 %d 次 本次 %.1f ms 最近 20 次均值 %.1f ms（返回 %d）", n, ms, sum / 20.0, st);
      sum = 0.0;
      /* 每 20 次刷新一次值域（2%/98% 分位） */
      if (outHost.size() == (size_t) (kPipeInW * kPipeInH)) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, outBo);
        if (void* map = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0,
                                         (GLsizeiptr) (outHost.size() * sizeof(float)), GL_MAP_READ_BIT)) {
          memcpy(outHost.data(), map, outHost.size() * sizeof(float));
          glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        constexpr int kBuckets = 512;
        int hist[kBuckets] = {0};
        int counted = 0;
        for (float v : outHost) {
          if (!(v >= 0.f) || v > 1.f) continue;   // 非有限值/越界不计
          int b = (int) (v * (kBuckets - 1));
          if (b < 0) b = 0;
          if (b >= kBuckets) b = kBuckets - 1;
          hist[b]++;
          counted++;
        }
        if (counted > 1000) {
          const int loN = counted * 2 / 100;
          const int hiN = counted * 98 / 100;
          int acc = 0, loBucket = 0, hiBucket = kBuckets - 1;
          for (int b = 0; b < kBuckets; b++) { acc += hist[b]; if (acc >= loN) { loBucket = b; break; } }
          acc = 0;
          for (int b = 0; b < kBuckets; b++) { acc += hist[b]; if (acc >= hiN) { hiBucket = b; break; } }
          float lo = (float) loBucket / (kBuckets - 1);
          float hi = (float) hiBucket / (kBuckets - 1);
          if (hi - lo < 0.02f) hi = lo + 0.02f;
          depthGlPipeSetSpan(lo, hi);
          /* 全幅分布：与写入时实际用的区间对账。
           * 之前写入方传的是写死的 0.05/0.10，只有老的那条函数读这里算出的分位 */
          {
            float fmn = 1e9f, fmx = -1e9f;
            double facc = 0;
            for (float v : outHost) {
              if (!(v >= 0.f) || v > 1.f) continue;
              if (v < fmn) fmn = v;
              if (v > fmx) fmx = v;
              facc += v;
            }
            const float fmean = counted > 0 ? (float) (facc / counted) : 0.f;
            LOGE("全幅分布：min=%.4f max=%.4f 均值=%.4f｜2%%分位=%.3f 98%%分位=%.3f（写入方当前传 0.050/0.100）",
                 fmn, fmx, fmean, lo, hi);
          }
        }
      }
      /* 探针：把输出 SSBO 的前 4096 个 float 读回来，确认模型真的写进了这块缓冲 */
      {
        /* 先等这一轮算完：跨上下文写 GL 缓冲，不等就读会读到旧值（全零） */
        glFinish();
        std::vector<float> probe(4096, 0.f);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, outBo);
        if (void* map = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0,
                                         (GLsizeiptr) (probe.size() * sizeof(float)), GL_MAP_READ_BIT)) {
          memcpy(probe.data(), map, probe.size() * sizeof(float));
          glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        float mn = 1e9f, mx = -1e9f, acc = 0.f;
        int nz = 0;
        for (float v : probe) {
          if (v < mn) mn = v;
          if (v > mx) mx = v;
          acc += v;
          if (v != 0.f) nz++;
        }
        LOGI("S1b 输出探针：min=%.4f max=%.4f 均值=%.4f 非零 %d/%zu 首个=%.4f", mn, mx, acc / (float) probe.size(), nz,
             probe.size(), probe[0]);
        /* 每第 3 次探针把整幅输出存成 PGM（512×288 灰度），用来区分
         * "数据本身有条带" 与 "显示环节加了条带"。路径固定，取回后在电脑上看。 */
        {
          static int dumpSeq = 0;
          if (++dumpSeq % 3 == 1) {
            std::vector<unsigned char> gray((size_t) (kPipeInW * kPipeInH));
            for (int i = 0; i < kPipeInW * kPipeInH; i++) {
              float v = (outHost[(size_t) i] - 0.05f) / 0.05f;
              v = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
              gray[(size_t) i] = (unsigned char) (v * 255.f + 0.5f);
            }
            if (FILE* f = fopen("/data/local/tmp/depth_out.pgm", "wb")) {
              fprintf(f, "P5\n%d %d\n255\n", kPipeInW, kPipeInH);
              fwrite(gray.data(), 1, gray.size(), f);
              fclose(f);
              LOGI("已存整幅模型输出 → /data/local/tmp/depth_out.pgm（第 %d 次）", dumpSeq);
            }
          }
        }
        /* 输入缓冲同样看一眼：画面到底有没有写进模型输入 */
        {
          std::vector<float> in(4096, 0.f);
          glBindBuffer(GL_SHADER_STORAGE_BUFFER, inBo);
          if (void* map = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0,
                                           (GLsizeiptr) (in.size() * sizeof(float)), GL_MAP_READ_BIT)) {
            memcpy(in.data(), map, in.size() * sizeof(float));
            glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
          }
          glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
          float imn = 1e9f, imx = -1e9f, iacc = 0.f;
          int inz = 0;
          for (float v : in) {
            if (v < imn) imn = v;
            if (v > imx) imx = v;
            iacc += v;
            if (v != 0.f) inz++;
          }
          LOGI("S1b 输入探针：min=%.4f max=%.4f 均值=%.4f 非零 %d/%zu", imn, imx, iacc / (float) in.size(), inz,
               in.size());
        }
      }
    }
  }
}

}  // namespace

// 渲染线程调用：用当前渲染上下文作为 share context，另起一条推理线程
extern "C" void depthGlPipeStartShared() {
  if (gSharedStartRequested.exchange(true)) return;
  if (gPipeModel.empty()) {
    LOGE("S1b：还没有模型");
    return;
  }
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLContext renderCtx = eglGetCurrentContext();
  if (dpy == EGL_NO_DISPLAY || renderCtx == EGL_NO_CONTEXT) {
    LOGE("S1b：当前线程没有 EGL 上下文");
    return;
  }
  const EGLint cfgAttrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
  EGLConfig config = nullptr;
  EGLint num = 0;
  if (!eglChooseConfig(dpy, cfgAttrs, &config, 1, &num) || num < 1) {
    LOGE("S1b：eglChooseConfig 失败");
    return;
  }
  const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  EGLContext sharedCtx = eglCreateContext(dpy, config, renderCtx, ctxAttrs);
  if (sharedCtx == EGL_NO_CONTEXT) {
    LOGE("S1b：共享上下文创建失败");
    return;
  }
  const EGLint pbAttrs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
  EGLSurface surf = eglCreatePbufferSurface(dpy, config, pbAttrs);
  if (surf == EGL_NO_SURFACE) {
    LOGE("S1b：pbuffer 创建失败");
    return;
  }
  std::thread(sharedInferLoop, dpy, sharedCtx, surf).detach();
  LOGI("S1b：推理线程已启动");
}

// ============================================================================
// S2/S3：画面直接写进模型输入（渲染线程 compute），深度结果直接写成纹理。
// 两者都在渲染上下文里跑 GL，模型推理在共享上下文的线程里跑；只交换两块 SSBO。
// 开关：depth_gl_pipe=2（默认 0，不动老路）。
// ============================================================================
namespace {

GLuint gPipeScaleProg = 0;
GLuint gPipeDepthProg = 0;
GLuint gPipeInSsbo = 0;
GLuint gPipeOutSsbo = 0;
GLuint gPipeDepthVao = 0;
GLuint gPipeDepthVbo = 0;
GLuint gPipeDepthFbo = 0;
bool gPipeGlReady = false;

const char* kScaleShader =
    "#version 310 es\n"
    "layout(local_size_x=16, local_size_y=16) in;\n"
    "uniform sampler2D uSrc;\n"
    "uniform ivec2 uInSize;\n"
    "layout(std430, binding=0) writeonly buffer Dst { float v[]; };\n"
    "void main(){\n"
    "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (p.x >= uInSize.x || p.y >= uInSize.y) return;\n"
    // 抓帧纹理第 0 行是画面底部（GL 惯例），模型要顶行在前，这里翻一次
    "  vec2 uv = vec2((float(p.x) + 0.5) / float(uInSize.x), 1.0 - (float(p.y) + 0.5) / float(uInSize.y));\n"
    "  vec3 c = textureLod(uSrc, uv, 0.0).rgb;\n"
    "  int i = (p.y * uInSize.x + p.x) * 3;\n"
    "  v[i] = c.r; v[i+1] = c.g; v[i+2] = c.b;\n"
    "}\n";

const char* kDepthQuadVs =
    "#version 310 es\n"
    "layout(location=0) in vec2 aPos;\n"
    "out vec2 vUv;\n"
    "void main(){ vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }\n";

/* 深度写纹理走"全屏四边形 + 片元着色器"，不用 compute 的 image 写入：
 * Adreno 上 rgba8 的读写图像不被支持，写了也编译不过（2026-11-30 实测报错
 * unsupported format on read/write image）。片元着色器读 SSBO 是通用路径。 */
const char* kDepthQuadFs =
    "#version 310 es\n"
    "precision highp float;\n"
    "in vec2 vUv;\n"
    "layout(std430, binding=0) readonly buffer Src { float d[]; };\n"
    "layout(std430, binding=1) readonly buffer Col { float c[]; };\n"
    "uniform int uInvert;\n"
    "uniform float uSpanLo;\n"
    "uniform float uSpanHi;\n"
    // 源（模型输出/画面缓冲）固定 512x288；目标画布尺寸由 uniform 给，不能写死
    "uniform int uDstW;\n"
    "uniform int uDstH;\n"
    "out vec4 fragColor;\n"
    "void main(){\n"
    // 目标纹理 v=0 是画面顶部；模型输出与输入画面都是"顶行在前"，所以这里不翻
    // 目标画布上这一像素的整数坐标
    "  int dx = int(clamp(vUv.x, 0.0, 0.9999) * float(uDstW));\n"
    "  int dy = int(clamp(vUv.y, 0.0, 0.9999) * float(uDstH));\n"
    // 映射回 512x288 的源坐标；目标第 0 行取源的最后一行（与上传的翻行一致）
    "  int sx = int(float(dx) * 512.0 / float(uDstW));\n"
    "  int sy = 287 - int(float(dy) * 288.0 / float(uDstH));\n"
    "  sx = clamp(sx, 0, 511);\n"
    "  sy = clamp(sy, 0, 287);\n"
    "  int i = sy * 512 + sx;\n"
    "  float raw = d[i];\n"
    "  float dep = clamp((raw - uSpanLo) / max(uSpanHi - uSpanLo, 0.02), 0.0, 1.0);\n"
    "  if (uInvert != 0) dep = 1.0 - dep;\n"
    // RGB = 这一帧的低分辨率画面（上采样做颜色引导要用），A = 深度
    "  fragColor = vec4(c[i * 3], c[i * 3 + 1], c[i * 3 + 2], dep);\n"
    "}\n";

GLuint compileCompute(const char* src) {
  GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
  glShaderSource(sh, 1, &src, nullptr);
  glCompileShader(sh);
  GLint ok = 0;
  glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
    LOGE("S2/S3 着色器编译失败：%s", log);
    glDeleteShader(sh);
    return 0;
  }
  GLuint prog = glCreateProgram();
  glAttachShader(prog, sh);
  glLinkProgram(prog);
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
    LOGE("S2/S3 着色器链接失败：%s", log);
    glDeleteProgram(prog);
    glDeleteShader(sh);
    return 0;
  }
  glDeleteShader(sh);
  return prog;
}

GLuint compileQuadProgram(const char* vsSrc, const char* fsSrc) {
  auto make = [](GLenum type, const char* src) -> GLuint {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      char log[512];
      glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
      LOGE("S3 着色器编译失败：%s", log);
      glDeleteShader(sh);
      return 0;
    }
    return sh;
  };
  GLuint vs = make(GL_VERTEX_SHADER, vsSrc);
  GLuint fs = make(GL_FRAGMENT_SHADER, fsSrc);
  if (vs == 0 || fs == 0) return 0;
  GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  GLint ok = 0;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  glDeleteShader(vs);
  glDeleteShader(fs);
  if (!ok) {
    char log[512];
    glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
    LOGE("S3 着色器链接失败：%s", log);
    glDeleteProgram(prog);
    return 0;
  }
  return prog;
}

}  // namespace

/** 渲染线程：建两个程序与两块 SSBO（与推理线程共享） */
extern "C" bool depthGlPipeGlEnsure() {
  if (gPipeGlReady) return true;
  gPipeScaleProg = compileCompute(kScaleShader);
  gPipeDepthProg = compileQuadProgram(kDepthQuadVs, kDepthQuadFs);
  if (gPipeDepthProg != 0) {
    glGenVertexArrays(1, &gPipeDepthVao);
    glGenBuffers(1, &gPipeDepthVbo);
    glBindVertexArray(gPipeDepthVao);
    glBindBuffer(GL_ARRAY_BUFFER, gPipeDepthVbo);
    const float quad[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindVertexArray(0);
    glGenFramebuffers(1, &gPipeDepthFbo);
  }
  if (gPipeScaleProg == 0 || gPipeDepthProg == 0) return false;
  glGenBuffers(1, &gPipeInSsbo);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, gPipeInSsbo);
  glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr) (kPipeInW * kPipeInH * 3 * sizeof(float)), nullptr,
               GL_DYNAMIC_DRAW);
  glGenBuffers(1, &gPipeOutSsbo);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, gPipeOutSsbo);
  glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr) (kPipeInW * kPipeInH * sizeof(float)), nullptr,
               GL_DYNAMIC_DRAW);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
  gPipeGlReady = true;
  LOGI("S2/S3：compute 程序与 SSBO 就绪（输入 %d B 输出 %d B）",
       (int) (kPipeInW * kPipeInH * 3 * sizeof(float)), (int) (kPipeInW * kPipeInH * sizeof(float)));
  return true;
}

/** 渲染线程：把这一帧画面（2D 纹理）缩放并写进模型输入 SSBO */
extern "C" void depthGlPipeScaleFrame(GLuint srcTex) {
  if (!gPipeGlReady || srcTex == 0) return;
  glUseProgram(gPipeScaleProg);
  glUniform2i(glGetUniformLocation(gPipeScaleProg, "uInSize"), kPipeInW, kPipeInH);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, srcTex);
  glUniform1i(glGetUniformLocation(gPipeScaleProg, "uSrc"), 0);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gPipeInSsbo);
  glDispatchCompute((kPipeInW + 15) / 16, (kPipeInH + 15) / 16, 1);
  glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
  glBindTexture(GL_TEXTURE_2D, 0);
  glUseProgram(0);
}

/** 渲染线程：把模型输出 SSBO 写成深度纹理（RGBA8，A 通道存深度） */
extern "C" void depthGlPipeDepthToTexture(GLuint dstTex, int dstW, int dstH, int invert) {
  if (!gPipeGlReady || dstTex == 0 || dstW <= 0 || dstH <= 0) return;
  if (gPipeDepthProg == 0 || gPipeDepthFbo == 0) return;
  GLint prevFbo = 0;
  GLint prevViewport[4] = {0, 0, 0, 0};
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
  glGetIntegerv(GL_VIEWPORT, prevViewport);
  glBindFramebuffer(GL_FRAMEBUFFER, gPipeDepthFbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dstTex, 0);
  glViewport(0, 0, dstW, dstH);
  /* 绘制会继承渲染循环里开着的状态，上传不会。裁剪框/混合/深度测试任一开着都会让
   * 只有部分区域被写进去，其余保留旧内容 —— 表现出来就是一条条的"。画完恢复。 */
  const GLboolean scissorOn = glIsEnabled(GL_SCISSOR_TEST);
  const GLboolean blendOn = glIsEnabled(GL_BLEND);
  const GLboolean depthOn = glIsEnabled(GL_DEPTH_TEST);
  const GLboolean cullOn = glIsEnabled(GL_CULL_FACE);
  if (scissorOn) glDisable(GL_SCISSOR_TEST);
  if (blendOn) glDisable(GL_BLEND);
  if (depthOn) glDisable(GL_DEPTH_TEST);
  if (cullOn) glDisable(GL_CULL_FACE);
  /* 这两项同样会"限制写入区域"：模板测试会挡掉一部分像素，颜色写掩码若被前面的 pass
   * 关掉部分通道，glClear 与绘制就只作用在一部分上，其余保留旧内容 → 表现为横条。
   * 渲染循环里 2026-10-09 已为同一原因显式清零过这几项，这里同样必须自己清。 */
  const GLboolean stencilOn = glIsEnabled(GL_STENCIL_TEST);
  GLboolean mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  if (stencilOn) glDisable(GL_STENCIL_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glUseProgram(gPipeDepthProg);
  glUniform1i(glGetUniformLocation(gPipeDepthProg, "uInvert"), invert);
  glUniform1f(glGetUniformLocation(gPipeDepthProg, "uSpanLo"), gPipeSpanLo.load());
  glUniform1f(glGetUniformLocation(gPipeDepthProg, "uSpanHi"), gPipeSpanHi.load());
  glUniform1i(glGetUniformLocation(gPipeDepthProg, "uDstW"), dstW);
  glUniform1i(glGetUniformLocation(gPipeDepthProg, "uDstH"), dstH);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gPipeOutSsbo);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gPipeInSsbo);
  /* 先清空：绘制若因任何状态只覆盖一部分，未覆盖处就不会残留旧内容叠在上面 */
  glClearColor(0.f, 0.f, 0.f, 0.f);
  glClear(GL_COLOR_BUFFER_BIT);
  glBindVertexArray(gPipeDepthVao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  if (depthOn) glEnable(GL_DEPTH_TEST);
  if (cullOn) glEnable(GL_CULL_FACE);
  if (blendOn) glEnable(GL_BLEND);
  if (scissorOn) glEnable(GL_SCISSOR_TEST);
  if (stencilOn) glEnable(GL_STENCIL_TEST);
  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint) prevFbo);
  glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
}

/** 供推理线程取两块 SSBO 的 id（跨上下文共享对象） */
extern "C" void depthGlPipeNotifyFrame() { gFramePending.store(1); }

/** 当前推理结果的序号；渲染侧比对它判断有没有新结果 */
extern "C" int depthGlPipeOutSeq() { return gOutSeq.load(); }

extern "C" void depthGlPipeBuffers(unsigned int* inBo, unsigned int* outBo) {
  if (inBo) *inBo = gPipeInSsbo;
  if (outBo) *outBo = gPipeOutSsbo;
}


namespace {
std::atomic<int> gPipeMode{0};
}

extern "C" void depthGlPipeSetSpan(float lo, float hi) {
  gPipeSpanLo.store(lo);
  gPipeSpanHi.store(hi);
}

extern "C" void depthGlPipeSetMode(int mode) { gPipeMode.store(mode); }
extern "C" int depthGlPipeMode() { return gPipeMode.load(); }

extern "C" JNIEXPORT void JNICALL
Java_com_xxxx_emby_1vr_vr_VrNative_nativeSetDepthGlPipe(JNIEnv* /*env*/, jobject /*thiz*/, jint mode) {
  depthGlPipeSetMode((int) mode);
}


// 渲染线程：把整张深度纹理读回来存成 PGM，用来数"到底有多少行有内容"
extern "C" void depthGlPipeDumpTexture(unsigned int tex, int w, int h) {
  if (tex == 0 || w <= 0 || h <= 0) return;
  static GLuint fbo = 0;
  if (fbo == 0) glGenFramebuffers(1, &fbo);
  GLint prev = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  glFinish();
  std::vector<unsigned char> px((size_t) w * h * 4, 0);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint) prev);
  int rowsWith = 0;
  for (int y = 0; y < h; y++) {
    bool any = false;
    for (int x = 0; x < w; x++) {
      if (px[(size_t)(y * w + x) * 4 + 3] != 0) { any = true; break; }
    }
    if (any) rowsWith++;
  }
  LOGI("纹理整幅：%dx%d 有内容行数=%d/%d", w, h, rowsWith, h);
  if (FILE* f = fopen("/sdcard/Android/data/com.xxxx.emby_vr/files/depth_tex.pgm", "wb")) {
    if (fprintf(f, "P5\n%d %d\n255\n", w, h) > 0) {
      for (int y = 0; y < h; y++) {
        std::vector<unsigned char> row((size_t) w);
        for (int x = 0; x < w; x++) row[(size_t) x] = px[(size_t)(y * w + x) * 4 + 3];
        fwrite(row.data(), 1, row.size(), f);
      }
    }
    fclose(f);
    LOGI("纹理整幅已存 → depth_tex.pgm");
  } else {
    LOGE("纹理整幅存图失败");
  }
}

// 渲染线程：深度纹理写完后读回中心一个像素，确认里面真的有深度值
extern "C" void depthGlPipeProbeDepthTexture(unsigned int tex, int w, int h) {
  if (tex == 0 || w <= 0 || h <= 0) return;
  static GLuint fbo = 0;
  if (fbo == 0) glGenFramebuffers(1, &fbo);
  GLint prev = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  unsigned char px[4] = {0, 0, 0, 0};
  glFinish();   // 等绘制真正写完，否则读到旧值
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(w / 2, h / 2, 1, 1, GL_RED, GL_UNSIGNED_BYTE, px);
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint) prev);
  LOGI("S3 纹理探针：中心像素 rgba=%d,%d,%d,%d（目标 %dx%d）", px[0], px[1], px[2], px[3], w, h);
}

// 渲染线程：把模型输出缓冲读回 CPU（512×288 float32）。
// 走这条路是为了复用老管道那段"打包 RGBA8 + 翻行 + glTexSubImage2D"的成熟逻辑，
// 先保证画面正确；显存直写以后再谈。
extern "C" int depthGlPipeReadOutput(float* dst, int maxCount) {
  if (dst == nullptr || maxCount <= 0 || gPipeOutSsbo == 0) return 0;
  const int want = kPipeInW * kPipeInH;
  const int n = want < maxCount ? want : maxCount;
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, gPipeOutSsbo);
  int got = 0;
  if (void* map = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr) (n * sizeof(float)), GL_MAP_READ_BIT)) {
    memcpy(dst, map, (size_t) n * sizeof(float));
    glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    got = n;
  }
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
  return got;
}

// ============================================================================
// 照 4XVR 的写法：用计算程序把原始深度归一化后直接写进单通道 R32F 图像。
// 4XVR 二进制里的原文（lib/arm64-v8a/libvr4p-oculus.so）：
//   layout(local_size_x=16, local_size_y=16) in;
//   layout(std430, binding=1) readonly buffer RawDepth { float depth[]; };
//   layout(binding=0,r32f) readonly uniform highp image2D previousDepth;
//   layout(binding=1,r32f) writeonly uniform highp image2D normalizedDepth;
//   ... result = clamp((v - normal.x)/span, 0, 1);
//       if (normal.z < 1.0) result = mix(imageLoad(previousDepth, ivec2(p)).r, result, normal.z);
//       imageStore(normalizedDepth, ivec2(p), vec4(result,0,0,1));
// 与"画四边形"相比，它不绑帧缓冲，因此不会出现同图既读又写的问题。
// ============================================================================
namespace {
const char* kNormShader =
    "#version 310 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "layout(local_size_x=16, local_size_y=16) in;\n"
    "layout(std430, binding=1) readonly buffer RawDepth { float depth[]; };\n"
    "layout(binding=0, r32f) readonly uniform highp image2D previousDepth;\n"
    "layout(binding=1, r32f) writeonly uniform highp image2D normalizedDepth;\n"
    "uniform vec4 uNormal;\n"   // x=下界 y=上界 z=平滑系数(1=不平滑) w=是否取反
    "uniform int uFirst;\n"     // 1 = 第一帧（不读上一帧）
    "uniform ivec2 uInSize;\n"
    "void main(){\n"
    "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (p.x >= uInSize.x || p.y >= uInSize.y) return;\n"
    "  float v = depth[p.y * uInSize.x + p.x];\n"
    "  float span = max(uNormal.y - uNormal.x, max(1e-6, abs(uNormal.x) * 1e-5));\n"
    "  float r = clamp((v - uNormal.x) / span, 0.0, 1.0);\n"
    "  if (uNormal.w > 0.5) r = 1.0 - r;\n"
    "  if (uNormal.z < 1.0 && uFirst == 0) r = mix(imageLoad(previousDepth, p).r, r, uNormal.z);\n"
    "  imageStore(normalizedDepth, p, vec4(r, 0.0, 0.0, 1.0));\n"
    "}\n";
GLuint gNormProg = 0;
}  // namespace

extern "C" bool depthGlPipeNormEnsure() {
  if (gNormProg != 0) return true;
  gNormProg = compileCompute(kNormShader);
  if (gNormProg == 0) {
    LOGE("归一化计算程序建不起来");
    return false;
  }
  LOGI("归一化计算程序就绪（照 4XVR：R32F 单通道直写）");
  return true;
}

/** 渲染线程：把原始深度归一化写进 dstTex（R32F）；prevTex 用于时间平滑，可传 0 */
extern "C" void depthGlPipeNormDepth(GLuint dstTex, GLuint prevTex, float lo, float hi, float smooth,
                                    int invert, int first) {
  static int calls = 0;
  if (++calls % 60 == 1) {
    LOGE("归一化：第 %d 次调用 tex=%u lo=%.3f hi=%.3f smooth=%.2f first=%d prog=%u", calls,
         (unsigned) dstTex, lo, hi, smooth, first, (unsigned) gNormProg);
  }
  if (dstTex == 0 || !depthGlPipeNormEnsure()) {
    static int fails = 0;
    if (++fails % 60 == 1) LOGE("归一化：第 %d 次失败（tex=%u，程序=%u）", fails, (unsigned) dstTex,
                                (unsigned) gNormProg);
    return;
  }
  glUseProgram(gNormProg);
  /* 上一帧的图与这一帧的目标必须是两张不同的图：同一张同时挂读取和写入单元，
   * 驱动视为冲突，结果不可控（实测表现为内容不更新、一闪一黑）。4XVR 也是双图轮换。 */
  static GLuint dummy = 0;
  if (dummy == 0) {
    glGenTextures(1, &dummy);
    glBindTexture(GL_TEXTURE_2D, dummy);
    /* 同一条限制：图像单元只能用不可变存储，兜底图也一样，否则绑定就报无效操作 */
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32F, 1, 1);
    const float zero = 0.f;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RED, GL_FLOAT, &zero);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
  }
  GLuint prev = (prevTex != 0 && prevTex != dstTex) ? prevTex : dummy;
  glBindImageTexture(0, prev, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32F);
  glBindImageTexture(1, dstTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gPipeOutSsbo);
  glUniform4f(glGetUniformLocation(gNormProg, "uNormal"), lo, hi, smooth, invert ? 1.f : 0.f);
  glUniform1i(glGetUniformLocation(gNormProg, "uFirst"), first);
  glUniform2i(glGetUniformLocation(gNormProg, "uInSize"), kPipeInW, kPipeInH);
  glDispatchCompute((kPipeInW + 15) / 16, (kPipeInH + 15) / 16, 1);
  glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
  glUseProgram(0);
}

// ============================================================================
// 诊断：把写进去的深度纹理读回来。
//
// 为什么不直接读那张 R32F：把浮点纹理当颜色附件要驱动支持，1899 实测不支持
//（整张图直接建失败，连读的机会都没有）。这里改成画一次 64×36 的八位图再读
// 像素 —— 八位颜色附件到处都支持，不写文件、不要权限，只出日志。
// ============================================================================
namespace {
const char* kProbeVs =
    "#version 300 es\n"
    "layout(location=0) in vec2 aPos;\n"
    "out vec2 vUv;\n"
    "void main(){ vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
const char* kProbeFs =
    "#version 300 es\n"
    "precision highp float;\n"
    "in vec2 vUv;\n"
    "uniform sampler2D uSrc;\n"
    "out vec4 o;\n"
    "void main(){ float d = texture(uSrc, vUv).r; o = vec4(d, d, d, 1.0); }\n";
constexpr int kProbeW = 64;
constexpr int kProbeH = 36;
GLuint gProbeProg = 0, gProbeFbo = 0, gProbeTex = 0, gProbeVao = 0, gProbeVbo = 0;
}  // namespace

extern "C" void depthGlPipeGetSpan(float* lo, float* hi) {
  if (lo) *lo = gPipeSpanLo.load();
  if (hi) *hi = gPipeSpanHi.load();
}

static bool probeEnsure() {
  if (gProbeProg != 0) return true;
  auto make = [](GLenum t, const char* src) -> GLuint {
    GLuint s = glCreateShader(t);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      char log[512];
      glGetShaderInfoLog(s, sizeof(log), nullptr, log);
      LOGE("读回诊断：着色器编译失败 %s", log);
      glDeleteShader(s);
      return 0;
    }
    return s;
  };
  GLuint vs = make(GL_VERTEX_SHADER, kProbeVs);
  GLuint fs = make(GL_FRAGMENT_SHADER, kProbeFs);
  if (vs == 0 || fs == 0) return false;
  gProbeProg = glCreateProgram();
  glAttachShader(gProbeProg, vs);
  glAttachShader(gProbeProg, fs);
  glLinkProgram(gProbeProg);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(gProbeProg, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetProgramInfoLog(gProbeProg, sizeof(log), nullptr, log);
    LOGE("读回诊断：链接失败 %s", log);
    return false;
  }
  glGenTextures(1, &gProbeTex);
  glBindTexture(GL_TEXTURE_2D, gProbeTex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kProbeW, kProbeH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_2D, 0);
  glGenFramebuffers(1, &gProbeFbo);
  glBindFramebuffer(GL_FRAMEBUFFER, gProbeFbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gProbeTex, 0);
  const GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (st != GL_FRAMEBUFFER_COMPLETE) {
    LOGE("读回诊断：FBO 不完整 0x%x", st);
    return false;
  }
  glGenVertexArrays(1, &gProbeVao);
  glGenBuffers(1, &gProbeVbo);
  glBindVertexArray(gProbeVao);
  glBindBuffer(GL_ARRAY_BUFFER, gProbeVbo);
  const float quad[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
  glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  return true;
}

/** 渲染线程：把刚写完的深度纹理缩小画一张八位图、读回像素，打印取值范围。 */
extern "C" void depthGlPipeProbeTexture(GLuint tex, const char* tag) {
  static int calls = 0;
  if (tex == 0 || !probeEnsure()) return;
  if (++calls % 60 != 1) return;
  GLint texW = 0, texH = 0;
  glBindTexture(GL_TEXTURE_2D, tex);
  glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &texW);
  glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &texH);
  glBindTexture(GL_TEXTURE_2D, 0);
  /* 先清掉此前累积的错误，才能保证后面读到的错误码确实来自这次读回 */
  while (glGetError() != GL_NO_ERROR) {
  }
  GLint prevFbo = 0;
  GLint prevVp[4] = {0, 0, 0, 0};
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
  glGetIntegerv(GL_VIEWPORT, prevVp);
  const GLboolean scissorOn = glIsEnabled(GL_SCISSOR_TEST);
  const GLboolean blendOn = glIsEnabled(GL_BLEND);
  const GLboolean depthOn = glIsEnabled(GL_DEPTH_TEST);
  const GLboolean stencilOn = glIsEnabled(GL_STENCIL_TEST);
  GLboolean mask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
  glGetBooleanv(GL_COLOR_WRITEMASK, mask);
  if (scissorOn) glDisable(GL_SCISSOR_TEST);
  if (blendOn) glDisable(GL_BLEND);
  if (depthOn) glDisable(GL_DEPTH_TEST);
  if (stencilOn) glDisable(GL_STENCIL_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glBindFramebuffer(GL_FRAMEBUFFER, gProbeFbo);
  glViewport(0, 0, kProbeW, kProbeH);
  glUseProgram(gProbeProg);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, tex);
  glUniform1i(glGetUniformLocation(gProbeProg, "uSrc"), 0);
  glBindVertexArray(gProbeVao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  unsigned char px[kProbeW * kProbeH * 4];
  memset(px, 0, sizeof(px));
  glReadPixels(0, 0, kProbeW, kProbeH, GL_RGBA, GL_UNSIGNED_BYTE, px);
  const GLenum err = glGetError();
  glBindVertexArray(0);
  glUseProgram(0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint) prevFbo);
  glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
  if (scissorOn) glEnable(GL_SCISSOR_TEST);
  if (blendOn) glEnable(GL_BLEND);
  if (depthOn) glEnable(GL_DEPTH_TEST);
  if (stencilOn) glEnable(GL_STENCIL_TEST);
  glColorMask(mask[0], mask[1], mask[2], mask[3]);
  int mn = 255, mx = 0, nz = 0;
  long sum = 0;
  for (int i = 0; i < kProbeW * kProbeH; i++) {
    const int v = px[i * 4];
    if (v < mn) mn = v;
    if (v > mx) mx = v;
    if (v != 0) nz++;
    sum += v;
  }
  float slo = 0.f, shi = 0.f;
  depthGlPipeGetSpan(&slo, &shi);
  LOGE("读回诊断[%s] 第 %d 次：纹理 %u 实际 %dx%d｜读回 64x36 min=%d max=%d 均值=%.1f 非零 %d/%d err=0x%x｜分位 lo=%.3f hi=%.3f",
       tag, calls, (unsigned) tex, texW, texH, mn, mx, sum / (float) (kProbeW * kProbeH), nz,
       kProbeW * kProbeH, err, slo, shi);
}
