package com.xxxx.emby_vr.vr

import android.util.Log

/**
 * OpenXR 原生层的 Kotlin 入口。
 *
 * 2026-10-05 起：VR 影院模式（PICO 的 VR 模式）必须自己接 VR 运行时，
 * 走官方 OpenXR（Khronos loader；PICO OS ≥ 5.9 支持，本机 5.13.7）。
 *
 * 现在只有探针函数，用来证明「云端 CI 能编原生代码 + 官方 loader 能链上」；
 * 真正的会话循环（立体渲染、手柄输入）随后加在 native 侧。
 */
object VrNative {

    private const val TAG = "B0BEmbyVR"

    /** 原生库是否加载成功（加载失败不崩：应用按 2D 面板模式继续跑） */
    val loaded: Boolean = try {
        System.loadLibrary("b0bvr")
        true
    } catch (t: Throwable) {
        Log.e(TAG, "原生库加载失败：${t.message}")
        false
    }

    private external fun nativeProbe(): String

    /**
     * 显卡缓冲零拷贝推理自检（POC）：把 .tflite 交给原生侧，用 GL SSBO 当输入/输出，
     * 跑次计时并返回描述。返回前不会碰渲染线程；失败只打日志，不影响播放。
     */
    external fun nativeDepthGlSelfTest(modelBytes: ByteArray, iterations: Int): String

    /** S1：把模型交给渲染线程，在渲染自己的显卡上下文里建常驻推理环境（不另起上下文） */
    external fun nativeDepthGlWarmup(modelBytes: ByteArray)

    /** 深度管线开关：0=老路 1=仅建环境 2=画面与深度都留在显卡（S2/S3） */
    external fun nativeSetDepthGlPipe(mode: Int)

    private external fun nativeStartVr(activity: android.app.Activity): Boolean

    private external fun nativeStopVr()

    private external fun nativeSetPanelActive(active: Boolean)

    /**
     * 杜比还原总开关（1=跳过还原，用于量还原本身的开销）。
     * 走内核里的 libplacebo，不插滤镜，所以不带来额外开销。
     */
    private external fun nativeSetDoviSkip(on: Int)

    /** 由渲染层做杜比还原（1=开，内核同时跳过）。 */
    private external fun nativeSetDvRendererReshape(on: Int)

    /** 杜比参数文件路径（内核写、渲染层读）。 */
    private external fun nativeSetDoviParamPath(path: String)

    /** 杜比还原开关的外部入口（1=跳过还原，仅供测量）。 */
    fun setDoviSkip(on: Boolean) = runCatching { nativeSetDoviSkip(if (on) 1 else 0) }

    /** 由渲染层做杜比还原（内核会同时跳过还原）。 */
    fun setDvRendererReshape(on: Boolean) = runCatching { nativeSetDvRendererReshape(if (on) 1 else 0) }

    /**
     * 本次播放是否是杜比 P5（2026-11-16 父亲定：非 P5 一律不许走新路径）。
     *
     * 起播时置 false，自管解码真的解出 RPU 之后再置 true —— 判据必须来自码流，
     * 不能看参数文件在不在（换片时旧文件会残留，普通片就会被套上杜比参数）。
     */
    private external fun nativeSetDoviStreamActive(on: Int)

    fun setDoviStreamActive(on: Boolean) = runCatching { nativeSetDoviStreamActive(if (on) 1 else 0) }

    /** P5 亮度曲线三项（调参 dovi_white / dovi_knee / dovi_gamma），改文件即生效 */
    fun setDoviTuning(white: Float, knee: Float, gamma: Float) =
        runCatching { nativeSetDoviTuning(white, knee, gamma) }
    private external fun nativeSetDoviTuning(white: Float, knee: Float, gamma: Float)

    /** HDR10 走自管解码：颜色（PQ→线性→压亮度→BT.2020→709）由渲染层做 */
    fun setHdr10StreamActive(on: Boolean) = runCatching { nativeSetHdr10StreamActive(if (on) 1 else 0) }

    /** HDR10 高光压缩两个可调项（调参 hdr10_knee / hdr10_peak），改文件即生效 */
    /** 跳转后抽干 Surface 队列里的积压帧（否则解码器 release 阻塞、画面停住） */
    fun drainVideoFrames(n: Int = 4) = runCatching { nativeDrainVideoFrames(n) }
    private external fun nativeDrainVideoFrames(n: Int)

