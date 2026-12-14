// SPDX-License-Identifier: Apache-2.0
#include <ooa/transport.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);     \
            exit(EXIT_FAILURE);                                                 \
        }                                                                       \
    } while (0)

static ooa_transport_api_v1 api;

static unsigned word(const uint8_t* p) {
    return p[0] | ((unsigned)p[1] << 8);
}

static void carrier(const ooa_transport_burst* b, unsigned rate, unsigned channels,
                    unsigned frames, unsigned pc, unsigned pd) {
    CHECK(b->carrier_rate_hz == rate && b->carrier_channels == channels && b->carrier_frames == frames);
    CHECK(b->bytes && b->byte_count == 2 * channels * frames);
    CHECK(word(b->bytes) == 0xf872 && word(b->bytes + 2) == 0x4e1f);
    CHECK(b->pc == pc && word(b->bytes + 4) == pc);
    CHECK(b->pd == pd && word(b->bytes + 6) == pd);
}

static void payload(const ooa_transport_burst* b, unsigned offset, const uint8_t* input, unsigned length) {
    CHECK(offset + length <= b->byte_count);
    for (unsigned i = 0; i < length; ++i) CHECK(b->bytes[offset + (i ^ 1u)] == input[i]);
}

static void ac3(const char* path, int enhanced) {
    uint8_t au[4096];
    FILE* file = fopen(path, "rb");
    CHECK(file);
    uint32_t size = (uint32_t)fread(au, 1, sizeof(au), file);
    CHECK(size > 1 && feof(file) && !ferror(file) && fclose(file) == 0);
    ooa_transport* handle;
    ooa_transport_result result;
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, au, size, &result) == OOA_TRANSPORT_OK);
    CHECK(result.burst_count == 1 && !result.error);
    const ooa_transport_burst* b = &result.bursts[0];
    if (enhanced) carrier(b, 192000, 2, 6144, 21, size);
    else carrier(b, 48000, 2, 1536, 1, size * 8);
    payload(b, 8, au, size);
    for (unsigned i = 8 + size; i < b->byte_count; ++i) CHECK(b->bytes[i] == 0);

    CHECK(api.push(handle, au, size - 1, &result) == OOA_TRANSPORT_REJECTED);
    CHECK(!result.burst_count && !result.bursts[0].bytes && result.error && result.error_offset == size);
    CHECK(api.push(handle, au, size, &result) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, au, size, &result) == OOA_TRANSPORT_OK && result.burst_count == 1);
    CHECK(api.finish(handle, &result) == OOA_TRANSPORT_OK && !result.burst_count);
    api.destroy(handle);
}

static void eac3_stream(void) {
    /* Same 48 kHz mono programme, six blocks as one frame or as two
       three-block frames with convsync on the first frame. */
    uint8_t single[64] = {0x0b, 0x77, 0, 0x1f, 0x32, 0x80};
    uint8_t pair[128] = {0x0b, 0x77, 0, 0x1f, 0x22, 0x80, 0x04};
    memcpy(pair + 64, pair, 6);
    ooa_transport* handle;
    ooa_transport_result r;
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, single, sizeof(single), &r) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_REJECTED);
    CHECK(!r.burst_count && r.error && r.error_offset == sizeof(single));
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_OK);
    pair[4] = pair[68] = 0x62; /* 44.1 kHz */
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_REJECTED);
    CHECK(!r.burst_count && r.error && r.error_offset == 2 * sizeof(pair));
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_OK && r.burst_count == 1);
    carrier(&r.bursts[0], 176400, 2, 6144, 21, sizeof(pair));
    api.destroy(handle);
}

