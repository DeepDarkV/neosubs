# neosubs — NeoPlayer 字幕翻译增强模块

面向 NeoPlayer（`live.alist.mpv.gp`）的 LSPosed / libxposed（API 101）模块，把播放器自带的「翻译当前字幕」改造成**渐进式（当前播放时间优先）字幕翻译**，并在翻译完成后把完整字幕写回源视频所在目录。

> 适配基线：**NeoPlayer 1.8.6-playstore（versionCode 1101）**。其他版本请见下文「版本适配」。

## 功能

1. **内嵌文本字幕提取（网络视频只读索引与字幕块，不读整部视频）**
   播放器原生只支持对外挂字幕做整文件翻译。模块在点击「翻译当前字幕」时，用播放器自带的 `libffmpeg.so` 把内嵌文本字幕（Matroska SRT/ASS、MP4 mov_text 等）提取为临时 SRT：
   - **Matroska**：Cues 索引 + HTTP Range，仅读取文件头 64KB、Tracks、Cues 与每条字幕 4KB 字幕块；
   - **MP4/MOV（非分片）**：仅读取文件头、`moov` sample table 与 `mov_text (tx3g)` 字幕样本（多段 Range 合并去重、12 并发），几 MB 流量即可提取 20GB 影片的字幕；
   - **SMB / FTP 连接**：不拼 `http://host:445/...` 直连（SMB/FTP 没有 HTTP Range），提取走播放器自带的本地回环代理（1.00.08）；SMB 进一步由 `SmbRangeServer` 通过播放器内部的 smbj 会话池按 4KB 小窗口读取字幕块，并支持原生提取器的 `multipart/byteranges` 批量请求与 32 线程并发（1.00.09 / 1.00.10），实测 2.16GB MKV、638 条内嵌字幕约 0.25 秒；
   - **禁止整文件读取**：网络 URL 绝不回退到顺序下载整部视频。遇到无法仅靠索引提取的情况（服务器不支持 Range、MKV 缺 Cues、fragmented MP4、无 moov、无文本字幕轨、不支持的容器等）时直接中止，并由 toast 与日志给出错误码和具体原因；
   - 本地文件仍使用 FFmpeg 本地解复用。

2. **渐进翻译：当前时间优先**
   解析 SRT 后取 mpv 的 `time-pos`，先翻译当前时间附近的一小批（默认 12 条）并立即交还播放器 `sub-add` 显示；随后后台继续翻译其余条目，边写文件边用 mpv `sub-reload` 刷新屏幕上的同一条字幕轨，直到拼出完整 SRT。
   - LLM 引擎（DeepSeek / Qwen / GLM / Groq / OpenAI / Custom）：走编号批量请求，失败时回退应用自身的单条翻译接口 `hw4.k()`。
   - 离线 / 非 LLM 引擎（ML Kit、Bing、Google Free 等）：走应用自身的逐条翻译接口。单条被引擎判为「无有效译文」时（如纯音效 `[ Music ]`、同文、纯标点）保留原文写入，不丢句；连续多条同情况才判定引擎不可用并中止。
   - 格式标签保留：译文继承源字幕的样式标签（`<i>` 斜体、`<b>` 粗体、`<u>` 下划线、`<font color=...>` 颜色，以及 `{\an8}` 等 ASS 定位/样式块）；LLM 路径提示词要求原样保留全部标签，单条回退路径则把整条包裹标签与定位标签套回译文，并自动修复不成对标签。
   - MP4 内嵌字幕（tx3g / mov_text）每条字幕样本的 `styl` 样式盒（斜体、粗体、下划线、文字颜色）同样会被转换为上述标签保留，不依赖文本里自带标签。

3. **完整字幕写回源视频目录**
   全部条目完成后，以 `<视频文件名去扩展名>.<语言标签>.srt`（如 `Movie.zh-cn.srt`）写回源视频同目录：
   - WebDAV：复用应用内保存的连接 URL 与认证信息，直接 `PUT` 到视频所在目录；
   - 本地文件路径：写到同目录文件；
   - 其他协议（SMB/FTP/`content://`）暂不支持写回。

4. **播放历史入口字幕自动加载修复**
   NeoPlayer 的目录浏览入口与网络播放历史入口传给播放器的 `network_file_path` 不同（前者是完整文件路径，后者是所在目录），导致从历史进入时外挂同名字幕匹配不到。模块 hook 字幕扫描入口 `m8f.b`，当路径末段不像媒体文件名时用「目录 + 标题」还原成完整路径后再匹配。

5. **版本适配管理**
   所有 R8 混淆类名集中在 `Compat.java`（按 `versionCode` 映射，结构同 dutyforward 的 `WxCompat`）。启动后读取目标 App 版本号：
   - 已适配版本：日志记录 `Compat: NeoPlayer versionCode=1101 (1.8.6-playstore) 已适配`；
   - 未适配版本：日志 + toast 告警，并回退到 1101 的映射继续尝试（可能失效，需更新模块）。

## 下载

从 Releases 页面下载可直接刷入的安装包：`neosubs-v1.00.10.apk`（GitHub：https://github.com/DeepDarkV/neosubs/releases/latest ；内网 GitLab：项目 Releases 页）。校验用的 MD5 见对应 Release 说明。

## 安装

