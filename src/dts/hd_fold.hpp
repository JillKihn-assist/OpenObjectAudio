// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>

namespace ooa::dts {

// HD Mode 0 v1 reference mix at unit radius. Input angles in degrees,
// positive azimuth to the right. Output columns C L R LFE Lsr Rsr Lss Rss.
std::array<double, 8> position_fold(double azimuth, double elevation, bool direct) noexcept;

} // namespace ooa::dts
