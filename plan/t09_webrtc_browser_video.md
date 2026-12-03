# T09 · Edge 到原生播放器

`RTC_ENABLE_BROWSER_VIDEO=ON` 启用 libdatachannel v0.24.6 和 SRTP。接收端把完整 SDP 写入新建信令目录，从该目录读取 Edge 的 answer，确认单条 H.264/90000、packetization-mode 1 的视频轨。使用文件交换可以给 ICE 收集、等待 answer 和 DTLS 建连设同一个超时。手动复现见 [README](../README.md#edge-向播放器发送-webrtc-视频)。

轨回调把已解密的 RTP 交给容量 256 的队列，满时丢最旧包。网络线程校验协商 PT 和可用的 SDP SSRC，再走现有乱序缓冲和 H.264 解包。FFmpeg 解码并由 OpenGL 显示。需要 PLI 时在后续的安全媒体接收回调中发出，关闭窗口或浏览器断开后，程序先回收播放工作线程，再关闭 PeerConnection。

## 连接与失败处理

在 Windows x64、MSVC 14.52、Edge 158.0.4370.45 环境运行，Edge 使用虚拟摄像头和 T08 官方页面。最终构建复用本机已安装的 vcpkg 依赖。

| 操作 | 实测结果 |
| --- | --- |
| `--webrtc-check` 交换完整 SDP | ICE `completed`，`host → host`，DTLS `connected`，H.264 PT 96，正常关闭并退出 0 |
| 750 ms 内未提交 answer | 输出 `SDP answer timed out`，关闭并退出 1 |
| 提交无效 SDP | 输出 `invalid or unsupported SDP answer`，关闭并退出 1 |
| 重用信令目录 | 拒绝启动并退出 1 |
| 默认构建使用 `--webrtc` | 提示启用构建选项并退出 1 |

## 播放、断开与回归

| 命令（从项目根目录运行） | 实测结果 | 本地日志 |
| --- | --- | --- |
| `python temp/t09-browser.py build-ninja/t09-nmake/rtc_video_engine.exe --playback` | Edge 视频解码为 640×360，实际显示 30 帧，纹理校验通过，PPM 有非均匀像素，退出 0 | `temp/t09-playback.log` |
| `python temp/t09-browser.py build-ninja/t09-nmake/rtc_video_engine.exe --disconnect-only` | 明确关闭浏览器 PeerConnection 后，接收端报告断开，此前共显示 73 帧，两个工作线程回收，退出 0 | `temp/t09-disconnect.log` |
| `python temp/t09-rtp.py build-ninja/t07-nmake temp/t09-rtp-default.log` | 默认构建实际显示裸 RTP 30 帧，两端均退出 0 | `temp/t09-rtp-default.log` |
| `python temp/t09-rtp.py build-ninja/t09-nmake temp/t09-rtp-enabled.log` | 启用 WebRTC 的构建实际显示裸 RTP 30 帧，两端均退出 0 | `temp/t09-rtp-enabled.log` |
| `ctest --test-dir build-ninja/t07-nmake --output-on-failure` | 默认构建 12/12 通过，退出 0 | `temp/t09-disabled-ctest.log` |
| `ctest --test-dir build-ninja/t09-nmake --output-on-failure` | WebRTC 构建 12/12 通过，退出 0 | `temp/t09-enabled-ctest.log` |

组合实验中，紧接普通播放启动的断开用例曾在连通前超时。最终分别启动播放与断开测试，断开用例在媒体已发送后显式关闭 PeerConnection。跨 NAT 的直连与 TURN 中继由 T10 验收。