1. 编译或下载 release 中的 APK；
2. 在 LSPosed 管理器中安装该模块，启用它并勾选作用域 **NeoPlayer**（`live.alist.mpv.gp`）；
3. 强停 NeoPlayer 后重新打开（模块在进程启动时注入）。

## 使用

在播放器中打开视频、切到内嵌字幕轨，点击字幕菜单里的「翻译当前字幕」：

- 几秒内当前播放位置附近的字幕会先显示出来；
- 后台继续翻译，字幕会随进度补全；
- 全部完成后提示「字幕翻译完成」，并在支持的情况下提示「已保存到源视频目录：xxx.srt」。

另外模块带一个调试触发器（仅用于自动化测试）：由 root 创建 `/data/user/0/live.alist.mpv.gp/cache/neosubs_trigger`，模块会删除它并触发一次「翻译当前字幕」。

## 实现概览

| 文件 | 作用 |
| --- | --- |
| `src/com/eta/neosubs/Module.java` | libxposed 入口：hook 点击代理 `mv`、内嵌字幕提取与类型切换、渐进翻译 hook `baf.e`、历史入口修复 `m8f.b`、`Compat` 版本检测 |
| `src/com/eta/neosubs/Progressive.java` | 渐进翻译核心：SRT 解析/写回、当前时间优先调度、LLM 批量翻译、单条回退、mpv `sub-reload`、终稿写回源目录 |
| `src/com/eta/neosubs/Compat.java` | 版本号 → 混淆类名映射表（版本号匹配管理） |
| `src/com/eta/neosubs/SmbRangeServer.java` | SMB 小读回环 HTTP Range 服务：smbj 会话池按 4KB 窗口读字幕块，支持 `multipart/byteranges` 与 32 线程并发（1.00.09+） |
| `src/com/eta/neosubs/NativeExtract.java` | 运行时加载 `libneosubext.so` 提取内嵌字幕 |
| `native/neosubext.c` | 原生提取实现（Matroska Cues + Range 快速路径，libavformat 回退） |
| `ext-src/` | `etaTy2Box`：以默认包混淆类 `ty2` 为父类的运行期帮助类（打成 APK 内 `assets/box.dex`，由 `InMemoryDexClassLoader` 加载） |
| `stub-api/` | libxposed API 101 的编译期桩（仅签名用） |
| `tools/Sign.java` | 基于 apksig 的 v2/v3 签名工具 |
| `mkmanifest.py` / `mkarsc.py` | 不依赖 aapt2 生成二进制 Manifest 与 resources.arsc |

运行时关键点：

- `baf.e(File, String, hob, ty2)` 是 Kotlin 挂起函数并返回 `Result<File>`（`y9d` 盒）。模块接管后恢复续体必须传 `y9d(File)`，失败传 `y9d(x9d(Throwable))`，否则应用状态机会 `check-cast y9d` 崩溃。
- 应用自身单条翻译入口 `hw4.k(text, lang, ty2)` 需要真实的 `ty2`（ContinuationImpl）子类，Java Proxy 无法满足，故用 `etaTy2Box`。
- 缓存文件沿用应用命名 `translated_<lang>_<时间戳>.srt` 写在其 cache 目录。

## 构建

**依赖**（不随仓库分发，请自备）：

- JDK（javac/java，8 兼容目标）
- `android-all.jar`（Robolectric `android-all` 或 Android SDK `android.jar`，作为编译与 D8 的 bootclasspath）
- `r8.jar`（`com.android.tools:r8`，提供 D8）
- `apksig.jar`（`com.android.tools.build:apksig`，仅签名需要）
- 可选：重新编译 `native/neosubext.c` 需要 Android NDK + FFmpeg 头文件/库；默认直接用 `prebuilt/libneosubext.so`

```sh
export ANDROID_ALL_JAR=/path/to/android-all.jar
export R8_JAR=/path/to/r8.jar
export APKSIG_JAR=/path/to/apksig.jar
# 可选：export KEYSTORE=/path/to/ks.p12 KS_PASS=***
sh build.sh
```

产物：`unsigned.apk`（设置了 `KEYSTORE`/`KS_PASS` 时另有 `signed.apk`）。

## 已知限制

- 仅适配 NeoPlayer 1.8.6-playstore（versionCode 1101）；其他版本 hook 点可能变化，届时需在 `Compat.java` 增加对应版本的映射。
- 图片字幕（PGS/VobSub）不支持文本翻译。
- 网络视频仅支持 Matroska (Cues) 与非分片 MP4/MOV (mov_text)；fragmented MP4、无 Cues 的 MKV、服务器不支持 HTTP Range 时会给出原因并拒绝提取，不会整文件下载。
- 字幕写回仅支持 WebDAV 与本地文件路径；SMB / FTP / `content://` 会给出提示而不写回。
- 网络视频 URL 若为 302 等临时链接，写回依赖应用解析出的真实 WebDAV 数据源。

## 隐私说明

- 仓库不包含任何签名密钥、账号、私有服务器地址、API Key 或测试数据；
- 模块运行时所需的 WebDAV 凭据、翻译引擎 API Key 均读取自播放器自身配置，不写入模块、不外传；
- 翻译请求由播放器自身的引擎配置发出（LLM 批量翻译使用应用内已配置的端点与密钥）。

## License

MIT，见 [LICENSE](LICENSE)。
