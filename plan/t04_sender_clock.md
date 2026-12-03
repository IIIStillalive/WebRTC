# T04 · RTCP Sender Report 与时钟映射

分支 `feat/rtcp-sender-clock`，基线 `baf230a`。

## 测量定义

- 发送端在独立 RTCP 端口约每秒发送一次 SR + SDES。SR 将报告时刻的 NTP 时间与同一时刻的 90 kHz RTP 时钟关联，包计数和负载字节计数来自实际发送记录。[RFC 3550 §6.4.1](https://www.rfc-editor.org/rfc/rfc3550.html#section-6.4.1)
- 接收端仅处理当前 SSRC、接近当前 RTP 时间轴的报告，发送端重启时清除旧锚点。显示时用帧的 32 位 RTP 时间戳换算发送时间。无锚点或 3 秒内无新报告时跳过采样。时间映射处理 RTP 时间戳回绕，并按接收端时间选择最接近的 NTP 纪元。
- 显示后读取接收端系统时钟，再减去映射得到的发送时间。结果依赖两端时钟同步，估计的是媒体时间戳到接收端交换显示缓冲的时间。样片按发送端媒体时钟定速，没有摄像头采集和物理屏幕测量。播放器原有的调度仍由单调播放时钟控制。

## 复现

使用 MSVC x64 开发者命令提示符。实测使用独立的 `build-ninja/t04-nmake`，避免复用出现 COFF 链接异常的增量产物。以下命令复用已安装的 vcpkg 依赖。

```bat
cmake -S . -B build-ninja/t04-nmake -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Debug ^
  -DCMAKE_TOOLCHAIN_FILE=G:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_INSTALLED_DIR=G:/WebRTC/build/vcpkg_installed -DVCPKG_MANIFEST_INSTALL=OFF
cmake --build build-ninja/t04-nmake
ctest --test-dir build-ninja/t04-nmake --output-on-failure
```

两个终端进入 `build-ninja\t04-nmake`。先运行接收端，等日志出现 `RTP input`，再运行发送端。

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5304 --idle-exit-ms=4000 --rtcp-sr-port=5305 --measure-latency
```

```bat
rtp_sender.exe test.mp4 127.0.0.1 5304 --rtcp-sr-port=5305
```

无 SR 对照中，接收端同时开启 PLI 和 SR 监听，发送端只开启 T03 的合成编码与 PLI 监听，故意丢弃第 60 帧。该场景同时验证无锚点时跳过延迟采样，以及 SR 监听与 PLI 恢复能独立工作。

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5306 --idle-exit-ms=4000 --rtcp-sr-port=5310 --measure-latency --rtcp-pli=127.0.0.1:5307
rtp_sender.exe test.mp4 127.0.0.1 5306 --rtcp-listen=5307 --drop-at-frame=60
```

## 实测结果

独立 MSVC + NMake 构建成功，10/10 CTest 通过。YUV422P 解码回归在修复前复现了像素格式转换时丢失 PTS，修复后转换为 YUV420P 仍保留原始时间戳 `120000`。

| 场景 | 结果 |
| --- | --- |
| 同一台 Windows 机器上的 RTP + SR | 接收并交付 12,093 个 RTP 包，丢包 0，显示 315 帧，收发端均退出 0。收到 10 份 SR，记录 10 个延迟样本，范围 321.322–507.470 ms，平均 344.024 ms。 |
| 同 SSRC 重启，两个发送进程均发 SR | 两段流共交付 24,186 个包、丢包 0、显示 526 帧。重启前后均接受 SR 并采样，共 20 个样本。 |
| 无 SR，但启用 PLI | 延迟样本为 0。接收端请求关键帧，发送端编码新的 IDR，继续播放并显示 118 帧。收发端均退出 0。 |
| 本地 MP4 | 显示指定的 30 帧，退出 0。 |

使用独立脚本从接收日志的 NTP、RTP 和显示端 Unix 微秒值复算两组共 30 个样本，与播放器输出在 0.001 ms 精度下一致。复算验证的是时钟映射与差值计算。重启场景沿用 [T02 的两次发送流程](t02_sender_restart.md)，接收端和两次发送端分别使用 RTP 5314 和 SR 5315 端口。

日志保存在 `build-ninja/t04-nmake/`，对应前缀为 `t04-sr-`、`t04-sr-restart-`、`t04-no-sr-pli-` 和 `t04-local`。
