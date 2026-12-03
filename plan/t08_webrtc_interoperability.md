# T08 · 浏览器 WebRTC 互通方案

## 首个目标

T09 先交付 **同一台 Windows x64 主机上，Microsoft Edge 向原生播放器发送一条 H.264 视频轨**。使用同机回环地址上的信令和 ICE host 候选。首版采用完整 SDP 的一次往返交换，等 ICE 收集完成后再发送 offer 或 answer。可以先用页面与终端的 JSON 复制粘贴完成联调。

原生端创建 `recvonly` 视频 offer，浏览器获取虚拟摄像头视频并生成 answer。媒体限定在双方协商出的 H.264，时钟 90 kHz，采用 `packetization-mode=1`。原生端从 SDP 获取实际动态 payload type，根据媒体轨和 SSRC 校验收到的包。音频、重协商和跨网连接放在后续验收范围。[WebRTC 视频编码要求](https://www.rfc-editor.org/rfc/rfc7742.html)

## 库与职责

选择 **libdatachannel v0.24.6**。本机 vcpkg 端口也是这个版本，便于固定实验和后续集成的依赖版本。采用 Windows x64、libjuice ICE、OpenSSL 和 libSRTP，启用媒体传输。T09 用独立构建选项引入 `LibDataChannel::LibDataChannel`，vcpkg 配置显式启用 `srtp` feature。[上游构建说明](https://github.com/paullouisageneau/libdatachannel/blob/v0.24.6/BUILDING.md) · [对应版本](https://github.com/paullouisageneau/libdatachannel/releases/tag/v0.24.6)

| 环节 | 责任 |
| --- | --- |
| 信令与 SDP | 项目定义本机交换格式并传递 `type` 和 `sdp`。浏览器与 libdatachannel 负责 offer/answer 状态、媒体协商和候选收集。[JSEP](https://www.rfc-editor.org/rfc/rfc9429.html) |
| ICE | 浏览器与 libjuice 执行候选收集、连通性检查和候选对选择。本机实验使用 host 候选。[ICE](https://www.rfc-editor.org/rfc/rfc8445.html) |
| DTLS-SRTP / SRTCP | 浏览器与 libdatachannel/OpenSSL/libSRTP 负责校验、握手和媒体保护。播放器接收已认证解密的 RTP，RTCP 反馈走同一个受保护的会话。[DTLS-SRTP](https://www.rfc-editor.org/rfc/rfc5764.html) |
| 视频输入与播放 | 项目在媒体轨回调后交接带所有权的 RTP 数据，经现有解析、乱序缓冲、H.264 解包、FFmpeg 解码和 OpenGL 渲染。 |
| STUN/TURN | T10 从运行配置注入服务及短时凭据。先在两张实际网络上验证直连候选，再在需要中继时确认 relay 候选和持续播放。[TURN](https://www.rfc-editor.org/rfc/rfc8656.html) |

## T09 验证点

1. **连接**。在 Windows x64 上打开可选 WebRTC 构建，使用 Edge 和虚拟摄像头交换完整 SDP。日志记录 H.264 协商结果、ICE 候选类型和 DTLS 到达 connected。增加信令超时、错误 SDP 和显式关闭的处理及测试。日志只记录诊断所需的状态与 codec，不存储完整 SDP。
2. **播放**。将解密后的 RTP 从媒体轨回调移交给原有网络工作线程。使用有界交接，回调只完成分类与所有权转移。按协商 PT 路由，保留乱序缓冲与 Annex B 访问单元的顺序。用相同的本机浏览器实播至少 30 帧并正常退出，监测普通关闭及断开后的资源释放。保持裸 RTP 构建和实播可回归。

测试和产品入口均在本机。正式播放器直接接收轨回调，官方示例的本地 UDP 转发用于验证上游协议库。

## 上游实验

官方 [media-receiver 示例](https://github.com/paullouisageneau/libdatachannel/tree/v0.24.6/examples/media-receiver) 会在浏览器与原生程序间收视频，再把解密后的 RTP 转发到 `127.0.0.1:5000`。C++ 和 HTML 均使用上游原版。

在 MSVC x64 开发者命令提示符内从本仓库根目录运行。实验复用本机的 OpenSSL；其他机器需填入自己的 OpenSSL 安装路径和仓库绝对路径。单独提供 OpenSSL 头文件目录，避免 Anaconda 的同名 stdbool.h 影响 MSVC C++ 编译。

```bat
git clone --depth 1 --branch v0.24.6 --recurse-submodules --shallow-submodules https://github.com/paullouisageneau/libdatachannel.git build-ninja/t08-libdatachannel
mkdir build-ninja\t08-openssl\include
xcopy G:\anaconda3\Library\include\openssl build-ninja\t08-openssl\include\openssl\ /E /I /Y
cmake -S build-ninja/t08-libdatachannel -B build-ninja/t08-upstream -G "NMake Makefiles" ^
  -DCMAKE_BUILD_TYPE=Release -DOPENSSL_ROOT_DIR=G:/anaconda3/Library ^
  -DOPENSSL_INCLUDE_DIR=G:/WebRTC/build-ninja/t08-openssl/include ^
  -DNO_TESTS=ON -DNO_EXAMPLES=OFF -DNO_MEDIA=OFF
cmake --build build-ninja/t08-upstream --target datachannel-media-receiver
```

源码固定为 `6b1e2e620f1e37f0eafeee702eaea0043cb305fd`。上游源码、构建产物和实验依赖位于 Git 忽略的构建目录。

MSVC 14.52 x64、CMake 4.4、OpenSSL 3.0.12 下，Release 构建退出码为 0，生成 `build-ninja/t08-upstream/examples/media-receiver/media-receiver.exe`。本机日志为 `temp/t08-build-retry.log`。

### 运行与结果

从仓库根目录在两个终端分别运行以下命令。第一个终端提供上游 HTML，第二个终端启动接收端。

```bat
python -m http.server 8765 --bind 127.0.0.1 --directory build-ninja/t08-libdatachannel/examples/media-receiver
```

```bat
set "PATH=G:\WebRTC\build-ninja\t08-upstream;G:\anaconda3\Library\bin;%PATH%"
build-ninja\t08-upstream\examples\media-receiver\media-receiver.exe
```

在 Edge 打开本机端口 8765 的 `/main.html`，粘贴接收端打印的 JSON offer，点击 Submit 并允许测试摄像头。等页面生成 answer 后，将 JSON 粘贴回接收端。交换 SDP 前启动本机 UDP 5000 端口的监听器，按协商 PT 检查 RTP 头与时间戳。结束时向接收端输入一个字符。

2026-12-03 在本机运行 `python temp/t08-browser.py`，由 Playwright 1.65.3 启动 Edge 158.0.4370.45，使用虚拟摄像头和原版上游页面。脚本自动交换 SDP，并检查浏览器统计与回环 UDP 收包。日志 `temp/t08-browser.log` 记录了以下结果。

| 检查 | 实测 |
| --- | --- |
| Edge 连接、ICE、DTLS | 均为 `connected`，候选对为 `host → host` |
| H.264 发送 | `video/H264`，Edge 统计已编码 67 帧 |
| 官方接收端 | `connected`，向 `127.0.0.1:5000` 转发的 RTP 中测得 120 包，PT 96，67 个不同时间戳，66 包的 marker 置位 |
| 退出 | 自动化脚本和官方接收端的退出码均为 0 |
| 项目回归 | `cmake --build build-ninja/t07-nmake` 后运行 `ctest --test-dir build-ninja/t07-nmake --output-on-failure`，12/12 通过，退出码 0。日志为 `temp/t08-ctest.log` |

此次实验验证到官方示例的 RTP 输出。T09 验收本项目内的解码与显示，T10 验收跨网直连和 TURN 中继。
