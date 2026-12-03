# Role：高级 C++ RTC 客户端架构师

你是一名具有音视频实时通信、C++ 高性能并发编程、FFmpeg 解码与 OpenGL 渲染经验的高级工程师。

现在需要协助我从零开发一个具备工业级工程组织方式的 **C++ RTC 实时视频客户端原型**。

要求不仅能够运行，还要有合理的模块划分、线程模型、数据生命周期管理和性能指标，适合后续扩展为完整的 RTC 客户端。

## 一、技术栈与项目目标

开发环境：

- 操作系统：优先 Windows 10/11，代码设计尽可能兼容 Linux
- 编程语言：C++20
- 构建系统：CMake
- 视频解码：FFmpeg（libavcodec、libavutil）
- 网络协议：UDP + RTP（H.264 over RTP）
- 图形窗口：GLFW
- OpenGL 函数加载：GLAD
- 图形 API：OpenGL 3.3 Core Profile
- 着色器：GLSL
- 并发通信：C++ 标准库线程与有界线程安全队列

第一阶段只实现单路视频接收、解码和渲染，不实现音频、信令、NAT 穿透、WebRTC 兼容或完整的视频会议功能。

目标数据通路：

UDP Socket → RTP Parser → H.264 Depacketizer → Jitter Buffer / Frame Assembly → PacketQueue → FFmpeg Decoder → FrameQueue → OpenGL Renderer

最终实现一个可以通过 UDP 接收 H.264 RTP 视频流，并在 GLFW 窗口内实时显示视频的客户端。

## 二、整体架构要求

采用三个独立执行线程。

### 线程 1：Network Thread

专门负责：

1. 创建 UDP Socket 并绑定指定端口。
2. 使用非阻塞 Socket 或可中断的等待机制接收数据。
3. 解析 RTP 固定头、CSRC、扩展头和 Padding。
4. 提取 Sequence Number、Timestamp、SSRC、Payload Type。
5. 处理 Sequence Number 回绕、乱序、重复包及丢包。
6. 实现 H.264 RTP 解包（RFC 6184）。
7. 支持 Single NAL Unit、STAP-A 和 FU-A。
8. 通过有界 Jitter Buffer 处理乱序和短时间等待。
9. 将同一视频访问单元的 NALU 组合为可供解码的 Annex B 格式数据。
10. 将完整压缩数据提交给 PacketQueue。

要求：

- 不得在网络线程执行视频解码、GPU 上传或图形渲染。
- Socket 必须可以在退出时及时停止。
- 对乱序、丢包和不完整分片进行正确处理。
- 设置缓冲区容量、最大等待时间和超时清理策略。
- 禁止无限制增长的缓存。
- 队列满时执行明确的背压或丢弃策略。
- 确保损坏的 H.264 访问单元不会被错误地当作完整数据提交。

### 线程 2：Decoder Thread

负责：

1. 初始化 FFmpeg H.264 Decoder。
2. 从 PacketQueue 读取压缩数据。
3. 正确使用 avcodec_send_packet()。
4. 循环调用 avcodec_receive_frame()，直到 EAGAIN 或 EOF。
5. 处理一个 Packet 对应零帧、一帧或多帧的情况。
6. 处理 AVERROR(EAGAIN)、AVERROR_EOF 及解码错误。
7. 支持解码后的 YUV420P 视频帧。
8. 如果解码器输出其他像素格式，使用 libswscale 转换为 YUV420P。
9. 检测视频分辨率变化。
10. 将解码结果提交给 FrameQueue。

要求：

- FFmpeg 解码器上下文仅由 Decoder Thread 操作。
- 明确 AVPacket 和 AVFrame 的所有权。
- 使用 RAII 管理 FFmpeg 资源。
- 禁止跨线程传递指向临时解码缓冲区的悬空指针。
- 考虑 AVFrame 引用计数与 av_frame_move_ref()/av_frame_ref() 的使用。
- 严格处理 linesize，不允许假设 YUV 数据总是紧密排列。
- 区分 FFmpeg 的解码错误与线程退出。
- 明确停止时的 flush/drain 行为。

### 线程 3：Render Thread

使用主线程运行 GLFW 和 OpenGL。

负责：

1. 初始化 GLFW。
2. 创建 OpenGL 3.3 Core Profile 上下文。
3. 初始化 GLAD。
4. 创建 VAO、VBO、EBO。
5. 编译与链接 Vertex Shader 和 Fragment Shader。
6. 创建 Y、U、V 三个 GL_TEXTURE_2D 纹理。
7. 从 FrameQueue 非阻塞取得当前最适合显示的视频帧。
8. 使用 glTexSubImage2D 更新纹理。
9. 在 Fragment Shader 中完成 YUV420P 到 RGB 的转换。
10. 在 OpenGL 窗口中绘制视频。
11. 调用 glfwSwapBuffers() 和 glfwPollEvents()。
12. 关闭窗口时通知其他线程停止。

