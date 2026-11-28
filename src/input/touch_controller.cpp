#include "input/touch_controller.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ps5 {

namespace {

float clampVal(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

} // namespace

void TouchController::init() {
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    initialized_ = true;
    state_ = TouchState::Idle;
    lockedAxis_ = TouchAxis::None;
    wasDown_ = false;
    caughtInertia_ = false;
    overscrollActive_ = false;
    activeFingerId_ = -1;
    lastSampleTimeStamp_ = 0;
    velX_ = 0.0f;
    velY_ = 0.0f;
    velHistHead_ = 0;
    velHistCount_ = 0;
}

void TouchController::cancelInertia() {
    velX_ = 0.0f;
    velY_ = 0.0f;
    overscrollActive_ = false;
    if (state_ == TouchState::Inertia) {
        state_ = TouchState::Idle;
        lockedAxis_ = TouchAxis::None;
    }
}

TouchFrame TouchController::update(float dt, bool enabled) {
    if (!initialized_) {
        init();
    }

    const float safeDt = clampVal(dt, 0.001f, 0.05f);
    TouchFrame out{};

    if (!enabled) {
        wasDown_ = false;
        activeFingerId_ = -1;
        cancelInertia();
        state_ = TouchState::Idle;
        out.state = TouchState::Idle;
        return out;
    }

    // High-frequency buffer peek (reads entire available hardware buffer up to 16 packets)
    SceTouchData samples[kPeekBufferSize];
    std::memset(samples, 0, sizeof(samples));
    int count = sceTouchPeek(SCE_TOUCH_PORT_FRONT, samples, kPeekBufferSize);
    if (count < 0) count = 0;
    if (count > kPeekBufferSize) count = kPeekBufferSize;

    // Inspect buffer packets chronologically, prioritizing the single active primary finger (report[0])
    bool hasFinger = false;
    float latestRawX = curX_;
    float latestRawY = curY_;
    bool gotNewSample = false;

    auto extractPrimaryFinger = [&](const SceTouchData& pkt, float& rx, float& ry) -> bool {
        if (pkt.reportNum <= 0) return false;
        int chosenIdx = 0;
        if (activeFingerId_ >= 0) {
            for (int r = 0; r < pkt.reportNum && r < SCE_TOUCH_MAX_REPORT; ++r) {
                if (pkt.report[r].id == activeFingerId_) {
                    chosenIdx = r;
                    break;
                }
            }
        }
        const SceTouchReport& rep = pkt.report[chosenIdx];
        activeFingerId_ = rep.id;
        // Exact PS Vita front panel scaling: 1920x1088 -> 960x544
        rx = static_cast<float>(rep.x) * (kScreenW / kTouchMaxX);
        ry = static_cast<float>(rep.y) * (kScreenH / kTouchMaxY);
        return true;
    };

    if (count > 0) {
        // Walk all unread packets to smooth out capacitive jitter at full touch-controller frequency
        for (int i = 0; i < count; ++i) {
            if (samples[i].timeStamp != 0 && samples[i].timeStamp <= lastSampleTimeStamp_) {
                continue;
            }
            gotNewSample = true;
            lastSampleTimeStamp_ = samples[i].timeStamp;
            float rx = 0.0f, ry = 0.0f;
            if (extractPrimaryFinger(samples[i], rx, ry)) {
                hasFinger = true;
                if (!wasDown_) {
                    latestRawX = rx;
                    latestRawY = ry;
                } else {
                    // Light exponential low-pass filter eliminates capacitive noise with near-zero latency
                    constexpr float kSmoothAlpha = 0.68f;
                    latestRawX = latestRawX + (rx - latestRawX) * kSmoothAlpha;
                    latestRawY = latestRawY + (ry - latestRawY) * kSmoothAlpha;
                }
            } else {
                hasFinger = false;
                activeFingerId_ = -1;
            }
        }
        // If no packet had a newer timestamp (e.g., 60Hz sync), inspect the latest packet directly
        if (!gotNewSample) {
            float rx = 0.0f, ry = 0.0f;
            if (extractPrimaryFinger(samples[count - 1], rx, ry)) {
                hasFinger = true;
                if (!wasDown_) {
                    latestRawX = rx;
                    latestRawY = ry;
                } else {
                    constexpr float kSmoothAlpha = 0.68f;
                    latestRawX = curX_ + (rx - curX_) * kSmoothAlpha;
                    latestRawY = curY_ + (ry - curY_) * kSmoothAlpha;
                }
            } else {
                hasFinger = false;
                activeFingerId_ = -1;
            }
        }
    }

    // ==================== State Machine Transitions ====================
    if (hasFinger && !wasDown_) {
        // Finger DOWN (IDLE or INERTIA -> PRESSED)
        const bool wasMovingByInertia =
            (state_ == TouchState::Inertia) &&
            (std::fabs(velX_) > 18.0f || std::fabs(velY_) > 18.0f);

        caughtInertia_ = wasMovingByInertia;
        velX_ = 0.0f;
        velY_ = 0.0f;
        overscrollActive_ = false;
        lockedAxis_ = TouchAxis::None;

        startX_ = latestRawX;
        startY_ = latestRawY;
        curX_ = latestRawX;
        curY_ = latestRawY;
        prevX_ = latestRawX;
        prevY_ = latestRawY;

        velHistHead_ = 0;
        velHistCount_ = 0;
        for (int i = 0; i < kVelHistorySize; ++i) {
            velHistX_[i] = 0.0f;
            velHistY_[i] = 0.0f;
        }

        state_ = TouchState::Pressed;
        out.justPressed = true;
    } else if (hasFinger && wasDown_) {
        // Finger HELD (PRESSED -> DRAGGING_H / DRAGGING_V once deadzone exceeded)
        prevX_ = curX_;
        prevY_ = curY_;
        curX_ = latestRawX;
        curY_ = latestRawY;

        const float frameDx = curX_ - prevX_;
        const float frameDy = curY_ - prevY_;

        // Record instantaneous velocity into 3-frame rolling window
        const float instVx = clampVal(frameDx / safeDt, -4200.0f, 4200.0f);
        const float instVy = clampVal(frameDy / safeDt, -4200.0f, 4200.0f);
        velHistX_[velHistHead_] = instVx;
        velHistY_[velHistHead_] = instVy;
        velHistHead_ = (velHistHead_ + 1) % kVelHistorySize;
        if (velHistCount_ < kVelHistorySize) ++velHistCount_;

        if (state_ == TouchState::Pressed) {
            const float totDx = curX_ - startX_;
            const float totDy = curY_ - startY_;
            const float dist = std::sqrt(totDx * totDx + totDy * totDy);
            if (dist >= kDeadzonePx) {
                // Smooth Axis Lock: horizontal vs vertical
                if (std::fabs(totDx) > std::fabs(totDy)) {
                    state_ = TouchState::DraggingH;
                    lockedAxis_ = TouchAxis::Horizontal;
                    out.dragDeltaX = frameDx;
                } else {
                    state_ = TouchState::DraggingV;
                    lockedAxis_ = TouchAxis::Vertical;
                    out.dragDeltaY = frameDy;
                }
            }
        } else if (state_ == TouchState::DraggingH) {
            out.dragDeltaX = frameDx;
        } else if (state_ == TouchState::DraggingV) {
            out.dragDeltaY = frameDy;
        }
    } else if (!hasFinger && wasDown_) {
        // Finger RELEASED
        out.justReleased = true;
        activeFingerId_ = -1;

        if (state_ == TouchState::Pressed) {
            // Only fire TAP if finger stayed inside 10px deadzone AND wasn't catching kinetic inertia!
            if (!caughtInertia_) {
                out.tapped = true;
            }
            caughtInertia_ = false;
            state_ = TouchState::Idle;
            lockedAxis_ = TouchAxis::None;
            velX_ = 0.0f;
            velY_ = 0.0f;
        } else if (state_ == TouchState::DraggingH || state_ == TouchState::DraggingV) {
            // Average velocity across the last 3 frames before release
            float sumVx = 0.0f, sumVy = 0.0f;
            const int n = std::max(1, velHistCount_);
            for (int i = 0; i < velHistCount_; ++i) {
                sumVx += velHistX_[i];
                sumVy += velHistY_[i];
            }
            const float avgVx = sumVx / static_cast<float>(n);
            const float avgVy = sumVy / static_cast<float>(n);

            if (state_ == TouchState::DraggingH) {
                velX_ = avgVx;
                velY_ = 0.0f;
                lockedAxis_ = TouchAxis::Horizontal;
            } else {
                velX_ = 0.0f;
                velY_ = avgVy;
                lockedAxis_ = TouchAxis::Vertical;
            }
            state_ = TouchState::Inertia;
        } else {
            state_ = TouchState::Idle;
            lockedAxis_ = TouchAxis::None;
        }
    } else if (!hasFinger && state_ == TouchState::Inertia) {
        // Kinetic inertia at 60 FPS with exponential friction (vel *= powf(0.92f, dt * 60.0f))
        const float friction = std::pow(0.92f, safeDt * 60.0f);
        velX_ *= friction;
        velY_ *= friction;

        if (std::fabs(velX_) < 8.0f) velX_ = 0.0f;
        if (std::fabs(velY_) < 8.0f) velY_ = 0.0f;

        if (velX_ == 0.0f && velY_ == 0.0f && !overscrollActive_) {
            state_ = TouchState::Idle;
            lockedAxis_ = TouchAxis::None;
        }
    }

    wasDown_ = hasFinger;

    out.state = state_;
    out.activeAxis = lockedAxis_;
    out.isDown = hasFinger;
    out.startX = startX_;
    out.startY = startY_;
    out.x = curX_;
    out.y = curY_;
    out.velX = velX_;
    out.velY = velY_;
    return out;
}

bool TouchController::applyScrollPhysics(float& scrollOffset,
                                         float minScroll,
                                         float maxScroll,
                                         bool isDraggingThisAxis,
                                         float dragDeltaPx,
                                         float& velocityPxPerSec,
                                         float dt) {
    if (maxScroll < minScroll) maxScroll = minScroll;
    const float safeDt = clampVal(dt, 0.001f, 0.05f);

    if (isDraggingThisAxis) {
        // Natural touch scroll direction: drag finger left/up -> scroll increases
        float step = -dragDeltaPx;
        if ((scrollOffset < minScroll && step < 0.0f) ||
            (scrollOffset > maxScroll && step > 0.0f)) {
            // Smooth rubber-band resistance beyond bounds
            const float over = (scrollOffset < minScroll)
                ? (minScroll - scrollOffset)
                : (scrollOffset - maxScroll);
            const float resistance = 0.42f / (1.0f + over / 52.0f);
            step *= resistance;
        }
        scrollOffset = clampVal(scrollOffset + step,
                                minScroll - kOverscrollMaxPx,
                                maxScroll + kOverscrollMaxPx);
        return (scrollOffset < minScroll || scrollOffset > maxScroll);
    }

    // Kinetic glide + elastic rubber-band spring return when released
    if (std::fabs(velocityPxPerSec) > 0.1f) {
        float step = -velocityPxPerSec * safeDt;
        if ((scrollOffset < minScroll && step < 0.0f) ||
            (scrollOffset > maxScroll && step > 0.0f)) {
            step *= 0.25f;
            velocityPxPerSec *= std::pow(0.62f, safeDt * 60.0f);
        }
        scrollOffset = clampVal(scrollOffset + step,
                                minScroll - kOverscrollMaxPx,
                                maxScroll + kOverscrollMaxPx);
    }

    // Spring smoothly back inside [minScroll, maxScroll]
    if (scrollOffset < minScroll) {
        velocityPxPerSec *= std::pow(0.68f, safeDt * 60.0f);
        const float alpha = 1.0f - std::exp(-16.0f * safeDt);
        scrollOffset += (minScroll - scrollOffset) * alpha;
        if (std::fabs(scrollOffset - minScroll) < 0.4f && std::fabs(velocityPxPerSec) < 12.0f) {
            scrollOffset = minScroll;
            velocityPxPerSec = 0.0f;
            return false;
        }
        return true;
    }

    if (scrollOffset > maxScroll) {
        velocityPxPerSec *= std::pow(0.68f, safeDt * 60.0f);
        const float alpha = 1.0f - std::exp(-16.0f * safeDt);
        scrollOffset += (maxScroll - scrollOffset) * alpha;
        if (std::fabs(scrollOffset - maxScroll) < 0.4f && std::fabs(velocityPxPerSec) < 12.0f) {
            scrollOffset = maxScroll;
            velocityPxPerSec = 0.0f;
            return false;
        }
        return true;
    }

    return false;
}

} // namespace ps5
