package com.xxxx.emby_vr

import android.app.Activity
import android.os.Bundle
import android.util.Log
import com.xxxx.emby_vr.vr.VrNative
import com.xxxx.emby_vr.vr.VrTuning

/**
 * 显卡缓冲推理自检（独立进程 `:depthtest`）。
 *
 * 为什么必须独立进程：自检要在进程内另建一套 EGL 上下文交给 LiteRT，会与正在播放的
 * 渲染线程抢同一块显卡；实测在主进程里跑，自检结束数秒后渲染线程 SIGSEGV
 * （2026-11-30 三次，render thread / GC 线程）。放独立进程后最坏只崩测试进程。
 *
 * 触发：adb shell am start -n com.xxxx.emby_vr/.DepthSelfTestActivity
 * 模型：vr-tuning.txt 的 `depth_gl_model`（逗号分隔可写多个）；留空则跑三份默认候选：
 *       512 普通 / 512 gl（4XVR 的同名变体）/ 256。
 * 结果：logcat 里 tag `B0BEmbyVR-GLDepth`，形如「自检[文件名]：20 次 平均 X ms …」。
 */
class DepthSelfTestActivity : Activity() {

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        VrTuning.applyStartup(this)

        val picked = VrTuning.depthGlModel.split(',')
            .map { it.trim() }
            .filter { it.isNotEmpty() }
        val models = if (picked.isNotEmpty()) picked else listOf(
            "zipdepth_512x288_fp16.tflite",
            "zipdepth_512x288_gl_fp16.tflite",
            "zipdepth_256x256_fp16.tflite",
        )

        Thread({
            for (model in models) {
                val text = try {
                    val bytes = assets.open("models/$model").use { it.readBytes() }
                    VrNative.nativeDepthGlSelfTest(bytes, 20)
                } catch (t: Throwable) {
                    "自检异常：${t.message}"
                }
                Log.i("B0BEmbyVR-GLDepth", "自检[$model]：$text")
            }
            runOnUiThread { finish() }
        }, "b0b-depth-selftest-proc").start()
    }
}
