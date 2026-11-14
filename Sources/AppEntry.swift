import SwiftUI
import AppKit
import SceneKit

@main
struct IRRenderer16chApp: App {
    @StateObject private var model = AppViewModel()

    init() {
        NSApplication.shared.setActivationPolicy(.regular)
        NSApplication.shared.activate(ignoringOtherApps: true)
    }

    var body: some Scene {
        WindowGroup(UIConfig.Texts.appWindowTitle) {
            ContentView()
                .environmentObject(model)
                .frame(minWidth: UIConfig.Layout.mainWindowMinWidth, minHeight: UIConfig.Layout.mainWindowMinHeight)
                .onAppear {
                    model.loadDevices()
                    model.refreshSessions()
                    NSApplication.shared.activate(ignoringOtherApps: true)
                }
        }
        WindowGroup(UIConfig.Texts.measurementWindowTitle, id: "measurement") {
            MeasurementView()
                .environmentObject(model)
                .frame(minWidth: UIConfig.Layout.measurementWindowMinWidth, minHeight: UIConfig.Layout.measurementWindowMinHeight)
        }
        WindowGroup(UIConfig.Texts.soloGroupWindowTitle, id: "soloGroups") {
            SoloGroupSettingsView()
                .environmentObject(model)
                .frame(minWidth: UIConfig.Layout.soloGroupWindowMinWidth, minHeight: UIConfig.Layout.soloGroupWindowMinHeight)
        }
        WindowGroup(UIConfig.Texts.globalSettingsWindowTitle, id: "globalSettings") {
            GlobalSettingsView()
                .environmentObject(model)
                .frame(minWidth: UIConfig.Layout.globalSettingsWindowMinWidth, minHeight: UIConfig.Layout.globalSettingsWindowMinHeight)
        }
    }
}