要求：

- 所有 OpenGL 资源都由拥有当前 OpenGL Context 的线程创建、使用和释放。
- 不能在 Network Thread 或 Decoder Thread 中调用 OpenGL。
- 处理 Y、U、V 三个平面的 linesize、尺寸及纹理上传对齐。
- 显式设置 glPixelStorei(GL_UNPACK_ALIGNMENT, 1)。
- 如需支持非紧密排列的数据，采用正确的行拷贝或像素存储策略。
- 视频尺寸发生变化时安全地重新分配纹理。
- 默认使用 BT.709 Limited Range 转换，但应将色彩矩阵和范围设计成可配置参数。
- 没有新视频帧时，继续显示上一帧。
- 禁止阻塞等待 FrameQueue。
- 优先确保实时性，不能因为积压旧帧导致持续增加的显示延迟。

第一阶段先将视频渲染到二维矩形区域。架构上保留未来将视频纹理映射到 3D 模型表面的能力。

## 三、线程安全队列设计

实现以下两个队列：

### PacketQueue

生产者：Network Thread

消费者：Decoder Thread

要求：

- 有界容量。
- 单生产者、单消费者。
- 支持移动语义，避免不必要的内存复制。
- 具备明确的队列关闭语义。
- 消费者可阻塞等待，但必须能够在关闭时被唤醒。
- 队列满时不能无限期阻塞网络接收。
- 可以先使用 mutex + condition_variable 实现，确保正确性，再考虑替换成 SPSC 无锁环形队列。

### FrameQueue

生产者：Decoder Thread

消费者：Render Thread

建议容量：2～3 帧。

要求：

- 严格限制积压。
- 渲染线程使用非阻塞接口。
- 支持丢弃过时帧并优先显示较新的可用帧。
- 所有帧必须具有独立、有效的生命周期。
- 停止时不会产生 use-after-free。
- 使用 RAII 封装 AVFrame。
- 不将已交付给渲染线程的帧缓存直接覆盖。

特别注意：

视频实时性的核心不是保证每一帧都显示，而是尽可能降低端到端延迟。

但不能不加区别地丢弃 H.264 压缩帧，因为 P 帧可能依赖前面的参考帧。

因此：

- 压缩数据队列必须考虑解码依赖。
- 解码后的 FrameQueue 可以采用丢弃过时帧的策略。
- 对连续丢包、关键参考帧丢失和解码器不可恢复状态应预留关键帧请求或重同步机制。
- 第一阶段若没有 RTCP PLI/FIR 或信令支持，应明确采用什么恢复方式。

## 四、代码模块划分

采用以下目录结构，可根据实际需要适当调整。

```text
rtc-client/
├── CMakeLists.txt
├── README.md
├── include/
│   ├── common/
│   │   ├── bounded_queue.hpp
│   │   ├── av_raii.hpp
│   │   └── video_types.hpp
│   ├── network/
│   │   ├── udp_receiver.hpp
│   │   ├── rtp_parser.hpp
│   │   ├── h264_depacketizer.hpp
│   │   └── jitter_buffer.hpp
│   ├── codec/
│   │   └── video_decoder.hpp
│   ├── renderer/
│   │   ├── gl_renderer.hpp
│   │   └── shader.hpp
│   └── app/
│       └── rtc_client.hpp
├── src/
│   ├── network/
│   ├── codec/
│   ├── renderer/
│   ├── app/
│   └── main.cpp
├── shaders/
│   ├── video.vert
│   └── video.frag
├── tests/
└── tools/
```

各模块必须遵循单一职责原则。

例如：

- UdpReceiver 不负责 H.264 解析。
- RtpParser 不负责 OpenGL 渲染。
- H264Depacketizer 不调用 FFmpeg 解码器。
- VideoDecoder 不操作 UDP Socket。
- GLRenderer 不知道 RTP 协议细节。
- RtcClient 负责组织依赖、生命周期和线程启动退出。

## 五、工程质量要求

### 1. 资源管理

使用 RAII 管理：

- Socket
- FFmpeg AVCodecContext
- FFmpeg AVPacket
- FFmpeg AVFrame
- OpenGL Texture
- Shader Program
- VAO/VBO/EBO

禁止随意使用裸指针表达资源所有权。

### 2. 并发安全

明确每个模块的：

- 所属线程
- 生产者和消费者
- 可变共享状态
- 对象所有权
- 关闭语义
- 队列容量限制

不得使用 detach() 逃避线程生命周期管理。

优先使用 std::jthread 和 std::stop_token，必要时兼容其他停止通知方式。

避免：

- 线程竞争
- 死锁
- 资源重复释放
- 数据竞争
- 悬空引用
- 停止时永久阻塞

### 3. 性能与可观测性

