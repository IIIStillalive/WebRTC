# T10 · STUN/TURN 与跨 NAT 验证

播放器在启动时读取 [README 中的 ICE 配置](../README.md#配置-stun-和-turn)。STUN 用于发现映射地址。TURN 使用服务签发的短时凭据获取中继地址。连接日志记录候选类型和 DTLS 状态，供现场验收核对。[ICE RFC 8445](https://www.rfc-editor.org/rfc/rfc8445.html) · [TURN RFC 8656](https://www.rfc-editor.org/rfc/rfc8656.html)

原生端 `relay` 模式限制 SDP 只发布本地 relay 候选，并在 ICE 完成提名后校验选中的本地候选类型。底层库仍可能发出直连 ICE 探测。当它最终选中直连路径时，应用关闭会话并报告原因。

## 本机实测

在 Windows x64 上使用 libjuice 1.7.4 临时服务和 Edge 158.0.4370.45 虚拟摄像头。信令及媒体两端均运行在同一台机器。

| 项目 | 结果 | 本地日志 |
| --- | --- | --- |
| `python temp/t10-ice.py` | STUN 服务实际处理 4 次 Binding 请求，原生端收集到 1 个 server-reflexive 候选。最终同机直连为 `host → host`，播放 30 帧并退出 0。四种错误端点在信令开始前被拒绝 | `temp/t10-stun.log` |
| `python temp/t10-ice.py relay` | 认证 TURN 服务处理 8 次 Allocate 请求，浏览器 answer 只含 relay 候选。原生端记录 `host → relay` 和 `DTLS connected`，实际播放 30 帧，OpenGL 纹理校验通过，退出 0。缺少密码在候选收集前退出 1 | `temp/t10-turn.log` |
| `python temp/t10-ice.py guard` | 原生端 offer 只含 relay 候选。底层最终选中非 relay 本地候选时，应用按预期拒绝开播并退出 1 | `temp/t10-turn-guard.log` |
| 默认 WebRTC 模式与两套 CTest | 未配置外部 ICE 服务时，Edge 同机播放仍显示 30 帧。默认构建与 WebRTC 构建各 12/12 通过 | `temp/t10-local-regression.log`、`temp/t10-default-ctest.log`、`temp/t10-webrtc-ctest.log` |
| `python temp/t09-rtp.py build-ninja/t09-nmake temp/t10-rtp.log` | 裸 RTP 播放 30 帧，发送与接收进程均退出 0 | `temp/t10-rtp.log` |

## 双网复测步骤

2026-12-08 确认结项。T10 以代码审查和同机实测结果交付，双端跨网直连与中继测试本次跳过。以下保留后续复测步骤。

1. 在独立网络上各启动一个端点，例如原生播放器接固定宽带，Edge 接手机数据网络。为双方配置可访问的 STUN，播放器使用环境变量，Edge 在本地测试页面的 `RTCPeerConnection` 配置中设置 `iceServers`。按 T09 的完整 SDP 流程，经受控通道交换 offer 和 answer。
2. 直连用例关闭 TURN。核对选中的候选对没有 relay，且路径通过实际 NAT 映射或探测获得的候选。记录两端候选类型、DTLS 状态、显示帧数及退出码。
3. 中继用例给 Edge 配置测试 TURN 的 `urls`、`username`、`credential`，并使用 `iceTransportPolicy: "relay"`。核对选中候选对包含 relay，保存同样的播放证据。日志和版本库只保留候选类型，SDP 与短时凭据留在受控的实验环境。