struct ContentView: View {
    @EnvironmentObject private var model: AppViewModel
    @Environment(\.openWindow) private var openWindow
    @State private var showRealtime = true
    @State private var showMonitor = true
    @State private var showHeadTracking = true
    @State private var showOfflineRender = false
    @State private var showLog = false

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: UIConfig.Layout.mainSpacing) {
                Text(UIConfig.Texts.appTitle)
                    .font(.title3.bold())

                GroupBox {
                    DisclosureGroup(UIConfig.Texts.mainSection, isExpanded: $showRealtime) {
                        VStack(alignment: .leading, spacing: UIConfig.Layout.sectionSpacing) {
                            HStack {
                                labeledField(UIConfig.Texts.sessionLibrary, text: $model.sessionLibraryDirectory, width: UIConfig.Layout.sessionLibraryWidth)
                                Button(UIConfig.Texts.chooseDirectory) { model.chooseSessionLibraryDirectory() }
                                Button(UIConfig.Texts.refreshSessions) { model.refreshSessions() }
                                Button(UIConfig.Texts.irTest) {
                                    openWindow(id: "measurement")
                                }
                                Button(UIConfig.Texts.globalSettings) {
                                    openWindow(id: "globalSettings")
                                }
                            }
                            HStack {
                                Text("IR来源")
                                    .frame(width: UIConfig.Layout.standardLabelWidth, alignment: .leading)
                                Picker("", selection: $model.selectedIRSourceRaw) {
                                    ForEach(IRRenderSource.allCases) { source in
                                        Text(source.displayName).tag(source.rawValue)
                                    }
                                }
                                .pickerStyle(.segmented)
                                .frame(width: 430)
                                Text(model.selectedIRSource == .currentSession ? "使用会话库IR" : "内置IR未放入时会提示未安装")
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                            HStack {
                                Text(UIConfig.Texts.session)
                                    .frame(width: UIConfig.Layout.standardLabelWidth, alignment: .leading)
                                Picker("", selection: $model.selectedSessionID) {
                                    ForEach(model.availableSessions) { session in
                                        Text(session.displayName).tag(session.id)
                                    }
                                }
                                .disabled(model.selectedIRSource != .currentSession)
                            }
                            HStack {
                                Text(UIConfig.Texts.realtimeInput)
                                    .frame(width: UIConfig.Layout.standardLabelWidth, alignment: .leading)
                                Picker("", selection: $model.realtimeInputUID) {
                                    ForEach(model.inputDevices, id: \.uid) { device in
                                        Text(device.displayName).tag(device.uid)
                                    }
                                }
                            }
                            HStack {
                                Text(UIConfig.Texts.realtimeOutput)
                                    .frame(width: UIConfig.Layout.standardLabelWidth, alignment: .leading)
                                Picker("", selection: $model.realtimeOutputUID) {
                                    ForEach(model.outputDevices, id: \.uid) { device in
                                        Text(device.displayName).tag(device.uid)
                                    }
                                }
                            }
                            HStack {
                                labeledField("Block", text: $model.realtimeBlockSize, width: 100)
                                Text(model.realtimeStatus)
                                    .foregroundStyle(model.realtimeIsRunning ? .green : .secondary)
                            }
                            HStack {
                                Button(UIConfig.Texts.startRealtime) { model.startRealtimeRender() }
                                    .disabled(model.realtimeIsRunning || model.availableSessions.isEmpty)
                                Button(UIConfig.Texts.stopRealtime) { model.stopRealtimeRender() }
                                    .disabled(!model.realtimeIsRunning)
                            }
                            Text(UIConfig.Texts.routeHint)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                        .padding(.top, 6)
                    }
                }

                GroupBox {
                    DisclosureGroup(UIConfig.Texts.audioMonitor, isExpanded: $showMonitor) {
                        AudioMonitorView()
                            .environmentObject(model)
                            .padding(.top, 6)
                    }
                }

                GroupBox {
                    DisclosureGroup(UIConfig.Texts.headTracking, isExpanded: $showHeadTracking) {
                        HeadTrackingView()
                            .environmentObject(model)
                            .padding(.top, 6)
                    }
                }

                GroupBox {
                    DisclosureGroup(UIConfig.Texts.offlineSection, isExpanded: $showOfflineRender) {
                        VStack(alignment: .leading, spacing: 7) {
                            HStack {
                                labeledField("Source", text: $model.sourceFilePath, width: UIConfig.Layout.pathFieldWidth)
                                Button(UIConfig.Texts.chooseSource) { model.chooseSourceFile() }
                            }
                            HStack {
                                labeledField("Render Out", text: $model.renderedFilePath, width: UIConfig.Layout.pathFieldWidth)
                            }
                            HStack {
                                Button(UIConfig.Texts.renderBinaural) { model.renderBinaural() }
                                    .disabled(model.isRendering || model.availableSessions.isEmpty)
                                Button(UIConfig.Texts.playRendered) { model.playRendered() }
                            }
                            ProgressView(value: model.renderProgress)
                            Text(model.renderStatus)
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                        .padding(.top, 6)
                    }
                }

                GroupBox {
                    DisclosureGroup(UIConfig.Texts.logSection, isExpanded: $showLog) {
                        ScrollView {
                            Text(model.logText.isEmpty ? UIConfig.Texts.emptyLog : model.logText)
                                .font(.system(.body, design: .monospaced))
                                .frame(maxWidth: .infinity, alignment: .topLeading)
                                .textSelection(.enabled)
                        }
                        .frame(maxWidth: .infinity, minHeight: UIConfig.Layout.logMinHeight, maxHeight: UIConfig.Layout.logMaxHeight)
                        .padding(.top, 6)
                    }
                }
            }
            .padding(UIConfig.Layout.mainPadding)
            .controlSize(.small)
        }
    }

    private func labeledField(_ title: String, text: Binding<String>, width: CGFloat) -> some View {
        HStack(spacing: 8) {
            Text(title)
                .frame(width: UIConfig.Layout.standardLabelWidth, alignment: .leading)
            TextField(title, text: text)
                .textFieldStyle(.roundedBorder)
                .frame(width: width)
        }
    }

    private func fmt(_ value: Float) -> String {
        String(format: "%.4f", value)
    }
}

struct HeadTrackingView: View {
    @EnvironmentObject private var model: AppViewModel
    @State private var showHeadTrackingDebug = false

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            HeadPoseAvatarView(
                yaw: Double(model.headTrackingYaw) ?? 0,
                pitch: Double(model.headTrackingPitch) ?? 0,
                roll: Double(model.headTrackingRoll) ?? 0,
                active: model.headTrackingEnabled
            )
            .frame(width: 500, height: 300)

