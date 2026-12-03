# 16ch IR Renderer

一个跨平台（macOS SwiftUI & Windows x64 C++17 Direct2D/WASAPI）GUI 工具，用于测量、管理和加载 16 声道（9.1.6）双耳 IR，并进行实时或离线双耳渲染。

## 功能

- GUI 窗口
- 输入设备选择
- 输出设备选择
- 16 声道扫频测量刺激生成
- 通过所选输出设备播放测量刺激
- 通过所选输入设备录制双声道测量结果
- 自动反卷积并导出每个声道的双耳 IR
- 用导出的 IR 对多声道 WAV 做双耳离线渲染
- 实时 16ch 输入到双耳输出渲染
- 输入/输出检测、Solo/Mute、Solo Group
- OSC 头部追踪与离散声道声场旋转

## 会话目录结构

- `manifest.json`: 当前测量会话配置
- `stimulus_16ch.wav`: 16 声道串行扫频刺激
- `reference_sweep.wav`: 参考扫频
- `recorded_stereo.wav`: 双声道测量录音
- `ir/ir_ch01.wav ... ir_ch16.wav`: 每个声道对应的双耳 IR
- `binaural_render.wav`: 离线卷积后的双耳结果

## 使用流程

1. 在 GUI 里选择输入设备和输出设备。
2. 设置采样率、通道数、扫频时长、前后静音、IR 长度。
3. 点击“生成测量会话”。
4. 确认 16 声道测量链路已经建立好：输出设备进入待测链路，输入设备能录到双声道测量结果。
5. 点击“开始测试”。
6. 测量完成后，`ir/` 目录会生成每个声道的双耳 IR。
7. 在主界面选择该 IR 会话，用实时输入进行双耳渲染，或选择多声道 WAV 做离线渲染。

## 构建与运行

### Windows x64（当前分支）

Windows 版本位于 `windows/`，采用原生 Win32 + Direct2D / DirectWrite UI、WASAPI（兼容 16ch 虚拟 ASIO 桥接与 Quest OpenXR OSC 头追桥接）。构建需要 Visual Studio 2022（MSVC v143 / C++17）、Windows 11 SDK 与 CMake：

```powershell
powershell -ExecutionPolicy Bypass -File scripts/package-windows.ps1
```

打包产物位于 `dist/16ch-IR-Renderer-Windows/`（含 `16ch IR Renderer.exe`、`ir16_virtual_asio.dll`、`quest-osc-bridge.exe` 及自动单元测试验证）。

### macOS（`main` 分支）

macOS 版本最低 macOS 13，构建需要 Swift 6 工具链和 Apple SDK。
在仓库根目录运行：

```bash
swift build -c release
bash scripts/package-macos.sh
open "dist/16ch IR Renderer.app"
```

打包脚本会将可执行文件、`Info.plist` 和参考 IR 资源目录组合为 app，并进行本机临时签名。
该签名不等于 Developer ID 签名或公证，不能保证其他电脑直接通过 Gatekeeper。

## 文档

- [Windows 移植架构说明](docs/WINDOWS_ARCHITECTURE_PLAN.md)：Windows x64 模块边界、DSP、WASAPI/ASIO 与 OSC 桥接说明。
- [当前源码实现说明](docs/CURRENT_IMPLEMENTATION.md)：模块职责、信号流程、文件协议与参数。
- [Windows 版本需求](docs/WINDOWS_REQUIREMENTS.md)：功能和验收要求，不规定技术栈或实现方式。
- [已知限制与验证记录](docs/STATUS.md)：当前行为、尚未完成部分及验证范围。

默认会话库为用户音乐目录下的 `16ch IR Renderer/Sessions`。
会话库、所选会话、实时输出设备和 IR 来源会记住上次选择。
`Sources/UIConfig.swift` 集中管理部分文案和尺寸；具体布局在 `Sources/AppEntry.swift`。

## 参考 IR

主界面提供当前会话、Apple Music 参考 IR、Dolby Renderer 参考 IR 三个选项。
后两项仅预留加载框架，本仓库没有这些 IR，也没有个人测量数据。
资源路径为 `Sources/Resources/BuiltInIR/{AppleMusic,DolbyRenderer}/ir_ch01.wav` 至 `ir_ch16.wav`。
每个文件为对应输入通道的双声道响应，左耳在前、右耳在后，采样率须一致。
添加资源后重新打包；修改已签名 app 的内容会使原签名失效。

当前运行中点击来源会自动重新启动渲染引擎，存在短暂中断，并非无缝切换。
详细错误行为见验证记录。

## 注意

- 本工具不包含任何第三方商业渲染器、专有模型或厂商素材。
- 用户需确保所加载或测量的 IR 数据来源和使用方式合法。
- 源文件建议使用 WAV。
- 第一次录音时，macOS 可能会请求麦克风权限。
