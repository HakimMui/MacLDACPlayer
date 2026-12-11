// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "MacLDACPlayer",
    platforms: [
        .macOS(.v14)
    ],
    products: [
        .executable(name: "MacLDACPlayer", targets: ["MacLDACPlayer"])
    ],
    targets: [
        .systemLibrary(
            name: "CLDACEngine",
            path: "Sources/CLDACEngine"
        ),
        .executableTarget(
            name: "MacLDACPlayer",
            dependencies: ["CLDACEngine"],
            path: "Sources/MacLDACPlayer",
            linkerSettings: [
                .unsafeFlags([
                    "-L../build",
                    "-L/opt/homebrew/lib",
                    "-lldac_core",
                    "-lldacBT_static",
                    "-lusb-1.0",
                    "-lavformat",
                    "-lavcodec",
                    "-lavutil",
                    "-lswresample",
                    "-lm"
                ]),
                .linkedFramework("CoreFoundation"),
                .linkedFramework("IOKit"),
                .linkedFramework("CoreAudio"),
                .linkedFramework("AudioToolbox")
            ]
        )
    ]
)
