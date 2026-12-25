// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include <ooa/truehd_segments.hpp>

struct ooa_truehd_feed {
    explicit ooa_truehd_feed(ooa::TruehdSegmentFeed::Limits limits) : source(limits) {}
    ooa::TruehdSegmentFeed source;
    ooa::TruehdFeedResult last;
    ooa_status status{};
};

namespace host {
namespace {
ooa_status describe(ooa_truehd_feed& feed, ooa::TruehdFeedResult result) {
    feed.last = std::move(result);
    using enum ooa::TruehdFeedStatus;
    switch (feed.last.status) {
    case ok:
    case duplicate:
    case stale: return OOA_OK;
    case invalid_call: return OOA_INVALID_STATE;
    case invalid_data: return OOA_CORRUPT;
    case unsupported: return OOA_UNSUPPORTED;
    case fetch_failed: return OOA_IO_ERROR;
    }
    return OOA_DEPENDENCY_ERROR;
}

template<class F>
ooa_status operation(ooa_truehd_feed* feed, F call) noexcept {
    if (!feed) return OOA_INVALID_ARGUMENT;
    feed->last = {};
    feed->status = guarded([&] { return call(feed->source); });
    return feed->status;
}

ooa_status waiting(ooa_truehd_feed& feed) {
    if (const auto& failure = feed.source.error()) return describe(feed, *failure);
    return feed.source.finished() ? OOA_END : OOA_NEED_INPUT;
}
} // namespace

ooa_status OOA_CALL truehd_feed_create(const ooa_truehd_feed_config* config, ooa_truehd_feed** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa::TruehdSegmentFeed::Limits limits;
    if (config) {
        ooa_truehd_feed_config c{};
        if (auto status = input(config, c, sizeof(c.struct_size)); status != OOA_OK) return status;
        if (c.window) limits.window = c.window;
        if (c.max_attempts) limits.max_attempts = c.max_attempts;
        if (c.max_segment_bytes) limits.max_segment_bytes = c.max_segment_bytes;
    }
    return guarded([&] {
        *out = new ooa_truehd_feed(limits);
        return OOA_OK;
    });
}

void OOA_CALL truehd_feed_destroy(ooa_truehd_feed* feed) noexcept { delete feed; }

ooa_status OOA_CALL truehd_feed_initialize(ooa_truehd_feed* feed, const uint8_t* bytes, uint32_t size,
                                         uint32_t track_id, ooa_truehd_feed_format* out) noexcept {
    return operation(feed, [&](auto& source) -> ooa_status {
        if (!out || (!bytes && size)) return OOA_INVALID_ARGUMENT;
        if (out->struct_size < OOA_END_FIELD(ooa_truehd_feed_format, frames_per_au)) return OOA_ABI_MISMATCH;
        const auto status = describe(*feed, source.initialize({bytes, size}, track_id));
        if (status != OOA_OK) return status;
        const auto& format = *source.format();
        return output(out, ooa_truehd_feed_format{0, 0, 0, format.track_id, format.timescale,
                                                  format.sample_rate, format.frames_per_au});
    });
}

ooa_status OOA_CALL truehd_feed_schedule(ooa_truehd_feed* feed, uint64_t segment, uint32_t discontinuity) noexcept {
    return operation(feed, [&](auto& source) -> ooa_status {
        if (discontinuity > 1) return OOA_INVALID_ARGUMENT;
        return describe(*feed, source.schedule(segment, discontinuity != 0));
    });
}

ooa_status OOA_CALL truehd_feed_finish(ooa_truehd_feed* feed) noexcept {
    return operation(feed, [](auto& source) {
        if (!source.format()) return OOA_INVALID_STATE;
        source.end_of_stream();
        return OOA_OK;
    });
}

ooa_status OOA_CALL truehd_feed_next_request(ooa_truehd_feed* feed, ooa_truehd_feed_request* out) noexcept {
    return operation(feed, [&](auto& source) -> ooa_status {
        if (!out) return OOA_INVALID_ARGUMENT;
        if (out->struct_size < OOA_END_FIELD(ooa_truehd_feed_request, segment)) return OOA_ABI_MISMATCH;
        if (!source.format()) return OOA_INVALID_STATE;
        const auto request = source.next_request();
        if (!request) return waiting(*feed);
        return output(out, ooa_truehd_feed_request{0, 0, 0, request->attempt, request->ticket, request->segment});
    });
}

ooa_status OOA_CALL truehd_feed_deliver(ooa_truehd_feed* feed, uint64_t ticket, const uint8_t* bytes,
                                       uint32_t size, uint32_t mode) noexcept {
    return operation(feed, [&](auto& source) -> ooa_status {
        if ((!bytes && size) || mode > OOA_TRUEHD_LAST_CHUNK) return OOA_INVALID_ARGUMENT;
        const std::span<const uint8_t> data{bytes, size};
        if (mode == OOA_TRUEHD_WHOLE_SEGMENT) return describe(*feed, source.deliver(ticket, data));
        return describe(*feed, source.deliver_chunk(ticket, data, mode == OOA_TRUEHD_LAST_CHUNK));
    });
}

ooa_status OOA_CALL truehd_feed_fail(ooa_truehd_feed* feed, uint64_t ticket) noexcept {
    return operation(feed, [&](auto& source) { return describe(*feed, source.fail(ticket)); });
}

ooa_status OOA_CALL truehd_feed_cancel(ooa_truehd_feed* feed, uint64_t ticket) noexcept {
    return operation(feed, [&](auto& source) { return describe(*feed, source.cancel(ticket)); });
}

ooa_status OOA_CALL truehd_feed_drop_from(ooa_truehd_feed* feed, uint64_t segment) noexcept {
    return operation(feed, [&](auto& source) { return describe(*feed, source.drop_from(segment)); });
}

ooa_status OOA_CALL truehd_feed_next_unit(ooa_truehd_feed* feed, ooa_truehd_feed_unit* out) noexcept {
    return operation(feed, [&](auto& source) -> ooa_status {
        if (!out) return OOA_INVALID_ARGUMENT;
        if (out->struct_size < OOA_END_FIELD(ooa_truehd_feed_unit, major_sync)) return OOA_ABI_MISMATCH;
        if (!source.format()) return OOA_INVALID_STATE;
        const auto unit = source.next_unit();
        if (!unit) return waiting(*feed);
        return output(out, ooa_truehd_feed_unit{
            0, 0, 0, static_cast<uint32_t>(unit->bytes.size()), unit->bytes.data(), unit->segment,
            unit->segment_offset, unit->decode_time, unit->stretch, unit->duration, unit->stretch_start, unit->major_sync});
    });
}

ooa_status OOA_CALL truehd_feed_info(const ooa_truehd_feed* feed, ooa_truehd_feed_info* out) noexcept {
    if (!feed) return OOA_INVALID_ARGUMENT;
    const auto& last = feed->last;
    uint32_t disposition = OOA_TRUEHD_FEED_NORMAL;
    if (last.status == ooa::TruehdFeedStatus::stale) disposition = OOA_TRUEHD_FEED_STALE;
    if (last.status == ooa::TruehdFeedStatus::duplicate) disposition = OOA_TRUEHD_FEED_DUPLICATE;
    return output(out, ooa_truehd_feed_info{0, 0, 0, feed->status, disposition, last.attempts_left, last.segment,
                                            last.byte_offset, feed->source.duplicate_fragments(), last.message.c_str()});
}
} // namespace host
