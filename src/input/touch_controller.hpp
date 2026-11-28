#pragma once

#include <psp2/touch.h>
#include <cstdint>

namespace ps5 {

enum class TouchState : int {
    Idle = 0,
    Pressed,
    DraggingH,
    DraggingV,
    Inertia
};

enum class TouchAxis : int {
    None = 0,
    Horizontal,
    Vertical
};

struct TouchFrame {
    TouchState state = TouchState::Idle;
    TouchAxis activeAxis = TouchAxis::None;

    bool isDown = false;
    bool justPressed = false;
    bool justReleased = false;
    bool tapped = false;

    float startX = 0.0f;
    float startY = 0.0f;
    float x = 0.0f;
    float y = 0.0f;

    // 1:1 finger drag delta for the locked axis this frame (pixels)
    float dragDeltaX = 0.0f;
    float dragDeltaY = 0.0f;

    // Kinetic inertia velocity (px/s) while in Inertia state
    float velX = 0.0f;
    float velY = 0.0f;
};

class TouchController {
public:
    static constexpr float kScreenW = 960.0f;
    static constexpr float kScreenH = 544.0f;
    static constexpr float kTouchMaxX = 1920.0f;
    static constexpr float kTouchMaxY = 1088.0f;
    static constexpr float kDeadzonePx = 10.0f;
    static constexpr float kOverscrollMaxPx = 84.0f;

    void init();
    TouchFrame update(float dt, bool enabled = true);

    // Immediately stops kinetic scroll inertia (e.g. when user switches to D-Pad/buttons or changes tabs)
    void cancelInertia();

    // Applies 1:1 finger drag or kinetic inertia + rubber-banding & spring return to a scroll offset.
    // Returns true if the scroll offset is still overscrolled (so Inertia state stays alive until settled).
    static bool applyScrollPhysics(float& scrollOffset,
                                   float minScroll,
                                   float maxScroll,
                                   bool isDraggingThisAxis,
                                   float dragDeltaPx,
                                   float& velocityPxPerSec,
                                   float dt);

    // Expose mutable velocities so UI spring physics can damp velocity cleanly on bounds
    float& inertiaVelX() { return velX_; }
    float& inertiaVelY() { return velY_; }
    void notifyOverscrollActive(bool active) { overscrollActive_ = active; }

private:
    static constexpr int kVelHistorySize = 3;
    static constexpr int kPeekBufferSize = 16;

    TouchState state_ = TouchState::Idle;
    TouchAxis lockedAxis_ = TouchAxis::None;

    bool initialized_ = false;
    bool wasDown_ = false;
    bool caughtInertia_ = false;
    bool overscrollActive_ = false;
    int activeFingerId_ = -1;
    uint64_t lastSampleTimeStamp_ = 0;

    float startX_ = 0.0f;
    float startY_ = 0.0f;
    float curX_ = 0.0f;
    float curY_ = 0.0f;
    float prevX_ = 0.0f;
    float prevY_ = 0.0f;

    // 3-frame rolling velocity history for smooth release inertia
    float velHistX_[kVelHistorySize] = {0.0f, 0.0f, 0.0f};
    float velHistY_[kVelHistorySize] = {0.0f, 0.0f, 0.0f};
    int velHistHead_ = 0;
    int velHistCount_ = 0;

    // Active kinetic scroll velocity (px/s)
    float velX_ = 0.0f;
    float velY_ = 0.0f;
};

} // namespace ps5
