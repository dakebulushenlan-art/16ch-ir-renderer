# 当前 macOS 版本实现说明

本文描述提交中的实际代码，不是 Windows 实现方案。公开代码没有附带个人 IR、录音或商业参考 IR。

## 模块索引

| 文件 | 当前职责 |
| --- | --- |
| `Sources/AppEntry.swift` | SwiftUI 主窗口、测量/设置独立窗口、监听卡片、SceneKit 三维预览 |
| `Sources/UIConfig.swift` | 集中文案、部分尺寸、16 声道显示名 |
| `Sources/ViewModel.swift` | 主线程应用状态、设备选择、会话、后台测量/离线任务、实时引擎生命周期 |
| `Sources/Models.swift` | 会话模型、IR 数据、音箱方向、监控/头追控制快照 |
| `Sources/AudioDevices.swift` | CoreAudio 设备枚举、UID、通道数与标称采样率 |
| `Sources/AudioQueues.swift` | 测量刺激播放、录音、离线结果回放 |
| `Sources/RealTimeAudio.swift` | HAL 输入/输出、分块与排队、监控控制、离散声道头追重映射、C++ 包装 |
| `Sources/RealtimeDSP/RealtimeDSP.cpp` | C++17 分区卷积；FFT 仍依赖 Apple Accelerate |
| `Sources/RealtimeDSP/include/RealtimeDSP.h` | 不暴露 C++ 类型的 C 接口 |
| `Sources/DSP.swift` | 扫频、逆扫频、离线 FFT 卷积 |
| `Sources/SessionSupport.swift` | 会话/IR 加载、统一缩放、反卷积提取 |
| `Sources/WaveIO.swift` | WAV 读写 |
| `Sources/HeadTrackerOSC.swift` | UDP OSC 接收和姿态解码 |

SwiftUI、AppKit、CoreAudio、AudioToolbox、AudioUnit、Accelerate、Network、SceneKit 是当前平台依赖；当前代码不是跨平台构建。

## 声道顺序

数字为对用户显示的 1-based 编号，数组索引为编号减一。WAV、IR 文件和音频输入均按此顺序，当前不读取扬声器掩码来重排。

| 编号 | 名称 | 默认方位角 | 仰角 |
| --- | --- | --- | --- |
| 1 | L | -30 | 0 |
| 2 | R | 30 | 0 |
| 3 | C | 0 | 0 |
| 4 | LFE | 不参与头追 | 不参与头追 |
| 5 | Ls | -110 | 0 |
| 6 | Rs | 110 | 0 |
| 7 | Lrs | -150 | 0 |
| 8 | Rrs | 150 | 0 |
| 9 | Lw | -60 | 0 |
| 10 | Rw | 60 | 0 |
| 11 | Ltf | -45 | 45 |
| 12 | Rtf | 45 | 45 |
| 13 | Ltm | -90 | 45 |
| 14 | Rtm | 90 | 45 |
| 15 | Ltr | -135 | 45 |
| 16 | Rtr | 135 | 45 |

单位为度。布局是默认 9.1.6 假设，不是从个人 IR 推导的实际房间位置。

## 实时信号链

选择的多声道输入 → 收集为固定大小 block → 输入 Solo/Mute → 头追声道重映射 → 16 组双耳 IR 卷积求和 → Trim/硬限幅 → Master Mute/Dim → 双声道队列 → 所选输出设备前两路。

- 默认 block 512，Trim 0，prefill 4；prefill/Trim 在全局设置。输入设备少于 IR 声道时仅处理可用前几路。
- 输入、IR、输出设备标称采样率必须匹配（判断差值小于 1 Hz）；没有重采样或独立设备时钟漂移补偿。
- HAL 回调帧长可与卷积 block 不同，Swift 输入暂存负责拼块，串行 `processingQueue` 执行卷积。控制状态由加锁快照读取。
- 输出启动后先输出静音；累计渲染达到 prefill 块数才进入有声输出。缺数据补零并计 underrun，当前不会自动重新预充。
- `StereoSampleQueue` 有锁、数组分配和整理；上限为 384000 个样本（48 kHz 双声道约 4 秒），超过丢弃旧数据。上游后台任务无同等有界队列约束。
- 输入表读取控制处理前的峰值，输出表读取主输出控制后的峰值。UI 更新约每 0.12 秒推送一次；峰值采用衰减显示。
- 任何 Solo 存在时只让 Solo 通道通过；当前 Solo 优先于该通道 Mute。Dim 系数 0.1，即 -20 dB。
- Solo A=1–10，B=11–16，C=5–16。组可编辑；当前组成员不持久化。

### C++ 卷积接口与计算

`RTConvolverCreate` 接收输入声道数、有效声道数、block、左右 IR 数组、统一 IR 长度和增益；失败返回空句柄并写错误文本。IR 数组各自按 `channel * irLength + sample` 排列，不是双耳交错。

`RTConvolverProcess` 每次必须接收恰好一个 block，输入 Float32 帧交错 `frames * inputChannels`，输出 Float32 帧交错 `frames * 2`。返回布尔成功状态。创建/销毁管理句柄生命周期，单个句柄含历史状态，不是无状态函数，也没有并发处理契约。

每个 IR 以 B 样本等长分区，FFT 长度 N=2B，分区数 P=ceil(IRLength/B)。当前使用完整长度的复数 FFT，虚部输入补零。每个输入声道的 FFT 写入 P 项历史环，频域按分区延迟乘加，左右各做一次 IFFT。逆变换仅归一化一次，系数 1/N；前 B 样本与前一块后 B 样本 overlap-add。

输出乘 Trim 线性增益后被硬限幅到 [-1,1]，再交给 Swift 主输出控制。IR 峰值小于 1 并不能保证多个声道求和后不削波。