    fun setHdr10Tuning(knee: Float, peak: Float, exposure: Float, gamma: Float) =
        runCatching { nativeSetHdr10Tuning(knee, peak, exposure, gamma) }
    private external fun nativeSetHdr10Tuning(knee: Float, peak: Float, exposure: Float, gamma: Float)

    private external fun nativeSetHdr10StreamActive(on: Int)

    /** 画面直出（定位用）：跳过全部颜色处理与输出转换，直接吐取样值。 */
    private external fun nativeSetRawVideo(on: Int)

    private external fun nativeSetDumpRaw(on: Int)

    fun setRawVideo(on: Boolean) = runCatching { nativeSetRawVideo(if (on) 1 else 0) }

    /** 取样导出：视频层画完回读一次网格写日志（调参 dump_raw=1，全进程只做一次） */
    fun setDumpRaw(on: Boolean) = runCatching { nativeSetDumpRaw(if (on) 1 else 0) }

    fun setDoviParamPath(path: String) = runCatching { nativeSetDoviParamPath(path) }

    /**
     * 把一帧的杜比参数直接交给渲染层（2026-11-21）。
     *
     * 为什么不走文件：参数按场景变，写盘再按 mtime 重读，写入时刻与**显示**时刻差好几帧
     * （显示侧有 187ms 环形缓冲），场景切换那一瞬就会"新画面用旧参数"，颜色跳一下。
     * 直传后渲染层按"当前显示帧的时间"取参数，参数与帧天然对齐。
     *
     * @param gen       管线代次：原生只接受不小于当前代次的推送，旧线程晚到的推送会被丢弃
     * @param ptsNs     这一帧的片源时间（纳秒，与 SurfaceTexture.getTimestamp 同单位）
     * @param segments  分段数（P5 固定 9）
     * @param channels  通道数（P5 固定 3）
     * @param data      参数（segments × channels × 33 个 float）
     */
    fun pushDoviParams(gen: Long, ptsNs: Long, segments: Int, channels: Int, data: FloatArray) =
        runCatching { nativePushDoviParams(gen, ptsNs, segments, channels, data) }
            /* JNI 调用不许静默失败：符号缺失、签名不匹配都必须留痕（2026-11-21 踩过） */
            .onFailure { android.util.Log.e("VrNative", "推送杜比参数失败：" + it.javaClass.simpleName + ": " + it.message) }

    /**
     * 当前显示的这一帧是否已经取到杜比参数。
     *
     * 收黑幕与放声音共用这一个判据（父亲 2026-11-21 定的口径）：
     * 第一眼看到的必须是正确颜色，而不是"稍后自己变对"。
     */
    /**
     * 保持当前参数：跳转认领后置 true、放行/中止置 false。
     *
     * 保持期内渲染层**根本不取参**，直接沿用 g_doviFlat 当前值 ——
     * 屏幕上是上一帧，颜色自然不变（2026-11-21 定案，取代"冻结+最后一套"的组合）。
     */
    fun setDoviHold(on: Boolean) = runCatching { nativeSetDoviHold(if (on) 1 else 0) }

    private external fun nativeSetDoviHold(on: Int)

    /** 本帧用的是否"时间接近的新鲜参数"（收黑幕、解除保持用这一问） */
    fun doviFreshReady(): Boolean =
        runCatching { nativeDoviFreshReady() }.getOrDefault(false)

    private external fun nativeDoviFreshReady(): Boolean

    /** 换片/停播时全清（表、文件标记、最后一套、就绪、保持） */
    fun resetDoviAll() = runCatching { nativeResetDoviAll() }

    private external fun nativeResetDoviAll()

    fun doviParamsReady(): Boolean =
        runCatching { nativeDoviParamsReady() }.getOrDefault(false)

    private external fun nativeDoviParamsReady(): Boolean

    /** 清空参数表（新管线起播前调用）：旧代的参数绝不能落到新管线头上 */
    fun resetDoviParams(gen: Long) = runCatching { nativeResetDoviParams(gen) }
        .onFailure { android.util.Log.e("VrNative", "清空参数表失败：" + it.javaClass.simpleName + ": " + it.message) }
        .getOrDefault(false)

    private external fun nativePushDoviParams(
        gen: Long,
        ptsNs: Long,
        segments: Int,
        channels: Int,
        data: FloatArray,
    )

