# T07 · Windows H.264 硬件解码

分支 `feat/windows-hw-decode`，基线 `348de7b`。

## 路径与回退

- `--hw-decode=d3d11va` 通过现有解码器工厂启用 D3D11VA。默认模式为软件解码。显式指定适配器时，以 DXGI 枚举和 LUID 核对实际打开的设备；DXGI 软件适配器会被拒绝。[DXGI 适配器标志](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/ne-dxgi-dxgi_adapter_flag)
- 设备创建或解码器初始化失败时尝试软件解码。FFmpeg 像素格式协商未提供 D3D11 表面时，使用可用的软件格式。只有 GPU 表面下载并转换成功的帧才打印 `output backend=d3d11va`，同时保留 PTS 供视频调度和 SR 测量使用。[FFmpeg 硬件解码示例](https://ffmpeg.org/doxygen/trunk/hw_decode_8c-example.html)
- 首版通过 GPU 到 CPU 的下载复用现有 YUV/OpenGL 渲染器。运行中 GPU 帧下载失败会报告解码器错误，设备丢失后的无缝切换属于后续范围。

## 复现

使用 [T05 的 MSVC + NMake 配置](t05_rtp_audio_playback.md)，将构建目录换成 `build-ninja/t07-nmake`。

```bat
cmake --build build-ninja/t07-nmake
ctest --test-dir build-ninja/t07-nmake --output-on-failure
cd build-ninja\t07-nmake
rtc_video_engine.exe test.mp4 shaders 30 --hw-decode=d3d11va --hw-adapter=0
rtc_video_engine.exe test.mp4 shaders 30 --hw-decode=d3d11va --hw-adapter=9999
make_reschange_media.exe t07-h264-reschange.ts --h264
rtc_video_engine.exe t07-h264-reschange.ts shaders 0 --hw-decode=d3d11va --hw-adapter=0
```

适配器 9999 用于本机不可用适配器对照。H.264 生成器选择 libx264 或 Windows 的 `h264_mf`。

RTP 测试在两个终端进行，先启动接收端，再启动发送端。

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5604 --rtcp-sr-port=5605 --measure-latency --hw-decode=d3d11va --idle-exit-ms=5000
rtp_sender.exe test.mp4 127.0.0.1 5604 --rtcp-sr-port=5605
```

## 实测结果

MSVC + NMake 构建成功，12/12 CTest 通过。实测 Windows 设备为 Intel UHD Graphics，DXGI 设备 ID `8086:9bc4`。

| 场景 | 结果 |
| --- | --- |
| 指定适配器 0 播放 1080p H.264 | D3D11VA 输出，显示 30 帧，退出 0。 |
| 指定不存在的适配器 9999 | 日志记录适配器不可用，切换到软件解码，显示 30 帧，退出 0。 |
| H.264 从 640×360 切换到 1280×720 | 两种尺寸均确认 D3D11VA 输出。解码 120 帧、显示 115 帧。渲染端切换尺寸，退出 0。 |
| localhost RTP + SR，1080p | D3D11VA 输出，交付 12,093 个 RTP 包，丢包 0，显示 270 帧。生成 10 个 SR 延迟样本，发送端和接收端退出 0。 |

日志位于 `build-ninja/t07-nmake/`，分别为 `t07-adapter0.log`、`t07-fallback.log`、`t07-hw-reschange.log` 和 `t07-hw-rtp.log`。
