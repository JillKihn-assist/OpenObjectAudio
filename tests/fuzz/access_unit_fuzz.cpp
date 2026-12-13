// SPDX-License-Identifier: Apache-2.0
// AC-3/E-AC-3 framing and access-unit inspection. The input is a byte stream
// after one leading byte that sets the chunk sizes for the incremental framer.
// The strict reader over the whole stream and the incremental framer fed in
// chunks must deliver the same syncframes and stop at the same place.
#include "fuzz_support.hpp"

#include <ooa/eac3_access_unit.hpp>
#include <ooa/eac3_stream_framer.hpp>

#include <algorithm>
#include <cstring>
#include <vector>

namespace {
using namespace ooa;

struct Frame {
    std::size_t offset{};
    std::size_t size{};
    Eac3SyncframeHeader header{};
};

bool same(const Eac3SyncframeHeader& a, const Eac3SyncframeHeader& b) {
    return a.stream_type == b.stream_type && a.byte_order == b.byte_order && a.substream_id == b.substream_id &&
           a.bitstream_id == b.bitstream_id && a.audio_coding_mode == b.audio_coding_mode && a.lfe_on == b.lfe_on &&
           a.audio_blocks == b.audio_blocks && a.frame_bytes == b.frame_bytes &&
           a.sample_rate_hz == b.sample_rate_hz;
}

void check_header(const Eac3SyncframeHeader& h) {
    OOA_FUZZ_CHECK(h.frame_bytes >= 6 && h.frame_bytes <= 4096);
    OOA_FUZZ_CHECK(h.audio_blocks == 1 || h.audio_blocks == 2 || h.audio_blocks == 3 || h.audio_blocks == 6);
    OOA_FUZZ_CHECK(h.substream_id < 8);
    OOA_FUZZ_CHECK(h.sample_rate_hz != 0);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0)
        return 0;
    const std::size_t chunk = 1 + data[0] % 97;
    const std::span<const std::uint8_t> stream(data + 1, size - 1);

    // Strict framing over the whole stream.
    std::vector<Frame> strict;
    Eac3SyncframeReader reader(stream);
    Eac3Error strict_end = Eac3Error::none;
    std::size_t strict_offset = 0;
    for (;;) {
        const auto r = reader.next();
        if (r.error != Eac3Error::none) {
            strict_end = r.error;
            strict_offset = r.byte_offset;
            OOA_FUZZ_CHECK(reader.position() == r.byte_offset);
            break;
        }
        check_header(r.frame.header);
        OOA_FUZZ_CHECK(r.frame.bytes.data() == stream.data() + r.byte_offset);
        OOA_FUZZ_CHECK(r.frame.bytes.size() == r.frame.header.frame_bytes);
        OOA_FUZZ_CHECK(r.byte_offset + r.frame.bytes.size() <= stream.size());
        strict.push_back({r.byte_offset, r.frame.bytes.size(), r.frame.header});
    }

    // The same stream through the incremental framer in chunks.
    Eac3StreamFramer framer;
    std::vector<Frame> incremental;
    std::size_t fed = 0;
    Eac3Error incremental_end = Eac3Error::none;
    std::size_t incremental_offset = 0;
    bool failed = false;
    while (!failed) {
        const auto piece = stream.subspan(fed, std::min(chunk, stream.size() - fed));
        std::size_t used = 0;
        while (!failed) {
            const auto r = framer.push(piece.subspan(used));
            OOA_FUZZ_CHECK(r.consumed_bytes <= piece.size() - used);
            used += r.consumed_bytes;
            if (r.status == Eac3FramingStatus::frame_ready) {
                check_header(r.frame.header);
                OOA_FUZZ_CHECK(r.frame.bytes.size() == r.frame.header.frame_bytes);
                OOA_FUZZ_CHECK(r.byte_offset + r.frame.bytes.size() == fed + used);
                OOA_FUZZ_CHECK(std::memcmp(r.frame.bytes.data(), stream.data() + r.byte_offset,
                                           r.frame.bytes.size()) == 0);
                incremental.push_back({static_cast<std::size_t>(r.byte_offset), r.frame.bytes.size(),
                                       r.frame.header});
                continue;
            }
            if (r.status == Eac3FramingStatus::error) {
                failed = true;
                incremental_end = r.error;
                incremental_offset = static_cast<std::size_t>(r.byte_offset);
                // A failed framer keeps failing.
                const auto again = framer.push(piece.subspan(used));
                OOA_FUZZ_CHECK(again.status == Eac3FramingStatus::error && again.consumed_bytes == 0);
                break;
            }
            OOA_FUZZ_CHECK(r.status == Eac3FramingStatus::need_input);
            OOA_FUZZ_CHECK(used == piece.size());
            break;
        }
        fed += piece.size();
        if (fed == stream.size() && !failed) {
            const auto end = framer.finish();
            if (end.status == Eac3FramingStatus::end) {
                incremental_end = Eac3Error::end_of_input;
                incremental_offset = static_cast<std::size_t>(end.byte_offset);
            } else {
                OOA_FUZZ_CHECK(end.status == Eac3FramingStatus::error);
                incremental_end = end.error;
                incremental_offset = static_cast<std::size_t>(end.byte_offset);
            }
            OOA_FUZZ_CHECK(framer.push(stream).status != Eac3FramingStatus::frame_ready);
            break;
        }
    }

    OOA_FUZZ_CHECK(incremental.size() == strict.size());
    for (std::size_t i = 0; i < strict.size(); ++i) {
        OOA_FUZZ_CHECK(incremental[i].offset == strict[i].offset && incremental[i].size == strict[i].size);
        OOA_FUZZ_CHECK(same(incremental[i].header, strict[i].header));
    }
    OOA_FUZZ_CHECK(incremental_end == strict_end && incremental_offset == strict_offset);

    // The whole stream as one ISO BMFF sample.
    const auto unit = inspect_eac3_access_unit(stream);
    if (unit.error == Eac3Error::none) {
        const auto& info = unit.info;
        OOA_FUZZ_CHECK(strict_end == Eac3Error::end_of_input);
        OOA_FUZZ_CHECK(info.syncframe_count == strict.size());
        OOA_FUZZ_CHECK(info.independent_substreams >= 1 && info.independent_substreams <= 8);
        // Each group starts at independent substream 0, and the groups' block
        // counts add up to one 1536-sample unit; they need not all be equal.
        unsigned groups = 0;
        unsigned blocks = 0;
        for (const auto& frame : strict) {
            OOA_FUZZ_CHECK(frame.header.audio_blocks == 1 || frame.header.audio_blocks == 2 ||
                           frame.header.audio_blocks == 3 || frame.header.audio_blocks == 6);
            if (frame.header.stream_type != Eac3StreamType::dependent && frame.header.substream_id == 0) {
                ++groups;
                blocks += frame.header.audio_blocks;
            }
        }
        OOA_FUZZ_CHECK(info.time_groups == groups && groups >= 1 && groups <= 6);
        OOA_FUZZ_CHECK(blocks == 6);
        OOA_FUZZ_CHECK(stream.size() <= eac3_max_access_unit_bytes);
        unsigned dependents = 0;
        for (unsigned i = 0; i < info.independent_substreams; ++i)
            dependents += info.programmes[i].dependent_substreams;
        OOA_FUZZ_CHECK(dependents == info.dependent_substreams);
        OOA_FUZZ_CHECK(info.syncframe_count ==
                       static_cast<std::size_t>(info.time_groups) *
                           (info.independent_substreams + info.dependent_substreams));
    } else {
        OOA_FUZZ_CHECK(unit.byte_offset <= stream.size());
    }
    return 0;
}
