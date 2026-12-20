// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "iec61937_internal.hpp"
#include "dts_uhd_burst.hpp"

#include <ooa/dts_access_unit.hpp>
#include <ooa/dts_hd_burst.hpp>
#include <ooa/truehd_mat.hpp>

#include <algorithm>
#include <deque>
#include <istream>
#include <optional>

namespace ooa::iec {

// A file produced by one transport handle. DTS periods can change length.
enum class Format { ac3, eac3, dts_core, dts_hd, truehd_mat, dts_uhd };

struct Inspection {
    std::string_view error{};
    std::uint64_t periods{}, bytes{}; // Validated prefix, even on failure.
    Format format{};
    std::uint32_t rate_hz{};
    std::uint16_t channels{}, min_frames{}, max_frames{};
    std::uint32_t source_rate_hz{}; // Zero when extension or presentation selection is needed.
    std::uint32_t source_channels{}; // Zero for unknown or varying configurations.
    std::uint64_t access_units{};
    unsigned bursts_per_au{}, delay_factor{};
    bool uhd_fefe{};
    std::uint64_t carrier_frames() const noexcept { return channels ? bytes / (2 * channels) : 0; }

    bool permits_source_rate(std::uint32_t hz) const noexcept {
        if (source_rate_hz) return hz == source_rate_hz;
        if (format == Format::dts_core) return hz == rate_hz || hz == 2 * rate_hz;
        if (format == Format::dts_hd)
            return std::ranges::find(dts_hd_sample_rates, hz) != dts_hd_sample_rates.end() &&
                   (std::uint64_t{min_frames} * hz) % rate_hz == 0;
        return false;
    }

    void accept(std::uint32_t rate, std::uint16_t lanes, std::uint16_t frames, unsigned count = 1) {
        if (!periods) {
            rate_hz = rate;
            channels = lanes;
            min_frames = frames;
        }
        min_frames = std::min(min_frames, frames);
        max_frames = std::max(max_frames, frames);
        periods += count;
        bytes += count * frames * lanes * 2u;
    }

    void accept(const Iec61937Burst& burst) {
        accept(burst.carrier_rate_hz, burst.carrier_channels, burst.carrier_frames);
    }
};

using Bytes = std::span<const std::uint8_t>;

inline unsigned word(Bytes data, std::size_t pos) {
    return data[pos] | (unsigned{data[pos + 1]} << 8);
}

// Recover one physical AU at a time. Count periods only after the entire
// sequence, including its FTOC and carrier duration, has been verified.
class UhdInspection {
    dts::UhdFramer framer_;
    std::vector<std::uint8_t> au_;
    unsigned next_{}, first_size_{}, previous_size_{}, period_bytes_{};

public:
    std::string_view push(Bytes wire, unsigned pd, Inspection& out) {
        if (pd < 2) return "empty DTS-UHD fragment";
        const unsigned control = wire[9];
        const unsigned count = 1u << ((control >> 5) & 3);
        const unsigned factor = 8u >> (control & 3);
        if ((control & 0x80) || ((control >> 2) & 7) != next_) return "invalid DTS-UHD burst index";
        if (!out.periods && !next_) {
            out.bursts_per_au = count;
            out.delay_factor = factor;
            // First AU starts with a sync word (0x40 or 0x71), whereas
            // the experimental chunk wrapper starts with 0x01 after MBControl.
            out.uhd_fefe = wire[8] == 1;
        }
        if (count != out.bursts_per_au || factor != out.delay_factor)
            return "DTS-UHD multi-burst configuration changed";
        if (!next_) {
            first_size_ = previous_size_ = pd;
            period_bytes_ = static_cast<unsigned>(wire.size());
        }
        if (period_bytes_ != wire.size() || pd > previous_size_ || pd + 1 < first_size_)
            return "inconsistent DTS-UHD fragments";
        previous_size_ = pd;
        if (out.uhd_fefe && (pd <= 12 || wire[8] != 1 || word(wire, 10) || word(wire, 12) ||
                             word(wire, 14) || word(wire, 16) != 0xfefe || word(wire, 18) != pd - 12))
            return "invalid DTS-UHD FEFE chunk";
        for (unsigned i = out.uhd_fefe ? 12 : 1; i < pd; ++i) au_.push_back(wire[8 + (i ^ 1u)]);
        for (unsigned i = pd; i < period_bytes_ - 8; ++i)
            if (wire[8 + (i ^ 1u)]) return "nonzero DTS-UHD padding";
        if (++next_ != count) return {};

        const auto frame = framer_.probe(au_, true);
        if (!frame.error.empty()) return frame.error;
        if (frame.consumed_bytes != au_.size()) return "multiple AUs in DTS-UHD sequence";
        const auto frames = frame.ticks * 4;
        const auto bytes = period_bytes_ * count;
        const auto lanes = bytes / (frames * 2);
        if ((lanes != 2 && lanes != 8) || frames * lanes * 2 != bytes || frames % count)
            return "DTS-UHD carrier duration mismatch";
        if (out.periods && (out.channels != lanes || out.rate_hz != frame.clock * 4))
            return "DTS-UHD carrier changed";
        out.source_rate_hz = frame.sample_rate;
        out.accept(frame.clock * 4, static_cast<std::uint16_t>(lanes), static_cast<std::uint16_t>(frames / count), count);
        ++out.access_units;
        next_ = 0;
        au_.clear();
        return {};
    }

