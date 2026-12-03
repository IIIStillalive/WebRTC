# T03 · RTCP 关键帧反馈

分支 `feat/rtcp-keyframe-feedback` 基于 `1c60690`。

## 报文与恢复行为

- PLI 在 PSFB 公共头携带目标媒体 SSRC。FIR 的公共媒体 SSRC 为 0，目标 SSRC 和命令序号位于 FCI。接收端的丢包恢复使用 PLI。[RFC 4585 §6.3.1](https://www.rfc-editor.org/rfc/rfc4585.html#section-6.3.1) · [RFC 5104 §4.3.1](https://www.rfc-editor.org/rfc/rfc5104.html#section-4.3.1)
- RTP 接收端通过 `--rtcp-pli=IPv4:PORT` 指定控制端点。进入 IDR 恢复后每 500 ms 最多发送一次，恢复关键帧进入解码队列时停止。控制报文使用单个无填充的 reduced-size RTCP PSFB，适用于本项目显式配置的实验链路。[RFC 5506](https://www.rfc-editor.org/rfc/rfc5506.html)
- 如果关键帧因解码队列满而被丢弃，接收端继续请求并等待下一次带内 SPS/PPS 和 IDR。
- 合成测试发送器监听 PLI/FIR，校验目标 SSRC，并抑制同一请求方重复的 FIR 命令。刷新时重新初始化 Media Foundation H.264 编码器，使用当前帧生成新的 IDR，RTP 序号和时间戳继续递进。
- 常规 MP4 发送仍使用预编码样片。当前控制通路限于单目标 PLI/FIR。复合 RTCP、接收报告、SDP 协商与 SRTP 属于后续范围。

## 验证命令

在 MSVC x64 开发者命令提示符下使用 [Phase 5 的 NMake 配置](phase5_report.md)。

```bat
cmake --build build-ninja/phase5-nmake
ctest --test-dir build-ninja/phase5-nmake --output-on-failure
cd build-ninja\phase5-nmake
```

先启动接收端，等到 `RTP input` 后在第二个终端运行发送端。

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5204 --idle-exit-ms=3000 --rtcp-pli=127.0.0.1:5205
```

```bat
rtp_sender.exe test.mp4 127.0.0.1 5204 --rtcp-listen=5205 --drop-at-frame=60
```

无 PLI 对照使用同样的命令，接收端省略 `--rtcp-pli` 并将 RTP/RTCP 端口分别改为 5206/5207。FIR 测试使用端口 5208/5209，发送器省略丢帧选项，另用 UDP 注入错目标、正确目标和重复的 FIR 命令。

## 实测结果

MSVC + NMake 构建成功，8/8 CTest 通过。以下三组 localhost 实播的发送端和接收端均以 0 退出。

| 场景 | 控制行为 | 解码 / 显示帧 |
| --- | --- | ---: |
| 丢弃第 60 帧，启用 PLI | 接收端报告丢包并发送 PLI。发送端收到目标 SSRC `5a17beef` 的 PLI 后生成新 IDR，接收端在序号 127 恢复。 | 130 / 120 |
| 丢弃第 60 帧，禁用 PLI | 接收端进入等待 IDR，发送端未触发新的 IDR。 | 51 / 45 |
| 注入 FIR 测试命令 | 错目标和重复命令被忽略。正确目标收到一次新编码的 IDR。 | 134 / 122 |

日志保存在 `build-ninja/phase5-nmake/`，文件名前缀分别是 `t03-pli-`、`t03-disabled-` 和 `t03-fir-`。

普通 MP4 RTP 回归交付 12,093 个包、丢包为 0、显示 327 帧。直接打开本地 MP4 显示指定的 30 帧，两组均以 0 退出。对应日志是 `t03-mp4-rtp.log` 和 `t03-local.log`。
