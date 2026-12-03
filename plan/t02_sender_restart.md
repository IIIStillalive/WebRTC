# T02 · RTP 发送端重启恢复

分支 `fix/rtp-sender-restart`，基线 `0262253`。

## 重启条件与恢复过程

- 当前流至少 750 ms 没有向前推进后，接收端才开始确认重启。候选包使用相同的 payload type，并在 250 ms 内收到同 SSRC、序号连续的下一包。
- SSRC 保持不变时，还要求序号跳变超过 256、RTP 时间戳回退至少 1 秒，并且候选首包携带 SPS。连续序号的短暂停顿可以恢复原流。
- 确认重启后，清理旧的乱序缓冲、H.264 解包及待处理队列状态。候选首包进入新流，解包器等待 SPS/PPS 和 IDR。解码线程重新打开解码器，主线程在显示新流首帧时重新锚定播放时钟。
- 重启后的 1 秒内会过滤明显偏离新流的旧包。裸 RTP 缺少可信的发送端重启标记，超过这个窗口的迟到包或序号、时间戳恰好与新流相近的旧包仍可能混淆。改用不同 payload type 也超出当前恢复条件。

## 验证命令

在 MSVC x64 开发者命令提示符下使用 [Phase 5 的 NMake 配置](phase5_report.md)。

```bat
cmake --build build-ninja/phase5-nmake
ctest --test-dir build-ninja/phase5-nmake --output-on-failure
```

实播时在构建目录开两个终端。每个场景用同一个接收端进程持续播放，开下一场景前重新启动接收端。

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5104 --jitter-delay-ms=100 --idle-exit-ms=5000
```

等接收端打印 `RTP input`，再运行发送端。第一次发送结束后等约 1.2 秒，执行第二次发送。

```bat
:: 同 SSRC，两次均执行此命令。
rtp_sender.exe test.mp4 127.0.0.1 5104 --mtu=1200

:: 新 SSRC，第二次改用此命令。
rtp_sender.exe test.mp4 127.0.0.1 5104 --mtu=1200 --ssrc=42

:: 普通暂停场景只启动一次发送端，序号连续。
rtp_sender.exe test.mp4 127.0.0.1 5104 --mtu=1200 --pause-at-frame=100 --pause-ms=1200
```

## 实测结果

MSVC + NMake 构建退出码为 0，7/7 CTest 通过。分类测试覆盖同 SSRC 重置、新 SSRC、确认窗口、迟到包和 RTP 序号与时间戳回绕。

| 场景 | RTP 包交付 | 丢包 | 重启次数 | 解码 / 显示帧 |
| --- | ---: | ---: | ---: | ---: |
| 同 SSRC 重启 | 24,186 | 0 | 1 | 664 / 652 |
| 新 SSRC 重启 | 24,186 | 0 | 1 | 664 / 646 |
| 发送暂停 1.2 秒后继续 | 12,093 | 0 | 0 | 332 / 323 |

两种重启场景都在同一接收进程中显示了初始流和重启后流的首帧。三个 RTP 场景的发送端和接收端退出码均为 0，接收端由 5 秒空闲阈值关闭。本地 MP4 回归测试显示了指定的 30 帧并以 0 退出。

日志在 `build-ninja/phase5-nmake/`，接收端文件为
`t02-same-ssrc-receiver.log`、`t02-new-ssrc-receiver.log`、
`t02-pause-receiver.log` 和 `t02-local.log`。
