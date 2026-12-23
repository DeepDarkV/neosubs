# Changelog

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