    std::string_view finish() const {
        if (next_) return "truncated DTS-UHD sequence";
        return framer_.finish();
    }
};

// MAT places variable-length FBA units across two data regions per period.
// Recover whole units, then let the existing packer verify the FIFO clock,
// markers, gaps, and the final, potentially only partly occupied period.
class MatInspection {
    TruehdMatPacker packer;
    std::deque<std::vector<std::uint8_t>> pending;
    std::vector<std::uint8_t> unit;
    unsigned unit_bytes{};

    std::string_view check(const TruehdMatResult& packed, Inspection& out) {
        if (!packed.error.empty()) return packed.error;
        for (const auto& burst : packed.bursts) {
            if (pending.empty() || pending.front() != burst.bytes) return "MAT period mismatch";
            pending.pop_front();
            out.accept(burst);
        }
        return {};
    }

    std::string_view consume(Bytes region, Inspection& out) {
        for (std::size_t i = 0; i < region.size(); i += 2) {
            if (unit.empty()) {
                const unsigned header = word(region, i);
                if (!header) continue; // Stuffing between AUs.
                unit_bytes = (header & 0xfff) * 2;
                if (!unit_bytes) return "invalid FBA length";
            }
            unit.push_back(region[i + 1]);
            unit.push_back(region[i]);
            if (unit.size() == unit_bytes) {
                const auto error = check(packer.push(unit), out);
                if (!error.empty()) return error;
                out.source_rate_hz = packer.source_rate();
                ++out.access_units;
                unit.clear();
            }
        }
        return {};
    }

  public:
    std::string_view push(Bytes period, Inspection& out) {
        using namespace detail::mat;
        pending.emplace_back(period.begin(), period.end());
        const auto payload = period.subspan(8);
        auto error = consume(payload.subspan(sizeof(prefix), first_end - sizeof(prefix)), out);
        if (error.empty()) error = consume(payload.subspan(middle, second_end - middle), out);
        // A late AU may close two periods when its tail arrives in the next.
        if (error.empty() && pending.size() > 2) return "missing MAT access units";
        return error;
    }