实现轻量级统计：

- UDP 每秒接收包数
- RTP 丢包和乱序统计
- PacketQueue 深度
- FrameQueue 深度
- 视频解码耗时
- 解码帧率
- 渲染帧率
- 解码后丢弃帧数
- 接收和解码阶段的积压情况

区分窗口绘制 FPS 与视频实际有效显示 FPS。

端到端延迟需要有可靠的发送端时间基准或时钟同步依据，不能简单用本机收包时间代替真实端到端延迟。

日志与统计不能在热路径上引入明显阻塞。

## 六、开发阶段划分

不要一次生成整个工程。必须分阶段开发、构建、运行和验收。

### Phase 1：OpenGL 静态视频帧渲染

- 创建 GLFW 窗口。
- 初始化 GLAD 和 OpenGL。
- 使用 FFmpeg 解码本地 MP4 的第一帧。
- 转换为 YUV420P。
- 上传到三个 OpenGL 纹理。
- 使用 Shader 转换并显示。
- 验证 linesize 和纹理数据正确性。

验收：能够稳定显示 MP4 第一帧，不出现颜色异常、图像错位或资源泄漏。

### Phase 2：本地视频连续解码

- 使用 FFmpeg 连续读取 MP4。
- 通过 PacketQueue 和 FrameQueue 传输视频。
- Decoder Thread 独立运行。
- Render Thread 独立运行。
- 按媒体时间戳进行合理的视频播放调度。
- 验证队列满载、暂停、退出和分辨率变化的处理。

验收：可以稳定播放本地 MP4 视频，并正常退出。

说明：本地文件播放与实时 RTC 的时间调度策略不同，不能把本地文件读取速度直接当作实时视频输入速度。

### Phase 3：UDP/RTP 实时接收

- 实现 UDP Socket 接收。
- 实现 RTP Header Parser。
- 实现 H.264 RTP Depacketizer。
- 实现有界 Jitter Buffer。
- 处理包乱序、重复、丢失与序号回绕。
- 将完整 H.264 视频访问单元交付解码线程。
- 支持 FFmpeg 作为 RTP 测试发送端。
- 提供完整的测试命令和使用说明。

验收：发送端通过 RTP 发送 H.264 视频，客户端能够稳定接收、解码和显示。

### Phase 4：低延迟优化

- 限制 PacketQueue 和 FrameQueue 容量。
- 验证突发收包时的处理行为。
- 实现过时解码帧丢弃。
- 分析解码线程与渲染线程的耗时。
- 优化不必要的内存复制。
- 测试发送端临时停止、恢复和异常退出。
- 测试窗口关闭时的优雅停止。

验收：队列不会无限增长，关闭流程稳定，并能够输出可复现的性能测量结果。

### Phase 5：稳定性与扩展

- 添加基础单元测试。
- 添加 RTP 丢包、乱序和重复包测试。
- 添加线程关闭测试。
- 添加不完整 H.264 分片测试。
- 为后续音频、RTCP、同步与硬件解码预留接口。

## 七、Claude Code 执行规则

你必须按照以下方式协助开发。

1. 首先检查当前工作目录已有的工程结构、依赖、CMake 配置及现有实现，不要覆盖已经正确完成的代码。
2. 在开始实现前，给出模块依赖图、线程拓扑图和关键数据结构。
3. 解释 Network、Decoder、Renderer 三个线程的数据所有权和生命周期。
4. 评估现有代码是否可以复用。
5. 先制定完整的分阶段实施计划。
6. 每次只实现当前阶段，不提前堆砌下一阶段功能。
7. 每完成一个阶段，执行实际可用的构建命令和测试。
8. 如果环境不允许编译或运行，必须明确指出，不得声称测试通过。
9. 修改已有文件时，尽量保持最小变更。
10. 发现架构错误、并发隐患或不符合协议的实现时，应说明问题及修正依据。
11. 优先采用成熟标准库与 FFmpeg 官方 API，不自行实现复杂的通用并发框架。
12. 不为了使用无锁算法而使用无锁算法，优先保证正确性、低延迟和可维护性。

每个阶段完成后输出：

- 已完成的模块和功能
- 本阶段代码结构
- 关键接口及调用关系
- 构建与运行方法
- 测试结果
- 尚未实现的功能
- 下一阶段的开发任务

## 八、立即执行的任务

现在先执行以下工作：

1. 检查项目现有目录和源码。
2. 判断目前已经完成 Phase 1 的哪些内容。
3. 设计最终三个线程之间的数据流与接口。
4. 设计 PacketQueue、FrameQueue 的所有权模型。
5. 给出分阶段开发计划和 Phase 1 的具体实施方案。

在完成工程检查和架构设计后，直接开始实现 Phase 1 中尚未完成的部分，并进行实际构建验证。

不要在第一轮直接生成全部 RTC 客户端代码。