            VStack(alignment: .leading, spacing: 7) {
                HStack {
                    Toggle(UIConfig.Texts.enableHeadTracking, isOn: $model.headTrackingEnabled)
                    Button(model.headTrackingOSCEnabled ? UIConfig.Texts.stopOSC : UIConfig.Texts.startOSC) {
                        model.headTrackingOSCEnabled ? model.stopHeadTrackingOSC() : model.startHeadTrackingOSC()
                    }
                    Button(UIConfig.Texts.zeroHeadTracking) {
                        model.zeroHeadTracking()
                    }
                }
                Text(UIConfig.Texts.defaultStudio916)
                    .font(.caption)
                    .foregroundStyle(.secondary)
                Text(model.headTrackingStatus)
                    .font(.caption.monospaced())
                    .foregroundStyle(model.headTrackingOSCEnabled ? .green : .secondary)
                    .lineLimit(1)
                DisclosureGroup(UIConfig.Texts.headTrackingDebug, isExpanded: $showHeadTrackingDebug) {
                    HStack {
                        labeledField("Yaw", text: $model.headTrackingYaw)
                        labeledField("Pitch", text: $model.headTrackingPitch)
                        labeledField("Roll", text: $model.headTrackingRoll)
                    }
                    .padding(.top, 4)
                }
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func labeledField(_ title: String, text: Binding<String>) -> some View {
        HStack(spacing: 4) {
            Text(title)
            TextField(title, text: text)
                .textFieldStyle(.roundedBorder)
                .frame(width: 58)
        }
    }
}

struct HeadPoseAvatarView: NSViewRepresentable {
    let yaw: Double
    let pitch: Double
    let roll: Double
    let active: Bool

    func makeCoordinator() -> Coordinator {
        Coordinator()
    }

    func makeNSView(context: Context) -> SCNView {
        let view = LockedOrbitSCNView()
        view.scene = context.coordinator.makeScene()
        view.allowsCameraControl = false
        view.autoenablesDefaultLighting = false
        view.backgroundColor = NSColor(calibratedWhite: 0.18, alpha: 1.0)
        view.antialiasingMode = .multisampling4X
        view.dragHandler = { deltaX, deltaY in
            context.coordinator.orbit(deltaX: deltaX, deltaY: deltaY)
        }
        updateNSView(view, context: context)
        return view
    }

    func updateNSView(_ nsView: SCNView, context: Context) {
        context.coordinator.update(yaw: yaw, pitch: pitch, roll: roll, active: active)
    }

    final class Coordinator {
        private let headPivot = SCNNode()
        private let roomNode = SCNNode()
        private let cameraOrbit = SCNNode()
        private let activeMaterial = SCNMaterial()
        private let idleMaterial = SCNMaterial()
        private var orbitYaw: CGFloat = -0.46
        private var orbitPitch: CGFloat = -0.20

        func makeScene() -> SCNScene {
            let scene = SCNScene()
            scene.rootNode.addChildNode(makeCameraRig())
            scene.rootNode.addChildNode(makeLights())
            scene.rootNode.addChildNode(makeRoom())
            scene.rootNode.addChildNode(makeHead())
            return scene
        }

        func update(yaw: Double, pitch: Double, roll: Double, active: Bool) {
            SCNTransaction.begin()
            SCNTransaction.animationDuration = 0.08
            headPivot.eulerAngles = SCNVector3(
                CGFloat(-pitch * .pi / 180.0),
                CGFloat(yaw * .pi / 180.0),
                CGFloat(roll * .pi / 180.0)
            )
            roomNode.opacity = active ? 0.72 : 0.42
            SCNTransaction.commit()
        }

        func orbit(deltaX: CGFloat, deltaY: CGFloat) {
            orbitYaw += deltaX * 0.008
            orbitPitch = min(0.45, max(-0.55, orbitPitch + deltaY * 0.006))
            SCNTransaction.begin()
            SCNTransaction.animationDuration = 0
            cameraOrbit.eulerAngles = SCNVector3(orbitPitch, orbitYaw, 0)
            SCNTransaction.commit()
        }

        private func makeCameraRig() -> SCNNode {
            cameraOrbit.position = SCNVector3(0, 0.50, 0)
            cameraOrbit.eulerAngles = SCNVector3(orbitPitch, orbitYaw, 0)

            let cameraNode = SCNNode()
            cameraNode.camera = SCNCamera()
            cameraNode.camera?.usesOrthographicProjection = true
            cameraNode.camera?.orthographicScale = 2.0
            cameraNode.position = SCNVector3(0, 0, 4.25)
            let target = SCNNode()
            target.position = SCNVector3(0, 0.50, 0)
            cameraOrbit.addChildNode(target)
            let constraint = SCNLookAtConstraint(target: target)
            constraint.isGimbalLockEnabled = true
            cameraNode.constraints = [constraint]
            cameraOrbit.addChildNode(cameraNode)
            return cameraOrbit
        }

