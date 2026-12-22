// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/head_pose.hpp"

#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>

namespace ooa::detail {

// The sample count samples later, at most the last one.
inline std::int64_t sample_after(std::int64_t sample, std::uint64_t count) noexcept {
    const auto room = static_cast<std::uint64_t>(INT64_MAX) - static_cast<std::uint64_t>(sample);
    return count > room ? INT64_MAX : static_cast<std::int64_t>(static_cast<std::uint64_t>(sample) + count);
}

// Head poses on a sample clock: the shortest rotation at constant speed from
// each to the next, the first before it and the last after it.
class HeadTrajectory {
public:
    // False for a pose that is not finite or has no direction, and for one
    // before the last; one at the last one's sample replaces it.
    bool add(std::int64_t sample, HeadPose pose) {
        const double norm = std::hypot(std::hypot(pose.w, pose.x), std::hypot(pose.y, pose.z));
        if (!std::isfinite(norm) || std::abs(norm - 1) > 1e-3) return false;
        if (!empty() && sample < points().back().sample) return false;
        pose = {pose.w / norm, pose.x / norm, pose.y / norm, pose.z / norm};
        if (schedule_) {
            // An edit branches at the current interpolation anchor.
            live_ = std::make_unique<Points>(schedule_->begin() + first_, schedule_->end());
            schedule_.reset();
            first_ = 0;
        }
        if (!live_) live_ = std::make_unique<Points>();
        if (!live_->empty() && sample == live_->back().sample)
            live_->back().pose = pose;
        else
            live_->push_back({sample, pose});
        return true;
    }
    [[nodiscard]] bool empty() const noexcept { return (!live_ && !schedule_) || points().empty(); }
    void clear() noexcept { *this = {}; }

    // Freeze the queued path once. Each seek point then needs only a
    // read-only reference and its own cursor, even for a long recording.
    HeadTrajectory snapshot() {
        if (live_) schedule_ = std::move(live_);
        HeadTrajectory copy;
        copy.schedule_ = schedule_;
        copy.first_ = first_;
        return copy;
    }

    HeadPose advance(std::int64_t sample) {
        const auto& path = points();
        while (first_ + 1 < path.size() && path[first_ + 1].sample <= sample) ++first_;
        if (first_ && live_) {
            live_->erase(live_->begin(), live_->begin() + first_);
            first_ = 0;
        }
        const auto& from = path[first_];
        if (first_ + 1 == path.size() || sample <= from.sample) return from.pose;
        const auto& to = path[first_ + 1];
        // Differences of 64-bit samples may exceed the signed range.
        const auto span = static_cast<std::uint64_t>(to.sample) - static_cast<std::uint64_t>(from.sample);
        const auto part = static_cast<std::uint64_t>(sample) - static_cast<std::uint64_t>(from.sample);
        return slerp(from.pose, to.pose, static_cast<double>(part) / static_cast<double>(span));
    }

private:
    struct Point {
        std::int64_t sample;
        HeadPose pose;
    };
    static HeadPose slerp(const HeadPose& a, HeadPose b, double t) {
        double cosine = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
        if (cosine < 0) {
            b = {-b.w, -b.x, -b.y, -b.z};
            cosine = -cosine;
        }
        double u = 1 - t, v = t;
        if (cosine < 1 - 1e-9) {
            const double angle = std::acos(cosine), sine = std::sin(angle);
            u = std::sin((1 - t) * angle) / sine;
            v = std::sin(t * angle) / sine;
        }
        return {u * a.w + v * b.w, u * a.x + v * b.x, u * a.y + v * b.y, u * a.z + v * b.z};
    }
    using Points = std::deque<Point>;
    std::unique_ptr<Points> live_;
    std::shared_ptr<const Points> schedule_;
    const Points& points() const noexcept { return live_ ? *live_ : *schedule_; }
    std::size_t first_{};
};

} // namespace ooa::detail
