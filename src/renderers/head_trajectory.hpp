// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/head_pose.hpp"

#include <cmath>
#include <cstdint>
#include <deque>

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
        if (!points_.empty() && sample < points_.back().sample) return false;
        pose = {pose.w / norm, pose.x / norm, pose.y / norm, pose.z / norm};
        if (!points_.empty() && sample == points_.back().sample)
            points_.back().pose = pose;
        else
            points_.push_back({sample, pose});
        return true;
    }
    [[nodiscard]] bool empty() const noexcept { return points_.empty(); }
    void clear() noexcept { points_.clear(); }

    // The pose at a sample. Poses before the one in effect there are dropped:
    // later calls ask for no earlier sample.
    HeadPose advance(std::int64_t sample) {
        while (points_.size() > 1 && points_[1].sample <= sample) points_.pop_front();
        const auto& from = points_.front();
        if (points_.size() == 1 || sample <= from.sample) return from.pose;
        const auto& to = points_[1];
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
    std::deque<Point> points_;
};

} // namespace ooa::detail