    private external fun nativeResetDoviParams(gen: Long): Boolean

    /** 运行时可调参数（key 见 VrTuning.KEY_*） */
    private external fun nativeSetTuning(key: Int, value: Float)

    /*
     * 实时 2D→3D 的深度链路（2026-11-01）：原生抓帧 → [DepthEngine] 推理 → 回传。
     * 这三个方法只给 DepthEngine 用，外面别直接调。
     */
    private external fun nativeSetDepthSink(sink: Any?)

    private external fun nativeSetDepthInputSize(w: Int, h: Int)

    private external fun nativePushDepth(data: ByteArray, w: Int, h: Int, seq: Long)
    private external fun nativePushDepthF32(data: FloatArray, w: Int, h: Int, seq: Long, precision: Int)

    private external fun nativeNotifySeek()

    internal fun setDepthSink(sink: Any?) {
        try {
            if (loaded) nativeSetDepthSink(sink)
        } catch (t: Throwable) {
            Log.e(TAG, "挂深度回调失败：${t.message}")
        }
    }

    internal fun setDepthInputSize(w: Int, h: Int) {
        try {
            if (loaded) nativeSetDepthInputSize(w, h)
        } catch (t: Throwable) {
            Log.e(TAG, "设置深度输入尺寸失败：${t.message}")
        }
    }

    /** 浮点/半浮点深度（0..1）；precision：1 = 16 位来源，2 = 32 位浮点 */
    internal fun pushDepthF32(data: FloatArray, w: Int, h: Int, seq: Long, precision: Int) {
        try {
            if (loaded) nativePushDepthF32(data, w, h, seq, precision)
        } catch (t: Throwable) {
            Log.e(TAG, "回传浮点深度失败：${t.message}")
        }
    }

    internal fun pushDepth(data: ByteArray, w: Int, h: Int, seq: Long) {
        try {
            if (loaded) nativePushDepth(data, w, h, seq)
        } catch (t: Throwable) {
            Log.e(TAG, "回传深度失败：${t.message}")
        }
    }

    /**
     * 跳转 / 换片：让原生清空画面环形缓冲。
     *
     * 不清的话，环形缓冲里还留着跳转前的画面，按延迟一帧帧往外吐，屏幕上会先闪回
     * 一两帧旧位置，且那几帧的深度对不上新画面。
     */
    internal fun notifySeek() {
        try {
            if (loaded) nativeNotifySeek()
        } catch (t: Throwable) {
            Log.e(TAG, "通知跳转失败：${t.message}")
        }
    }

    /**
     * 影厅资源路径（父亲 2026-10-10）：assets 里的影厅几何 / 环境光贴图先拷到应用目录，
     * 再把两个路径塞给原生。原生读不到 APK 里的 assets，只认文件路径。
     */
    private external fun nativeSetAssetPaths(cinemaPath: String, envPath: String)

    /** 选座：0 = 近排（第 1 排）· 1 = 中排（第 3 排）· 2 = 远排（第 6 排） */
    private external fun nativeSetSeat(seat: Int)

    /** 座椅布纹像素（ARGB）；GL 上传在渲染线程里做 */
    private external fun nativeSetSeatTexture(pixels: IntArray, width: Int, height: Int)

    /** 把座椅布纹交给原生（必须在 [startVr] 之前调，渲染线程起来时才上传） */
    fun setSeatTexture(pixels: IntArray, width: Int, height: Int) {
        try {
            if (loaded) nativeSetSeatTexture(pixels, width, height)
        } catch (t: Throwable) {
            Log.e(TAG, "传座椅布纹失败：${t.message}")
        }
    }

    /** 把影厅资源路径交给原生（必须在 [startVr] 之前调） */
    fun setAssetPaths(cinemaPath: String, envPath: String) {
        try {
            if (loaded) nativeSetAssetPaths(cinemaPath, envPath)
        } catch (t: Throwable) {
            Log.e(TAG, "设置影厅资源路径失败：${t.message}")
        }
    }

    /**
     * 网页里那块视频画面（父亲 2026-10-15：网页视频也要跟 Emby 播片一样自动调高宽、用足墙宽）。
     *
     * x/y/w/h 是这块画面在网页视口里的位置与大小（0~1），aspect 是视频真实比例；
     * 没在播或读不到时 aspect 传 0（原生会退回"整张画布 + 原比例"）。
     */
    private external fun nativeSetWebVideoRect(
        x: Float,
        y: Float,
        w: Float,
        h: Float,
        aspect: Float,
    )