        private func makeLights() -> SCNNode {
            let parent = SCNNode()

            let key = SCNNode()
            key.light = SCNLight()
            key.light?.type = .area
            key.light?.intensity = 720
            key.light?.color = NSColor(calibratedWhite: 0.92, alpha: 1)
            key.position = SCNVector3(-1.8, 2.2, 2.8)
            parent.addChildNode(key)

            let fill = SCNNode()
            fill.light = SCNLight()
            fill.light?.type = .omni
            fill.light?.intensity = 95
            fill.position = SCNVector3(1.8, 1.0, 1.8)
            parent.addChildNode(fill)

            let ambient = SCNNode()
            ambient.light = SCNLight()
            ambient.light?.type = .ambient
            ambient.light?.intensity = 75
            ambient.light?.color = NSColor(calibratedWhite: 0.55, alpha: 1)
            parent.addChildNode(ambient)

            return parent
        }

        private func makeRoom() -> SCNNode {
            let parent = roomNode
            let width: Float = 3.35
            let height: Float = 1.78
            let length: Float = 2.65
            let centerY: Float = 0.38
            parent.addChildNode(makeRoomPlane(width: width, height: length, position: SCNVector3(0, centerY - height / 2, 0), euler: SCNVector3(-Float.pi / 2, 0, 0), alpha: 0.34))
            parent.addChildNode(makeRoomPlane(width: width, height: length, position: SCNVector3(0, centerY + height / 2, 0), euler: SCNVector3(Float.pi / 2, 0, 0), alpha: 0.14))
            parent.addChildNode(makeRoomPlane(width: width, height: height, position: SCNVector3(0, centerY, -length / 2), euler: SCNVector3(0, 0, 0), alpha: 0.28))
            parent.addChildNode(makeRoomPlane(width: width, height: height, position: SCNVector3(0, centerY, length / 2), euler: SCNVector3(0, Float.pi, 0), alpha: 0.16))
            parent.addChildNode(makeRoomPlane(width: length, height: height, position: SCNVector3(-width / 2, centerY, 0), euler: SCNVector3(0, Float.pi / 2, 0), alpha: 0.24))
            parent.addChildNode(makeRoomPlane(width: length, height: height, position: SCNVector3(width / 2, centerY, 0), euler: SCNVector3(0, -Float.pi / 2, 0), alpha: 0.24))
            parent.addChildNode(makeRoomEdges(width: width, height: height, length: length, centerY: centerY))
            return parent
        }

        private func makeRoomPlane(width: Float, height: Float, position: SCNVector3, euler: SCNVector3, alpha: CGFloat) -> SCNNode {
            let plane = SCNPlane(width: CGFloat(width), height: CGFloat(height))
            let material = SCNMaterial()
            material.lightingModel = .constant
            material.diffuse.contents = NSColor(calibratedWhite: 0.68, alpha: 1)
            material.emission.contents = NSColor(calibratedWhite: 0.22, alpha: 1)
            material.transparency = alpha
            material.isDoubleSided = true
            plane.materials = [material]
            let node = SCNNode(geometry: plane)
            node.position = position
            node.eulerAngles = euler
            return node
        }

        private func makeRoomEdges(width: Float, height: Float, length: Float, centerY: Float) -> SCNNode {
            let x = width / 2
            let y0 = centerY - height / 2
            let y1 = centerY + height / 2
            let z = length / 2
            let points = [
                SCNVector3(-x, y0, -z), SCNVector3(x, y0, -z), SCNVector3(x, y0, z), SCNVector3(-x, y0, z),
                SCNVector3(-x, y1, -z), SCNVector3(x, y1, -z), SCNVector3(x, y1, z), SCNVector3(-x, y1, z)
            ]
            let indices: [Int32] = [
                0, 1, 1, 2, 2, 3, 3, 0,
                4, 5, 5, 6, 6, 7, 7, 4,
                0, 4, 1, 5, 2, 6, 3, 7
            ]
            let source = SCNGeometrySource(vertices: points)
            let element = SCNGeometryElement(indices: indices, primitiveType: .line)
            let geometry = SCNGeometry(sources: [source], elements: [element])
            let material = SCNMaterial()
            material.lightingModel = .constant
            material.diffuse.contents = NSColor(calibratedWhite: 0.78, alpha: 0.95)
            material.emission.contents = NSColor(calibratedWhite: 0.48, alpha: 1)
            geometry.materials = [material]
            return SCNNode(geometry: geometry)
        }

