// SPDX-License-Identifier: Apache-2.0
// TruehdSegmentFeed driven as a host would drive it. The input is records
// (fuzz_support.hpp). The first is the initialization segment. Each later
// record's first byte picks a call; bits 3-7 pick an outstanding ticket. The
// rest of the record is the segment for a delivery or the number to drop.
#include <ooa/truehd_segments.hpp>

#include "fuzz_support.hpp"

#include <deque>
#include <optional>

namespace {
using namespace ooa;

struct Checks {
    std::optional<std::uint64_t> stretch, next_time;

    void unit(const TruehdFeedUnit& unit) {
        OOA_FUZZ_CHECK(unit.bytes.size() >= 8 && unit.duration > 0);
        OOA_FUZZ_CHECK(2u * ((unsigned(unit.bytes[0]) << 8 | unit.bytes[1]) & 0xfffu) == unit.bytes.size());
        OOA_FUZZ_CHECK(!unit.stretch_start || unit.major_sync);
        if (stretch != unit.stretch) {
            // Stretches advance one at a time and always open at a restart.
            OOA_FUZZ_CHECK(unit.stretch_start);
            OOA_FUZZ_CHECK(!stretch || unit.stretch == *stretch + 1);
        } else if (!unit.stretch_start) {
            OOA_FUZZ_CHECK(next_time == unit.decode_time);
        }
        stretch = unit.stretch;
        next_time = unit.decode_time + unit.duration;
    }
};

void check(const TruehdFeedResult& result) {
    OOA_FUZZ_CHECK(result.status == TruehdFeedStatus::ok || !result.message.empty());
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    fuzz::Records records({data, size});
    std::span<const std::uint8_t> record;
    if (!records.next(record)) return 0;
    TruehdSegmentFeed::Limits limits;
    limits.window = 3;
    limits.max_attempts = 2;
    limits.max_segment_bytes = 1u << 16;
    TruehdSegmentFeed feed(limits);
    const auto init = feed.initialize(record);
    check(init);
    if (init.status != TruehdFeedStatus::ok) {
        OOA_FUZZ_CHECK(!feed.format());
        return 0;
    }
    OOA_FUZZ_CHECK(feed.format() && feed.format()->frames_per_au >= 40);

    std::uint64_t number = 0;
    for (int i = 0; i < 3; ++i) check(feed.schedule(number++));
    std::deque<std::uint64_t> tickets;
    Checks checks;
    const auto drain = [&] {
        while (const auto unit = feed.next_unit()) checks.unit(*unit);
        if (const auto& error = feed.error()) {
            OOA_FUZZ_CHECK(error->status != TruehdFeedStatus::ok && error->status != TruehdFeedStatus::duplicate &&
                           error->status != TruehdFeedStatus::stale);
            OOA_FUZZ_CHECK(!feed.next_request());
        }
    };
    while (records.next(record)) {
        while (const auto request = feed.next_request()) {
            OOA_FUZZ_CHECK(request->attempt >= 1 && request->attempt <= limits.max_attempts);
            tickets.push_back(request->ticket);
        }
        if (record.empty()) continue;
        const auto op = record[0];
        const auto body = record.subspan(1);
        const auto pick = [&]() -> std::uint64_t {
            if (tickets.empty()) return op >> 3; // Any number, usually stale.
            const auto at = (op >> 3) % tickets.size();
            const auto ticket = tickets[at];
            tickets.erase(tickets.begin() + static_cast<std::ptrdiff_t>(at));
            return ticket;
        };
        switch (op & 7) {
        case 0:
        case 1: check(feed.deliver(pick(), body)); break;
        case 2: check(feed.fail(pick())); break;
        case 3: check(feed.cancel(pick())); break;
        case 4: check(feed.deliver(op >> 3, body)); break;
        case 5: check(feed.drop_from(body.empty() ? 0 : body[0])); break;
        case 6: check(feed.schedule(number++, op & 8)); break;
        default: drain(); break;
        }
    }
    feed.end_of_stream();
    drain();
    return 0;
}