    std::string_view finish(Inspection& out) {
        if (!unit.empty()) return "truncated FBA access unit";
        const auto error = check(packer.finish(), out);
        if (!error.empty()) return error;
        return pending.empty() ? std::string_view{} : "unmatched MAT period";
    }
};

[[nodiscard]] inline Inspection inspect_bursts(std::istream& input) {
    Inspection out;
    const auto fail = [&](std::string_view error) {
        out.error = error;
        return out;
    };
    std::optional<MatInspection> mat;
    std::optional<UhdInspection> uhd;
    DtsHdBurstPacker hd;
    std::uint8_t blocks{};
    std::vector<std::uint8_t> wire, au;
    const auto read_to = [&](std::size_t end) {
        const auto start = wire.size();
        wire.resize(end);
        return bool(input.read(reinterpret_cast<char*>(wire.data() + start),
                               static_cast<std::streamsize>(end - start)));
    };
    for (;;) {
        wire.clear();
        if (!read_to(8)) {
            if (input.bad() || !input.eof()) return fail("IEC read failed");
            if (input.gcount()) return fail("truncated IEC preamble");
            break;
        }
        if (word(wire, 0) != 0xf872 || word(wire, 2) != 0x4e1f) return fail("invalid IEC sync");
        const auto pc = word(wire, 4), pd = word(wire, 6);
        Format format;
        unsigned period;
        switch (pc & 31) {
        case 1: format = Format::ac3; period = 1536 * 4; break;
        case 21: format = Format::eac3; period = 6144 * 4; break;
        case 11: case 12: case 13:
            format = Format::dts_core;
            period = (512 * 4u) << ((pc & 31) - 11);
            break;
        case 17:
            if ((pc & ~0x700u) == 0x811 && ((pc >> 8) & 7) <= 5) {
                format = Format::dts_uhd;
                period = 2048u << ((pc >> 8) & 7);
                break;
            }
            if ((pc & 0xff) != 0x11 || (pc >> 8) < 2 || (pc >> 8) > 5)
                return fail("unsupported DTS-HD period");
            format = Format::dts_hd;
            period = 2048u << (pc >> 8);
            break;
        case 22: format = Format::truehd_mat; period = detail::mat::period; break;
        default: return fail("unsupported IEC data type");
        }
        if ((out.periods || mat || uhd) && out.format != format) return fail("IEC format changed");
        out.format = format;
        if (format == Format::truehd_mat) {
            if (pc != 22 || pd != detail::mat::period - detail::iec61937_overhead)
                return fail("invalid MAT preamble");
            if (!read_to(detail::mat::period)) return fail("truncated MAT period");
            if (!mat) mat.emplace();
            const auto error = mat->push(wire, out);
            if (!error.empty()) return fail(error);
            continue;
        }

        // Pd is a 16-bit count. Only whole-byte payloads are emitted by OOA.
        const bool bits = format == Format::ac3 || format == Format::dts_core;
        if (!pd || (bits && pd % 8)) return fail("invalid IEC length");
        const auto payload = bits ? pd / 8 : pd;
        // Never let a malformed length consume the following period.
        if (payload > period - detail::iec61937_overhead) return fail("invalid IEC length");
        if (!read_to(period)) return fail("truncated IEC period");
        if (format == Format::dts_uhd) {
            if (!uhd) uhd.emplace();
            const auto error = uhd->push(wire, pd, out);
            if (!error.empty()) return fail(error);
            continue;
        }
        unsigned start = 8, size = payload;
        if (format == Format::dts_hd) {
            if (payload < 12) return fail("short DTS-HD wrapper");
            size = word(wire, 18);
            if (size > payload - 12) return fail("invalid DTS-HD wrapper length");
            start += 12;
        }
        au.resize(size);
        for (unsigned i = 0; i < size; ++i) au[i] = wire[start + (i ^ 1u)];
        if (format == Format::dts_hd && !out.periods) {
            // Pc is a period in two-word frames. Infer the fixed lane
            // count from the first coded interval and keep it across AUs.
            const auto first = inspect_dts_access_unit(au, true);
            if (first.status != DtsProbeStatus::frame_ready) return fail(first.error);
            const auto ticks = first.has_core() ? first.core.samples : first.hd.duration_samples;
            if (period == ticks * 4 * 4) hd = DtsHdBurstPacker(DtsHdBurstPacker::Carrier::two_channel);
        }
        const auto packed = format == Format::dts_hd ? hd.push(au) :
                            format == Format::dts_core ? pack_iec61937_dts_core(au) : pack_iec61937_ac3(au);
        if (!packed.error.empty()) return fail(packed.error);
        const auto& burst = packed.burst;
        if (pc != burst.pc || pd != burst.pd) return fail("IEC preamble disagrees with payload");
        if (wire != burst.bytes) return fail("IEC payload or padding mismatch");
        if (out.periods && out.rate_hz != burst.carrier_rate_hz) return fail("carrier rate changed");
        if (blocks && blocks != packed.blocks_per_syncframe) return fail("E-AC-3 block count changed");
        blocks = packed.blocks_per_syncframe;
        if (!out.periods) {
            out.source_rate_hz = packed.source_rate_hz;
            out.source_channels = packed.source_channels;
        } else {
            if (packed.source_rate_hz != out.source_rate_hz) out.source_rate_hz = 0;
            if (packed.source_channels != out.source_channels) out.source_channels = 0;
        }
        out.accept(burst);
        ++out.access_units;
    }
    if (uhd) {
        const auto error = uhd->finish();
        if (!error.empty()) return fail(error);
    }
    if (mat) {
        const auto error = mat->finish(out);
        if (!error.empty()) return fail(error);
    }
    return out.periods ? out : fail("empty IEC input");
}

} // namespace ooa::iec
