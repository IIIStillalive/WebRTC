# T05 · RTP 音频接收与播放

分支 `feat/rtp-audio-playback`，基线 `a4091b6`。

## 音频格式与播放路径

- 接收端通过 `--audio-ssrc` 显式配置一个 PCMU/8000 单声道轨道，使用 RTP 静态 payload type 0。视频应使用独立 SSRC 和动态 payload type。配置的音频 SSRC 与 PT 都匹配时，接收线程才将包送进音频乱序缓冲。[RFC 3551 §4.5.14](https://www.rfc-editor.org/rfc/rfc3551.html#section-4.5.14)
- 独立缓冲处理音频序号回绕与重复包。解码将每个 PCMU 字节扩展为一个有符号 16 位 PCM 样本。RTP 时间戳按 8 kHz 样本数推进，回绕不记为不连续。日志记录时间戳间隙，首版不补偿丢失的音频。
- Windows 默认 WaveOut 设备接收 PCM。最多有 6 个设备缓冲区，满时保留一个待写块，暂缓从有界音频乱序缓冲取包，接收循环仍继续处理网络。`--mute-audio` 保持设备运行并将零值 PCM 提交给设备。关闭前统计驱动已完成的缓冲区，再取消还在排队的缓冲区。[WaveOut 写入](https://learn.microsoft.com/en-us/windows/win32/api/mmeapi/nf-mmeapi-waveoutwrite) · [WaveOut 重置](https://learn.microsoft.com/en-us/windows/win32/api/mmeapi/nf-mmeapi-waveoutreset)
- 音频设备和视频使用独立的播放时钟，T06 负责同步和联动暂停。

## 复现

从项目根目录的 MSVC x64 开发者命令提示符配置并构建。此处使用本机已有的 vcpkg 依赖。

```bat
cmake -S . -B build-ninja/t05-nmake -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Debug ^
  -DCMAKE_TOOLCHAIN_FILE=G:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_INSTALLED_DIR=G:/WebRTC/build/vcpkg_installed -DVCPKG_MANIFEST_INSTALL=OFF
cmake --build build-ninja/t05-nmake
ctest --test-dir build-ninja/t05-nmake --output-on-failure
```

接收端和视频发送端在 `build-ninja\t05-nmake` 运行。先启动接收端，等 `WaveOut open`，再从项目根目录启动音频发送器，最后启动视频发送器。

```bat
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5404 --audio-ssrc=7001 --idle-exit-ms=5000
```

```bat
python tools/rtp_pcmu_sender.py 127.0.0.1 5404 --ssrc 7001 --packets 200 --seq-start 65530 --timestamp-start 4294967040
```

```bat
rtp_sender.exe test.mp4 127.0.0.1 5404
```

静音对照换用端口 5406，接收端追加 `--mute-audio`。日志中的 `completed_blocks` 与 `completed_samples` 由 WaveOut 驱动的完成状态计数，`played_pcm_peak` 是这些缓冲区提交给驱动时的 PCM 峰值。

## 实测结果

MSVC + NMake 构建成功，11/11 CTest 通过。普通和静音两组均在同一个 UDP 端口并发发送 PCMU 与 H.264。音频序号与时间戳在发送初期均跨过回绕点。每组音频收齐 200 个包，解码并完成 32,000 个样本，RTP 丢包与时间戳间隙计数均为 0。

| 场景 | WaveOut 完成的 PCM 块 | PCM 峰值 | 显示视频帧 |
| --- | ---: | ---: | ---: |
| 普通音频 | 200 | 4092 | 329 |
| 静音音频 | 200 | 0 | 326 |

两组的音频发送器、视频发送器和接收端均以 0 退出，WaveOut 关闭，两个工作线程正常结束。本地 MP4 回归播放了指定的 30 帧并以 0 退出。

提前关闭场景使用 RTP 端口 5410，接收端静音并限制显示 25 帧，音频发送器发送 300 个包。接收端退出时音频仍在发送，WaveOut 取消了 6 个在途缓冲区，设备关闭、工作线程正常结束，接收端退出码为 0。

日志位于 `build-ninja/t05-nmake/`，普通与静音场景分别使用 `t05-audible-` 和 `t05-muted-` 前缀，提前关闭和本地播放记录分别为 `t05-active-close-receiver.log` 与 `t05-local.log`。