        private func makeHead() -> SCNNode {
            activeMaterial.diffuse.contents = NSColor(calibratedRed: 0.78, green: 0.78, blue: 0.76, alpha: 1)
            activeMaterial.emission.contents = NSColor(calibratedWhite: 0.08, alpha: 1)
            activeMaterial.roughness.contents = 0.72
            idleMaterial.diffuse.contents = NSColor(calibratedRed: 0.48, green: 0.48, blue: 0.47, alpha: 1)

            let head = SCNNode(geometry: SCNSphere(radius: 0.27))
            head.geometry?.materials = [activeMaterial]
            head.scale = SCNVector3(0.86, 1.12, 0.82)
            head.position = SCNVector3(0, 0.74, 0)
            headPivot.addChildNode(head)

            let jaw = SCNNode(geometry: SCNBox(width: 0.32, height: 0.22, length: 0.30, chamferRadius: 0.09))
            jaw.geometry?.materials = [activeMaterial]
            jaw.position = SCNVector3(0, 0.48, 0.02)
            headPivot.addChildNode(jaw)

            let neck = SCNNode(geometry: SCNCylinder(radius: 0.13, height: 0.34))
            neck.geometry?.materials = [activeMaterial]
            neck.position = SCNVector3(0, 0.25, -0.02)
            headPivot.addChildNode(neck)

            let nose = SCNNode(geometry: SCNCone(topRadius: 0.0, bottomRadius: 0.055, height: 0.17))
            nose.geometry?.materials = [directionMaterial()]
            nose.eulerAngles.x = .pi / 2
            nose.position = SCNVector3(0, 0.70, 0.27)
            headPivot.addChildNode(nose)

            addEar(side: -1)
            addEar(side: 1)

            headPivot.position = SCNVector3(0, 0, 0)
            headPivot.scale = SCNVector3(1.18, 1.18, 1.18)
            return headPivot
        }

        private func addEar(side: Float) {
            let ear = SCNNode(geometry: SCNSphere(radius: 0.075))
            ear.geometry?.materials = [activeMaterial]
            ear.scale = SCNVector3(0.62, 1.15, 0.32)
            ear.position = SCNVector3(side * 0.25, 0.70, 0.0)
            headPivot.addChildNode(ear)

            let inner = SCNNode(geometry: SCNTorus(ringRadius: 0.044, pipeRadius: 0.008))
            inner.geometry?.materials = [directionMaterial(alpha: 0.32)]
            inner.eulerAngles.y = .pi / 2
            inner.position = SCNVector3(side * 0.258, 0.70, 0.004)
            headPivot.addChildNode(inner)
        }

        private func directionMaterial(alpha: CGFloat = 0.88) -> SCNMaterial {
            let material = SCNMaterial()
            material.diffuse.contents = NSColor(calibratedRed: 0.96, green: 0.62, blue: 0.22, alpha: alpha)
            material.emission.contents = NSColor(calibratedRed: 0.25, green: 0.10, blue: 0.02, alpha: alpha)
            return material
        }
    }

}

final class LockedOrbitSCNView: SCNView {
    var dragHandler: ((CGFloat, CGFloat) -> Void)?
    private var lastDragPoint: NSPoint?

    override func mouseDown(with event: NSEvent) {
        lastDragPoint = convert(event.locationInWindow, from: nil)
    }

    override func mouseDragged(with event: NSEvent) {
        let point = convert(event.locationInWindow, from: nil)
        if let lastDragPoint {
            dragHandler?(point.x - lastDragPoint.x, point.y - lastDragPoint.y)
        }
        lastDragPoint = point
    }

    override func mouseUp(with event: NSEvent) {
        lastDragPoint = nil
    }
}

struct MeasurementView: View {
    @EnvironmentObject private var model: AppViewModel

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("IR 测量")
                .font(.headline.bold())

