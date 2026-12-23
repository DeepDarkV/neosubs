# Changelog

## 1.00.05 — 2026-12-23

- 修复“同时勾选翻译字幕与原字幕却只显示翻译字幕”：mpv 的次字幕有独立的开关 `secondary-sub-visibility`，一旦处于 `no`，即使已经选中次字幕轨道（`secondary-sid` 有效、字幕面板也显示“次字幕”），屏幕上也不会出现第二排。
- `Progressive` 在每次写入/重载字幕（`flush` / `reload`）前检查并强制 `secondary-sub-visibility=yes`，保证渐进翻译期间和之后双字幕都能正常显示。

## 1.00.04 — 2026-12-23

- 渐进翻译不再每译完一批就立即 `sub-reload`：译文先缓存在内存，只有播放进度接近"已加载字幕即将用完"（或已出现缺口）时才写入并重载一次，把累积的译文一次性拼进去。
- 依据 `Entry.visible` 跟踪 mpv 当前轨道已加载的译文；`Progressive.shouldReloadNow()` 用最早一条"已译但未加载"字幕的起始时间与当前播放位置比较，提前 6 秒（`RELOAD_LEAD_MS`）重载；实时进度由 `mpv time-pos` 取得。
- 完整字幕译完后仍会做最后一次强制刷新，保证整份字幕立即生效。

## 1.00.03 — 2026-12-23

- 修复内嵌字幕提取偶发乱码/丢句：MKV 的 Cues 偏移可能落在 BlockGroup/BlockAdditional 前几个字节，扫描候选元素时现在要求 Block 轨道号与会选字幕轨一致，避免误读成空文本或截断文本。
- 提取输出统一做 UTF-8 清洗（丢弃非法字节与控制字符），不再产出带无效字节的 SRT（此前会让模块解码失败而回退到应用原生整篇翻译，表现为“一直在翻译但不显示当前字幕”）。
- `Progressive.decode()` 对含非法 UTF-8 字节的字幕改为优先按 UTF-8 容错解码（只要结果仍像 SRT），不再被误判成 UTF-16。

## 1.00.02 — 2026-12-23

- 新增 **MP4/MOV (non-fragmented) 快速路径**：只通过 HTTP Range 读取文件头、`moov` 索引盒与 `mov_text (tx3g)` 字幕样本（多段 Range 合并去重、12 并发），不再顺序读取整部视频。
- **网络视频禁止整文件读取**：旧的 libavformat 全量解复用回退只保留给本地文件；网络 URL 遇到无法走 Range 索引的情况时直接返回明确错误码与原因（不支持 Range、MKV 缺 Cues、无文本字幕轨、fragmented MP4、缺 moov、不支持的容器、样本拉取失败等），并通过 toast / 日志告知。
- 新增 `NativeExtract.lastStatus()` 返回本次提取的状态或拒绝原因（含轨道、字幕条数、读取量 / 缺失数）。
- 修复 IPv6 字面量 URL 的 TLS/TCP 连接地址拼接。
- 连接建立（TLS 握手）串行化，避免并发 avio_open2 触发 libffmpeg 内存错误。
- 探测脚本 `test/norange.py`（模拟无 Range 服务器）等测试辅助不在仓库。

## 1.00.01 — 2026-12-23

首个公开版本，适配 NeoPlayer 1.8.6-playstore（versionCode 1101）。

- 内嵌文本字幕提取（Matroska Cues + HTTP Range 快速路径，libavformat 回退）
- 渐进式（当前时间优先）字幕翻译：先显示当前时间附近译文，后台继续翻译并 `sub-reload` 刷新
- LLM 引擎批量翻译 + 回退应用自身单条翻译；ML Kit 等逐条引擎支持，不可译行保留原文
- 完整字幕以 `<视频名>.<语言>.srt` 写回源视频目录（WebDAV PUT / 本地同目录）
- 修复从网络播放历史进入时无法匹配同目录外挂字幕
- 版本号适配表 `Compat`：已适配 1101，未适配版本告警并回退
