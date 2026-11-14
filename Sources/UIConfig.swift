import SwiftUI

enum UIConfig {
    enum Texts {
        static let appWindowTitle = "16ch IR Renderer"
        static let appTitle = "16ch IR Renderer"
        static let measurementWindowTitle = "IR 测量"
        static let soloGroupWindowTitle = "Solo Group 设置"
        static let globalSettingsWindowTitle = "高级设置"

        static let mainSection = "实时渲染"
        static let sessionLibrary = "IR库"
        static let chooseDirectory = "选择目录"
        static let refreshSessions = "刷新IR列表"
        static let irTest = "IR测试"
        static let globalSettings = "全局设置"
        static let session = "IR会话"
        static let realtimeInput = "输入驱动"
        static let realtimeOutput = "输出驱动"
        static let startRealtime = "启动实时渲染"
        static let stopRealtime = "停止实时渲染"
        static let routeHint = "路由场景: 系统输出 -> 16 通道虚拟驱动 -> 本软件实时卷积 -> 所选输出设备前两路。"
        static let headTracking = "头部追踪 / 声场旋转"
        static let enableHeadTracking = "启用声场旋转"
        static let startOSC = "监听 OSC 8000"
        static let stopOSC = "停止 OSC"
        static let zeroHeadTracking = "归零"
        static let defaultStudio916 = "默认布局: 9.1.6 Mixing Room"
        static let headTrackingDebug = "手动 / OSC 调试"

        static let offlineSection = "离线渲染"
        static let chooseSource = "选择源文件"
        static let renderBinaural = "渲染双耳输出"
        static let playRendered = "使用主界面输出设备回放"
        static let logSection = "日志"
        static let emptyLog = "等待操作..."

        static let audioMonitor = "输入 / 输出检测"
        static let realtimeRunning = "实时渲染运行中"
        static let realtimeWaiting = "等待实时渲染"
        static let resetChannels = "Reset Channels"
        static let masterMute = "Mute"
        static let masterDim = "Dim"
        static let soloGroups = "Solo Groups"
        static let settingsEllipsis = "设置..."
        static let soloGroupHelp = "A 默认平面音箱；B 默认天空音箱；C 默认关 L/C/R/LFE "
        static let restoreDefaults = "恢复默认"

        static let measurementName = "新会话名"
        static let estimatedDuration = "预计时长"
        static let measurementInput = "测量输入"
        static let measurementOutput = "测量输出"
        static let generateSession = "生成测试会话"
        static let startMeasurement = "开始测试"
        static let reextractIR = "从当前所选会话重提取 IR"

        static let realtimeAdvanced = "实时渲染高级参数"
        static let measurementDefaults = "测量默认参数"
        static let realtimeAdvancedHint = "这些参数会在下一次启动实时渲染时生效。"
    }

    enum Layout {
        static let mainWindowMinWidth: CGFloat = 980
        static let mainWindowMinHeight: CGFloat = 700
        static let measurementWindowMinWidth: CGFloat = 720
        static let measurementWindowMinHeight: CGFloat = 320
        static let soloGroupWindowMinWidth: CGFloat = 500
        static let soloGroupWindowMinHeight: CGFloat = 360
        static let globalSettingsWindowMinWidth: CGFloat = 420
        static let globalSettingsWindowMinHeight: CGFloat = 190

        static let mainPadding: CGFloat = 12
        static let mainSpacing: CGFloat = 10
        static let sectionSpacing: CGFloat = 8
        static let standardLabelWidth: CGFloat = 80
        static let compactLabelWidth: CGFloat = 66
        static let sessionLibraryWidth: CGFloat = 420
        static let pathFieldWidth: CGFloat = 420
        static let channelTileWidth: CGFloat = 68
        static let outputMeterHeight: CGFloat = 108
        static let outputPanelWidth: CGFloat = 132
        static let logMinHeight: CGFloat = 120
        static let logMaxHeight: CGFloat = 160
    }

    static let speakerChannels: [(number: Int, name: String)] = [
        (1, "L"), (2, "R"), (3, "C"), (4, "LFE"),
        (5, "Ls"), (6, "Rs"), (7, "Lrs"), (8, "Rrs"),
        (9, "Lw"), (10, "Rw"), (11, "Ltf"), (12, "Rtf"),
        (13, "Ltm"), (14, "Rtm"), (15, "Ltr"), (16, "Rtr")
    ]
}
