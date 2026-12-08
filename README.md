# rtc_video_engine

这是一个面向 Windows 的 C++20 实时媒体接收与播放原型。你可以用它播放本地视频，也可以用仓库自带的发送器把 H.264 视频打包成 RTP，经 UDP 发送给播放器，观察包重排、丢包恢复、解码、渲染和超时退出。裸 RTP 模式可选接收 PCMU 单声道音频，并启用 RTCP 关键帧反馈、Sender Report 时钟映射与音视频同步。信令与浏览器互通见 [后续计划](TASK.md)。

输入和解码各占一个工作线程，主线程负责 GLFW 窗口与 OpenGL 渲染。RTP 包先经过乱序缓冲，再重组为 H.264 访问单元，随后由 FFmpeg 解码。渲染端以三张 `GL_R8` 纹理上传 YUV420P，在 GLSL 中转换为 RGB。压缩包和解码帧通过有界队列传递，帧队列满时丢弃最旧帧。

## 目录结构

| 路径 | 内容 |
| --- | --- |
| [`src/`](src) | C++ 实现。`main.cpp` 解析命令行，`app/` 管理线程和播放，`network/` 处理 RTP 分流、乱序缓冲、H.264 解包和 PCMU 解码，`codec/` 封装视频解码，`renderer/` 负责 OpenGL 渲染，`audio/` 输出 PCM 到 Windows 音频设备。 |
| [`include/`](include) | 与 `src/` 模块对应的头文件。`common/` 提供有界队列、播放时钟、视频类型和 FFmpeg 资源管理。 |
| [`shaders/`](shaders) | GLSL 顶点和片元着色器，包括 YUV 到 RGB 的转换。 |
| [`assets/`](assets) | 本地播放和 RTP 演示共用的 H.264 样片 `test.mp4`。 |
| [`tools/`](tools) | RTP 发送器、媒体信息探测、首帧导出和分辨率切换样片生成工具。 |
| [`tests/`](tests) | CTest 用例，覆盖乱序、序号回绕、重复包、丢包、H.264 解包与队列关闭。 |
| [`plan/`](plan) | 原始需求、架构说明、阶段报告和验证记录。 |
| [`temp/`](temp) | 针对原开发机器路径的构建脚本。其他机器可使用下文的命令。 |
| [`.vscode/`](.vscode) | VS Code 的本地 CMake 配置示例，使用前按机器调整路径。 |

根目录的 [`CMakeLists.txt`](CMakeLists.txt) 定义构建目标，[`vcpkg.json`](vcpkg.json) 声明 FFmpeg、GLFW、GLAD 依赖，[`TASK.md`](TASK.md) 记录待审核的后续任务。CMake 将程序、运行时 DLL、样片和着色器放在构建目录，构建目录由 Git 忽略。

## 配置与安装

### 1. 准备 Windows 工具链

- Windows 10/11 x64 和支持 OpenGL 3.3 Core 的显卡驱动。
- 安装 Git 和 Visual Studio 或 Build Tools，选择 **使用 C++ 的桌面开发**，确保已安装 MSVC x64、Windows SDK 和 CMake 工具。
- 从开始菜单打开 **x64 Native Tools Command Prompt for VS**。以下安装和运行示例使用 `cmd.exe`。用 `cl`、`cmake --version` 和 `nmake /?` 检查环境，项目要求 CMake 3.20 或更高版本。

### 2. 获取源码和 vcpkg

