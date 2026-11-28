package com.xxxx.emby_vr.player

/**
 * 播放方式的跨层标记（父亲 2026-10-08）。
 *
 * 取播放信息（EmbyApi.getPlaybackInfo）时已经能看到片源的色彩范围，那里一旦发现
 * 是杜比视界，就把标记立起来；真正起播（MainActivity.startPlayer）在另一处，
 * 靠这个标记决定走哪条解码内核。用一个进程内的简单标记，不引额外数据流。
 */
object PlaybackFlags {

    /**
     * 本条片源是杜比视界（不管哪一版）。只作诊断与日志用。
     */
    @Volatile
    var dolbyVisionSource: Boolean = false

    /**
     * 起播是否改走 mpv 内核（父亲 2026-10-08 定）。
     *
     * **只有杜比视界 Profile 5 才需要**：那一版的画面用杜比私有的色彩编码，
     * 系统解码器既解不出画面、也还原不了颜色。
     *
     * 而 Profile 8.1 是「HDR10 兼容」的那一版 —— 底层就是标准 HDR10，
     * 系统播放器把它当普通 HDR 播，颜色是对的（父亲 2026-10-08 在 Mac 上实测
     * 《律界战争》就是 8.1，服务端能正常送）。所以**普通片源与 8.1 一律保持
     * 原路径**，内核只留给 5.0。
     */
    @Volatile
    var useKernelDecoder: Boolean = false

    /**
     * HDR10 强制走内核（2026-11-23 父亲定：HDR10 交给 MPV）。
     *
     * 与 [useKernelDecoder] 分开的原因：取播放地址与起播两处都按"杜比 P5"判断，
     * HDR10 只置 useKernelDecoder 会被重新交回系统播放器（真机实测：日志说切了、
     * 画面还是系统播放器）。这个标志只由 HDR10 那条路置位，并在换片时清掉。
     */
    @Volatile
    var forceKernelForHdr10: Boolean = false

    /**
     * 起播后核对真实码流：Emby 登记的格式不对，按实际更换解码器（父亲 2026-11-28 定）。
     *
     * 两种纠错各占一个标志，只在本次播放内有效（换片时清掉）：
     *   · [forceHdr10SelfPipe]：登记说普通色域、实际码流是 HDR10（PQ）→ 下一拍起播走 HDR10 自管路；
     *   · [vetoHdr10SelfPipe]：登记说 HDR10、实际码流不是 → 禁止走自管路，交回系统播放器。
     *
     * 纠错只做一次：切换本身要重起播，反复纠会变成来回切。
     */
    @Volatile
    var forceHdr10SelfPipe: Boolean = false

    @Volatile
    var vetoHdr10SelfPipe: Boolean = false

    /**
     * 本条片源是纯 HDR10（非杜比，PQ/BT.2020）。
     *
     * 父亲 2026-11-23 定：HDR10 走**自管解码 + 渲染层做颜色**（全包），
     * 不再交给 MPV（4K 帧率扛不住），也不再交给系统播放器（颜色发灰）。
     */
    @Volatile
    var hdr10Source: Boolean = false

    /** 探到的杜比视界版本（如 "DoviProfile81" / "DoviProfile50" / "未探到"），只写日志。 */
    @Volatile
    var dolbyVisionProfile: String? = null

    /** 片源的视频描述，写日志用（如 "hevc DolbyVision 3840x2160"）。 */
    @Volatile
    var videoDescriptor: String? = null

    /** 片源画面比例（宽/高），探片源时顺带算出；探不到就按 16:9。 */
    @Volatile
    var videoAspect: Float? = null

    /**
     * 片源分辨率（探片源时拿到）。
     *
     * 用途：起播前设画面缓冲尺寸。硬解的解码器会自己按视频尺寸设，内核不会 ——
     * 不设就按默认尺寸画，屏幕上是拉伸的纯色块（父亲 2026-10-08 实测）。
     */
    @Volatile
    var videoWidth: Int = 0

    @Volatile
    var videoHeight: Int = 0

    /**
     * 选了**图形字幕**（蓝光 PGS / VobSub）时：这部片改走自带内核播放
     * （父亲 2026-10-09 拍板试这条路）。
     *
     * 为什么不请服务端烧字幕：图形字幕是图片不是文字，服务端转不出文字（实测 200 但 0 字节）；
     * 让服务端把字幕编进画面那条路（SubtitleMethod=Encode）实测也不烧 ——
     * 服务端确实重编码了，但命令里没有任何叠加字幕的滤镜，画面上什么都没有，
     * 而且必然转码、掉一档画质。
     *
     * 改走内核：内核（mpv）自己就会画蓝光图片字幕，不需要字体、不需要服务端参与、
     * 不转码。代价是这部片的视频也由内核解（内核那条链开销略高）。
     * 选中图形字幕时立这个标记，取消选择（或换成文字字幕）时清掉 → 回到系统播放器。
     */
    @Volatile
    var forceKernelForImageSubs: Boolean = false

    /**
     * 用户为当前这部片选定的**媒体源**（同一部片在库里有多个版本文件，每个版本自带一份
     * 字幕/音轨清单，条数与语言都可能不同）。
     *
     * null = 用服务端返回的第一个源（Emby 默认排序，通常是最佳版本）。
     * 取流时把它传给 PlaybackInfo 的 MediaSourceId，服务端就会按这个版本出流，
     * 客户端拿到的 MediaStreams 也就是这个版本的清单 —— 字幕菜单才不会串版本。
     */
    var mediaSourceId: String? = null

    /**
     * 本次播放是不是网页流（B站/腾讯/爱奇艺，2026-11-16）。
     *
     * 用途：网页流是 SDR 且常常不带色彩标记，不能套「无标记就当 HDR10」那条推断 ——
     * 套上去会被当成 HDR 做色调映射，红色变土红、整体发灰。
     */
    var webSource: Boolean = false

    /**
     * 丢掉「上一部片源」的格式判定。
     *
     * 这几个字段是**本次探测的结果**，不是设置项：新片起播前必须先清成"未知"，
     * 由本次探测重新赋值。不清就会拿上一部的结论去决定这一部走哪条解码、
     * 画质菜单显示哪套档位（父亲 2026-11-07 现场：网页里播普通片，
     * 菜单还是上一部杜比片的 1920/1280 两档）。
     */
    /**
     * 格式纠错结果属于哪一部片子。
     *
     * 纠错要重起播，而重起播会走换片清场（[clearSourceFormat]）；纠错标志若跟着被清，
     * 重播后又发现不一致、再纠一次，就成了来回切。所以纠错结果单独按片号保存：
     * 同一部重播时保留，换到别的片子自动作废。
     */
    var hdr10CorrectMediaId: String = ""

    fun clearSourceFormat() {
        dolbyVisionSource = false
        dolbyVisionProfile = null
        useKernelDecoder = false
        hdr10Source = false
        videoDescriptor = null
    }

    fun reset() {
        forceKernelForImageSubs = false
        clearSourceFormat()
        videoAspect = null
        videoWidth = 0
        videoHeight = 0
    }
}
