// swift-tools-version: 6.0
import PackageDescription

let pkgDir = Context.packageDirectory
let repoRoot = "\(pkgDir)/.."

let frameworks = [
    "AudioToolbox", "AVFAudio", "AVFoundation", "CoreAudio", "CoreBluetooth",
    "CoreFoundation", "CoreGraphics", "CoreHaptics", "CoreMedia", "CoreMotion",
    "CoreVideo", "Foundation", "GameController", "IOSurface", "Metal",
    "QuartzCore", "UIKit", "UniformTypeIdentifiers"
]

var linkerFlags: [LinkerSetting] = [
    .unsafeFlags([
        "-Xlinker", "-u", "-Xlinker", "_vkGetInstanceProcAddr",
        "-Xlinker", "-u", "-Xlinker", "_bf3_ios_run",
        "\(repoRoot)/build-ios/libbf3.a",
        "\(repoRoot)/build-ios/libppc_launcher.a",
        "\(repoRoot)/build-ios/libppc_bi.a",
        "\(repoRoot)/build-ios/libppc_main.a",
        "\(repoRoot)/build-ios/third_party/ffmpeg-xenia/libffmpeg_xma.a",
        "\(repoRoot)/build-ios/third_party/lua54/liblua54.a",
        "\(repoRoot)/build-ios/_deps/sdl3-build/libSDL3.a",
        "\(repoRoot)/build-ios/_deps/sdl3-build/libSDL_uclibc.a",
        "\(repoRoot)/refs/moltenvk/MoltenVK/MoltenVK/static/MoltenVK.xcframework/ios-arm64/libMoltenVK.a",
        "-liconv",
        "-lz",
        "-lc++"
    ])
]

for fw in frameworks {
    linkerFlags.append(.linkedFramework(fw))
}

let package = Package(
    name: "BF3Recomp",
    platforms: [.iOS(.v17)],
    products: [
        .library(name: "BF3App", targets: ["BF3App"])
    ],
    targets: [
        .target(
            name: "BF3Launcher",
            path: "Sources/BF3Launcher",
            exclude: ["main.m"],
            publicHeadersPath: "include",
            cSettings: [
                .unsafeFlags([
                    "-fobjc-arc",
                    "-O3",
                    "-mcpu=apple-a18",
                    "-I\(repoRoot)/build-linux/_deps/sdl3-src/include"
                ])
            ],
            linkerSettings: linkerFlags
        ),
        .target(
            name: "BF3App",
            dependencies: ["BF3Launcher"],
            path: "Sources/BF3Entry"
        )
    ]
)