以下示例把仓库和 vcpkg 放在同一父目录。如果已经装过 vcpkg，设置 `VCPKG_ROOT` 指向实际安装目录即可。参考 [Microsoft 的 vcpkg 与 CMake 安装说明](https://learn.microsoft.com/en-us/vcpkg/get_started/get-started-vs)。

```bat
git clone https://github.com/IIIStillalive/WebRTC.git
git clone https://github.com/microsoft/vcpkg.git
set "VCPKG_ROOT=%CD%\vcpkg"
call "%VCPKG_ROOT%\bootstrap-vcpkg.bat"
cd WebRTC
```

### 3. 安装依赖、编译和运行测试

CMake 配置时，vcpkg 会读取项目清单并自动安装 `x64-windows` 依赖。首次配置需要下载和编译依赖。本示例使用仓库验证过的 MSVC + NMake 构建方式。

```bat
cmake -S . -B build-nmake -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Debug ^
  "-DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
  -DVCPKG_TARGET_TRIPLET=x64-windows
cmake --build build-nmake
ctest --test-dir build-nmake --output-on-failure
```

如果你已用同一工具链安装好依赖，可在配置时加上 `"-DVCPKG_INSTALLED_DIR=C:/path/to/vcpkg_installed"` 和 `-DVCPKG_MANIFEST_INSTALL=OFF` 复用现有依赖。使用 Ninja 时，另选一个构建目录并将生成器改成 `-G Ninja`。如果同一目录曾用过其他生成器，请为本次配置使用新的目录。完整验证记录见 [Phase 5 报告](plan/phase5_report.md)。

### 4. 先验证本地播放

```bat
cd build-nmake
rtc_video_engine.exe test.mp4 shaders 30
```

显示 30 帧后程序会退出。省略帧数或填 `0` 时，可按 Esc 或关闭窗口结束播放。第四个位置参数可指定 PPM 截图路径，例如 `rtc_video_engine.exe test.mp4 shaders 30 shot.ppm`。

## Edge 向播放器发送 WebRTC 视频

Windows x64 上使用与上文相同的工具链，另建目录并开启 WebRTC。vcpkg 端口需提供 libdatachannel 0.24.6，项目清单会启用其 `srtp` feature。

```bat
cmake -S . -B build-webrtc -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release ^
  "-DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" ^
  -DVCPKG_TARGET_TRIPLET=x64-windows -DRTC_ENABLE_BROWSER_VIDEO=ON
cmake --build build-webrtc
```

在项目根目录运行下面的命令。程序会创建全新的信令目录 `session-1` 并写入 `offer.sdp`，等对端就绪后打开播放器。每次运行使用新的目录名。

```bat
cd build-webrtc
rtc_video_engine.exe test.mp4 shaders 30 browser.ppm --webrtc=session-1 --webrtc-timeout-ms=30000 --idle-exit-ms=5000
```

用另一个终端按 [T08 上游实验](plan/t08_webrtc_interoperability.md#运行与结果) 在回环地址提供官方 `main.html`。在 Edge 打开该页面，从项目根目录的 PowerShell 运行以下命令，将剪贴板中的 offer JSON 粘贴到页面，点击 Submit 并允许使用测试摄像头。

```powershell
$signal = 'build-webrtc/session-1'
@{type='offer'; sdp=(Get-Content "$signal/offer.sdp" -Raw)} | ConvertTo-Json -Compress | Set-Clipboard
```

复制页面生成的完整 answer JSON，再在同一个 PowerShell 终端运行以下命令。接收端等文件改名完成后读取 SDP。

```powershell
$answer = Get-Clipboard -Raw | ConvertFrom-Json
[IO.File]::WriteAllText((Join-Path (Resolve-Path $signal) 'answer.tmp'), $answer.sdp)
Rename-Item "$signal/answer.tmp" 'answer.sdp'
```

协商完成后日志会报告 ICE 候选类型、DTLS 连接和 H.264 payload type。播放器显示 30 帧并保存 `browser.ppm`。把帧数设为 `0` 可持续播放，按 Esc 或关闭窗口退出。`--webrtc-check=DIR` 可单独验证连接并关闭会话。SDP 文件含 ICE 凭据和候选地址，实验结束后请清理本机信令目录。

同机验证使用一条 H.264 视频轨。信令超时涵盖 ICE 收集、等待 answer 和建立连接。WebRTC 模式下，配置的空闲超时从开始播放阶段起计时，收到有效 RTP 后刷新。

### 配置 STUN 和 TURN

启动播放器前，在同一个终端配置下面的环境变量。地址接受 DNS 名或 IPv4，省略端口时使用 3478。当前 TURN 使用 UDP。

| 环境变量 | 用途 |
| --- | --- |
| `RTC_WEBRTC_STUN_URL` | `stun:host[:port]`，用于收集 server-reflexive 候选 |
| `RTC_WEBRTC_TURN_URL` | `turn:host[:port]`，用于申请中继 |
| `RTC_WEBRTC_TURN_USERNAME`、`RTC_WEBRTC_TURN_PASSWORD` | TURN 服务签发的短时凭据。只通过进程环境传入 |
| `RTC_WEBRTC_ICE_POLICY` | 默认 `all`。设为 `relay` 时，原生端只发布本地 relay 候选，且只有 ICE 提名的本地候选确实为 relay 才开始播放 |

原生端日志会记录收集到的候选数量和最终候选对类型。本机 TURN 已实际中继播放。本次结项跳过两个独立网络之间的直连与中继测试。实测结果和跨网复测步骤见 [T10 验证记录](plan/t10_webrtc_nat_traversal.md)。

## 完整示例：本机 RTP 收发与超时退出

打开两个终端，都进入 `WebRTC\build-nmake`。先启动接收端，等日志出现 `RTP input` 后再启动发送端，以便收到开头的 SPS/PPS 和 IDR。UDP 使用单向数据报，这个示例通过地址和端口建立收发路径，无需握手。

**终端 1 · 接收并播放**

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5004 --jitter-delay-ms=30 --idle-exit-ms=5000
echo Receiver exit code: %ERRORLEVEL%
```

**终端 2 · 发送样片**

```bat
rtp_sender.exe test.mp4 127.0.0.1 5004 --mtu=1200
echo Sender exit code: %ERRORLEVEL%
```

```mermaid
flowchart TD
    A["接收端绑定 UDP 5004"] --> B{"绑定成功？"}
    B -->|否| C["报告绑定错误并退出"]
    B -->|是| D["发送端读取 MP4 并向 127.0.0.1:5004 发送 H.264 RTP"]
    D --> E["RTP 解析 → 乱序缓冲 → H.264 解包"]
    E --> F["PacketQueue → FFmpeg 解码 → FrameQueue"]
    F --> G["OpenGL 显示视频帧"]
    G --> H{"已显示首帧且连续 5000 ms 无 UDP 数据报？"}
    H -->|否| I["继续接收和渲染，等待发送结束或手动关闭"]
    I --> H
    H -->|是| J["关闭窗口，等待工作线程退出，打印统计"]
```

| 设置 | 行为 |
| --- | --- |
| `--rtp=5004` | 接收端绑定 `0.0.0.0:5004`。RTP 模式从网络读取，位置参数中的 `test.mp4` 用作占位。 |
| `127.0.0.1 5004` | 发送端目标是本机 UDP 5004。两台机器测试时，目标地址用接收机地址，并确保 UDP 端口可达。 |
| `--mtu=1200` | 发送端将单个 RTP 数据报大小限制为 1200 字节，较大的 H.264 NAL 使用 FU-A 分片。 |
| `--jitter-delay-ms=30` | 乱序缓冲的播放等待时间，单位为毫秒。用 `--jitter-capacity=N` 修改缓冲区容量，默认 64。 |
| `--idle-exit-ms=5000` | 从首帧显示后开始判断空闲。连续约 5000 ms 未收到 UDP 数据报时退出。设为 `0` 可关闭自动退出。首帧前无包时，可用 Esc 或关闭窗口退出。 |
| `--rtcp-pli=127.0.0.1:5005` | 可选。检测到画面丢失并等待 IDR 时，向指定的独立 IPv4 UDP 控制端口发送 PLI。 |
| `--rtcp-sr-port=5006` | 可选。接收端在独立 UDP 端口接收 Sender Report。发送端指定相同的端口，向 RTP 目标主机发报告。 |
| `--measure-latency` | 可选。接收端有有效 Sender Report 映射时记录发送时间戳到显示时间的估计值。两端时钟须同步。 |
| `--audio-ssrc=7001` | 可选。在同一个 RTP 端口接收指定 SSRC 的 PT 0（PCMU/8000 单声道），通过默认 Windows WaveOut 设备播放。视频使用另一个 SSRC。 |
| `--mute-audio` | 可选。开启音频时以静音方式运行，将零值 PCM 提交到同一个输出设备。 |
| `--av-sync=750` | 可选。以音频设备播放位置调度视频，数字是音频预缓冲时间（毫秒，1–1500）。需要 `--audio-ssrc`、`--rtcp-sr-port` 和发送端两路共同时钟的 SR。 |
| `--hw-decode=d3d11va` | 可选。请求 Windows D3D11VA 硬件解码 H.264，设置失败或格式不支持时回退到软件。 |
| `--hw-adapter=0` | 可选。和 `--hw-decode=d3d11va` 一起指定 DXGI 适配器索引。省略时使用默认设备。 |

正常发送时，发送端到达文件末尾后退出。若发送过程中无包的间隔先达到阈值，接收端也会退出。接收端达到空闲阈值时会打印 `no RTP packets for 5000 ms; stopping`，随后打印 `worker threads joined`、`frames_displayed` 和 RTP 统计。接收端退出码 `0` 表示正常结束，`1` 表示文件打开、UDP 绑定或窗口初始化失败，`2` 表示工作线程失败或整次运行未显示任何帧。

一次 Windows 本机实测中，发送端和接收端均以 `0` 退出。接收端收到全部 12,093 个 RTP 包并显示 332 帧，在发送端退出约 5 秒后结束。

### 常用诊断

- **模拟发送暂停**：给发送端追加 `--pause-at-frame=100 --pause-ms=7000`，对比 5000 ms 空闲退出和禁用空闲退出时的行为。
- **模拟发送端重启**：让接收端保持运行，发送端退出后等待约 1.2 秒，再启动第二次发送。默认保留 SSRC，追加 `--ssrc=42` 可模拟新 SSRC。接收端打印 `sender restart`，新流显示首帧后打印 `stream generation=1 first frame displayed`。完整命令见 [T02 验证记录](plan/t02_sender_restart.md)。
- **验证 RTCP 恢复**：用 `rtp_sender.exe test.mp4 127.0.0.1 5004 --rtcp-listen=5005 --drop-at-frame=60` 启动实时编码的合成画面，接收端追加 `--rtcp-pli=127.0.0.1:5005`。丢帧后接收端发送 PLI，合成发送器重新初始化编码器并发送新编码的 IDR。该演示需要 FFmpeg 的 Windows `h264_mf` 编码器。[T03 验证记录](plan/t03_rtcp_keyframe_feedback.md)
- **测量发送到显示的延迟**：在同一台机器上运行 RTP 收发示例，两端追加 `--rtcp-sr-port=5006`，接收端再追加 `--measure-latency`。接收端先打印 `accepted SR`，再打印 `sender_to_display_ms`。跨主机测量前需用外部时钟同步，两端的时钟偏差会直接进入结果。[T04 验证记录](plan/t04_sender_clock.md)
- **播放 RTP 音频**：接收端追加 `--audio-ssrc=7001`，在项目根目录另开一个终端执行 `python tools/rtp_pcmu_sender.py 127.0.0.1 5004 --ssrc 7001`，同时用原 `rtp_sender.exe` 命令发送视频。接收端追加 `--mute-audio` 可验证静音。[T05 验证记录](plan/t05_rtp_audio_playback.md)
- **验证音视频同步**：两路发送器在同一时刻分别发出白屏闪光和 400 Hz 短音，并发送共享时钟的 SR。开启 `--av-sync` 后，按空格暂停或恢复音视频。完整命令与偏差统计见 [T06 验证记录](plan/t06_av_sync.md)。
- **验证 Windows 硬解**：给本地或 RTP 播放命令追加 `--hw-decode=d3d11va`。日志出现 `output backend=d3d11va` 表示已解码并下载 GPU 帧。用 `make_reschange_media.exe reschange-h264.ts --h264` 可生成两种分辨率的 H.264 样片。[T07 验证记录](plan/t07_windows_hw_decode.md)
- **模拟包异常**：发送端支持 `--drop-every=N`、`--dup-every=N`、`--reorder-every=N` 和 `--seq-start=N`。接收端会报告丢包、重复包和乱序包计数，以及需要等待 IDR 的次数。
- **检查队列压力**：运行 `rtc_video_engine.exe test.mp4 shaders 120 --unpaced --packet-capacity=4 --frame-capacity=2`。默认压缩包队列容量为 24，解码帧队列容量为 3。
- **检查媒体和解码**：`probe_media.exe test.mp4` 打印媒体信息，`dump_first_frame.exe test.mp4 decoded` 导出 Y/U/V 三个 PGM 平面，`make_reschange_media.exe reschange.ts` 生成分辨率切换测试片段。

## 当前限制与扩展

RTP 输入需要带内 SPS/PPS，丢包后可能要等下一个可解码的 IDR。开播前的乱序缓冲可以处理初始序号回绕，例如先收到 `0`、随后收到 `65535` 时仍按 `65535 → 0` 交付。发送端重启通过静默时间、SSRC、序号和媒体时间戳识别，适用条件见 [T02 验证记录](plan/t02_sender_restart.md)。RTP 停止时 FFmpeg 中尚未输出的末尾帧可能缺失，重启前后的播放漂移需要按各自时间轴解读。

`RtcClient::Config` 提供关键帧请求回调、解码器工厂、可覆盖显示延迟测量的发送端时钟回调，以及显式音频轨道配置。同步模式依赖来自音频与视频的 RTCP SR 和可用的音频设备游标，缺少时钟时回退到视频调度。D3D11VA 帧经 CPU 内存转交给现有 OpenGL 渲染器，运行中下载失败会报错。后续实现及验收条件见 [TASK.md](TASK.md)。线程所有权、缓冲区和阶段验证详见 [架构说明](plan/architecture.md) 与 [阶段报告](plan/phase5_report.md)。
