# T06 · 音视频同步

分支 `feat/av-sync`，基线 `c74c08c`。

## 同步策略

- 音频与视频分别用 8 kHz 和 90 kHz RTP 时间戳，通过各自的 Sender Report 映射到同一发送端时钟。音频设备游标是播放基准，视频根据该游标等待或赶上。带同步标记的两个发送器从同一个 Unix 毫秒时刻起播，并使用相同的 RTCP CNAME。[RTCP SR](https://www.rfc-editor.org/rfc/rfc3550.html#section-6.4.1) · [WaveOut 播放游标](https://learn.microsoft.com/en-us/windows/win32/api/mmeapi/nf-mmeapi-waveoutgetposition)
- 视频领先音频超过 5 ms 时等待。视频落后超过 60 ms 且有更新帧时跳过旧帧。缺少时钟、游标样本超过 100 ms 或偏差超过 2 秒时，视频回到原有时钟，等有效映射恢复后重新锁定。
- 同步模式暂停时停止音频设备输出、丢弃暂停前的待播块，并跳过暂停期间的音频包。恢复后从新收到的包重新预缓冲，视频随后跟随新的音频游标。预缓冲能力受音频发包频率与有界队列容量影响，本次测试用 20 ms/包。
- 偏差按视频交换缓冲时刻和 WaveOut 游标估计。测试以这里的设备与渲染时间戳为准。

## 复现

使用 [T05 的 MSVC + NMake 配置](t05_rtp_audio_playback.md)，将构建目录换成 `build-ninja/t06-nmake`。

```bat
cmake --build build-ninja/t06-nmake
ctest --test-dir build-ninja/t06-nmake --output-on-failure
cd build-ninja\t06-nmake
rtc_video_engine.exe test.mp4 shaders 0 --rtp=5504 --rtcp-sr-port=5505 --audio-ssrc=7001 --av-sync=750 --frame-capacity=32 --idle-exit-ms=4000
```

等接收端打印 `WaveOut open`，在项目根目录的 PowerShell 启动两个发送器。

```powershell
$start = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() + 5000
Start-Process python -ArgumentList @('tools/rtp_pcmu_sender.py','127.0.0.1','5504','--ssrc','7001','--packets','250','--rtcp-sr-port','5505','--sync-start-ms',"$start")
Start-Process .\build-ninja\t06-nmake\rtp_sender.exe -ArgumentList @('test.mp4','127.0.0.1','5504','--rtcp-listen=5506','--rtcp-sr-port=5505',"--sync-start-ms=$start")
```

两个发送器每秒各产生一个持续 100 ms 的标记，共五组。暂停场景将三处端口改为 5514、5515、5516，对接收端追加 `--pause-after=35 --pause-ms=750`。

## 实测结果

MSVC + NMake 构建成功，12/12 CTest 通过。实播验收阈值为锁定期间平均绝对偏差 ≤80 ms、最大绝对偏差 ≤250 ms，暂停结束至重新锁定 ≤1,800 ms。

| 场景 | 锁定帧数 | 平均绝对偏差 | 最大绝对偏差 | 恢复至重新锁定 |
| --- | ---: | ---: | ---: | ---: |
| 连续播放 | 117 | 7.212 ms | 50.641 ms | — |
| 暂停 750 ms 后恢复 | 80 | 5.776 ms | 41.812 ms | 799.492 ms |

两个场景均收到音频与视频的 SR，收发三进程均以 0 退出。暂停时跳过 39 个音频包，恢复后重新锁定。日志位于 `build-ninja/t06-nmake/` 的 `t06-normal-*` 和 `t06-pause-*`。

关闭同步模式的回归中，WaveOut 完成 32,000 个静音样本，PCM 峰值为 0，两路 RTP 均无丢包。本地 MP4 回归显示指定的 30 帧并以 0 退出。日志使用 `t06-regression-` 前缀。
