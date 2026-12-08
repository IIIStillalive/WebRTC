# 剩余功能开发计划

- **状态：项目已结项。T01–T09 已验收，T10 通过代码审查和同机 STUN/TURN 实测。按结项决定，双端跨网测试本次跳过。** [T01](plan/t01_startup_wrap.md) · [T02](plan/t02_sender_restart.md) · [T03](plan/t03_rtcp_keyframe_feedback.md) · [T04](plan/t04_sender_clock.md) · [T05](plan/t05_rtp_audio_playback.md) · [T06](plan/t06_av_sync.md) · [T07](plan/t07_windows_hw_decode.md) · [T08](plan/t08_webrtc_interoperability.md) · [T09](plan/t09_webrtc_browser_video.md) · [T10](plan/t10_webrtc_nat_traversal.md)
- **当前基线：** `18decb8`，Phase 0–5 已纳入 `main`。
- **范围：** P0 修复现有 RTP 接收问题，P1 补齐已预留功能，P2 为浏览器互通单独确认范围。原始项目需求见 [项目需求](plan/original_project_brief.md)，基线验证见 [Phase 5 报告](plan/phase5_report.md)。

## 开发与验收

1. 你批准本计划后，按任务从最新已验收的 `main` 创建独立分支。依赖任务合并后，再启动下游任务。
2. 每个验证点完成后立即提交一个小步。提交包含该验证点对应的最小实现与测试，提交说明或验证记录写明实际运行的命令和结果。测试失败时先修复再重跑。
3. 任务结束时，实际构建并运行完整 CTest 和表中对应的集成测试。提交审核时提供分支、提交列表、`git diff main...<branch>`、运行命令、退出码及日志路径。缺少真实依赖或设备时，该项验收保持待完成。
4. 你确认任务 diff 和测试结果后，才将该任务合入 `main`。保留已验证的小步提交。审核要求修改时，在同一分支修复、复测并提交，再交你复审。

## P0 · RTP 接收稳定性

| 任务 | 建议分支 | 验证点与提交边界 |
| --- | --- | --- |
| T01 启动阶段的 RTP 序号回绕 | `fix/rtp-startup-wrap` | ① 先收到序号 0、后收到 65535 时，缓冲区按 65535→0 输出，且重复和丢包计数正确。② 用 localhost 发送器验证跨回绕乱序下的实际播放，并回归普通顺序播放。 |
| T02 同一发送端重启恢复，依赖 T01 | `fix/rtp-sender-restart` | ① 定义重启识别条件，测试同 SSRC 序号重置、新 SSRC、旧包迟到及短暂停顿。② 接入 jitter、解包、解码和播放时钟重置，验证连续运行的客户端能在新流 SPS/PPS 与 IDR 到达后恢复显示。 |

## P1 · 完成预留功能

| 任务 | 建议分支 | 验证点与提交边界 |
| --- | --- | --- |
| T03 RTCP 关键帧反馈，依赖 T02 | `feat/rtcp-keyframe-feedback` | ① 验证 PLI/FIR 编码、目标 SSRC 和反馈限频。② localhost 实测接收端在丢包后发送反馈、测试发送端生成新的关键帧、接收端恢复播放。 |
| T04 RTCP Sender Report 与时钟映射，依赖 T02 | `feat/rtcp-sender-clock` | ① 测试 SR 解析、RTP 时间戳回绕和无可用锚点。② 在 localhost 发送真实 SR，验证收到的时钟映射与日志；在时钟同步的条件下验证延迟计算。 |
| T05 音频接收与播放 | `feat/rtp-audio-playback` | ① 定义一个首版音频格式和 SDP 或显式配置方式，用测试流验证 track 分流、时间戳和 PCM 解码。② 在 Windows 实际音频设备上验证输出、静音及关闭，回归视频播放。 |
| T06 音视频同步，依赖 T04、T05 | `feat/av-sync` | ① 用可控音视频时间戳验证同步策略和重同步。② 使用有同步标记的音视频流实测播放、暂停和恢复，记录偏差及验收阈值。 |
| T07 Windows 硬件解码 | `feat/windows-hw-decode` | ① 通过现有工厂接入首个 Windows 硬件后端并测试软件回退。② 用支持的 GPU 实播 H.264，日志确认硬件路径，验证分辨率切换和关闭。 |

## P2 · 浏览器 WebRTC 互通

| 任务 | 建议分支 | 验证点与提交边界 |
| --- | --- | --- |
| T08 确定互通范围与集成方案 | `docs/webrtc-interoperability` | 明确首个浏览器、支持的传输拓扑、信令方式和协议库，列出 SDP、ICE、DTLS-SRTP、STUN/TURN 的责任边界。验证本机能构建并运行所选库的官方示例，提交实验记录与实施方案。 |
| T09 浏览器到客户端的视频通路，依赖 T08 | `feat/webrtc-browser-video` | ① 与真实浏览器完成本机信令及安全媒体协商。② 验证 H.264 视频可解码显示、关闭可回收资源，并回归裸 RTP。 |
| T10 跨 NAT 连通，依赖 T09 | `feat/webrtc-nat-traversal` | ① 从不同网络验证 ICE/STUN 直连场景。② 在需要中继的网络验证 TURN，检查连接状态和实际媒体显示。 |

T05 的音频格式、T06 的同步阈值、T07 的硬件后端以及 P2 的互通目标在对应任务首个验证点明确。独立任务可以调整顺序，建议从 T01 开始。
