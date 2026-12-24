// SPDX-License-Identifier: Apache-2.0
#include "sh_binaural.hpp"
#include "../hoa_basis.hpp"

#include <ear/fft.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace ooa::detail {
namespace {

// The same harmonics as sh_sn3d() at a unit vector, as polynomials in the
// AmbiX axes (front, left, up), which avoids trigonometry per direction.
std::array<double, sh_components> sh_vector(const std::array<double, 3>& v) noexcept {
    const double norm = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    const double x = v[1] / norm, y = -v[0] / norm, z = v[2] / norm;
    const double s3 = std::sqrt(3.0), s15 = std::sqrt(15.0), s58 = std::sqrt(5.0 / 8), s38 = std::sqrt(3.0 / 8);
    return {1,
            y,
            z,
            x,
            s3 * x * y,
            s3 * y * z,
            (3 * z * z - 1) / 2,
            s3 * x * z,
            s3 / 2 * (x * x - y * y),
            s58 * y * (3 * x * x - y * y),
            s15 * x * y * z,
            s38 * y * (5 * z * z - 1),
            z * (5 * z * z - 3) / 2,
            s38 * x * (5 * z * z - 1),
            s15 / 2 * z * (x * x - y * y),
            s58 * x * (x * x - 3 * y * y)};
}

// Project rotated harmonics onto the original SN3D basis. Products of
// order-3 harmonics contain at most azimuthal mode 6. Eight equispaced
// azimuths integrate that exactly, leaving a polynomial of degree at most
// 6 in z, integrated exactly by four-point Gauss–Legendre quadrature.
struct RotationBasis {
    static constexpr std::size_t azimuths = 8, count = 4 * azimuths;
    std::array<std::array<double, 3>, count> points{};
    std::array<double, count * sh_components> projection{};

    RotationBasis() {
        std::size_t j = 0;
        for (double root : {-1., 1.}) {
            const double height = std::sqrt((3 + root * 2 * std::sqrt(6. / 5)) / 7);
            const double radius = std::sqrt(1 - height * height);
            const double weight = (18 - root * std::sqrt(30.)) / 36;
            for (double z : {-height, height}) {
                for (std::size_t i = 0; i < azimuths; ++i, ++j) {
                    const double angle = static_cast<double>(i) * 2 * std::numbers::pi / azimuths;
                    points[j] = {radius * std::cos(angle), radius * std::sin(angle), z};
                    const auto y = sh_vector(points[j]);
                    for (std::size_t k = 0; k < sh_components; ++k) {
                        const auto order = static_cast<unsigned>(std::sqrt(static_cast<double>(k)));
                        // The mean square of SN3D component k is 1 / (2n+1).
                        projection[j * sh_components + k] = y[k] * weight * (2 * order + 1) / (2 * azimuths);
                    }
                }
            }
        }
    }
};

const RotationBasis& rotation_basis() {
    static const RotationBasis basis;
    return basis;
}

} // namespace

std::array<double, sh_components> sh_sn3d(double azimuth, double elevation) noexcept {
    std::array<double, (sh_order + 1) * (sh_order + 1)> scratch{};
    const N3dBasis basis(sh_order, azimuth, elevation, scratch);
    std::array<double, sh_components> out{};
    for (std::uint32_t n = 0; n <= sh_order; ++n)
        for (std::int32_t m = -static_cast<std::int32_t>(n); m <= static_cast<std::int32_t>(n); ++m)
            out[static_cast<std::size_t>(static_cast<std::int32_t>(n * n + n) + m)] = basis(n, m) / std::sqrt(2.0 * n + 1);
    return out;
}