    fun setWebVideoRect(x: Float, y: Float, w: Float, h: Float, aspect: Float) {
        try {
            if (loaded) nativeSetWebVideoRect(x, y, w, h, aspect)
        } catch (t: Throwable) {
            Log.e(TAG, "设置网页视频画面失败：${t.message}")
        }
    }

    /** 换排（控制条上的「选座」） */
    fun setSeat(seat: Int) {
        try {
            if (loaded) nativeSetSeat(seat)
        } catch (t: Throwable) {
            Log.e(TAG, "选座失败：${t.message}")
        }
    }

    /**
     * 三张画面纹理的回调（2026-10-05 晚修）。
     *
     * 纹理由**原生渲染线程在自己的 GL 上下文里**建好 —— 这是关键：之前建在 2D
     * 那条 GL 线程的上下文里，VR 侧按同一个编号取到的是另一张纹理，三块屏因此
     * 互相串画面（控制条贴视频 / 播放屏贴控制条）。
     * 建好后原生主动回调这里，界面层拿 SurfaceTexture 去建虚拟显示器或交给播放器。
     */
    /**
     * 画面纹理编号 —— 必须与原生 `openxr_renderer.cpp` 的 pushTexturesToJava 一致。
     *
     * 2026-10-06 晚改成单一入口：原来六块画面各有一个方法，实测弹幕与片名 logo
     * 这两个方法在原生侧查不到（GetMethodID 拿到空），两块画面从启动起就没被
     * 绘制过。统一成一个入口后，加层只需在这里多一个编号。
     */
    const val TEXTURE_PANEL = 0
    const val TEXTURE_VIDEO = 1
    const val TEXTURE_OSD = 2
    const val TEXTURE_MENU = 3
    const val TEXTURE_DANMAKU = 4
    const val TEXTURE_LOGO = 5

    /** 网页面（父亲 2026-10-13）：网页在自己的离屏画面上渲染，银幕取样它 */
    const val TEXTURE_WEB = 6

    interface TextureSink {
        /**
         * 原生建好一块画面纹理就回调一次。
         *
         * @param kind 见 [TEXTURE_PANEL] 等编号
         * @param st   画面纹理，拿去建虚拟显示器或交给播放器
         */
        fun onTexture(kind: Int, st: android.graphics.SurfaceTexture)
    }

    private external fun nativeAttachTextureSink(sink: TextureSink)

    /** 注册纹理回调：原生那边建好会立刻回调；如果已经建好，注册时补推一次 */
    fun attachTextureSink(sink: TextureSink) {
        try {
            if (loaded) nativeAttachTextureSink(sink)
        } catch (t: Throwable) {
            Log.e(TAG, "注册纹理回调失败：${t.message}")
        }
    }

    /** 界面开始往面板 Surface 上画了 → 允许贴纹理 */
    fun setPanelActive(active: Boolean) {
        panelActive = active
        try {
            if (loaded) nativeSetPanelActive(active)
        } catch (t: Throwable) {
            Log.e(TAG, "设置面板激活状态失败：${t.message}")
        }
    }

    /**
     * 界面是否已经在往面板上画（面板就绪）。
     *
     * 与 VrRenderer.panelActive 不是一回事：那个只在老的 2D 管线里被置位，
     * VR 模式下永远是 false —— 拿它当输入前置条件会把光柱输入全部丢掉
     * （run 109 实机现象：原生日志里点击一条条都在，界面却完全没反应）。
     */
    @Volatile
    var panelActive = false
        private set

    /** 起 VR 会话（原生渲染线程）；失败返回 false，应用继续按 2D 面板模式跑 */
    fun startVr(activity: android.app.Activity): Boolean = try {
        // 只挂回调：模型等 3D 打开时再加载，2D 播放不占推理资源
        DepthEngine.attach(activity)
        val ok = if (loaded) nativeStartVr(activity) else false
        vrRunning = ok
        ok
    } catch (t: Throwable) {
        Log.e(TAG, "启动 VR 会话失败：${t.message}")
        vrRunning = false
        false
    }

    /** VR 会话是否在跑：决定播放画面走 VR 原生纹理还是老的 2D 画面管线 */
    @Volatile
    var vrRunning = false
        private set

