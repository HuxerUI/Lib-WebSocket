// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "Lib-WebSocket",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "WebSocket",
            targets: ["WebSocket"]
        ),
    ],
    targets: [
        .target(name: "WebSocket"),
    ]
)
