# Changelog

## 1.00.01 — 2026-12-23

首个公开版本，适配 NeoPlayer 1.8.6-playstore（versionCode 1101）。

- 内嵌文本字幕提取（Matroska Cues + HTTP Range 快速路径，libavformat 回退）
- 渐进式（当前时间优先）字幕翻译：先显示当前时间附近译文，后台继续翻译并 `sub-reload` 刷新
- LLM 引擎批量翻译 + 回退应用自身单条翻译；ML Kit 等逐条引擎支持，不可译行保留原文
- 完整字幕以 `<视频名>.<语言>.srt` 写回源视频目录（WebDAV PUT / 本地同目录）
- 修复从网络播放历史进入时无法匹配同目录外挂字幕
- 版本号适配表 `Compat`：已适配 1101，未适配版本告警并回退