## 测量与 IR 提取

默认 48 kHz、16ch、1 秒对数扫频、20–22000 Hz、前静音 0.10 秒、后静音 0.20 秒、IR 长度 4096、峰前保留 128 样本、刺激 -18 dBFS。

刺激按声道依次串行播放，每一节仅激励一个输出。先启动双声道录音，再播放多声道刺激；结束后多录后静音时长加约 150 ms。生成、测量和提取有进度状态，主要工作在后台任务中。

提取用与刺激电平一致的扫频反转并加指数包络作为逆扫频，对录音分段分别进行 FFT 卷积。每个声道寻找左右响应绝对值之和的峰；所有通道用最早峰减 `prePeakSamples` 得到同一个裁剪起点，再裁剪/补零到统一 IR 长度。

**共用裁剪起点和共用增益是关键行为。** 不能逐声道或逐耳对齐峰值，否则会破坏通道间传播时间差和双耳 ITD；不能分别归一化每个声道或左右耳，否则会破坏相对强度与 ILD。

保存前以所有声道、两耳的全局峰值计算单一缩放系数：峰值大于 0.25 时统一乘 0.25/峰值，否则不放大。渲染加载旧 IR 时也采用这个规则。输出仍为 Float32 WAV，不是 PCM24；幅度限制与存储位深是两个不同概念。缩小提取后的 IR 不能修复录音链路已产生的削波。

## 离线渲染

对输入 WAV 的前 `min(源声道数, IR数)` 路分别做左右耳完整 FFT 卷积后求和，保留卷积尾音。当前不是实时 C++ 引擎，而是 `DSP.swift` 的整段卷积。最终左右声道共用一个系数把输出全局峰值调整到 0.98，因此绝对电平与实时路径不同。当前离线路径不应用监听 Solo/Mute、Dim 或头追，且未检查源文件与 IR 采样率匹配。

## 文件协议

```text
<会话目录>/
  manifest.json
  stimulus_16ch.wav
  reference_sweep.wav
  recorded_stereo.wav
  ir/
    ir_ch01.wav ... ir_ch16.wav
  binaural_render.wav
```

`manifest.json` 使用 JSON，字段与 `MeasurementManifest` 完全对应。下面是默认值示例；文件名字段是真正的读取依据，声道数可配置。

```json
{
  "channels": 16,
  "sampleRate": 48000,
  "sweepSeconds": 1,
  "leadSilenceSeconds": 0.1,
  "tailSilenceSeconds": 0.2,
  "startFrequency": 20,
  "endFrequency": 22000,
  "irLength": 4096,
  "prePeakSamples": 128,
  "sweepLevelDB": -18,
  "stimulusFilename": "stimulus_16ch.wav",
  "recordedFilename": "recorded_stereo.wav"
}
```

`sweepLevelDB` 是可选字段；旧会话缺失时按 0 dB 解释。每个 IR 文件左耳为第一个声道、右耳为第二个声道。会话加载以 manifest 采样率为准，当前未逐一校验 IR WAV 采样率；参考 IR 路径则逐个检查采样率一致。

WAV 读取支持 RIFF/WAVE PCM16/24/32 和 Float32/64，包括 WAVE_FORMAT_EXTENSIBLE 子格式；写出为 little-endian Float32。当前没有 RF64、大文件流式 I/O、畸形输入完善防护，也没有自动声道重排。

## 头追与显示

UDP 8000，单条 OSC message，字符串按 4 字节补齐，数值为大端 `f`、`i`、`d`。三项或以上数值按 yaw、pitch、roll 解读，单位度，例如 `/ypr ,fff`。单数值地址包含 yaw 或 roll 时只更新对应轴，否则更新 pitch。未包含的轴保持原值。当前不支持 OSC bundle。

坐标为 x 右、y 上、z 前；方向向量为 `(sin(az)*cos(el), sin(el), cos(az)*cos(el))`。声场方向依序绕 Y(-yaw)、X(-pitch)、Z(-roll) 旋转，找角距离最近的 4 个参与音箱。权重为角距离平方的倒数，再以权重平方和开根归一化；精确命中只使用一个音箱。矩阵每 block 以 0.18 系数平滑，LFE 原样通过。

这是对现有离散 IR 方向的重映射近似，没有 Ambisonics 中间转换、显式头宽参数或额外双耳延迟模型，也没有连续方向测量数据。房间反射随完整 IR 一同混合。

三维预览以 SceneKit 基础几何组合头、耳、鼻、颈，房间六面半透明。鼠标拖动控制观察视角；姿态来自手动输入或 OSC。预览是控制状态显示，不参与声音计算。当前“归零”仅将数值设零，不是传感器校准偏移。

## 状态与界面

主窗口依次为实时渲染、输入/输出检测、头追、离线渲染、日志。前三项可折叠且默认展开，后两项默认收起；测量和设置独立弹窗。监听音箱按四行五列排布：

```text
L    ·    C       ·    R
Lw   Ltf  LFE     Rtf  Rw
Ls   Ltm  ·       Rtm  Rs
Lrs  Ltr  Reset   Rtr  Rrs
```

竖向表、数字不重复 dB 单位、S/M、Reset、主输出 Mute/Dim 和 Solo Group ABC。没有 Mute All 或可见的实时诊断文字面板。

UserDefaults 保存会话库目录、会话路径、实时输出 UID、IR 来源、头追启用/OSC 开关。实时输入、测量设备、高级数字参数、Solo Group 和姿态未保存。设备重新枚举时会为失效的实时输出 UID 选择替代项。

当前 IR 来源按钮触发引擎重新启动；普通会话下拉只更新选择，不自动热切换当前引擎。失败、资源加载以及更多边界见 `STATUS.md`。
