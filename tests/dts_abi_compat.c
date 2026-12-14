// SPDX-License-Identifier: Apache-2.0
// Build against the 43a39c8 header. truehd_c_api.py supplies mixed.thd.
#include <ooa/ooa.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

_Static_assert(OOA_ABI_MAJOR == 1 && OOA_ABI_MINOR == 7, "compile this host with the frozen ABI 1.7 header");

static ooa_api_v1 negotiate(void) {
    ooa_api_v1 api = {0};
    // A partial pointer on either side of the boundary must remain untouched.
    // Use the exact 1.7 capacity for the subsequent decode.
    const size_t sizes[] = {sizeof(api) - 1, sizeof(api) + sizeof(api.truehd_create) - 1, sizeof(api)};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        unsigned char bytes[2 * sizeof(api)];
        const size_t end = sizes[i] < sizeof(api) ? offsetof(ooa_api_v1, truehd_diagnostic) : sizeof(api);
        memset(bytes, 0xa5, sizeof(bytes));
        CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, (uint32_t)sizes[i], bytes) == OOA_OK);
        memcpy(&api, bytes, end);
        CHECK(api.abi_major == OOA_ABI_MAJOR && api.abi_minor >= 8);
        CHECK(api.struct_size == sizes[i] && api.written_size == end && api.required_size > sizeof(api));
        for (size_t j = end; j < sizeof(bytes); ++j) CHECK(bytes[j] == 0xa5);
    }
    return api;
}

int main(void) {
    const ooa_api_v1 api = negotiate();
    uint8_t data[8192];
    FILE* file = fopen("mixed.thd", "rb");
    CHECK(file);
    const uint32_t size = (uint32_t)fread(data, 1, sizeof(data), file);
    CHECK(size > 1 && feof(file) && fclose(file) == 0);

    const ooa_truehd_config config = {.struct_size = sizeof(config), .presentation = OOA_TRUEHD_FOURTH, .epoch = 9};
    ooa_truehd_reader* reader = NULL;
    CHECK(api.truehd_create(&config, &reader) == OOA_OK && reader);
    ooa_truehd_block block = {.struct_size = sizeof(block)};
    uint32_t used;
    CHECK(api.truehd_push(reader, data, size - 1, &used, &block) == OOA_NEED_INPUT && used == size - 1);
    ooa_truehd_reader* copy = NULL;
    CHECK(api.truehd_clone(reader, 10, &copy) == OOA_OK && copy);
    CHECK(api.truehd_finish(reader, &block) == OOA_TRUNCATED);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.truehd_diagnostic(reader, &d) == OOA_OK && d.status == OOA_TRUNCATED && d.epoch == config.epoch);
    CHECK(d.stage == OOA_STAGE_FRAMING && d.byte_known && d.source_byte_offset == 0);
    CHECK(api.truehd_reset(reader, 11) == OOA_OK);
    CHECK(api.truehd_diagnostic(reader, &d) == OOA_OK && d.status == OOA_OK);
    api.truehd_destroy(reader);

    CHECK(api.truehd_push(copy, data + size - 1, 1, &used, &block) == OOA_OK && used == 1);
    CHECK(block.epoch == 10 && block.frames == 40 && block.channels == 14 && block.sample_rate == 48000);
    CHECK(block.slots && block.slots[0].bed_role == OOA_BED_CENTRE && block.planes[0][39] == 14 / 8388608.0f);
    CHECK(api.truehd_finish(copy, &block) == OOA_END);
    api.truehd_destroy(copy);
    return 0;
}