            GroupBox {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        labeledField("新会话名", text: $model.newMeasurementSessionName, width: 170)
                        Text("预计时长 \(model.estimatedMeasurementDurationText)")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    HStack {
                        Text("测量输入")
                            .frame(width: 80, alignment: .leading)
                        Picker("", selection: $model.measurementInputUID) {
                            ForEach(model.inputDevices, id: \.uid) { device in
                                Text(device.displayName).tag(device.uid)
                            }
                        }
                    }
                    HStack {
                        Text("测量输出")
                            .frame(width: 80, alignment: .leading)
                        Picker("", selection: $model.measurementOutputUID) {
                            ForEach(model.outputDevices, id: \.uid) { device in
                                Text(device.displayName).tag(device.uid)
                            }
                        }
                    }
                    HStack {
                        labeledField("SampleRate", text: $model.sampleRate, width: 74)
                        labeledField("Channels", text: $model.channels, width: 56)
                        labeledField("Sweep(s)", text: $model.sweepSeconds, width: 56)
                        labeledField("Lead(s)", text: $model.leadSilenceSeconds, width: 56)
                        labeledField("Tail(s)", text: $model.tailSilenceSeconds, width: 56)
                    }
                    HStack {
                        labeledField("F Start", text: $model.startFrequency, width: 74)
                        labeledField("F End", text: $model.endFrequency, width: 74)
                        labeledField("IR Len", text: $model.irLength, width: 74)
                        labeledField("PrePeak", text: $model.prePeakSamples, width: 74)
                        labeledField("Sweep dB", text: $model.sweepLevelDB, width: 74)
                    }
                    HStack {
                        Button("生成测试会话") { model.generateMeasurementSession() }
                            .disabled(model.isGeneratingMeasurement || model.isMeasuring)
                        Button("开始测试") { model.startMeasurement() }
                            .disabled(model.isGeneratingMeasurement || model.isMeasuring)
                        Button("从当前所选会话重提取 IR") { model.extractExistingRecording() }
                    }
                    ProgressView(value: model.measurementProgress)
                    Text(model.measurementStatus)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                .padding(2)
            }
        }
        .padding(12)
        .controlSize(.small)
        .onAppear {
            if model.inputDevices.isEmpty || model.outputDevices.isEmpty {
                model.loadDevices()
            }
        }
    }

    private func labeledField(_ title: String, text: Binding<String>, width: CGFloat) -> some View {
        HStack(spacing: 5) {
            Text(title)
                .frame(width: 66, alignment: .leading)
                .font(.caption)
            TextField(title, text: text)
                .textFieldStyle(.roundedBorder)
                .frame(width: width)
        }
    }
}

struct GlobalSettingsView: View {
    @EnvironmentObject private var model: AppViewModel

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("全局设置")
                .font(.headline.bold())

            GroupBox("实时渲染高级参数") {
                VStack(alignment: .leading, spacing: 6) {
                    labeledField("Block", text: $model.realtimeBlockSize, width: 80)
                    labeledField("Trim dB", text: $model.realtimeOutputTrimDB, width: 80)
                    labeledField("Prefill", text: $model.realtimePrefillBlocks, width: 80)
                    Text("这些参数会在下一次启动实时渲染时生效。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                .padding(2)
            }

            GroupBox("测量默认参数") {
                HStack {
                    labeledField("Sweep dB", text: $model.sweepLevelDB, width: 70)
                    labeledField("IR Len", text: $model.irLength, width: 70)
                    labeledField("PrePeak", text: $model.prePeakSamples, width: 70)
                }
                .padding(2)
            }
        }
        .padding(12)
        .controlSize(.small)
    }

    private func labeledField(_ title: String, text: Binding<String>, width: CGFloat) -> some View {
        HStack(spacing: 5) {
            Text(title)
                .frame(width: 64, alignment: .leading)
                .font(.caption)
            TextField(title, text: text)
                .textFieldStyle(.roundedBorder)
                .frame(width: width)
        }
    }
}

struct AudioMonitorView: View {
    @EnvironmentObject private var model: AppViewModel
    @Environment(\.openWindow) private var openWindow

    private let channels: [(number: Int, name: String)] = [
        (1, "L"), (2, "R"), (3, "C"), (4, "LFE"),
        (5, "Ls"), (6, "Rs"), (7, "Lrs"), (8, "Rrs"),
        (9, "Lw"), (10, "Rw"), (11, "Ltf"), (12, "Rtf"),
        (13, "Ltm"), (14, "Rtm"), (15, "Ltr"), (16, "Rtr")
    ]