    /** 播放开始/结束：true 贴视频画面，false 回到面板 */
    fun setVideoActive(active: Boolean) {
        try {
            if (loaded) nativeSetVideoActive(active)
        } catch (t: Throwable) {
            Log.e(TAG, "设置播放画面状态失败：${t.message}")
        }
    }

    /**
     * 换片 / 首播等待期：银幕转圈（父亲 2026-10-07）。
     *
     * 换片时 setVideoActive(false) 只负责清空银幕，转圈要另外开这个开关 ——
     * 原生的转圈条件只看 videoActive，清空后就再也不转了。
     */
    fun setSpinnerWanted(wanted: Boolean) {
        try {
            if (loaded) nativeSetSpinnerWanted(wanted)
        } catch (t: Throwable) {
            Log.e(TAG, "设置银幕转圈状态失败：${t.message}")
        }
    }

    private external fun nativeSetPanelShown(shown: Boolean)

    private external fun nativeGetPanelPlace(): FloatArray

    private external fun nativeSetPanelPlace(
        x: Float,
        y: Float,
        z: Float,
        yaw: Float,
        pitch: Float,
        width: Float,
    )

    /** 读海报墙当前摆放（位置 / 朝向 / 宽度）；拿不到返回 null */
    fun getPanelPlace(): FloatArray? = try {
        if (loaded) nativeGetPanelPlace() else null
    } catch (t: Throwable) {
        Log.e(TAG, "读海报墙摆放失败：${t.message}")
        null
    }

    /**
     * 还原海报墙摆放（父亲 2026-10-06 晚：位置、大小、远近都要记住，
     * 下次打开 APP 回到上次退出前那个样子）。
     */
    fun setPanelPlace(place: FloatArray) {
        if (place.size < 6) return
        try {
            if (loaded) {
                nativeSetPanelPlace(place[0], place[1], place[2], place[3], place[4], place[5])
            }
        } catch (t: Throwable) {
            Log.e(TAG, "还原海报墙摆放失败：${t.message}")
        }
    }

    /**
     * 海报墙显示 / 收起（控制条上的「选片」按钮切换，父亲 2026-10-05 定）。
     *
     * 海报墙常驻在左手边，播放不受影响；这个开关只决定它出不出现。
     * 状态记在这里，界面层随时可查当前是开还是关。
     */
    @Volatile
    var panelShown = true
        private set

    /**
     * 改海报墙显示状态并告诉原生层。
     *
     * 方法名不能叫 setPanelShown —— 那样会和上面 panelShown 自动生成的 setter
     * 撞成同一个 JVM 签名（run 123 编译失败：Platform declaration clash）。
     */
    fun updatePanelShown(shown: Boolean) {
        panelShown = shown
        try {
            if (loaded) nativeSetPanelShown(shown)
        } catch (t: Throwable) {
            Log.e(TAG, "设置海报墙状态失败：${t.message}")
        }
    }

    private external fun nativeSetVideoAspect(aspect: Float)

    private external fun nativeSetImageAdjust(
        brightness: Float,
        contrast: Float,
        saturation: Float,
        sharpen: Float,
        temperature: Float,
    )

    private external fun nativeSetVideoLayerMaxW(width: Int)


    private external fun nativeSetVideoSize(width: Int, height: Int)
    private external fun nativeSetDanmakuCanvas(width: Int, height: Int)

    /**
     * 弹幕画布尺寸（父亲 2026-10-07）：宽固定 2560，高按影片比例。
     * 原生侧下一帧自动重建这块画布，Java 侧同步改缓冲尺寸继续画。
     */
    fun setDanmakuCanvas(width: Int, height: Int) {
        runCatching { if (loaded) nativeSetDanmakuCanvas(width, height) }
    }

    /**
     * 画面调整五件套：亮度、对比度、饱和度、锐度、色温。
     *
     * 父亲 2026-10-06 定的流程：先在控制条上手动调好，再把数值抄进代码当默认值，
     * 最后把这些调节入口撤掉。
     * 亮度/对比度/饱和度 1.0 = 原样；锐度 0 = 不锐化；色温 -1 冷 … +1 暖。
     */
    fun setImageAdjust(
        brightness: Float,
        contrast: Float,
        saturation: Float,
        sharpen: Float,
        temperature: Float,
    ) {
        try {
            if (loaded) {
                nativeSetImageAdjust(brightness, contrast, saturation, sharpen, temperature)
            }
        } catch (t: Throwable) {
            Log.e(TAG, "设置画面调整失败：${t.message}")
        }
    }

