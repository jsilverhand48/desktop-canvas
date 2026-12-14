// Pointer buttons and wheel input forwarded to interactive wallpapers.
//
// Positions alone travel through WallpaperInstance::setPointer; this type
// carries what a position cannot: button presses, releases and wheel turns,
// each with the output local logical position it happened at.
//
// Source today: the Plasma wallpaper plugin (packaging/plasma/
// org.desktopcanvas.transparent), which watches clicks on the empty desktop
// and reports them over the KDE bridge (desktop/KdeBridge, method Input).
// Consumers: WallpaperInstance::pointerInput; the web helper turns them back
// into Qt mouse events (src/web-helper), the scene helper turns left clicks
// into script cursor events (src/scene-host).
#pragma once

#include <string>

namespace canvas {

struct PointerInput {
    enum class Kind { Press, Release, Wheel };

    // Button bits, same values as Qt::MouseButton.
    static constexpr int kLeft = 0x01;
    static constexpr int kRight = 0x02;
    static constexpr int kMiddle = 0x04;
    static constexpr int kBack = 0x08;
    static constexpr int kForward = 0x10;

    Kind kind = Kind::Press;
    std::string output;  // connector name, e.g. "DP-1"
    double x = 0;        // output local logical pixels
    double y = 0;
    int button = 0;      // Press / Release: exactly one button bit
    double dx = 0;       // Wheel: angle delta, 120 per notch
    double dy = 0;
};

inline const char* toString(PointerInput::Kind kind) {
    switch (kind) {
        case PointerInput::Kind::Press: return "press";
        case PointerInput::Kind::Release: return "release";
        case PointerInput::Kind::Wheel: return "wheel";
    }
    return "press";
}

}  // namespace canvas
