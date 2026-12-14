// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>
#include "truehd_residual.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace ooa {
namespace {
using Sample = std::int32_t;
using Row = std::array<Sample, 6>;
using Samples = std::array<Row, 40>;

struct Failure { std::string_view reason; };
struct Syntax {
    BitReader bits;
    unsigned read(unsigned width) {
        std::uint64_t n;
        if (!bits.read(width, n)) throw Failure{"truncated_block"};
        return static_cast<unsigned>(n);
    }
    int signed_field(unsigned width) {
        const auto sign = 1 << (width - 1);
        return (static_cast<int>(read(width)) ^ sign) - sign;
    }
};

struct Channel {
    unsigned order{}, shift{};
    std::array<int, 8> coefficients{};
    std::array<Sample, 8> history{};
    int offset{};
    unsigned book{}, lsbs{24};

    void filter(Syntax& s) {
        order = s.read(4);
        if (!order) return;
        if (order > history.size()) throw Failure{"unsupported_fir_order"};
        shift = s.read(4);
        const auto width = s.read(5);
        const auto scale_bits = s.read(3);
        if (!width || width + scale_bits > 16) throw Failure{"unsupported_coefficient_width"};
        const auto scale = 1 << scale_bits;
        for (unsigned i = 0; i < order; ++i) coefficients[i] = s.signed_field(width) * scale;
        if (s.read(1)) throw Failure{"unsupported_filter_state"};
    }

    Sample sample(Syntax& s, unsigned quant) {
        Sample residual;
        if (!detail::read_truehd_residual(s.bits, book, lsbs, quant, offset, residual))
            throw Failure{"invalid_residual"};
        std::int64_t sum = 0;
        for (unsigned i = 0; i < order; ++i)
            sum += std::int64_t{history[i]} * coefficients[i];
        const auto predicted = (sum >> shift) & -(std::int64_t{1} << quant);
        const auto value = predicted + residual;
        if (value < -8388608 || value > 8388607) throw Failure{"prediction_out_of_range"};
        // Initial unfiltered block samples also seed the next block's FIR.
        std::copy_backward(history.begin(), history.end() - 1, history.end());
        return history[0] = static_cast<Sample>(value);
    }
};

struct Matrix {
    unsigned target{}, precision{};
    bool bypass{};
    Row coefficients{};
};

struct Substream {
    TruehdRestart restart;
    unsigned flags{255}, length{8};
    std::array<unsigned, 6> quant{}, shift{};
    std::array<Channel, 6> channel{};
    std::array<Matrix, 6> matrices{};
    unsigned matrix_count{};

    void read_matrices(Syntax& s) {
        matrix_count = s.read(4);
        if (matrix_count > matrices.size()) throw Failure{"unsupported_matrix_count"};
        for (unsigned i = 0; i < matrix_count; ++i) {
            auto& m = matrices[i];
            m.target = s.read(4);
            m.precision = s.read(4);
            m.bypass = s.read(1);
            if (m.target > restart.last_matrix_channel || m.precision > 14)
                throw Failure{"invalid_matrix"};
            for (unsigned j = 0; j <= restart.last_matrix_channel; ++j)
                m.coefficients[j] = s.read(1) ? s.signed_field(m.precision + 2) : 0;
            // The last two optional columns address generated noise signals.
            if (s.read(1) || s.read(1)) throw Failure{"unsupported_noise_matrix"};
        }
    }

    void parameters(Syntax& s) {
        // Bit zero gates the next presence mask itself. The other seven bits
        // run from block size (MSB) down to the per-channel entropy offset.
        const auto update = [&](unsigned bit) { return (flags & bit) && s.read(1); };
        if (update(0x01)) flags = s.read(8);
        if (update(0x80)) length = s.read(9);
        if (update(0x40)) read_matrices(s);
        if (update(0x20)) {
            for (unsigned i = 0; i <= restart.last_matrix_channel; ++i) {
                shift[i] = s.read(4);
                if (shift[i] > 7) throw Failure{"unsupported_output_shift"};
            }
        }
        if (update(0x10)) {
            for (unsigned i = 0; i <= restart.last_channel; ++i) quant[i] = s.read(4);
        }
        for (unsigned i = restart.first_channel; i <= restart.last_channel; ++i) {
            if (!s.read(1)) continue;
            auto& ch = channel[i];
            if (update(0x08)) ch.filter(s);
            if (update(0x04) && s.read(4)) throw Failure{"unsupported_iir"};
            if (update(0x02)) ch.offset = s.signed_field(15);
            ch.book = s.read(2);
            ch.lsbs = s.read(5);
        }
    }