    /**
     * 视频独立层宽度上限（2026-10-09）：按播放路径下发。
     * 内核（杜比视界 Profile 5）这条链贵，给 1280；系统播放器那条便宜，可以给 1920。
     */
    /** 视频层交换链的真实宽高（控制条括号外显示这个，父亲 2026-11-24） */
    fun videoLayerWidth(): Int = runCatching { nativeVideoLayerWidth() }.getOrDefault(0)
    fun videoLayerHeight(): Int = runCatching { nativeVideoLayerHeight() }.getOrDefault(0)
    private external fun nativeVideoLayerWidth(): Int
    private external fun nativeVideoLayerHeight(): Int

    fun setVideoLayerMaxW(width: Int) {
        try {
            if (loaded) nativeSetVideoLayerMaxW(width)
        } catch (t: Throwable) {
            Log.e(TAG, "设置视频层宽度上限失败：${t.message}")
        }
    }

    /** 视频纹理尺寸（锐化邻域步长用）*/
    fun setVideoSize(width: Int, height: Int) {
        try {
            if (loaded) nativeSetVideoSize(width, height)
        } catch (t: Throwable) {
            Log.e(TAG, "设置视频尺寸失败：${t.message}")
        }
    }

    /**
     * 运行时可调参数（父亲 2026-10-08）。
     *
     * 戴着调参不再走「改代码 → 云端编译 → 拷贝安装」那条路；
     * 参数写在 vr-tuning.txt，界面层每秒读一次转到这里。key 见 VrTuning.KEY_*。
     */
    fun setTuning(key: Int, value: Float) {
        try {
            if (loaded) nativeSetTuning(key, value)
        } catch (t: Throwable) {
            Log.e(TAG, "设置调参失败 key=$key：${t.message}")
        }
    }

    /**
     * 告诉原生层当前片子的宽高比（宽/高），银幕按它调高度。
     *
     * 父亲 2026-10-06：「有些片子长宽比不对」—— 银幕原来固定 16:9，
     * 2.35:1 或 4:3 的片子贴上去被拉伸。
     */
    fun setVideoAspect(aspect: Float) {
        try {
            if (loaded) nativeSetVideoAspect(aspect)
        } catch (t: Throwable) {
            Log.e(TAG, "设置视频比例失败：${t.message}")
        }
    }

    /**
     * VR 输入回调（2026-10-05）。
     *
     * VR 模式下没有系统合成的触摸流，光柱指向、扳机、摇杆、B 键全部由原生层
     * 在渲染线程里推过来。坐标是**面板像素**（1920×1080，与 PanelLayer 一致）。
     * 实现方要注意：回调不在主线程，操作界面元素前自己切主线程。
     */
    interface InputSink {
        fun onPointer(px: Float, py: Float)
        fun onClick(px: Float, py: Float)

        /**
         * 大银幕上的网页点击 / 滚动（父亲 2026-10-13）。
         *
         * 海报墙和网页面是两套独立的坐标空间（都是 1920×1080），光柱落点换算出的
         * 像素值会撞在一起 —— 所以原生按"光柱落在哪块面上"分开回调：
         * 落在海报墙上走 [onClick]/[onStick]，落在大银幕上走这两个。
         */
        fun onWebClick(px: Float, py: Float)

        fun onWebStick(px: Float, py: Float, sx: Float, sy: Float)

        /**
         * 光柱在大银幕上的位置（网页模式；父亲 2026-10-13 定：手柄当鼠标用）。
         *
         * 只在"银幕上放网页 + 光柱落在银幕矩形内"时回调，海报墙与控制条那两路不受影响。
         * 网页收到 mouseover / mousemove 才会像真鼠标那样浮出菜单（例如 B站头像的二级菜单）。
         * 默认空实现：不关心悬停的实现类不用改。
         */
        fun onWebHover(px: Float, py: Float) {}

        /**
         * 光柱是否落在海报墙上（2026-10-06 加）。
         *
         * 只在状态变化时回推。界面层用它决定两件事：播放期间面板接不接输入、
         * B 键是给面板导航栈还是退出播放。
         */
        fun onPanelFocus(onPanel: Boolean)

