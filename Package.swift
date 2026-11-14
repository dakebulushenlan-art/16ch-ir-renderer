// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "16ch IR Renderer",
    platforms: [
        .macOS(.v13)
    ],
    targets: [
        .target(
            name: "RealtimeDSP",
            path: "Sources/RealtimeDSP",
            publicHeadersPath: "include",
            linkerSettings: [
                .linkedFramework("Accelerate")
            ]
        ),
        .executableTarget(
            name: "ir-renderer-16ch",
            dependencies: ["RealtimeDSP"],
            path: "Sources",
            exclude: ["RealtimeDSP"],
            resources: [
                .copy("Resources/BuiltInIR")
            ],
            linkerSettings: [
                .linkedFramework("SwiftUI"),
                .linkedFramework("AppKit"),
                .linkedFramework("CoreAudio"),
                .linkedFramework("AudioToolbox"),
                .linkedFramework("AudioUnit"),
                .linkedFramework("Accelerate"),
                .linkedFramework("Network"),
                .linkedFramework("SceneKit")
            ]
        ),
    ],
    cxxLanguageStandard: .cxx17
)