std::array<float, sh_components * sh_components> sh_head_rotation(const HeadPose& pose) {
    // R turns the head's axes into the scene's (the quaternion's own matrix,
    // as Eigen forms it); a scene direction appears to the head at R^T d.
    const double w = pose.w, x = pose.x, y = pose.y, z = pose.z;
    const std::array<double, 9> r{1 - 2 * (y * y + z * z), 2 * (x * y - w * z),     2 * (x * z + w * y),
                                  2 * (x * y + w * z),     1 - 2 * (x * x + z * z), 2 * (y * z - w * x),
                                  2 * (x * z - w * y),     2 * (y * z + w * x),     1 - 2 * (x * x + y * y)};
    const auto& basis = rotation_basis();
    std::array<std::array<double, sh_components>, RotationBasis::count> turned{};
    for (std::size_t j = 0; j < RotationBasis::count; ++j) {
        const auto& p = basis.points[j];
        turned[j] = sh_vector({r[0] * p[0] + r[3] * p[1] + r[6] * p[2], r[1] * p[0] + r[4] * p[1] + r[7] * p[2],
                               r[2] * p[0] + r[5] * p[1] + r[8] * p[2]});
    }
    std::array<float, sh_components * sh_components> out{};
    for (std::size_t a = 0; a < sh_components; ++a)
        for (std::size_t b = 0; b < sh_components; ++b) {
            double sum = 0;
            for (std::size_t j = 0; j < RotationBasis::count; ++j)
                sum += turned[j][a] * basis.projection[j * sh_components + b];
            out[a * sh_components + b] = static_cast<float>(sum);
        }
    return out;
}

ShBinauralEngine::ShBinauralEngine(const ShFilterBank& filters, std::span<const std::array<double, 2>> feeds,
                                   std::uint32_t block)
    : block_(block), size_(std::bit_ceil(2 * block)),
      partitions_(std::max<std::uint32_t>(1, (filters.length + block - 1) / block)), feeds_(feeds.size()),
      encode_(sh_components * feeds.size()), field_(sh_components * std::size_t{block}),
      turned_(sh_components * std::size_t{block}), fft_(ear::get_fft_kiss<float>().plan(size_)),
      work_(fft_->alloc_workbuf()), time_(size_), bins_(size_ / 2 + 1), overlap_(2 * std::size_t{block}) {
    (void)rotation_basis(); // Initialise the projection before processing the first pose.
    for (std::size_t f = 0; f < feeds_; ++f) {
        const auto y = sh_sn3d(feeds[f][0], feeds[f][1]);
        for (std::size_t k = 0; k < sh_components; ++k) encode_[k * feeds_ + f] = static_cast<float>(y[k]);
    }
    for (std::size_t k = 0; k < sh_components; ++k) rotation_[k * sh_components + k] = 1;
    const std::size_t per_slot = sh_components * std::size_t{bins_};
    filters_.resize(2 * partitions_ * per_slot);
    history_.resize(partitions_ * per_slot);
    sum_.resize(bins_);
    for (std::size_t ear = 0; ear < 2; ++ear) {
        const auto& source = ear ? filters.right : filters.left;
        for (std::uint32_t p = 0; p < partitions_; ++p)
            for (std::size_t k = 0; k < sh_components; ++k) {
                const std::uint32_t begin = p * block_;
                const std::uint32_t length = std::min(block_, filters.length - begin);
                std::copy_n(source.data() + k * filters.length + begin, length, time_.data());
                std::fill(time_.begin() + length, time_.end(), 0.0f);
                auto* h = filters_.data() + ((ear * partitions_ + p) * sh_components + k) * bins_;
                fft_->transform_forward(time_.data(), h, *work_);
            }
    }
}

ShBinauralEngine::~ShBinauralEngine() = default;

void ShBinauralEngine::turn(const HeadPose& pose) noexcept {
    tracking_ = true;
    target_ = {static_cast<float>(pose.w), static_cast<float>(pose.x), static_cast<float>(pose.y),
               static_cast<float>(pose.z)};
}

void ShBinauralEngine::set_rotation(const Quaternion& q) noexcept { rotation_ = sh_head_rotation({q.w, q.x, q.y, q.z}); }

namespace {

// The angle of the turn from a to b, in radians, as Eigen's AngleAxis gives it.
float turn_angle(float aw, float ax, float ay, float az, float bw, float bx, float by, float bz) noexcept {
    const float w = aw * bw + ax * bx + ay * by + az * bz;
    const float x = aw * bx - ax * bw - ay * bz + az * by;
    const float y = aw * by + ax * bz - ay * bw - az * bx;
    const float z = aw * bz - ax * by + ay * bx - az * bw;
    return 2 * std::atan2(std::sqrt(x * x + y * y + z * z), std::abs(w));
}

} // namespace

