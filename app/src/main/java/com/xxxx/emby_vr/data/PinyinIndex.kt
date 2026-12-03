package com.xxxx.emby_vr.data

import android.content.Context
import android.util.Log
import com.xxxx.emby_vr.data.repository.EmbyRepository
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import java.io.File

/**
 * 本地拼音索引（父亲 2026-10-10 定，方案 B）。
 *
 * ## 干什么
 * 内置键盘只能打出英文字母。为了能用字母搜中文片名/剧名，
 * 这里把**全库的片名与剧名**转成拼音（全拼 + 首字母），
 * 用户打 `qyn` 就出候选「庆余年」，选中后用真名走正常搜索。
 *
 * ## 数据从哪来
 * Emby 的 `/Users/{uid}/Items` 分页拉（每页 10000 条，实测 4.6 MB / 1.7 秒）。
 * 库里约 4.5 万条电影+剧集，拉完约 5 页。
 *
 * ## 缓存
 * 结果落在 `filesDir/pinyin_index.txt`（每行 `id\t名字`），有效期 7 天；
 * 过期的下次进键盘时自动重建。拼音是本地现算的（不存盘，省空间）。
 *
 * 索引只做**片名与剧名**；演员名走原来的「演员通道」（服务端 /Persons 查）。
 */
object PinyinIndex {

    private const val TAG = "B0BEmbyVR"
    private const val FILE_NAME = "pinyin_index.txt"
    private const val TABLE_ASSET = "pinyin_table.txt"
    // 10000 条一页约 4.6 MB，头显 Wi-Fi 慢时单页会顶到 45 秒读超时；2000 条一页稳得多。
    private const val PAGE_SIZE = 2000
    private const val MAX_ITEMS = 200_000
    private const val MAX_AGE_MS = 7L * 24 * 3600 * 1000

    data class Entry(val id: String, val name: String, val initials: String, val full: String)

    private val lock = Any()
    private var entries: List<Entry> = emptyList()

    /**
     * 汉字 → 拼音表（内置资源 `pinyin_table.txt`，26704 字，211 KB）。
     *
     * 父亲 2026-10-10 问「能不能用电视上那种拼音库」—— 能：那种电视端拼音搜索用的
     * 就是这类表（TinyPinyin 之类），我们直接自带一份**全量**的（中日韩统一表意文字
     * 扩展A + 基本区 + 兼容区），不依赖任何第三方包、纯离线。
     * 表里的拼音不带声调、全小写；`initials` 取每个字拼音的首字母。
     */
    private var table: Map<Char, String> = emptyMap()

    private fun ensureTable(context: Context) {
        if (table.isNotEmpty()) return
        synchronized(lock) {
            if (table.isNotEmpty()) return
            table = runCatching {
                context.assets.open(TABLE_ASSET).bufferedReader().useLines { lines ->
                    val m = HashMap<Char, String>(30000)
                    lines.forEach { line ->
                        val t = line.indexOf('\t')
                        if (t == 1 && line.length > 2) m[line[0]] = line.substring(2).trim()
                    }
                    m
                }
            }.getOrElse {
                Log.w(TAG, "拼音表载入失败：${it.message}")
                emptyMap()
            }
            Log.i(TAG, "拼音表：载入 ${table.size} 字")
        }
    }

    @Volatile
    private var building = false

    /** 索引建立放在进程级作用域里跑：键盘关掉、搜索浮层销毁都不该把半途的索引建到一半扔掉。 */
    private val buildScope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    @Volatile
    private var ready = false

    /** 索引是否已经可用（键盘那边用它决定显示"正在建立…"还是候选） */
    fun isReady(): Boolean = ready && entries.isNotEmpty()

    /** 索引里有多少条（诊断用） */
    fun size(): Int = entries.size

