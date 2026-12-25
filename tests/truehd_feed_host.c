// SPDX-License-Identifier: Apache-2.0
// Host-side bytes, timeline and decoded source columns for the same four AUs.
#include <ooa/ooa.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INIT(T) {.struct_size = sizeof(T)}
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
static ooa_api_v1 api;

static uint32_t load(const char* path, uint8_t* buffer, size_t capacity) {
    FILE* file = fopen(path, "rb");
    CHECK(file);
    size_t n = fread(buffer, 1, capacity, file);
    CHECK(n && n < capacity && feof(file) && !ferror(file));
    CHECK(fclose(file) == 0);
    return (uint32_t)n;
}

int main(void) {
    CHECK(ooa_get_api(1, 104, sizeof(api), &api) == OOA_OK && api.written_size == sizeof(api));
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_TRUEHD_SEGMENTS};
    ooa_capability_info cap = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
    ooa_truehd_feed* feed = NULL;
    ooa_truehd_feed_config cfg = {.struct_size = sizeof(cfg), .window = 1};
    CHECK(api.truehd_feed_create(&cfg, &feed) == OOA_OK);
    CHECK(api.truehd_feed_schedule(feed, 1, 0) == OOA_INVALID_STATE);
    uint8_t bytes[32768], raw[32768];
    uint32_t n = load("init.mp4", bytes, sizeof(bytes));
    ooa_truehd_feed_format format = INIT(ooa_truehd_feed_format);
    CHECK(api.truehd_feed_initialize(feed, bytes, n, 0, &format) == OOA_OK);
    CHECK(format.track_id == 1 && format.timescale == 10000 && format.sample_rate == 48000 && format.frames_per_au == 40);

    const uint64_t key = UINT64_C(0x100000007);
    CHECK(api.truehd_feed_schedule(feed, key, 0) == OOA_OK);
    CHECK(api.truehd_feed_schedule(feed, 0, 0) == OOA_OK);
    CHECK(api.truehd_feed_finish(feed) == OOA_OK);
    ooa_truehd_feed_request r = INIT(ooa_truehd_feed_request);
    r.struct_size = offsetof(ooa_truehd_feed_request, segment);
    CHECK(api.truehd_feed_next_request(feed, &r) == OOA_ABI_MISMATCH);
    r.struct_size = sizeof(r);
    CHECK(api.truehd_feed_next_request(feed, &r) == OOA_OK && r.segment == key && r.attempt == 1);
    const uint64_t old = r.ticket;
    CHECK(api.truehd_feed_cancel(feed, old) == OOA_OK);
    CHECK(api.truehd_feed_next_request(feed, &r) == OOA_OK && r.ticket != old && r.attempt == 1);
    n = load("first.m4s", bytes, sizeof(bytes));
    CHECK(api.truehd_feed_deliver(feed, old, bytes, n, OOA_TRUEHD_WHOLE_SEGMENT) == OOA_OK);
    ooa_truehd_feed_info info = INIT(ooa_truehd_feed_info);
    CHECK(api.truehd_feed_info(feed, &info) == OOA_OK && info.disposition == OOA_TRUEHD_FEED_STALE);
    CHECK(api.truehd_feed_deliver(feed, r.ticket, bytes, n, OOA_TRUEHD_WHOLE_SEGMENT) == OOA_OK);
    CHECK(api.truehd_feed_next_request(feed, &r) == OOA_NEED_INPUT);
    ooa_truehd_feed_unit unit = INIT(ooa_truehd_feed_unit);
    CHECK(api.truehd_feed_next_unit(feed, &unit) == OOA_NEED_INPUT);
    CHECK(api.truehd_feed_next_request(feed, &r) == OOA_OK && r.segment == 0);
    CHECK(api.truehd_feed_fail(feed, r.ticket) == OOA_OK);
    CHECK(api.truehd_feed_info(feed, &info) == OOA_OK && info.attempts_left == 2);
    CHECK(api.truehd_feed_next_request(feed, &r) == OOA_OK && r.attempt == 2);
    n = load("second.m4s", bytes, sizeof(bytes));
    for (uint32_t pos = 0; pos < n; ++pos) {
        uint32_t mode = pos + 1 == n ? OOA_TRUEHD_LAST_CHUNK : OOA_TRUEHD_MORE_CHUNKS;
        CHECK(api.truehd_feed_deliver(feed, r.ticket, bytes + pos, 1, mode) == OOA_OK);
        bytes[pos] = 0;
    }
    n = load("reference.thd", raw, sizeof(raw));
    ooa_truehd_reader* reader = NULL;
    ooa_truehd_config decoder = {.struct_size = sizeof(decoder), .presentation = OOA_TRUEHD_FOURTH};
    CHECK(api.truehd_create(&decoder, &reader) == OOA_OK);
    unit.struct_size = offsetof(ooa_truehd_feed_unit, major_sync);
    CHECK(api.truehd_feed_next_unit(feed, &unit) == OOA_ABI_MISMATCH);
    unit.struct_size = sizeof(unit);
    uint32_t at = 0;
    for (int i = 0; i < 4; ++i) {
        CHECK(api.truehd_feed_next_unit(feed, &unit) == OOA_OK);
        CHECK(unit.segment == (i == 0 ? key : 0) && unit.stretch == 0);
        CHECK(unit.stretch_start == (i == 0) && unit.major_sync == (i == 0));
        CHECK(unit.decode_time == (uint64_t)i * 40 * 10000 / 48000);
        CHECK(unit.decode_time + unit.duration == (uint64_t)(i + 1) * 40 * 10000 / 48000);
        CHECK(unit.byte_count <= n - at && memcmp(raw + at, unit.bytes, unit.byte_count) == 0);
        at += unit.byte_count;
        uint32_t used;
        ooa_truehd_block b = INIT(ooa_truehd_block);
        CHECK(api.truehd_push(reader, unit.bytes, unit.byte_count, &used, &b) == OOA_OK);
        CHECK(used == unit.byte_count && b.frames == 40 && b.channels == 3);
        for (unsigned f = 0; f < b.frames; ++f) {
            CHECK(b.planes[0][f] == (16 + i) / 512.0f);
            CHECK(b.planes[1][f] == (-32 - i) / 512.0f);
            CHECK(b.planes[2][f] == (16 + i) / 512.0f);
        }
    }
    CHECK(at == n && api.truehd_feed_next_unit(feed, &unit) == OOA_END);
    ooa_truehd_block tail = INIT(ooa_truehd_block);
    CHECK(api.truehd_finish(reader, &tail) == OOA_END);
    api.truehd_destroy(reader);
    api.truehd_feed_destroy(feed);
    return 0;
}