    var body: some View {
        HStack(alignment: .top, spacing: 18) {
            VStack(alignment: .leading, spacing: 10) {
                Text("Top View / 9.1.6")
                    .font(.caption.bold())
                    .foregroundStyle(.secondary)
                Grid(horizontalSpacing: 30, verticalSpacing: 12) {
                    GridRow {
                        speaker(0)
                        spacerSlot()
                        speaker(2)
                        spacerSlot()
                        speaker(1)
                    }
                    GridRow {
                        speaker(8)
                        speaker(10)
                        speaker(3)
                        speaker(11)
                        speaker(9)
                    }
                    GridRow {
                        speaker(4)
                        speaker(12)
                        spacerSlot()
                        speaker(13)
                        speaker(5)
                    }
                    GridRow {
                        speaker(6)
                        speaker(14)
                        Button("Reset Channels") { model.resetMonitorChannels() }
                            .frame(width: 96)
                        speaker(15)
                        speaker(7)
                    }
                }
                .padding(10)
                .frame(width: 560)
                .background(.quaternary.opacity(0.18))
                .clipShape(RoundedRectangle(cornerRadius: 10))
            }

            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    Text(model.realtimeIsRunning ? "实时渲染运行中" : "等待实时渲染")
                        .font(.caption.bold())
                        .foregroundStyle(model.realtimeIsRunning ? .green : .secondary)
                }

                HStack(alignment: .bottom, spacing: 8) {
                    VStack(spacing: 5) {
                        Text("L")
                            .font(.caption.bold())
                        VerticalMeter(value: peak(model.realtimeDiagnostics.outputChannelPeaks, index: 0), height: 108)
                    }
                    VStack(spacing: 5) {
                        Text("R")
                            .font(.caption.bold())
                        VerticalMeter(value: peak(model.realtimeDiagnostics.outputChannelPeaks, index: 1), height: 108)
                    }
                }
                Text("Master \(dbText(max(peak(model.realtimeDiagnostics.outputChannelPeaks, index: 0), peak(model.realtimeDiagnostics.outputChannelPeaks, index: 1))))")
                    .font(.system(.caption, design: .monospaced))
                Toggle("Mute", isOn: Binding(
                    get: { model.monitorMasterMuted },
                    set: { model.setMonitorMasterMuted($0) }
                ))
                Toggle("Dim", isOn: Binding(
                    get: { model.monitorDimEnabled },
                    set: { model.setMonitorDimEnabled($0) }
                ))
                Divider()
                Text("Solo Groups")
                    .font(.caption.bold())
                HStack(spacing: 8) {
                    ForEach(0..<3, id: \.self) { group in
                        Button(["A", "B", "C"][group]) {
                            model.applyMonitorSoloGroup(group)
                        }
                        .buttonStyle(.borderedProminent)
                        .tint(model.monitorSoloGroupIsActive(group) ? .yellow : .gray)
                    }
                }
                Button("设置...") {
                    openWindow(id: "soloGroups")
                }
            }
            .controlSize(.small)
            .frame(width: 150)
        }
        .padding(2)
        .frame(maxWidth: .infinity, alignment: .leading)
        .controlSize(.small)
    }

    private func speaker(_ index: Int) -> some View {
        let channel = channels[index]
        return MonitorChannelTile(
            number: channel.number,
            name: channel.name,
            peak: peak(model.realtimeDiagnostics.inputChannelPeaks, index: index),
            muted: model.monitorChannelMutes[index],
            soloed: model.monitorChannelSolos[index],
            muteAction: { model.toggleMonitorMute(channel: index) },
            soloAction: { model.toggleMonitorSolo(channel: index) }
        )
    }

    private func spacerSlot() -> some View {
        Color.clear
            .frame(width: 66, height: 62)
    }

    private func peak(_ values: [Float], index: Int) -> Float {
        values.indices.contains(index) ? values[index] : 0
    }

    private func dbText(_ value: Float) -> String {
        guard value > 0.000001 else { return "-inf" }
        return String(format: "%.1f", 20.0 * log10(value))
    }
}

struct SoloGroupSettingsView: View {
    @EnvironmentObject private var model: AppViewModel