    /**
     * 保证索引可用：有新鲜缓存就用缓存，否则拉全库重建。
     *
     * 可以重复调用（例如每次打开键盘时调一次），正在建的时候直接返回。
     */
    suspend fun ensure(context: Context, repository: EmbyRepository, force: Boolean = false) {
        ensureTable(context)
        synchronized(lock) {
            val f = File(context.filesDir, FILE_NAME)
            if (!force && f.isFile && System.currentTimeMillis() - f.lastModified() < MAX_AGE_MS) {
                if (entries.isEmpty() && loadFrom(f)) {
                    ready = true
                    Log.i(TAG, "拼音索引：用缓存，${entries.size} 条")
                    return
                }
                if (entries.isNotEmpty()) return
            }
        }

        run {
            val all = ArrayList<Entry>(4096)
            var start = 0
            while (all.size < MAX_ITEMS) {
                var page = runCatching { repository.getItemNamesPage(start, PAGE_SIZE) }
                    .getOrElse { emptyList() }
                if (page.isEmpty()) {
                    /*
                     * 单页失败重试两次（2026-10-10 系统排查）。
                     * 原来是一次失败就直接结束翻页 —— 索引只有前面一小部分，拼音搜会漏片。
                     */
                    for (retry in 0 until 2) {
                        kotlinx.coroutines.delay(900L)
                        page = runCatching { repository.getItemNamesPage(start, PAGE_SIZE) }
                            .getOrElse { emptyList() }
                        if (page.isNotEmpty()) break
                    }
                }
                if (page.isEmpty()) {
                    Log.w(TAG, "拼音索引：第 ${start / PAGE_SIZE + 1} 页三次都没拉到，索引到此为止")
                    break
                }
                all += page.mapNotNull { item ->
                    val name = item.name?.trim().orEmpty()
                    if (name.isEmpty()) return@mapNotNull null
                    val id = item.id.orEmpty()
                    val (full, initials) = pinyinOf(name)
                    if (initials.isEmpty()) return@mapNotNull null
                    Entry(id, name, initials, full)
                }
                start += page.size
                Log.i(TAG, "拼音索引：第 ${start / PAGE_SIZE} 页 ${page.size} 条，累计 ${all.size}")
                if (page.size < PAGE_SIZE) break
            }

            // 同名只留一条（同一部片有 4K/1080p/不同封装多个版本，名字是一样的）
            val dedup = LinkedHashMap<String, Entry>()
            for (e in all) dedup.putIfAbsent(e.name, e)

            entries = dedup.values.toList()
            ready = entries.isNotEmpty()
            Log.i(TAG, "拼音索引：建好 ${entries.size} 条（原始 ${all.size} 条，已去重）")
            saveTo(File(context.filesDir, FILE_NAME))
        }
    }

    /**
     * 后台开始建立索引（不跟随调用方的生命周期）。
     *
     * 之前是在搜索浮层的 LaunchedEffect 里直接 await `ensure`：键盘一关，
     * 协程被取消，建到一半的索引白扔，而 UI 的「正在建立」状态还留在 true，
     * 再打开就一直显示「正在建立…」。现在建立与轮询分开，关浮层不影响建库。
     */
    fun startBuild(context: Context, repository: EmbyRepository, force: Boolean = false) {
        synchronized(lock) {
            if (building) return
            if (!force && ready && entries.isNotEmpty()) return
            building = true
        }
        buildScope.launch {
            try {
                ensure(context, repository, force)
            } catch (e: Exception) {
                Log.w(TAG, "拼音索引：建立失败 ${e.message}")
            } finally {
                synchronized(lock) { building = false }
            }
        }
    }

    fun isBuilding(): Boolean = building

    /**
     * 输入字母 → 候选片名。
     *
     * 先匹配**首字母**（qyn → 庆余年），再匹配全拼（qingy → 庆余年）。
     * 两个都命中的按"名字短的在前面"（短名通常更贴近用户想找的）。
     */
    fun candidates(typed: String, limit: Int = 8): List<Entry> {
        val q = typed.lowercase().filter { it.isLetterOrDigit() }
        if (q.isEmpty() || entries.isEmpty()) return emptyList()

        val list = entries
        val initialHits = list.filter { it.initials.startsWith(q) }
        val fullHits = if (initialHits.size >= limit) {
            emptyList()
        } else {
            val taken = initialHits.map { it.name }.toHashSet()
            list.filter { it.name !in taken && it.full.startsWith(q) }
        }
        return (initialHits + fullHits)
            .sortedWith(compareBy({ it.name.length }, { it.name }))
            .take(limit)
    }

    /** 汉字 → 全拼 + 首字母（表里没有的字符按原样收进去，英文片名照样能打） */
    private fun pinyinOf(name: String): Pair<String, String> {
        val full = StringBuilder(name.length * 4)
        val initials = StringBuilder(name.length)
        for (ch in name) {
            val py = table[ch]
            when {
                py != null && py.isNotEmpty() -> {
                    full.append(py)
                    initials.append(py.first())
                }
                ch.isLetterOrDigit() -> {
                    full.append(ch.lowercaseChar())
                    initials.append(ch.lowercaseChar())
                }
                // 空格 / 标点跳过：不影响匹配，还能让首字母连起来
                else -> Unit
            }
        }
        return full.toString() to initials.toString()
    }

    private fun loadFrom(f: File): Boolean {
        return runCatching {
            val list = ArrayList<Entry>(45000)
            f.forEachLine { line ->
                val t = line.indexOf('\t')
                if (t > 0) {
                    val id = line.substring(0, t)
                    val name = line.substring(t + 1)
                    if (name.isNotBlank()) {
                        val (full, initials) = pinyinOf(name)
                        if (initials.isNotEmpty()) list.add(Entry(id, name, initials, full))
                    }
                }
            }
            entries = list
            entries.isNotEmpty()
        }.getOrElse {
            Log.w(TAG, "拼音索引：读缓存失败：${it.message}")
            false
        }
    }

    private fun saveTo(f: File) {
        runCatching {
            f.bufferedWriter().use { w ->
                entries.forEach { e -> w.write("${e.id}\t${e.name}\n") }
            }
            Log.i(TAG, "拼音索引：缓存已写 ${entries.size} 条")
        }.onFailure { Log.w(TAG, "拼音索引：写缓存失败：${it.message}") }
    }
}
