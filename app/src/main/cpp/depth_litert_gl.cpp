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
static_assert(sizeof(LiteRtLayoutAbi) == 68, "LiteRtLayout ABI mismatch");
static_assert(sizeof(LiteRtRankedTensorTypeAbi) == 72, "LiteRtRankedTensorType ABI mismatch");

struct LiteRtApi {
  void* handle = nullptr;

  LiteRtStatus (*createEnvironment)(int num_options, const void* options, LiteRtEnvironment* env) = nullptr;
  void (*destroyEnvironment)(LiteRtEnvironment env) = nullptr;
  LiteRtStatus (*supportsClGlInterop)(LiteRtEnvironment env, bool* supported) = nullptr;
  LiteRtStatus (*createOptions)(LiteRtOptions* options) = nullptr;
  void (*destroyOptions)(LiteRtOptions options) = nullptr;
  LiteRtStatus (*setHwAccelerators)(LiteRtOptions options, int accelerators) = nullptr;
  LiteRtStatus (*createGpuOptions)(LiteRtGpuOptions* gpu) = nullptr;
  void (*destroyGpuOptions)(LiteRtGpuOptions gpu) = nullptr;
  LiteRtStatus (*setGpuBackend)(LiteRtGpuOptions gpu, int backend) = nullptr;
  LiteRtStatus (*getOpaqueGpuData)(LiteRtGpuOptions gpu, const char** identifier, void** payload,
                                   void (**deleter)(void*)) = nullptr;
  LiteRtStatus (*createOpaqueOptions)(const char* identifier, void* payload, void (*destructor)(void*),
                                      LiteRtOpaqueOptions* options) = nullptr;
  LiteRtStatus (*addOpaqueOptions)(LiteRtOptions options, LiteRtOpaqueOptions opaque) = nullptr;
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
  LiteRtStatus (*getInputBufferRequirements)(LiteRtEnvironment env, LiteRtCompiledModel compiled, LiteRtParamIndex index,
                                             LiteRtTensorBufferRequirements* reqs) = nullptr;
  LiteRtStatus (*getOutputBufferRequirements)(LiteRtEnvironment env, LiteRtCompiledModel compiled, LiteRtParamIndex index,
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
  ok &= bind(api.handle, api.createGpuOptions, "LrtCreateGpuOptions");
  ok &= bind(api.handle, api.destroyGpuOptions, "LrtDestroyGpuOptions");
  ok &= bind(api.handle, api.setGpuBackend, "LrtSetGpuOptionsGpuBackend");
  ok &= bind(api.handle, api.getOpaqueGpuData, "LrtGetOpaqueGpuOptionsData");
  ok &= bind(api.handle, api.createOpaqueOptions, "LiteRtCreateOpaqueOptions");
  ok &= bind(api.handle, api.addOpaqueOptions, "LiteRtAddOpaqueOptions");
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
    if (api.createEnvironment(0, nullptr, &lrtEnv) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "环境创建失败");
      break;
    }
    bool interop = false;
    api.supportsClGlInterop(lrtEnv, &interop);

    if (api.createOptions(&options) != kLiteRtSuccess) {
      snprintf(out, sizeof(out), "选项创建失败");
      break;
    }
    const int stHw = api.setHwAccelerators(options, kLiteRtHwAccelGpu);
    // 指定 OpenCL 后端：只有它在 Adreno 上能与 OpenGL 共享缓冲；默认 Automatic 可能选到别家，
    // 那时 GL 缓冲根本交不进去（4XVR 的库字符串里同样挂了 gpu_options）。
    LiteRtGpuOptions gpuOpts = nullptr;
    int stGpuCreate = -1, stGpuBackend = -1, stOpaqueCreate = -1, stOpaqueAdd = -1;
    if (api.createGpuOptions != nullptr) {
      stGpuCreate = api.createGpuOptions(&gpuOpts);
      if (stGpuCreate == kLiteRtSuccess && gpuOpts != nullptr) {
        stGpuBackend = api.setGpuBackend(gpuOpts, 1 /* OpenCL */);
        const char* identifier = nullptr;
        void* payload = nullptr;
        void (*deleter)(void*) = nullptr;
        const int stData = api.getOpaqueGpuData(gpuOpts, &identifier, &payload, &deleter);
        if (stData == kLiteRtSuccess && identifier != nullptr) {
          LiteRtOpaqueOptions opaque = nullptr;
          stOpaqueCreate = api.createOpaqueOptions(identifier, payload, deleter, &opaque);
          if (stOpaqueCreate == kLiteRtSuccess && opaque != nullptr) {
            stOpaqueAdd = api.addOpaqueOptions(options, opaque);
          }
        }
        LOGI("GPU 选项：create=%d backend=%d opaque=%d/%d", stGpuCreate, stGpuBackend, stOpaqueCreate, stOpaqueAdd);
      }
    } else {
      LOGI("GPU 选项：库里没有 LrtCreateGpuOptions");
    }
    LOGI("环境：interop=%d hwAccel=%d", interop ? 1 : 0, stHw);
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
    const int stInReq = api.getInputBufferRequirements(lrtEnv, compiled, 0, &inReqs);
    const int stOutReq = api.getOutputBufferRequirements(lrtEnv, compiled, 0, &outReqs);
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
  if (inBo != 0) glDeleteBuffers(1, &inBo);
  if (outBo != 0) glDeleteBuffers(1, &outBo);
  egl.destroy();

  gLastResult = out;
  LOGI("%s", out);
  return env->NewStringUTF(out);
}