    void read_row(Syntax& s, Row& row, bool final) {
        std::array<unsigned, 6> bypass{};
        for (unsigned i = 0; i < matrix_count; ++i)
            if (matrices[i].bypass) bypass[i] = s.read(1);
        for (unsigned i = restart.first_channel; i <= restart.last_channel; ++i)
            row[i] = channel[i].sample(s, quant[i]);

        // Lower presentations contribute unmatrixed samples. Only the selected
        // presentation applies its ordered, in-place matrix operations.
        if (!final) return;
        for (unsigned i = 0; i < matrix_count; ++i) {
            const auto& m = matrices[i];
            std::int64_t acc = 0;
            for (unsigned j = 0; j <= restart.last_matrix_channel; ++j)
                acc += std::int64_t{row[j]} * m.coefficients[j];
            const auto step = std::int64_t{1} << quant[m.target];
            const auto value = ((acc >> m.precision) & -step) + bypass[i];
            if (value < -8388608 || value > 8388607) throw Failure{"matrix_out_of_range"};
            row[m.target] = static_cast<Sample>(value);
        }
        Row output{};
        for (unsigned i = 0; i <= restart.last_matrix_channel; ++i) {
            const auto value = std::int64_t{row[i]} * (1 << shift[i]);
            if (value < -8388608 || value > 8388607) throw Failure{"output_out_of_range"};
            output[restart.assignment[i]] = static_cast<Sample>(value);
        }
        row = output;
    }

    // Parse terminators only at a verified block boundary. Their bit patterns
    // can also occur inside residual data (§4.6).
    std::optional<unsigned> decode(std::span<const std::uint8_t> data, bool major, bool final, Samples& samples) {
        Syntax s{BitReader(data)};
        if (major && !s.bits.skip(restart.block_header_bit)) throw Failure{"short_restart"};
        unsigned frames = 0;
        for (unsigned block = 0;; ++block) {
            // §4.6.1 limits 0x31EA to four blocks even when five would fit.
            if (block >= 4) throw Failure{"too_many_blocks"};
            if (major && !block) parameters(s);
            else if (s.read(1)) {
                if (s.read(1)) throw Failure{"unexpected_restart"};
                parameters(s);
            }
            if (length < 8 || length > samples.size() - frames) throw Failure{"bad_block_size"};
            for (unsigned i = 0; i < length; ++i) read_row(s, samples[frames++], final);
            if (s.read(1)) break;
        }
        if (frames != samples.size()) throw Failure{"incomplete_frame"};
        const auto padding = static_cast<unsigned>((16 - s.bits.position() % 16) % 16);
        if (s.read(padding)) throw Failure{"block_padding"};
        if (s.bits.remaining_bits() == 0) return std::nullopt;
        if (s.bits.remaining_bits() != 32 || s.read(18) != 0x348d3) throw Failure{"bad_terminator"};
        const bool padded = s.read(1);
        const auto value = s.read(13);
        if ((padded && value >= frames) || (!padded && value != 0x1234)) throw Failure{"bad_tail"};
        return padded ? value : 0;
    }
};

unsigned channel_count(const TruehdPresentations& map) {
    if (map.sample_rate != 48000) throw Failure{"requires_48khz"};
    if (map.substreams > 2) throw Failure{"unsupported_presentation"};
    // For this profile the 8-channel presentation copies the 6-channel one.
    if (!map.standard_layout || map.six_channel_assignment != map.eight_channel_assignment)
        throw Failure{"inconsistent_layout"};
    if (map.substreams == 1 && map.mono && map.six_channel_assignment == 2) return 1;
    if (map.substreams == 1 && !map.mono && map.six_channel_assignment == 1) return 2;
    if (map.substreams == 2 && map.masks[1] == 3 && map.masks[2] == 3 &&
        map.six_channel_assignment == 15) return 6;
    throw Failure{"unsupported_presentation"};
}
} // namespace