        /**
         * 哪些面板"人在背面"（bit0 海报墙 / bit1 控制条 / bit2 菜单，2026-10-12 加）。
         *
         * 只在变化时回推。界面层据此把该面板的内容**左右镜像 + 盖一层半透明蒙层**，
         * 走到背面看到的就是"真正的背面"（左右反，像隔着毛玻璃从正面透过来），
         * 而不是把正面原样再摆一遍。原生那边同时会把面片翻 180° 朝向人 ——
         * 否则 quad 图层只画正面，人一到背面整块消失。
         */
        fun onPanelBackMask(mask: Int)

        /**
         * 视频画面**第一次真正到纹理层**（不是 ExoPlayer 的第一帧回调）。
         *
         * 换片 / 首播等待期的黑幕、转圈、片名提示等这个信号才收：
         * ExoPlayer 报的第一帧早那么一点，那时原生还没把帧取进纹理，
         * 黑幕一收就会露出下一层残留的上一部画面（父亲 2026-10-07 实测）。
         */
        fun onVideoFrameReady()

        /**
         * 摇杆状态（不是单次滚动量）。
         *
         * 原生层按 30Hz 把当前摇杆量送过来，回中时补一帧 (0,0) ——
         * 平滑与惯性都交给面板层逐帧算，原生不掺和节奏。
         * 方向：sx 右为正、sy **上**为正（与 OpenXR 一致），面板层内部再翻成面板坐标。
         */
        fun onStick(px: Float, py: Float, sx: Float, sy: Float)
        /**
         * B 键 → 返回。
         *
         * `onScreen` = 按下那一刻**光柱是否落在银幕上**（射线打中银幕面片）。
         * 2026-10-17 父亲定：接管之后只有「对着大银幕按 B」才把银幕交回网页，
         * 对着别处按 B 不许动它。落点只有原生算得出来，所以跟着这次按键一起报上来。
         */
        fun onBack(onScreen: Boolean)

        /** 控制条上的指针（坐标是控制条面板像素：1920×270） */
        /**
         * 控制条上的指针位置。
         *
         * @param pressed 扳机是否按住 —— 按住期间界面按「按下 / 拖动 / 抬起」处理，
         *                进度条才拖得动（父亲 2026-10-06：激光瞄准 + 扣扳机直接拖）。
         */
        fun onOsdPointer(px: Float, py: Float, pressed: Boolean)

        /** 控制条上的一次点击（扣扳机） */
        fun onOsdClick(px: Float, py: Float)

        /** 展开菜单上的指针（坐标是菜单面板像素：2560×1200） */
        /**
         * 展开菜单上的指针（2026-10-10 加扳机态）：控制条那条路子照搬过来，
         * 菜单里的「影厅亮度条」才拖得动。按下没动就抬起 = 一次点击。
         */
        fun onMenuPointer(px: Float, py: Float, pressed: Boolean)

        /** 展开菜单上的一次点击（扣扳机） */
        fun onMenuClick(px: Float, py: Float)

        /** 播放中扣扳机 = 开关控制条（由 Activity 决定显隐） */
        fun onToggleOsd()

        /**
         * 扳机**按住状态**变化（父亲 2026-10-09）。
         *
         * 与 onClick 的区别：onClick 只在"按下那一瞬"来一次，这个是状态 ——
         * 界面拿它做"按住连发"（弹幕时间偏移：点一下走一档，按住就一直走、越走越快）。
         */
        fun onTriggerState(pressed: Boolean)
    }

    private external fun nativeAttachInputSink(sink: InputSink)

    /**
     * 银幕画面来源（父亲 2026-10-13）：true = 银幕显示面板那块画面（网页全屏时用），
     * false = 显示影片画面。网页全屏时面板上就是视频本身，所以银幕照搬面板纹理即可。
     */
    fun setScreenPanel(on: Boolean) {
        if (!loaded) return
        runCatching { nativeSetScreenPanel(on) }
            .onFailure { Log.w(TAG, "银幕画面来源切换失败: ${it.message}") }
    }

    private external fun nativeSetScreenPanel(on: Boolean)

