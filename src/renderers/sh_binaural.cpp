// SPDX-License-Identifier: Apache-2.0
#include "sh_binaural.hpp"
#include "../hoa_basis.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace ooa::detail {
namespace {

using Matrix = std::array<double, sh_components * sh_components>;

// A scene direction in degrees as a vector with x right, y front and z up.
std::array<double, 3> vector(double azimuth, double elevation) noexcept {
    const double a = azimuth * std::numbers::pi / 180, e = elevation * std::numbers::pi / 180;
    return {-std::sin(a) * std::cos(e), std::cos(a) * std::cos(e), std::sin(e)};
}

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

// The rotation of the components follows from their values at fixed
// directions: with the 16 x K matrix A of their harmonics, D A = B for the
// harmonics B at the turned directions, so D = B G with G = A^T (A A^T)^-1.
struct RotationBasis {
    static constexpr std::size_t count = 64;
    std::array<std::array<double, 3>, count> points{};
    std::array<double, count * sh_components> solve{}; // G, K x 16.

    RotationBasis() {
        // A spherical Fibonacci lattice.
        const double golden = std::numbers::pi * (3 - std::sqrt(5.0));
        std::array<std::array<double, sh_components>, count> harmonics{};
        for (std::size_t j = 0; j < count; ++j) {
            const double z = 1 - (2 * static_cast<double>(j) + 1) / count;
            const double r = std::sqrt(1 - z * z), phi = golden * static_cast<double>(j);
            points[j] = {r * std::cos(phi), r * std::sin(phi), z};
            harmonics[j] = sh_vector(points[j]);
        }
        // A A^T, then its inverse by Gauss-Jordan elimination with pivoting.
        Matrix gram{}, inverse{};
        for (std::size_t a = 0; a < sh_components; ++a)
            for (std::size_t b = 0; b < sh_components; ++b) {
                for (std::size_t j = 0; j < count; ++j) gram[a * sh_components + b] += harmonics[j][a] * harmonics[j][b];
                inverse[a * sh_components + b] = a == b;
            }
        for (std::size_t c = 0; c < sh_components; ++c) {
            std::size_t pivot = c;
            for (std::size_t r = c + 1; r < sh_components; ++r)
                if (std::abs(gram[r * sh_components + c]) > std::abs(gram[pivot * sh_components + c])) pivot = r;
            for (std::size_t k = 0; k < sh_components; ++k) {
                std::swap(gram[c * sh_components + k], gram[pivot * sh_components + k]);
                std::swap(inverse[c * sh_components + k], inverse[pivot * sh_components + k]);
            }
            const double scale = 1 / gram[c * sh_components + c];
            for (std::size_t k = 0; k < sh_components; ++k) {
                gram[c * sh_components + k] *= scale;
                inverse[c * sh_components + k] *= scale;
            }
            for (std::size_t r = 0; r < sh_components; ++r) {
                if (r == c) continue;
                const double factor = gram[r * sh_components + c];
                for (std::size_t k = 0; k < sh_components; ++k) {
                    gram[r * sh_components + k] -= factor * gram[c * sh_components + k];
                    inverse[r * sh_components + k] -= factor * inverse[c * sh_components + k];
                }
            }
        }
        for (std::size_t j = 0; j < count; ++j)
            for (std::size_t b = 0; b < sh_components; ++b) {
                double sum = 0;
                for (std::size_t a = 0; a < sh_components; ++a) sum += harmonics[j][a] * inverse[a * sh_components + b];
                solve[j * sh_components + b] = sum;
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
                sum += turned[j][a] * basis.solve[j * sh_components + b];
            out[a * sh_components + b] = static_cast<float>(sum);
        }
    return out;
}

ShBinauralEngine::ShBinauralEngine(const ShFilterBank& filters, std::span<const std::array<double, 2>> feeds,
                                   std::uint32_t block)
    : block_(block), size_(std::bit_ceil(2 * block)),
      partitions_(std::max<std::uint32_t>(1, (filters.length + block - 1) / block)), feeds_(feeds.size()),
      encode_(sh_components * feeds.size()), field_(sh_components * std::size_t{block}),
      turned_(sh_components * std::size_t{block}), bins_(size_ / 2 + 1), overlap_(2 * std::size_t{block}) {
    for (std::size_t f = 0; f < feeds_; ++f) {
        const auto y = sh_sn3d(feeds[f][0], feeds[f][1]);
        for (std::size_t k = 0; k < sh_components; ++k) encode_[k * feeds_ + f] = static_cast<float>(y[k]);
    }
    for (std::size_t k = 0; k < sh_components; ++k) rotation_[k * sh_components + k] = 1;
    const auto bits = static_cast<std::uint32_t>(std::countr_zero(size_));
    twiddles_.resize(size_ / 2);
    for (std::uint32_t i = 0; i < size_ / 2; ++i) {
        const double angle = -2 * std::numbers::pi * i / size_;
        twiddles_[i] = {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
    }
    reversed_.resize(size_);
    for (std::uint32_t i = 0; i < size_; ++i) {
        std::uint32_t r = 0;
        for (std::uint32_t b = 0; b < bits; ++b) r |= ((i >> b) & 1) << (bits - 1 - b);
        reversed_[i] = r;
    }
    work_.resize(size_);
    const std::size_t per_slot = sh_components * std::size_t{bins_};
    filters_.resize(2 * partitions_ * per_slot);
    history_.resize(partitions_ * per_slot);
    sum_.resize(2 * std::size_t{bins_});
    for (std::size_t ear = 0; ear < 2; ++ear) {
        const auto& source = ear ? filters.right : filters.left;
        for (std::uint32_t p = 0; p < partitions_; ++p)
            for (std::size_t k = 0; k < sh_components; ++k) {
                std::fill(work_.begin(), work_.end(), std::complex<float>{});
                const std::uint32_t begin = p * block_;
                const std::uint32_t end = std::min(filters.length, begin + block_);
                for (std::uint32_t t = begin; t < end; ++t) work_[t - begin] = source[k * filters.length + t];
                fft(work_.data(), false);
                std::copy_n(work_.begin(), bins_, filters_.begin() + static_cast<std::ptrdiff_t>(
                                                                    ((ear * partitions_ + p) * sh_components + k) * bins_));
            }
    }
}

void ShBinauralEngine::fft(std::complex<float>* data, bool inverse) noexcept {
    for (std::uint32_t i = 0; i < size_; ++i)
        if (i < reversed_[i]) std::swap(data[i], data[reversed_[i]]);
    for (std::uint32_t length = 2; length <= size_; length *= 2) {
        const std::uint32_t half = length / 2, stride = size_ / length;
        for (std::uint32_t start = 0; start < size_; start += length)
            for (std::uint32_t j = 0; j < half; ++j) {
                auto w = twiddles_[j * stride];
                if (inverse) w = std::conj(w);
                const auto odd = w * data[start + j + half];
                data[start + j + half] = data[start + j] - odd;
                data[start + j] += odd;
            }
    }
}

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
    // Two real components per complex transform: a + ib in, then
    // A = (Z(f) + Z*(N - f)) / 2 and B = (Z(f) - Z*(N - f)) / 2i.
    const std::size_t per_slot = sh_components * std::size_t{bins_};
    for (std::size_t k = 0; k < sh_components; k += 2) {
        const float* a = field + k * block_;
        const float* b = a + block_;
        for (std::uint32_t t = 0; t < block_; ++t) work_[t] = {a[t], b[t]};
        std::fill(work_.begin() + block_, work_.end(), std::complex<float>{});
        fft(work_.data(), false);
        auto* first = history_.data() + next_ * per_slot + k * bins_;
        auto* second = first + bins_;
        for (std::uint32_t f = 0; f < bins_; ++f) {
            const auto z = work_[f], mirror = std::conj(work_[(size_ - f) % size_]);
            first[f] = 0.5f * (z + mirror);
            second[f] = std::complex<float>(0, -0.5f) * (z - mirror);
        }
    }
    // Both ears through one inverse transform: L + iR, with each ear's
    // spectrum extended by conjugate symmetry.
    std::array<std::complex<float>*, 2> ears{};
    for (std::size_t ear = 0; ear < 2; ++ear) {
        auto* sum = sum_.data() + ear * bins_;
        std::fill_n(sum, bins_, std::complex<float>{});
        for (std::uint32_t p = 0; p < partitions_; ++p) {
            const auto slot = (next_ + partitions_ - p) % partitions_;
            for (std::size_t k = 0; k < sh_components; ++k) {
                const auto* x = history_.data() + slot * per_slot + k * bins_;
                const auto* h = filters_.data() + ((ear * partitions_ + p) * sh_components + k) * bins_;
                for (std::uint32_t b = 0; b < bins_; ++b) sum[b] += x[b] * h[b];
            }
        }
        ears[ear] = sum;
    }
    const std::complex<float> i(0, 1);
    for (std::uint32_t f = 0; f < bins_; ++f) {
        work_[f] = ears[0][f] + i * ears[1][f];
        if (f > 0 && f < size_ / 2) work_[size_ - f] = std::conj(ears[0][f]) + i * std::conj(ears[1][f]);
    }
    fft(work_.data(), true);
    const float scale = 1.0f / static_cast<float>(size_);
    for (std::size_t ear = 0; ear < 2; ++ear) {
        float* out = output + ear * block_;
        float* overlap = overlap_.data() + ear * block_;
        for (std::uint32_t t = 0; t < block_; ++t) {
            const auto now = work_[t], later = work_[block_ + t];
            out[t] = (ear ? now.imag() : now.real()) * scale + overlap[t];
            overlap[t] = (ear ? later.imag() : later.real()) * scale;
        }
    }
    next_ = (next_ + 1) % partitions_;
}

} // namespace ooa::detail