static void dts(void) {
    /* Synthetic 512-sample core and 64-byte ExSS 0 from dts_hd_burst_tests.cpp. */
    uint8_t au[1024 + 64] = {0x7f, 0xfe, 0x80, 0x01, 0xfc, 0x3c, 0x3f, 0xf0, 0xb5, 0xe0, 1, 0x38, 0, 3};
    const uint8_t exss[] = {
        0x64, 0x58, 0x20, 0x25, 0, 3, 0x60, 7, 0xf8, 0, 0x80, 0x80, 8, 0xc1,
        0x40, 0x5f, 0, 0x70, 0x80, 0x10, 8, 1, 0x18, 0, 0, 0, 0xe0, 0x2f};
    memcpy(au + 1024, exss, sizeof(exss));
    ooa_transport *core, *hd;
    ooa_transport_result first, second;
    CHECK(api.create(OOA_TRANSPORT_DTS_CORE, &core) == OOA_TRANSPORT_OK);
    CHECK(api.create(OOA_TRANSPORT_DTS_HD, &hd) == OOA_TRANSPORT_OK);
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_OK && first.burst_count == 1);
    CHECK(api.push(hd, au, sizeof(au), &second) == OOA_TRANSPORT_OK && second.burst_count == 1);
    carrier(&first.bursts[0], 48000, 2, 512, 11, 8192);
    payload(&first.bursts[0], 8, au, 1024);
    carrier(&second.bursts[0], 192000, 8, 2048, 0x0411, 0x0458);
    payload(&second.bursts[0], 20, au, sizeof(au));
    CHECK(api.push(hd, au, 1024, &second) == OOA_TRANSPORT_REJECTED);
    CHECK(second.error && second.error_offset == sizeof(au) + 1024 && !second.burst_count);
    au[8] = 0xa1; /* 44.1 kHz core */
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_REJECTED && first.error_offset == 1024);
    CHECK(api.reset(core) == OOA_TRANSPORT_OK);
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_OK && first.burst_count == 1);
    carrier(&first.bursts[0], 44100, 2, 512, 11, 8192);
    api.destroy(core);
    api.destroy(hd);
}

static void mat(void) {
    /* truehd_mat_tests.cpp: a major sync and a late AU spanning two periods. */
    const uint8_t major[] = {
        0x80, 0x1b, 0xff, 0xd8, 0xf8, 0x72, 0x6f, 0xba, 0, 7, 0x80, 0x0f, 0xb7, 0x52, 0, 0,
        0, 0, 0x8c, 0x7f, 0x10, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0x4c, 0xa0, 0x20, 0x0a,
        0xf1, 0xea, 0, 0, 1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0xd2, 0x80, 0xf3, 0xd8};
    uint8_t late[300] = {0xb0, 0x96, 7, 0x57, 0x40, 0x93};
    for (unsigned i = 6; i < sizeof(late); ++i) late[i] = (uint8_t)(i + 1879);
    ooa_transport* handle;
    ooa_transport_result r;
    CHECK(api.create(OOA_TRANSPORT_TRUEHD_MAT, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK && !r.burst_count);
    CHECK(api.push(handle, late, 0, &r) == OOA_TRANSPORT_INVALID_ARGUMENT);
    CHECK(api.push(handle, late, sizeof(late), &r) == OOA_TRANSPORT_OK && r.burst_count == 2);
    for (unsigned i = 0; i < 2; ++i) carrier(&r.bursts[i], 192000, 8, 3840, 0x16, 61424);
    payload(&r.bursts[0], 28, major, sizeof(major));
    payload(&r.bursts[1], 61384, late, 32);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && r.burst_count == 1);
    carrier(&r.bursts[0], 192000, 8, 3840, 0x16, 61424);
    payload(&r.bursts[0], 28, late + 32, sizeof(late) - 32);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && !r.burst_count && !r.bursts[0].bytes);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK && !r.burst_count);
    CHECK(api.push(handle, late, sizeof(late) - 1, &r) == OOA_TRANSPORT_REJECTED);
    CHECK(r.error && r.error_offset == sizeof(major) && !r.burst_count);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_INVALID_STATE && !r.burst_count);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK && !r.burst_count);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && r.burst_count == 1);
    payload(&r.bursts[0], 28, major, sizeof(major));
    api.destroy(handle);
}

int main(int argc, char** argv) {
    CHECK(argc == 3);
    CHECK(ooa_transport_get_api(2, 0, sizeof(api), &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 1, sizeof(api), &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 0, sizeof(api) - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, OOA_TRANSPORT_ABI_MINOR,
                                sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == sizeof(api) && api.abi_major == 1 && api.abi_minor == 0);
    ooa_transport* invalid;
    CHECK(api.create(0, &invalid) == OOA_TRANSPORT_INVALID_ARGUMENT && !invalid);
    ac3(argv[1], 0);
    ac3(argv[2], 1);
    eac3_stream();
    dts();
    mat();
    return 0;
}
