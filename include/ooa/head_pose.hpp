// SPDX-License-Identifier: Apache-2.0
// The listener's head orientation for binaural rendering.
#pragma once

namespace ooa {

// A unit quaternion: the rotation from the head's axes to the scene's, both x
// right, y front and z up. The identity looks along y. Turning the head by a
// to the left is {cos(a/2), 0, 0, sin(a/2)}, raising the gaze by a is
// {cos(a/2), sin(a/2), 0, 0} and tilting the head by a towards the right
// shoulder is {cos(a/2), 0, sin(a/2), 0}. The product p * q turns by q about
// the axes of a head already in pose p.
struct HeadPose {
    double w{1.0};
    double x{};
    double y{};
    double z{};
};

} // namespace ooa
