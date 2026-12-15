// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "iec61937_internal.hpp"

#include <ooa/dts_access_unit.hpp>
#include <ooa/dts_hd_burst.hpp>
#include <ooa/truehd_mat.hpp>

#include <algorithm>
#include <deque>
#include <istream>
#include <optional>

namespace ooa::iec {

// A file produced by one transport handle. DTS periods can change length.
enum class Format { ac3, eac3, dts_core, dts_hd, truehd_mat };

struct Inspection {
    std::string_view error{};
    std::uint64_t periods{}, bytes{}; // Validated prefix, even on failure.
    Format format{};
    std::uint32_t rate_hz{};
    std::uint16_t channels{}, min_frames{}, max_frames{};
    std::uint32_t source_rate_hz{}; // Zero when extension or presentation selection is needed.
    std::uint32_t source_channels{}; // Zero for unknown or varying configurations.
    std::uint64_t access_units{};
    std::uint64_t carrier_frames() const noexcept { return channels ? bytes / (2 * channels) : 0; }

    bool permits_source_rate(std::uint32_t hz) const noexcept {
        if (source_rate_hz) return hz == source_rate_hz;
        if (format == Format::dts_core) return hz == rate_hz || hz == 2 * rate_hz;
        if (format == Format::dts_hd)
            return std::ranges::find(dts_hd_sample_rates, hz) != dts_hd_sample_rates.end() &&
                   (std::uint64_t{min_frames} * hz) % rate_hz == 0;
        return false;
    }

    void accept(const Iec61937Burst& burst) {
        if (!periods) {
            rate_hz = burst.carrier_rate_hz;
            channels = burst.carrier_channels;
            min_frames = burst.carrier_frames;
        }
        min_frames = std::min(min_frames, burst.carrier_frames);
        max_frames = std::max(max_frames, burst.carrier_frames);
        ++periods;
        bytes += burst.bytes.size();
    }
};

using Bytes = std::span<const std::uint8_t>;

inline unsigned word(Bytes data, std::size_t pos) {
    return data[pos] | (unsigned{data[pos + 1]} << 8);
}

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
            if ((pc & 0xff) != 0x11 || (pc >> 8) < 2 || (pc >> 8) > 5)
                return fail("unsupported DTS-HD period");
            format = Format::dts_hd;
            period = 2048u << (pc >> 8);
            break;
        case 22: format = Format::truehd_mat; period = detail::mat::period; break;
        default: return fail("unsupported IEC data type");
        }
        if ((out.periods || mat) && out.format != format) return fail("IEC format changed");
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
    if (mat) {
        const auto error = mat->finish(out);
        if (!error.empty()) return fail(error);
    }
    return out.periods ? out : fail("empty IEC input");
}

} // namespace ooa::iec