    private let channels: [(number: Int, name: String)] = [
        (1, "L"), (2, "R"), (3, "C"), (4, "LFE"),
        (5, "Ls"), (6, "Rs"), (7, "Lrs"), (8, "Rrs"),
        (9, "Lw"), (10, "Rw"), (11, "Ltf"), (12, "Rtf"),
        (13, "Ltm"), (14, "Rtm"), (15, "Ltr"), (16, "Rtr")
    ]

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("Solo Group 设置")
                    .font(.headline.bold())
                Spacer()
                Button("恢复默认") { model.resetSoloGroupsToDefaults() }
            }
            Text("A 默认平面音箱；B 默认天空音箱；C 默认除 L/C/R/LFE 外的其他音箱。")
                .font(.caption)
                .foregroundStyle(.secondary)
            Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 4) {
                GridRow {
                    Text("通道")
                        .font(.caption.bold())
                    Text("A")
                        .font(.caption.bold())
                    Text("B")
                        .font(.caption.bold())
                    Text("C")
                        .font(.caption.bold())
                }
                ForEach(Array(channels.enumerated()), id: \.offset) { index, channel in
                    GridRow {
                        Text("\(channel.number) \(channel.name)")
                            .font(.system(.caption, design: .monospaced))
                            .frame(width: 70, alignment: .leading)
                        ForEach(0..<3, id: \.self) { group in
                            Toggle("", isOn: Binding(
                                get: { model.monitorSoloGroups[group][index] },
                                set: { _ in model.toggleSoloGroupMembership(group: group, channel: index) }
                            ))
                            .labelsHidden()
                        }
                    }
                }
            }
        }
        .padding(12)
        .controlSize(.small)
    }
}

struct MonitorChannelTile: View {
    let number: Int
    let name: String
    let peak: Float
    let muted: Bool
    let soloed: Bool
    let muteAction: () -> Void
    let soloAction: () -> Void

    var body: some View {
        HStack(spacing: 5) {
            VerticalMeter(value: peak, height: 48, width: 10)
            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 4) {
                    Text("\(number)")
                        .font(.caption2.bold())
                        .foregroundStyle(.secondary)
                    Text(name)
                        .font(.caption.bold())
                }
                Text(dbText(peak))
                    .font(.system(.caption2, design: .monospaced))
                    .foregroundStyle(.secondary)
                HStack(spacing: 3) {
                    Button("S") { soloAction() }
                        .buttonStyle(.borderedProminent)
                        .tint(soloed ? .yellow : .gray)
                    Button("M") { muteAction() }
                        .buttonStyle(.borderedProminent)
                        .tint(muted ? .red : .gray)
                }
            }
        }
        .padding(5)
        .frame(width: 66, height: 62)
        .controlSize(.mini)
        .background(.quaternary.opacity(0.35))
        .clipShape(RoundedRectangle(cornerRadius: 8))
        .overlay {
            RoundedRectangle(cornerRadius: 8)
                .stroke(soloed ? Color.yellow : muted ? Color.red : Color.secondary.opacity(0.25), lineWidth: soloed || muted ? 2 : 1)
        }
    }

    private func dbText(_ value: Float) -> String {
        guard value > 0.000001 else { return "-inf" }
        return String(format: "%.1f", 20.0 * log10(value))
    }
}

struct HorizontalMeter: View {
    let value: Float

    var body: some View {
        GeometryReader { proxy in
            ZStack(alignment: .leading) {
                RoundedRectangle(cornerRadius: 3)
                    .fill(Color.black.opacity(0.2))
                RoundedRectangle(cornerRadius: 3)
                    .fill(meterColor(value))
                    .frame(width: proxy.size.width * CGFloat(normalized(value)))
            }
        }
        .frame(height: 6)
    }
}

struct VerticalMeter: View {
    let value: Float
    let height: CGFloat
    var width: CGFloat = 26

    var body: some View {
        ZStack(alignment: .bottom) {
            RoundedRectangle(cornerRadius: 5)
                .fill(Color.black.opacity(0.22))
            RoundedRectangle(cornerRadius: 5)
                .fill(meterColor(value))
                .frame(height: height * CGFloat(normalized(value)))
        }
        .frame(width: width, height: height)
        .overlay {
            RoundedRectangle(cornerRadius: 5)
                .stroke(Color.secondary.opacity(0.35), lineWidth: 1)
        }
    }
}

private func normalized(_ value: Float) -> Float {
    guard value > 0 else { return 0 }
    let db = max(-60.0, min(6.0, 20.0 * log10(value)))
    return Float((db + 60.0) / 66.0)
}

private func meterColor(_ value: Float) -> Color {
    let db = value > 0.000001 ? 20.0 * log10(value) : -120.0
    if db > -3 { return .red }
    if db > -12 { return .yellow }
    return .green
}