struct TruehdDecoder::State {
    TruehdProbe probe;
    std::array<Substream, 2> streams{};
    unsigned channels{};
    bool terminated{};
    std::string_view error;
    std::uint64_t error_offset{};
    std::uint32_t check{};

    void initialize(const TruehdUnit& unit, const TruehdPresentations& map) {
        const auto count = channel_count(map);
        if (channels && count != channels) throw Failure{"layout_changed"};
        // The first restart can follow an arbitrary seek. Later restarts
        // carry the byte-folded PCM check of the preceding interval.
        if (channels) {
            const auto folded = check ^ (check >> 16);
            if (((folded ^ (folded >> 8)) & 255) != unit.restart[map.substreams - 1].previous_check)
                throw Failure{"lossless_check"};
        }
        check = 0;
        channels = count;
        for (unsigned i = 0; i < map.substreams; ++i) {
            const auto& r = unit.restart[i];
            const auto end = i == 0 ? std::min(2U, channels) : channels;
            if (unit.segments[i][1] != 0xea || r.error_protect || r.first_channel != i * 2 ||
                r.last_channel + 1 != end || r.last_matrix_channel != r.last_channel)
                throw Failure{"unsupported_restart"};
            std::array<bool, 6> assigned{};
            for (unsigned j = 0; j < end; ++j) {
                const auto index = r.assignment[j];
                if (index >= end || assigned[index]) throw Failure{"channel_assignment"};
                assigned[index] = true;
            }
            streams[i] = {};
            streams[i].restart = r;
        }
    }

    void decode(const TruehdUnit& unit, TruehdPcmResult& result) {
        const auto& map = probe.presentations();
        if (unit.major) initialize(unit, map);
        Samples samples{};
        std::optional<unsigned> tail;
        for (unsigned i = 0; i < map.substreams; ++i) {
            const auto trim = streams[i].decode(unit.segments[i], unit.major, i + 1 == map.substreams, samples);
            if (i && trim != tail) throw Failure{"inconsistent_tail"};
            tail = trim;
        }
        terminated = tail.has_value();
        result.frames = 40 - tail.value_or(0);
        result.channels = channels;
        result.output_sample = unit.output_sample;
        for (unsigned i = 0; i < result.frames; ++i) {
            for (unsigned j = 0; j < channels; ++j) {
                const auto sample = samples[i][j];
                check ^= (static_cast<std::uint32_t>(sample) & 0xffffffU) << j;
                result.pcm[i * channels + j] = sample;
            }
        }
    }
};

TruehdDecoder::TruehdDecoder() : state_(std::make_unique<State>()) {}
TruehdDecoder::~TruehdDecoder() = default;

TruehdPcmResult TruehdDecoder::push(std::span<const std::uint8_t> bytes) {
    auto& state = *state_;
    if (state.terminated && !bytes.empty() && state.error.empty()) state.error = "data_after_terminator";
    if (!state.error.empty()) return {TruehdStatus::error, 0, state.error_offset, state.error};
    const auto input = state.probe.push(bytes);
    TruehdPcmResult result{input.status, input.consumed_bytes, input.byte_offset, input.error};
    if (input.status == TruehdStatus::unit_ready) {
        try {
            state.decode(input.unit, result);
            if (state.terminated) state.error_offset = input.byte_offset + input.unit.byte_count;
        } catch (const Failure& failure) {
            state.error_offset = input.byte_offset;
            result.status = TruehdStatus::error;
            result.error = state.error = failure.reason;
        }
    }
    return result;
}

TruehdPcmResult TruehdDecoder::finish() noexcept {
    const auto end = state_->probe.finish();
    if (!state_->error.empty()) return {TruehdStatus::error, 0, state_->error_offset, state_->error};
    return {end.status, 0, end.byte_offset, end.error};
}

void TruehdDecoder::reset() noexcept { *state_ = {}; }
} // namespace ooa