void ShBinauralEngine::rotate() noexcept {
    constexpr float quantum = static_cast<float>(std::numbers::pi / 180); // One degree.
    const auto angle = [](const Quaternion& a, const Quaternion& b) {
        return turn_angle(a.w, a.x, a.y, a.z, b.w, b.x, b.y, b.z);
    };
    const Quaternion identity{};
    if (!processed_) {
        processed_ = true;
        if (angle(current_, target_) >= quantum) {
            current_ = target_;
            set_rotation(current_);
        }
    }
    const auto apply = [&](std::uint32_t begin, std::uint32_t end) {
        for (std::size_t a = 0; a < sh_components; ++a) {
            float* out = turned_.data() + a * block_;
            std::fill(out + begin, out + end, 0.0f);
            for (std::size_t b = 0; b < sh_components; ++b) {
                const float gain = rotation_[a * sh_components + b];
                if (gain == 0) continue;
                const float* in = field_.data() + b * block_;
                for (std::uint32_t t = begin; t < end; ++t) out[t] += gain * in[t];
            }
        }
    };
    if (angle(current_, identity) < quantum && angle(target_, identity) < quantum) {
        std::copy(field_.begin(), field_.end(), turned_.begin());
        return;
    }
    if (angle(current_, target_) < quantum) {
        apply(0, block_);
        return;
    }
    for (std::uint32_t i = 0; i < block_; i += 32) {
        const auto duration = std::min(block_ - i, 32u);
        const float t = static_cast<float>(i + duration) / static_cast<float>(block_);
        // Eigen's slerp, with its linear fallback for nearly equal rotations.
        const float d = current_.w * target_.w + current_.x * target_.x + current_.y * target_.y + current_.z * target_.z;
        const float abs_d = std::abs(d);
        float s0 = 1 - t, s1 = t;
        if (abs_d < 1 - 1e-5f) {
            const float theta = std::acos(abs_d), sin_theta = std::sin(theta);
            s0 = std::sin((1 - t) * theta) / sin_theta;
            s1 = std::sin(t * theta) / sin_theta;
        }
        if (d < 0) s1 = -s1;
        set_rotation({s0 * current_.w + s1 * target_.w, s0 * current_.x + s1 * target_.x,
                      s0 * current_.y + s1 * target_.y, s0 * current_.z + s1 * target_.z});
        apply(i, i + duration);
    }
    current_ = target_;
}

void ShBinauralEngine::process(const float* input, float* output) noexcept {
    for (std::size_t k = 0; k < sh_components; ++k) {
        float* out = field_.data() + k * block_;
        std::fill_n(out, block_, 0.0f);
        for (std::size_t f = 0; f < feeds_; ++f) {
            const float gain = encode_[k * feeds_ + f];
            if (gain == 0) continue;
            const float* in = input + f * block_;
            for (std::uint32_t t = 0; t < block_; ++t) out[t] += gain * in[t];
        }
    }
    const float* field = field_.data();
    if (tracking_) {
        rotate();
        field = turned_.data();
    } else {
        processed_ = true;
    }
    const std::size_t per_slot = sh_components * std::size_t{bins_};
    std::fill(time_.begin() + block_, time_.end(), 0.0f);
    for (std::size_t k = 0; k < sh_components; ++k) {
        std::copy_n(field + k * block_, block_, time_.data());
        fft_->transform_forward(time_.data(), history_.data() + next_ * per_slot + k * bins_, *work_);
    }

    const float scale = 1.0f / static_cast<float>(size_);
    for (std::size_t ear = 0; ear < 2; ++ear) {
        std::fill(sum_.begin(), sum_.end(), std::complex<float>{});
        for (std::uint32_t p = 0; p < partitions_; ++p) {
            const auto slot = (next_ + partitions_ - p) % partitions_;
            for (std::size_t k = 0; k < sh_components; ++k) {
                const auto* x = history_.data() + slot * per_slot + k * bins_;
                const auto* h = filters_.data() + ((ear * partitions_ + p) * sh_components + k) * bins_;
                for (std::uint32_t b = 0; b < bins_; ++b) sum_[b] += x[b] * h[b];
            }
        }
        fft_->transform_reverse(sum_.data(), time_.data(), *work_);
        float* out = output + ear * block_;
        float* overlap = overlap_.data() + ear * block_;
        for (std::uint32_t t = 0; t < block_; ++t) {
            out[t] = time_[t] * scale + overlap[t];
            overlap[t] = time_[block_ + t] * scale;
        }
    }
    next_ = (next_ + 1) % partitions_;
}

} // namespace ooa::detail
