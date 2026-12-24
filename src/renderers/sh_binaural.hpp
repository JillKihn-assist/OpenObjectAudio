// SPDX-License-Identifier: Apache-2.0
// Binaural rendering through spherical-harmonic ear filters held by the
// library, for head-related responses that liboar does not embed: fixed
// sources are encoded to Ambisonics, the sound field turns against the head
// and each ear sums the components through its filters. See
// docs/rendering.md#外部-hrtf.
#pragma once

#include "ooa/head_pose.hpp"

#include <array>
#include <complex>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace ear {
class FFTWorkBuf;
template <class Real> class FFTPlan;
} // namespace ear

namespace ooa::detail {

// Ambisonic order 3: (3 + 1)^2 components.
inline constexpr std::uint32_t sh_order = 3, sh_components = 16;

// Real spherical harmonics of order 0 to 3 at a direction in degrees
// (azimuth to the left, elevation up), ACN order, SN3D normalisation, no
// Condon–Shortley phase: AmbiX, as liboar encodes.
std::array<double, sh_components> sh_sn3d(double azimuth, double elevation) noexcept;

// The ear responses to the 16 AmbiX components (ACN, SN3D) of a sound field:
// the response to a source in direction d is the sum over k of Y_k(d) times
// component k. Rows of `length` samples, component after component.
struct ShFilterBank {
    std::uint32_t length{};
    std::vector<float> left, right; // sh_components * length each.
};

// The rotation of the components that a head pose implies: Y(M d) = D Y(d)
// for every direction d, where M turns a scene direction into the head's.
// Row-major 16 x 16.
std::array<float, sh_components * sh_components> sh_head_rotation(const HeadPose& pose);

// Fixed sources through a filter bank, block by block, as liboar's binaural
// renderer treats its loudspeakers. The head pose turns the field the way
// liboar's rotator does: the first block after tracking starts takes the pose
// at once, later blocks move from the last pose to the new one in steps of 32
// samples, turns below one degree accumulate, and a field within one degree
// of rest on both ends is not turned. Convolution is exact (uniform
// partitioned, overlap-add), so the output depends only on the input and the
// poses of the last ceil(length / block) + 1 blocks. Construction allocates;
// turn() and process() do not.
class ShBinauralEngine {
public:
    // Directions in degrees, one per input feed.
    ShBinauralEngine(const ShFilterBank& filters, std::span<const std::array<double, 2>> feeds,
                     std::uint32_t block);
    ~ShBinauralEngine();
    // The pose the head reaches at the end of the next block; enables tracking.
    void turn(const HeadPose& pose) noexcept;
    // feeds.size() planes of `block` samples in, two (left, right) out.
    void process(const float* input, float* output) noexcept;

private:
    struct Quaternion {
        float w{1}, x{}, y{}, z{};
    };
    void rotate() noexcept;
    void set_rotation(const Quaternion& q) noexcept;

    std::uint32_t block_, size_, partitions_;
    std::size_t feeds_;
    std::vector<float> encode_; // sh_components x feeds, row-major.
    std::vector<float> field_, turned_;
    std::array<float, sh_components * sh_components> rotation_{};
    Quaternion current_, target_;
    bool tracking_{}, processed_{};
    // KISS FFT from the same libear prefix as the scene panner.
    std::shared_ptr<ear::FFTPlan<float>> fft_;
    std::unique_ptr<ear::FFTWorkBuf> work_;
    std::vector<float> time_;
    // Filter spectra (ear, partition, component, bin) and the delay line of
    // input spectra (slot, component, bin); slot `next_` is the newest.
    std::vector<std::complex<float>> filters_, history_, sum_;
    std::uint32_t bins_, next_{};
    std::vector<float> overlap_; // Two ears, block_ samples each.
};

} // namespace ooa::detail