    /**
     * 银幕放网页（父亲 2026-10-13 定）。
     *
     * true = 银幕取样"网页面"那块离屏画面（网页整块上大银幕，可点可滚），
     * 海报墙不受影响、照常浏览；false = 网页面关掉（被一部 Emby 片子顶掉时销毁）。
     * 注意：这里**不**把应用切进播放态，否则点击/摇杆会被播放器语义吃掉。
     */
    fun setScreenWeb(on: Boolean) {
        if (!loaded) return
        runCatching { nativeSetScreenWeb(on) }
            .onFailure { Log.w(TAG, "银幕切网页失败: ${it.message}") }
    }

    private external fun nativeSetScreenWeb(on: Boolean)

    /**
     * 网页面收起来时仍然取帧（2026-10-18）。
     *
     * 网页面的纹理没人取帧 → 生产端（火狐内核）缓冲队列堵死 → 页面冻住、
     * 分片不再来，表现就是"只播一小段"。攒分片接管播放时开着它。
     */
    fun setWebKeepSampling(on: Boolean) {
        if (!loaded) return
        runCatching { nativeSetWebKeepSampling(on) }
            .onFailure { Log.w(TAG, "网页面后台取帧开关失败: ${it.message}") }
    }

    private external fun nativeSetWebKeepSampling(on: Boolean)

    private external fun nativeSetVideoActive(active: Boolean)
    private external fun nativeSetSpinnerWanted(wanted: Boolean)

    private external fun nativeSetOsdVisible(visible: Boolean)

    private external fun nativeSetMenuVisible(visible: Boolean)

    private external fun nativeSetDanmakuVisible(visible: Boolean)

    private external fun nativeSetLogoVisible(visible: Boolean)

    private external fun nativeSetMenuHitRect(l: Float, t: Float, r: Float, b: Float)

    /**
     * 展开菜单显示/隐藏（2026-10-06）。
     *
     * 菜单是**另一块面板**，架在控制条正上方；控制条那块矮条尺寸不变。
     */
    fun setMenuVisible(visible: Boolean) {
        try {
            if (loaded) nativeSetMenuVisible(visible)
        } catch (t: Throwable) {
            Log.e(TAG, "设置展开菜单状态失败：${t.message}")
        }
    }

    /** 弹幕层显示/隐藏（父亲 2026-10-06：弹幕要接进来） */
    fun setDanmakuVisible(visible: Boolean) {
        try {
            if (loaded) nativeSetDanmakuVisible(visible)
        } catch (t: Throwable) {
            Log.e(TAG, "设置弹幕层状态失败：${t.message}")
        }
    }

    /** 片名 logo 显示/隐藏（播放中出现，停止后收起） */
    fun setLogoVisible(visible: Boolean) {
        try {
            if (loaded) nativeSetLogoVisible(visible)
        } catch (t: Throwable) {
            Log.e(TAG, "设置片名 logo 状态失败：${t.message}")
        }
    }

    /**
     * 上报菜单卡片实际占的那块矩形（归一化 0…1，相对整块菜单面板）。
     *
     * 光柱落在卡片外（透明区）时，射线要穿过去打到后面的控制条 / 银幕上
     * （父亲 2026-10-06）。菜单收起时上报全 0，等于不拦。
     */
    fun setMenuHitRect(l: Float, t: Float, r: Float, b: Float) {
        try {
            if (loaded) nativeSetMenuHitRect(l, t, r, b)
        } catch (e: Throwable) {
            Log.e(TAG, "上报菜单卡片位置失败：${e.message}")
        }
    }

    /** 控制条显示/隐藏 */
    fun setOsdVisible(visible: Boolean) {
        try {
            if (loaded) nativeSetOsdVisible(visible)
        } catch (t: Throwable) {
            Log.e(TAG, "设置控制条状态失败：${t.message}")
        }
    }

    fun attachInputSink(sink: InputSink) {
        try {
            if (loaded) nativeAttachInputSink(sink)
        } catch (t: Throwable) {
            Log.e(TAG, "注册 VR 输入回调失败：${t.message}")
        }
    }

    fun stopVr() {
        try {
            if (loaded) nativeStopVr()
        } catch (t: Throwable) {
            Log.e(TAG, "停止 VR 会话失败：${t.message}")
        }
        /* 会话结束就把推理侧一并收掉：解释器与四个推理线程不该留着 */
        DepthEngine.detach()
    }

    /** 打一行探针日志（失败也只是日志缺失，不影响界面） */
    fun probe(): String = try {
        if (loaded) nativeProbe() else "原生库未加载"
    } catch (t: Throwable) {
        "探针失败：${t.message}"
    }
}
