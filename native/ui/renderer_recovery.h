// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <optional>

namespace druta::ui {

// When to stop resetting the Direct3D 9 device and create a new one.
// TestCooperativeLevel and Reset bring back the ordinary losses (resize, lock
// screen, UAC, a mode change). A device on an adapter that no longer shows the
// desktop, as when the monitor moves to another GPU, never comes back, and the
// window stops drawing. Times are the host's monotonic seconds. The host reports
// only recovery attempts made because a frame was due, so time spent minimized
// or paused is not a failure.
class RendererRecovery {
public:
    // A due recovery attempt left the device lost.
    void failed(double now) {
        if (!failing_since_) failing_since_ = now;
    }
    // A frame reached the screen: start afresh.
    void presented() {
        failing_since_.reset();
        next_replacement_.reset();
        wait_ = first_wait;
    }
    bool replacement_due(double now) const {
        return failing_since_ && now - *failing_since_ >= first_wait &&
               (!next_replacement_ || now >= *next_replacement_);
    }
    // A replacement was tried, whether or not it made a device. Until a frame is
    // presented, each further one waits twice as long, up to max_wait.
    void replaced(double now) {
        next_replacement_ = now + wait_;
        wait_ = std::min(wait_ * 2, max_wait);
    }

    static constexpr double first_wait = 2.0;
    static constexpr double max_wait = 16.0;

private:
    std::optional<double> failing_since_, next_replacement_;
    double wait_ = first_wait;
};

} // namespace druta::ui
