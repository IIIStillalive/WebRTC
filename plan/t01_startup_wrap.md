# T01 · RTP 启动序号回绕

分支 `fix/rtp-startup-wrap`，基线为 `main` 上的 `ba2f80c`。

## 单元测试

在 MSVC x64 开发者命令提示符执行以下命令，构建目录沿用 [Phase 5 的 NMake 配置](phase5_report.md)。

```bat
cmake --build build-ninja/phase5-nmake
ctest --test-dir build-ninja/phase5-nmake --output-on-failure
```

新增用例 `jitter_startup_wrap` 在修复前因首个交付序号错误失败。修复后构建退出码为 0，CTest 退出码为 0，6/6 用例通过。用例覆盖先收到序号 0、再收到 65535、重复包、播放时跳过的缺包及迟到包。测试输入包含 5 次到包、3 次交付、3 次乱序、2 次重复或迟到，以及 1 次丢包。

## localhost 播放

每次在两个终端进入 `build-ninja\phase5-nmake`，先在接收端启动下面的命令，等待输出 `RTP input`，然后在发送端运行对应场景的命令。

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5004 --jitter-delay-ms=100 --idle-exit-ms=5000
```

```bat
:: 启动回绕乱序。发送器先生成 65535，再生成 0；逐对交换使 0 先到。
rtp_sender.exe test.mp4 127.0.0.1 5004 --mtu=1200 --seq-start=65535 --reorder-every=1

:: 普通顺序。先重新启动接收端，再运行这个命令。
rtp_sender.exe test.mp4 127.0.0.1 5004 --mtu=1200
```

| 场景 | 接收 / 交付 | 乱序 | 丢包 / 畸形 | 解码 / 显示帧 | 发送端 / 接收端退出码 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 启动回绕乱序 | 12093 / 12093 | 6046 | 0 / 0 | 332 / 270 | 0 / 0 |
| 普通顺序 | 12093 / 12093 | 0 | 0 / 0 | 332 / 227 | 0 / 0 |

两次均在发送结束后达到空闲阈值并正常回收工作线程。显示帧数包含既有渲染端的积压丢帧影响。日志分别位于 `build-ninja/phase5-nmake/t01-startup-wrap-{sender,receiver}.log` 和 `build-ninja/phase5-nmake/t01-ordered-{sender,receiver}.log`。
