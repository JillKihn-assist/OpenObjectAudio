// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>
#include "fixtures/adm_serial.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INIT(type) {.struct_size = sizeof(type)}
#define BINDING_SIZE_154 (offsetof(ooa_adm_binding_view, matrix_term_count) + sizeof(uint64_t))
#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        exit(1); \
    } \
} while (0)
#define STATUS(call, expected) do { \
    const ooa_status actual = (call); \
    if (actual != (expected)) { \
        fprintf(stderr, "line %d: %s returned %d, expected %d\n", __LINE__, #call, (int)actual, (int)(expected)); \
        exit(1); \
    } \
} while (0)

static ooa_api_v1 api;
static const uint64_t epoch = UINT64_C(4294967301);

typedef struct {
    uint8_t* bytes;
    size_t size;
    int fail;
    uint64_t failed_offset;
} source;

static source load(const char* directory, const char* name) {
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s", directory, name);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    FILE* file = fopen(path, "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    const long size = ftell(file);
    CHECK(size > 0 && fseek(file, 0, SEEK_SET) == 0);
    source data = {.bytes = malloc((size_t)size), .size = (size_t)size, .failed_offset = UINT64_MAX};
    CHECK(data.bytes && fread(data.bytes, 1, data.size, file) == data.size);
    CHECK(fclose(file) == 0);
    return data;
}

static ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    source* data = context;
    CHECK(data && size && offset <= data->size && size <= data->size - offset);
    if (data->fail) {
        data->failed_offset = offset;
        return OOA_IO_ERROR;
    }
    memcpy(dst, data->bytes + (size_t)offset, (size_t)size);
    return OOA_OK;
}

static float sample(int track, int index) {
    return track == 1 ? -(float)(index + 1) / 256.f : (index % 2 ? -1.f : 1.f) * (float)(index + 257) / 512.f;
}

static void check_scene(const ooa_frame* frame, const ooa_adm_metadata* metadata, int file,
                        uint64_t expected_epoch, int start, uint32_t count) {
    ooa_frame_info info = INIT(ooa_frame_info);
    STATUS(api.frame_info(frame, &info), OOA_OK);
    CHECK(info.epoch == expected_epoch && info.start_sample == start && info.sample_count == count);
    CHECK(info.sample_rate == 48000 && info.profile == OOA_SCENE_PROFILE && info.scene_bound);
    CHECK(info.signal_count == 2 && info.element_count == 2);
    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    CHECK(view.xml_carrier == (file ? OOA_ADM_XML_SXML : OOA_ADM_XML_SERIAL));
    CHECK(!view.transport_id && view.element_count == 2 && view.channels == (file ? 2u : 3u));
    CHECK(view.selected_programme && !strcmp(view.selected_programme, "APR_1001"));
    if (file) {
        CHECK(view.readable_frames == 144 && view.serial_documents == 3);
        CHECK(view.serial_document == (uint64_t)(start / 48 + 1));
    }

    /* Join by identity. The binding, scene and plane arrays may differ in order. */
    unsigned seen = 0;
    for (unsigned i = 0; i < 2; ++i) {
        ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
        STATUS(api.adm_binding(metadata, i, &binding), OOA_OK);
        CHECK(binding.written_size >= offsetof(ooa_adm_binding_view, transport_track) + sizeof(binding.transport_track));
        CHECK(binding.uid && binding.transport_id && binding.transport_track == 1);
        const int first = !strcmp(binding.uid, "ATU_00000001");
        CHECK(first || !strcmp(binding.uid, "ATU_00000002"));
        CHECK(!strcmp(binding.transport_id, first ? "TP_0001" : "TP_0002"));
        seen |= first ? 1u : 2u;
        const uint32_t global = file ? (first ? 1u : 2u) : (first ? 3u : 1u);
        CHECK(binding.physical_track_known && binding.physical_track == global);
        CHECK(file ? binding.chna_row_known && binding.chna_row == 0 : !binding.chna_row_known);
        ooa_element_view object = INIT(ooa_element_view);
        STATUS(api.frame_element(frame, 0, &object), OOA_OK);
        if (object.element_id != binding.element_id) STATUS(api.frame_element(frame, 1, &object), OOA_OK);
        CHECK(object.element_id == binding.element_id && object.kind == OOA_OBJECT);
        CHECK(object.signal_count == 1 && object.signal_ids[0] == binding.signal_id);
        ooa_signal_view signal = INIT(ooa_signal_view);
        STATUS(api.frame_signal(frame, 0, &signal), OOA_OK);
        if (signal.signal_id != binding.signal_id) STATUS(api.frame_signal(frame, 1, &signal), OOA_OK);
        CHECK(signal.signal_id == binding.signal_id && signal.sample_count == count && signal.sample_stride);
        for (uint32_t j = 0; j < count; ++j)
            CHECK(signal.samples[j * signal.sample_stride] == sample(first ? 1 : 2, start + (int)j));
    }
    CHECK(seen == 3);
}

static ooa_adm_metadata* file_snapshot(ooa_adm_reader* reader, uint64_t position, uint64_t document) {
    uint64_t sample_position = UINT64_MAX;
    STATUS(api.adm_reader_position(reader, &sample_position), OOA_OK);
    CHECK(sample_position == position);
    ooa_adm_metadata* metadata = NULL;
    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    CHECK(view.serial_document == document);
    return metadata;
}

static void check_file_errors(const ooa_adm_file_transport inputs[2]) {
    /* Both files carry local track 1. Fail the same header read at the same
       byte in each file, using the single input error as the common detail. */
    ooa_adm_reader* reader = NULL;
    ooa_adm_diagnostic single = INIT(ooa_adm_diagnostic);
    source* first = inputs[0].input.context;
    first->fail = 1;
    STATUS(api.adm_reader_open(&inputs[0].input, NULL, &reader, &single), OOA_IO_ERROR);
    CHECK(!reader && single.byte_known && single.message_bytes && single.message_bytes == strlen(single.message));
    first->fail = 0;
    for (size_t i = 0; i < 2; ++i) {
        source* failing = inputs[i].input.context;
        const char* id = inputs[i].transport_id;
        const size_t length = strlen(id);
        ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
        failing->failed_offset = UINT64_MAX;
        failing->fail = 1;
        STATUS(api.adm_reader_open_multi(inputs, 2, NULL, &reader, &diagnostic), OOA_IO_ERROR);
        failing->fail = 0;
        CHECK(!reader && diagnostic.byte_known && diagnostic.byte_offset == failing->failed_offset);
        CHECK(diagnostic.stage == single.stage && diagnostic.byte_offset == single.byte_offset);
        CHECK(diagnostic.message_bytes == length + 2 + single.message_bytes);
        CHECK(!strncmp(diagnostic.message, id, length) && !strncmp(diagnostic.message + length, ": ", 2));
        CHECK(!strcmp(diagnostic.message + length + 2, single.message));
    }

    /* Truncation applies to the combined message, including the transport ID. */
    char long_id[sizeof(single.message) + 1];
    memset(long_id, 'x', sizeof(long_id) - 1);
    long_id[sizeof(long_id) - 1] = 0;
    ooa_adm_file_transport named[] = {{long_id, inputs[0].input}, inputs[1]};
    ooa_adm_diagnostic truncated = INIT(ooa_adm_diagnostic);
    first->fail = 1;
    STATUS(api.adm_reader_open_multi(named, 2, NULL, &reader, &truncated), OOA_IO_ERROR);
    first->fail = 0;
    CHECK(!reader && truncated.message_bytes == strlen(long_id) + 2 + single.message_bytes);
    CHECK(!memcmp(truncated.message, long_id, sizeof(truncated.message) - 1));
    CHECK(truncated.message[sizeof(truncated.message) - 1] == 0);
}

static void check_files(const char* directory) {
    source first = load(directory, "main.wav"), second = load(directory, "second.wav");
    char id[] = "TP_0002";
    ooa_adm_file_transport inputs[] = {
        {"TP_0001", {.struct_size = sizeof(ooa_adm_input), .context = &first, .read_at = read_at, .byte_count = first.size}},
        {id, {.struct_size = sizeof(ooa_adm_input), .context = &second, .read_at = read_at, .byte_count = second.size}},
    };
    check_file_errors(inputs);
    ooa_adm_reader* reader = NULL;
    ooa_adm_config config = {.struct_size = sizeof(config), .epoch = epoch, .required_flags = OOA_ADM_SELECT_SXML};
    STATUS(api.adm_reader_open_multi(inputs, 1, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_ADM_SELECT_TRANSPORT;
    config.transport_id = id;
    STATUS(api.adm_reader_open_multi(inputs, 2, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.transport_id = NULL;
    config.required_flags = OOA_ADM_SELECT_SXML;
    inputs[1].input.struct_size = offsetof(ooa_adm_input, byte_count);
    STATUS(api.adm_reader_open_multi(inputs, 2, &config, &reader, NULL), OOA_ABI_MISMATCH);
    inputs[1].input.struct_size = sizeof(ooa_adm_input);
    STATUS(api.adm_reader_open_multi(inputs, 2, &config, &reader, NULL), OOA_OK);
    id[0] = '\0';
    memset(inputs, 0, sizeof(inputs));
    ooa_adm_metadata* original = file_snapshot(reader, 0, 1);
    ooa_adm_binding_view old = {.struct_size = offsetof(ooa_adm_binding_view, transport_id),
                                .transport_id = id, .transport_track = UINT32_MAX};
    STATUS(api.adm_binding(original, 0, &old), OOA_OK);
    const size_t binding_size = api.abi_minor >= 54 ? BINDING_SIZE_154 : offsetof(ooa_adm_binding_view, matrix_channel_id);
    CHECK(old.physical_track_known && old.written_size == old.struct_size && old.required_size >= binding_size);
    CHECK(old.transport_id == id && old.transport_track == UINT32_MAX);
    ooa_frame* held = NULL;
    STATUS(api.adm_reader_read(reader, 144, &held, NULL), OOA_OK);

    /* The second input fails just as the reader enters the next XML document. */
    second.failed_offset = UINT64_MAX;
    second.fail = 1;
    ooa_frame* frame = held;
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    STATUS(api.adm_reader_read(reader, 144, &frame, &diagnostic), OOA_IO_ERROR);
    CHECK(!frame && diagnostic.status == OOA_IO_ERROR && diagnostic.byte_known);
    CHECK(second.failed_offset != UINT64_MAX && diagnostic.byte_offset == second.failed_offset);
    CHECK(!strncmp(diagnostic.message, "TP_0002: ", sizeof("TP_0002: ") - 1));
    api.adm_metadata_release(file_snapshot(reader, 48, 1));
    second.fail = 0;
    STATUS(api.adm_reader_seek(reader, 48, epoch + 1, &diagnostic), OOA_OK);
    CHECK(!diagnostic.byte_known);
    api.adm_metadata_release(file_snapshot(reader, 48, 2));
    for (int start = 48; start < 144; start += 48) {
        STATUS(api.adm_reader_read(reader, 144, &frame, NULL), OOA_OK);
        ooa_adm_metadata* current = file_snapshot(reader, (uint64_t)start + 48, (uint64_t)(start / 48 + 1));
        check_scene(frame, current, 1, epoch + 1, start, 48);
        api.adm_metadata_release(current);
        api.frame_release(frame);
    }
    STATUS(api.adm_reader_read(reader, 1, &frame, NULL), OOA_END);
    CHECK(!frame);
    api.adm_reader_destroy(reader);
    free(first.bytes);
    free(second.bytes);
    check_scene(held, original, 1, epoch, 0, 48);
    api.adm_metadata_release(original);
    api.frame_release(held);
}

static uint32_t remaining(const ooa_adm_serial_reader* reader) {
    uint32_t value = UINT32_MAX;
    STATUS(api.adm_serial_remaining(reader, &value), OOA_OK);
    return value;
}

static void check_serial_config(ooa_adm_serial_config config) {
    ooa_adm_serial_reader* reader = NULL;
    config.channels = 3;
    config.struct_size = offsetof(ooa_adm_serial_config, transport_count);
    STATUS(api.adm_serial_create(&config, &reader, NULL), OOA_ABI_MISMATCH);
    config.struct_size = sizeof(config);
    config.required_flags = 0;
    STATUS(api.adm_serial_create(&config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_ADM_MULTI_TRANSPORT;
    config.transport_id = "TP_0001";
    STATUS(api.adm_serial_create(&config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.transport_id = NULL;
    config.channels = 2;
    STATUS(api.adm_serial_create(&config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.channels = 3;
    STATUS(api.adm_serial_create(&config, &reader, NULL), OOA_OK);
    api.adm_serial_destroy(reader);

    /* A 1.52 caller only exposes one interleaved input, even with a nonzero tail. */
    config.struct_size = offsetof(ooa_adm_serial_config, transports);
    config.required_flags = 0;
    config.channels = 2;
    config.transport_id = "TP_0002";
    STATUS(api.adm_serial_create(&config, &reader, NULL), OOA_OK);
    ooa_adm_serial_view view = INIT(ooa_adm_serial_view);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1, &view, NULL), OOA_OK);
    ooa_adm_metadata* metadata = NULL;
    ooa_adm_metadata_view snapshot = INIT(ooa_adm_metadata_view);
    ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
    binding.transport_id = config.transport_id;
    binding.transport_track = UINT32_MAX;
    STATUS(api.adm_serial_metadata(reader, &metadata), OOA_OK);
    STATUS(api.adm_metadata_info(metadata, &snapshot), OOA_OK);
    STATUS(api.adm_binding(metadata, 0, &binding), OOA_OK);
    const float pcm[] = {-.25f, .5f};
    const ooa_adm_transport_pcm blocks[] = {
        {"TP_0001", pcm, 0, epoch, 48000, 1, 1}, {"TP_0002", pcm + 1, 0, epoch, 48000, 1, 1},
    };
    ooa_frame* frame = NULL;
    STATUS(api.adm_serial_read_multi(reader, blocks, 2, 1, &frame, NULL), OOA_INVALID_ARGUMENT);
    CHECK(!frame && remaining(reader) == 4);
    STATUS(api.adm_serial_read(reader, pcm, 1, &frame, NULL), OOA_OK);
    CHECK(remaining(reader) == 3);
    api.frame_release(frame);
    api.adm_serial_destroy(reader);
    CHECK(snapshot.transport_id && !strcmp(snapshot.transport_id, "TP_0002"));
    CHECK(binding.physical_track_known && binding.physical_track == 2);
    CHECK(!binding.transport_id && !binding.transport_track);
    api.adm_metadata_release(metadata);
}

static void reject(ooa_adm_serial_reader* reader, const ooa_adm_transport_pcm* blocks, uint32_t count) {
    const uint32_t before = remaining(reader);
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    ooa_frame* frame = NULL;
    STATUS(api.adm_serial_read_multi(reader, blocks, count, 1, &frame, &diagnostic), OOA_INVALID_ARGUMENT);
    CHECK(!frame && diagnostic.status == OOA_INVALID_ARGUMENT && remaining(reader) == before);
}

static void check_retries(ooa_adm_serial_reader* reader, const ooa_adm_transport_pcm* blocks) {
    ooa_frame* frame = NULL;
    const float interleaved[] = {1, 2, 3};
    STATUS(api.adm_serial_read(reader, interleaved, 1, &frame, NULL), OOA_INVALID_ARGUMENT);
    CHECK(!frame && remaining(reader) == 37);
    reject(reader, NULL, 0);
    reject(reader, blocks, 1);
    ooa_adm_transport_pcm bad[] = {blocks[0], blocks[0]};
    reject(reader, bad, 2);
    bad[1].transport_id = "TP_0003";
    reject(reader, bad, 2);
    bad[1] = blocks[1];
    bad[1].interleaved = NULL;
    reject(reader, bad, 2);
    bad[1] = blocks[1];
    bad[1].frame_count = 0;
    reject(reader, bad, 2);
    bad[1] = blocks[1];
    ++bad[1].channels;
    bad[1].frame_count = 1;
    reject(reader, bad, 2);
    bad[1] = blocks[1];
    bad[1].sample_rate = 44100;
    reject(reader, bad, 2);
    bad[1] = blocks[1];
    --bad[1].start_sample;
    reject(reader, bad, 2);
    --bad[0].start_sample; /* Both agree with each other but lag behind the reader. */
    reject(reader, bad, 2);
    bad[0] = blocks[0];
    bad[1] = blocks[1];
    bad[1].epoch -= UINT64_C(1) << 32;
    reject(reader, bad, 2);
    bad[0].epoch = bad[1].epoch;
    reject(reader, bad, 2);
}

static void check_live(const char* directory) {
    /* TP_0002 comes first in the layout. Its spare track makes the PCM stride observable. */
    char id[] = "TP_0002";
    ooa_adm_transport_layout layout[] = {{id, 2}, {"TP_0001", 1}};
    ooa_adm_serial_config config = {.struct_size = sizeof(config), .required_flags = OOA_ADM_MULTI_TRANSPORT,
        .programme_id = "APR_1001", .sample_rate = 48000, .epoch = epoch, .transports = layout, .transport_count = 2};
    check_serial_config(config);
#if OOA_ABI_MINOR >= 58
    /* LP64 gives 1.59 callers four padding bytes after the count. Their
       contents cannot opt a synchronous reader into buffered delivery. */
    const size_t end = offsetof(ooa_adm_serial_config, matrix_variable_count) + sizeof(config.matrix_variable_count);
    if (sizeof(config) == end + sizeof(uint32_t))
        memset((unsigned char*)&config + end, 0xff, sizeof(uint32_t));
#endif
    ooa_adm_serial_reader* reader = NULL;
    STATUS(api.adm_serial_create(&config, &reader, NULL), OOA_OK);
    id[0] = '\0';
    memset(layout, 0, sizeof(layout));
    const char* documents[] = {"frame0.xml", "frame1.xml", "frame2.xml"};
    ooa_frame* held = NULL;
    ooa_adm_metadata* original = NULL;
    for (int n = 0; n < 3; ++n) {
        const int start = 48 * n;
        source xml = load(directory, documents[n]);
        ooa_adm_serial_view view = INIT(ooa_adm_serial_view);
        STATUS(api.adm_serial_push(reader, xml.bytes, xml.size, &view, NULL), OOA_OK);
        free(xml.bytes);
        CHECK(view.epoch == epoch && view.start_sample == start && view.sample_count == 48);
        CHECK(view.status == OOA_ADM_SERIAL_PRESENTED && view.transport_tracks == (n != 1));
        CHECK(view.type == (n == 1 ? OOA_ADM_SERIAL_INTERMEDIATE : OOA_ADM_SERIAL_FULL));
        ooa_adm_metadata* metadata = NULL;
        STATUS(api.adm_serial_metadata(reader, &metadata), OOA_OK);
        float mono[48], stereo[96];
        for (int i = 0; i < 48; ++i) {
            mono[i] = sample(1, start + i);
            stereo[2 * i] = sample(2, start + i);
            stereo[2 * i + 1] = .125f;
        }

        /* First the shorter block, then the caller's limit, then the rest of the interval. */
        ooa_adm_transport_pcm blocks[] = {
            {"TP_0001", mono, start, epoch, 48000, 1, 48}, {"TP_0002", stereo, start, epoch, 48000, 2, 11},
        };
        ooa_frame* frame = NULL;
        STATUS(api.adm_serial_read_multi(reader, blocks, 2, 48, &frame, NULL), OOA_OK);
        CHECK(remaining(reader) == 37);
        if (n == 0) {
            held = frame;
            original = metadata;
        } else {
            check_scene(frame, metadata, 0, epoch, start, 11);
            api.frame_release(frame);
        }
        blocks[0] = (ooa_adm_transport_pcm){"TP_0002", stereo + 22, start + 11, epoch, 48000, 2, 37};
        blocks[1] = (ooa_adm_transport_pcm){"TP_0001", mono + 11, start + 11, epoch, 48000, 1, 37};
        if (n == 1) check_retries(reader, blocks);
        STATUS(api.adm_serial_read_multi(reader, blocks, 2, 7, &frame, NULL), OOA_OK);
        check_scene(frame, metadata, 0, epoch, start + 11, 7);
        api.frame_release(frame);
        for (int i = 0; i < 2; ++i) {
            blocks[i].interleaved += 7 * blocks[i].channels;
            blocks[i].start_sample += 7;
            blocks[i].frame_count -= 7;
        }
        STATUS(api.adm_serial_read_multi(reader, blocks, 2, 48, &frame, NULL), OOA_OK);
        check_scene(frame, metadata, 0, epoch, start + 18, 30);
        api.frame_release(frame);
        STATUS(api.adm_serial_read_multi(reader, NULL, 0, 48, &frame, NULL), OOA_END);
        CHECK(!frame && remaining(reader) == 0);
        if (n) api.adm_metadata_release(metadata);
        memset(mono, 0, sizeof(mono));
        memset(stereo, 0, sizeof(stereo));
    }
    STATUS(api.adm_serial_reset(reader), OOA_OK);
    api.adm_serial_destroy(reader);
    check_scene(held, original, 0, epoch, 0, 11);
    api.adm_metadata_release(original);
    api.frame_release(held);
}

static void check_matrix_snapshot(const char* directory) {
    source a = load(directory, "TP_0002.wav"), b = load(directory, "TP_0001.wav");
    const ooa_adm_file_transport inputs[] = {
        {"TP_0002", {.struct_size = sizeof(ooa_adm_input), .context = &a, .read_at = read_at, .byte_count = a.size}},
        {"TP_0001", {.struct_size = sizeof(ooa_adm_input), .context = &b, .read_at = read_at, .byte_count = b.size}},
    };
    ooa_adm_reader* reader = NULL;
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_reader_open_multi(inputs, 2, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    api.adm_reader_destroy(reader);
    free(a.bytes);
    free(b.bytes);

    /* Older bindings cannot distinguish a calculated row from a silent slot. */
    ooa_adm_binding_view row = {.struct_size = offsetof(ooa_adm_binding_view, matrix_channel_id)};
    STATUS(api.adm_binding(metadata, 0, &row), OOA_ABI_MISMATCH);
    row.struct_size = sizeof(row);
    STATUS(api.adm_binding(metadata, 0, &row), OOA_OK);
    CHECK(row.matrix_term_count == 3 && !row.physical_track_known && row.matrix_channel_id);
    ooa_adm_matrix_term_view term = INIT(ooa_adm_matrix_term_view);
    STATUS(api.adm_matrix_term(metadata, 0, 1, &term), OOA_OK);
    CHECK(term.gain == 0.5 && term.physical_track_known && term.physical_track == 1);
    CHECK(term.transport_track == 1 && term.transport_id && !strcmp(term.transport_id, "TP_0002"));
    STATUS(api.adm_matrix_term(metadata, 0, row.matrix_term_count, &term), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_matrix_term(metadata, UINT64_MAX, 0, &term), OOA_INVALID_ARGUMENT);
    api.adm_metadata_release(metadata);
}

static void check_matrix_timing(const char* directory, int timed) {
    source data = load(directory, timed ? "matrix-timed.wav" : "matrix-delay.wav");
    const ooa_adm_input input = {.struct_size = sizeof(input), .context = &data,
                                 .read_at = read_at, .byte_count = data.size};
    ooa_adm_limits limits = INIT(ooa_adm_limits);
    const ooa_adm_config config = {.struct_size = sizeof(config), .limits = &limits};
    ooa_adm_reader* reader = NULL;
#if OOA_ABI_MINOR >= 55
    /* The centre track needs its longest delay once, even when several blocks use it. */
    const uint64_t bytes = (timed ? 6u : 1u) * sizeof(float);
    limits.max_matrix_delay_bytes = bytes - 1;
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    STATUS(api.adm_reader_open(&input, &config, &reader, &diagnostic), OOA_LIMIT_EXCEEDED);
    CHECK(!reader && diagnostic.status == OOA_LIMIT_EXCEEDED && diagnostic.stage == OOA_ADM_STAGE_READER);
    limits.max_matrix_delay_bytes = bytes;
    if (timed) {
        /* The four timed blocks share the endpoint budget with other ADM channels. */
        limits.max_endpoint_checks = 3;
        STATUS(api.adm_reader_open(&input, &config, &reader, &diagnostic), OOA_LIMIT_EXCEEDED);
        CHECK(!reader && diagnostic.stage == OOA_ADM_STAGE_TIMELINE);
        limits.max_endpoint_checks = 4;
    }
#endif
    STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_OK);
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);

    /* A 1.54 consumer encounters the timing requirement at the row or the delayed term. */
    ooa_adm_binding_view row = {.struct_size = BINDING_SIZE_154};
    STATUS(api.adm_binding(metadata, 0, &row), timed ? OOA_ABI_MISMATCH : OOA_OK);
    if (!timed) {
        ooa_adm_matrix_term_view old = {.struct_size = offsetof(ooa_adm_matrix_term_view, gain) + sizeof(double)};
        STATUS(api.adm_matrix_term(metadata, 0, 0, &old), OOA_OK);
        CHECK(old.gain == -.25);
        STATUS(api.adm_matrix_term(metadata, 0, 1, &old), OOA_ABI_MISMATCH);
    }
#if OOA_ABI_MINOR >= 55
    row.struct_size = sizeof(row);
    STATUS(api.adm_binding(metadata, 0, &row), OOA_OK);
    CHECK(row.matrix_term_count == (timed ? 12u : 3u) && row.matrix_block_count == (timed ? 4u : 0u));
    ooa_adm_matrix_block_view block = INIT(ooa_adm_matrix_block_view);
    STATUS(api.adm_matrix_block(metadata, 0, row.matrix_block_count, &block), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_matrix_block(metadata, UINT64_MAX, 0, &block), OOA_INVALID_ARGUMENT);
    if (timed) {
        /* Block 3 starts at 15.25 and finishes its gain ramp at 17.75 samples. */
        block.struct_size = offsetof(ooa_adm_matrix_block_view, required_size);
        STATUS(api.adm_matrix_block(metadata, 0, 2, &block), OOA_ABI_MISMATCH);
        block.struct_size = offsetof(ooa_adm_matrix_block_view, gain) + sizeof(block.gain) - 1;
        block.gain = .1;
        STATUS(api.adm_matrix_block(metadata, 0, 2, &block), OOA_OK);
        CHECK(block.written_size == offsetof(ooa_adm_matrix_block_view, gain) && block.gain == .1);
        block.struct_size = sizeof(block);
        STATUS(api.adm_matrix_block(metadata, 0, 2, &block), OOA_OK);
        CHECK(block.first_term == 6 && block.term_count == 3 && block.start_gain == 2. && block.gain == .5);
        CHECK(block.begin_sample == 16 && block.begin_fraction.numerator == 3 && block.begin_fraction.denominator == 4);
        CHECK(block.end_sample == 23 && block.end_fraction.numerator == 0);
        CHECK(block.interpolation_end_sample == 18 && block.interpolation_end_fraction.numerator == 1 &&
              block.interpolation_end_fraction.denominator == 4);
    }
    ooa_adm_matrix_term_view term = INIT(ooa_adm_matrix_term_view);
    STATUS(api.adm_matrix_term(metadata, 0, timed ? block.first_term + 1 : 1, &term), OOA_OK);
    CHECK(term.delay_samples == 1 && term.start_coefficient_gain == (timed ? -.5 : .5));
    CHECK(term.coefficient_gain == (timed ? .75 : .5) && term.gain == (timed ? .375 : .5));
#endif
    api.adm_metadata_release(metadata);
}

#if OOA_ABI_MINOR >= 57
static void check_matrix_bus(const char* directory) {
    source data = load(directory, "matrix-dynamic.wav");
    const ooa_adm_input input = {.struct_size = sizeof(input), .context = &data,
                                 .read_at = read_at, .byte_count = data.size};
    ooa_adm_reader* reader = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);

    ooa_adm_binding_view binding = {.struct_size = offsetof(ooa_adm_binding_view, matrix_bus_count)};
    STATUS(api.adm_binding(metadata, 0, &binding), OOA_ABI_MISMATCH);
    binding.struct_size = sizeof(binding);
    STATUS(api.adm_binding(metadata, 0, &binding), OOA_OK);
    CHECK(binding.matrix_bus_count == 2 && binding.matrix_term_count == 6);
    ooa_adm_matrix_term_view term = {.struct_size = offsetof(ooa_adm_matrix_term_view, bus_index_known)};
    STATUS(api.adm_matrix_term(metadata, 0, 1, &term), OOA_ABI_MISMATCH);
    term.struct_size = sizeof(term);
    STATUS(api.adm_matrix_term(metadata, 0, 1, &term), OOA_OK);
    CHECK(term.bus_index_known && term.bus_index == 1 && !term.uid && term.delay_samples == 1);

    ooa_adm_matrix_bus_view bus = INIT(ooa_adm_matrix_bus_view);
    STATUS(api.adm_matrix_bus(metadata, 0, binding.matrix_bus_count, &bus), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_matrix_bus(metadata, 0, term.bus_index, &bus), OOA_OK);
    CHECK(bus.channel_id && !strcmp(bus.channel_id, term.channel_id));
    CHECK(bus.matrix_term_count == 10 && bus.matrix_block_count == 4);
    ooa_adm_matrix_block_view block = INIT(ooa_adm_matrix_block_view);
    STATUS(api.adm_matrix_bus_block(metadata, 0, 1, bus.matrix_block_count, &block), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_matrix_bus_block(metadata, 0, 1, 1, &block), OOA_OK);
    CHECK(block.first_term == 3 && block.term_count == 3 && block.begin_sample == 9 &&
          block.begin_fraction.numerator == 1 && block.begin_fraction.denominator == 2);
    STATUS(api.adm_matrix_bus_term(metadata, 0, 1, bus.matrix_term_count, &term), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_matrix_bus_term(metadata, 0, 1, block.first_term + 2, &term), OOA_OK);
    CHECK(!term.bus_index_known && term.physical_track_known && term.uid &&
          term.delay_samples == 6 && term.start_coefficient_gain == .5 && term.coefficient_gain == -.5);
    api.adm_metadata_release(metadata);
}
#endif

#if OOA_ABI_MINOR >= 58
static void reject_controls(const ooa_adm_input* input, const ooa_adm_config* file,
                            const ooa_adm_serial_config* live, ooa_status expected) {
    ooa_adm_reader* reader = NULL;
    ooa_adm_serial_reader* serial = NULL;
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    STATUS(api.adm_reader_open(input, file, &reader, &diagnostic), expected);
    CHECK(!reader && diagnostic.status == expected);
    STATUS(api.adm_serial_create(live, &serial, &diagnostic), expected);
    CHECK(!serial && diagnostic.status == expected);
}

static void check_impulses(ooa_frame* frame, ooa_adm_metadata* metadata, const float lo[6], float tolerance) {
    const float ro[] = {0, .25f, -.0625f, 0, 0, .1875f};
    for (unsigned i = 0; i < 2; ++i) {
        const float* expected = i ? ro : lo;
        ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
        ooa_signal_view signal = INIT(ooa_signal_view);
        STATUS(api.adm_binding(metadata, i, &binding), OOA_OK);
        STATUS(api.frame_signal(frame, 0, &signal), OOA_OK);
        if (signal.signal_id != binding.signal_id) STATUS(api.frame_signal(frame, 1, &signal), OOA_OK);
        CHECK(signal.signal_id == binding.signal_id && signal.sample_count == 6 && signal.sample_stride);
        for (unsigned j = 0; j < 6; ++j)
            CHECK(fabsf(signal.samples[j * signal.sample_stride] - expected[j]) <= (i ? 0.f : tolerance));
    }
    api.frame_release(frame);
    api.adm_metadata_release(metadata);
}

static void check_control_impulses(ooa_frame* frame, ooa_adm_metadata* metadata) {
    /* Lo = L - 0.5 C[n-1] - 0.25 Ls. Ro retains the original mix. */
    const float lo[] = {.25f, 0, 0, -.125f, -.0625f, 0};
    ooa_adm_matrix_term_view centre = INIT(ooa_adm_matrix_term_view);
#if OOA_ABI_MINOR >= 59
    centre.phase_degrees = 999.;
#endif
    STATUS(api.adm_matrix_term(metadata, 0, 1, &centre), OOA_OK);
    CHECK(centre.gain == -.5 && centre.delay_samples == 1 && centre.physical_track_known && centre.physical_track == 1);
#if OOA_ABI_MINOR >= 59
    CHECK(centre.phase_degrees == (api.abi_minor >= 59 ? 0. : 999.));
#endif
    check_impulses(frame, metadata, lo, 0.f);
}

static void excite_transports(float* a, float* b) {
    a[2 * 2] = a[5 * 2 + 1] = .25f; /* C, Rs */
    b[1 * 4] = b[3 * 4 + 1] = b[2] = b[4 * 4 + 3] = .25f; /* R, LFE, L, Ls */
}

static void check_matrix_controls(const char* directory) {
    /* Supply a supported file to old libraries to isolate unknown flag handling. */
    source data = load(directory, "matrix-delay.wav");
    ooa_adm_input input = {.struct_size = sizeof(input), .context = &data, .read_at = read_at, .byte_count = data.size};
    const ooa_adm_transport_layout layout[] = {{"TP_0002", 2}, {"TP_0001", 4}};
    ooa_adm_config file = {.struct_size = sizeof(file), .required_flags = OOA_ADM_SELECT_AXML | OOA_ADM_MATRIX_CONTROLS};
    ooa_adm_serial_config live = {.struct_size = sizeof(live), .sample_rate = 48000, .epoch = epoch,
        .required_flags = OOA_ADM_MULTI_TRANSPORT | OOA_ADM_MATRIX_CONTROLS, .transports = layout, .transport_count = 2};
    if (api.abi_minor < 58) {
        reject_controls(&input, &file, &live, OOA_UNSUPPORTED);
        free(data.bytes);
        return;
    }

    /* On 32-bit targets the pointer fits in the old config's tail padding.
       Nonzero bytes there must not be interpreted as a variable table. */
    ooa_adm_matrix_variable padding = {NULL, NULL};
    ooa_adm_config legacy_file = {.struct_size = offsetof(ooa_adm_config, matrix_variable_count),
                                  .matrix_variables = &padding};
    ooa_adm_serial_config legacy_live = {.struct_size = offsetof(ooa_adm_serial_config, matrix_variable_count),
                                         .sample_rate = 48000, .channels = 6, .matrix_variables = &padding};
    ooa_adm_reader* reader = NULL;
    ooa_adm_serial_reader* stream = NULL;
    STATUS(api.adm_reader_open(&input, &legacy_file, &reader, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    STATUS(api.adm_serial_create(&legacy_live, &stream, NULL), OOA_OK);
    api.adm_serial_destroy(stream);
    free(data.bytes);
    data = load(directory, "matrix-phase.wav");
    input.byte_count = data.size;

    /* The count must be complete. Trailing structure padding is optional. */
    file.struct_size = offsetof(ooa_adm_config, matrix_variable_count) + sizeof(file.matrix_variable_count) - 1;
    live.struct_size = offsetof(ooa_adm_serial_config, matrix_variable_count) + sizeof(live.matrix_variable_count) - 1;
    reject_controls(&input, &file, &live, OOA_ABI_MISMATCH);
    ++file.struct_size;
    ++live.struct_size;
    ooa_adm_metadata* metadata = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, &file, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    STATUS(api.adm_reader_read(reader, 6, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    check_control_impulses(frame, metadata);

    file.matrix_variable_count = live.matrix_variable_count = 2;
    reject_controls(&input, &file, &live, OOA_INVALID_ARGUMENT);
    const ooa_adm_matrix_variable invalid[] = {
        {NULL, "1"}, {"", "1"}, {"-a", "1"}, {"+a", "1"}, {" a", "1"}, {"a\t", "1"},
        {"a", NULL}, {"a", ""}, {"a", "1x"}, {"a", "NaN"}, {"fold", "1"},
    };
    ooa_adm_matrix_variable pair[] = {{"fold", "0.5"}, {NULL, NULL}};
    file.matrix_variables = live.matrix_variables = pair;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        pair[1] = invalid[i];
        reject_controls(&input, &file, &live, OOA_INVALID_ARGUMENT);
    }

    char name[] = "fold", gain[] = "0.5", lag[] = "0.03125", phase[] = "180";
    ooa_adm_matrix_variable variables[] = {{name, gain}, {"lag", lag}, {"turn", phase}, {"rear", "0.25"}};
    file.matrix_variables = live.matrix_variables = variables;
    file.matrix_variable_count = live.matrix_variable_count = 4;
    file.required_flags = OOA_ADM_SELECT_AXML;
    live.required_flags = OOA_ADM_MULTI_TRANSPORT;
    reject_controls(&input, &file, &live, OOA_INVALID_ARGUMENT);
    free(data.bytes);

    data = load(directory, "matrix-controls.wav");
    input.byte_count = data.size;
    file.required_flags = OOA_ADM_SELECT_SXML | OOA_ADM_SELECT_TRANSPORT | OOA_ADM_MATRIX_CONTROLS;
    file.transport_id = "TP_0001";
    live.required_flags |= OOA_ADM_MATRIX_CONTROLS;
    ooa_adm_serial_reader* serial = NULL;
    STATUS(api.adm_reader_open(&input, &file, &reader, NULL), OOA_OK);
    STATUS(api.adm_serial_create(&live, &serial, NULL), OOA_OK);
    name[0] = gain[0] = lag[0] = phase[0] = '\0';
    memset(variables, 0, sizeof(variables));
    /* Seeking rebuilds the SXML snapshot after the caller has reused its storage. */
    STATUS(api.adm_reader_seek(reader, 0, epoch, NULL), OOA_OK);
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    STATUS(api.adm_reader_read(reader, 6, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    check_control_impulses(frame, metadata);

    source xml = load(directory, "matrix-controls.xml");
    ooa_adm_serial_view view = INIT(ooa_adm_serial_view);
    STATUS(api.adm_serial_push(serial, xml.bytes, xml.size, &view, NULL), OOA_OK);
    free(xml.bytes);
    float a[12] = {0}, b[24] = {0};
    excite_transports(a, b);
    const ooa_adm_transport_pcm blocks[] = {{"TP_0002", a, 0, epoch, 48000, 2, 6}, {"TP_0001", b, 0, epoch, 48000, 4, 6}};
    STATUS(api.adm_serial_metadata(serial, &metadata), OOA_OK);
    STATUS(api.adm_serial_read_multi(serial, blocks, 2, 6, &frame, NULL), OOA_OK);
    api.adm_serial_destroy(serial);
    check_control_impulses(frame, metadata);
}
#endif

#if OOA_ABI_MINOR >= 59
static void check_fir_frame(ooa_frame* frame, ooa_adm_metadata* metadata, int multi) {
    /* A 1.58 view can still read the surround term, but cannot represent the centre. */
    const uint32_t old_size = offsetof(ooa_adm_matrix_term_view, phase_degrees);
    ooa_adm_matrix_term_view term = {.struct_size = old_size, .phase_degrees = 999.};
    STATUS(api.adm_matrix_term(metadata, 0, 0, &term), OOA_OK);
    CHECK(term.gain == -.25 && term.written_size == old_size && term.phase_degrees == 999.);
    STATUS(api.adm_matrix_term(metadata, 0, 1, &term), OOA_ABI_MISMATCH);
    term.struct_size = old_size + sizeof(term.phase_degrees) - 1;
    STATUS(api.adm_matrix_term(metadata, 0, 1, &term), OOA_ABI_MISMATCH);
    ++term.struct_size;
    STATUS(api.adm_matrix_term(metadata, 0, 1, &term), OOA_OK);
    CHECK(term.written_size == term.struct_size && term.phase_degrees == -45. && term.gain == -.5);
    CHECK(term.start_coefficient_gain == -.5 && term.coefficient_gain == -.5 && !term.delay_samples);
    CHECK(term.physical_track_known && term.physical_track == (multi ? 5u : 1u));
    if (multi) CHECK(term.transport_id && !strcmp(term.transport_id, "TP_0002") && term.transport_track == 1);

    /* C[2] = 0.25. The centre tap is cos(135°)/8. At offsets ±1 and +3
       the contribution is -sin(135°) * 2 * Blackman(k)/(8πk), radius 3600. */
    const float lo[] = {.25f, .056269752f, -.088388348f, -.056269752f, -.0625f, -.018756537f};
    check_impulses(frame, metadata, lo, 1e-7f);
}

static void check_fir_impulses(ooa_adm_reader* reader, int multi) {
    ooa_frame* frame = NULL;
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_reader_read(reader, 6, &frame, NULL), OOA_OK);
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    api.adm_reader_destroy(reader);
    check_fir_frame(frame, metadata, multi);
}

static void check_matrix_fir(const char* directory) {
    /* A known-good file isolates rejection of the new flag on old libraries. */
    source data = load(directory, api.abi_minor < 59 ? "matrix-delay.wav" : "matrix-fir.wav");
    const ooa_adm_input input = {.struct_size = sizeof(input), .context = &data,
                                 .read_at = read_at, .byte_count = data.size};
    ooa_adm_limits limits = INIT(ooa_adm_limits);
    ooa_adm_config file = {.struct_size = sizeof(file), .required_flags = OOA_ADM_MATRIX_FIR, .limits = &limits};
    ooa_adm_serial_config live = {.struct_size = sizeof(live), .required_flags = OOA_ADM_MATRIX_FIR,
                                  .sample_rate = 48000, .channels = 6};
    if (api.abi_minor < 59) {
        reject_controls(&input, &file, &live, OOA_UNSUPPORTED);
        free(data.bytes);
        return;
    }
    ooa_adm_serial_reader* serial = NULL;
    STATUS(api.adm_serial_create(&live, &serial, NULL), OOA_UNSUPPORTED);
    CHECK(!serial);
    char angle[] = "-135";
    const ooa_adm_matrix_variable variable = {"turn", angle};
    live.matrix_variables = &variable;
    live.matrix_variable_count = 1;
    STATUS(api.adm_serial_create(&live, &serial, NULL), OOA_UNSUPPORTED);
    CHECK(!serial);
    live.required_flags |= OOA_ADM_MATRIX_CONTROLS;
    STATUS(api.adm_serial_create(&live, &serial, NULL), OOA_UNSUPPORTED);
    CHECK(!serial);

    ooa_adm_reader* reader = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_UNSUPPORTED);
    file.required_flags = OOA_ADM_MATRIX_CONTROLS;
    STATUS(api.adm_reader_open(&input, &file, &reader, NULL), OOA_UNSUPPORTED);
    file.required_flags = OOA_ADM_MATRIX_FIR;
    file.struct_size = offsetof(ooa_adm_config, matrix_variable_count) + sizeof(file.matrix_variable_count) - 1;
    STATUS(api.adm_reader_open(&input, &file, &reader, NULL), OOA_ABI_MISMATCH);
    ++file.struct_size;
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    limits.max_matrix_delay_bytes = 1024;
    STATUS(api.adm_reader_open(&input, &file, &reader, &diagnostic), OOA_LIMIT_EXCEEDED);
    CHECK(!reader && diagnostic.status == OOA_LIMIT_EXCEEDED && diagnostic.stage == OOA_ADM_STAGE_READER);
    limits.max_matrix_delay_bytes = 0;
    STATUS(api.adm_reader_open(&input, &file, &reader, NULL), OOA_OK);
    check_fir_impulses(reader, 0);
    free(data.bytes);

    source a = load(directory, "matrix-fir-TP_0001.wav"), b = load(directory, "matrix-fir-TP_0002.wav");
    const ooa_adm_file_transport inputs[] = {
        {"TP_0001", {.struct_size = sizeof(ooa_adm_input), .context = &a, .read_at = read_at, .byte_count = a.size}},
        {"TP_0002", {.struct_size = sizeof(ooa_adm_input), .context = &b, .read_at = read_at, .byte_count = b.size}},
    };
    file.required_flags |= OOA_ADM_SELECT_SXML;
    STATUS(api.adm_reader_open_multi(inputs, 2, &file, &reader, NULL), OOA_UNSUPPORTED);
    file.matrix_variables = &variable;
    file.matrix_variable_count = 1;
    STATUS(api.adm_reader_open_multi(inputs, 2, &file, &reader, NULL), OOA_OK);
    check_fir_impulses(reader, 1);
    file.required_flags |= OOA_ADM_MATRIX_CONTROLS;
    STATUS(api.adm_reader_open_multi(inputs, 2, &file, &reader, NULL), OOA_OK);
    angle[0] = '\0';
    STATUS(api.adm_reader_seek(reader, 0, epoch, NULL), OOA_OK);
    check_fir_impulses(reader, 1);
    free(a.bytes);
    free(b.bytes);
}
#endif

#if OOA_ABI_MINOR >= 60
static void check_serial_fir_multi(const char* directory) {
    const ooa_adm_transport_layout layout[] = {{"TP_0001", 4}, {"TP_0002", 2}};
    char turn[] = "-135";
    ooa_adm_matrix_variable vars[] = {{"fold", "0.5"}, {"lag", "0.125"}, {"turn", turn}, {"rear", "0.25"}};
    ooa_adm_serial_config live = {.struct_size = sizeof(live), .sample_rate = 48000, .epoch = epoch,
        .required_flags = OOA_ADM_MULTI_TRANSPORT | OOA_ADM_SERIAL_FIR, .transports = layout, .transport_count = 2,
        .matrix_variables = vars, .matrix_variable_count = 4, .matrix_max_delay_samples = 5};
    ooa_adm_serial_reader* reader = NULL;
    ooa_adm_serial_view view = INIT(ooa_adm_serial_view);
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    source xml = load(directory, "matrix-controls.xml");
    /* 0.125 ms is six samples. A limit of five rejects the document. */
    STATUS(api.adm_serial_create(&live, &reader, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, xml.bytes, xml.size, &view, &diagnostic), OOA_LIMIT_EXCEEDED);
    CHECK(diagnostic.status == OOA_LIMIT_EXCEEDED && !remaining(reader));
    api.adm_serial_destroy(reader);

    /* Match the file FIR's 135 degree centre tap using only the serial flag. */
    vars[1].value = "0";
    live.matrix_max_delay_samples = 0;
    STATUS(api.adm_serial_create(&live, &reader, NULL), OOA_OK);
    turn[0] = '\0';
    STATUS(api.adm_serial_push(reader, xml.bytes, xml.size, &view, NULL), OOA_OK);
    free(xml.bytes);
    enum { count = 31 };
    CHECK(view.sample_count == count && view.start_sample == 0 && view.epoch == epoch);
    float a[2 * count] = {0}, b[4 * count] = {0};
    excite_transports(a, b);
    ooa_adm_transport_pcm blocks[] = {
        {"TP_0002", a, 0, epoch, 48000, 2, 2}, {"TP_0001", b, 0, epoch, 48000, 4, count},
    };
    ooa_frame* frame = NULL;
    ooa_adm_metadata* metadata = NULL;
    uint32_t used = UINT32_MAX;
    STATUS(api.adm_serial_read_multi(reader, blocks, 2, 2, &frame, NULL), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_serial_write(reader, b, 1, &used, NULL), OOA_INVALID_ARGUMENT);
    CHECK(!frame && !used && remaining(reader) == count);
    STATUS(api.adm_serial_write_multi(reader, blocks, 2, count, &used, NULL), OOA_OK);
    CHECK(used == 2 && remaining(reader) == count - 2);
    blocks[0] = (ooa_adm_transport_pcm){"TP_0001", b + 8, 2, epoch, 48000, 4, count - 2};
    blocks[1] = (ooa_adm_transport_pcm){"TP_0002", a + 4, 2, epoch - (UINT64_C(1) << 32), 48000, 2, count - 2};
    STATUS(api.adm_serial_write_multi(reader, blocks, 2, count, &used, &diagnostic), OOA_INVALID_ARGUMENT);
    CHECK(!used && diagnostic.status == OOA_INVALID_ARGUMENT && remaining(reader) == count - 2);
    blocks[1].epoch = epoch;
    a[2 * (count - 1)] = NAN;
    STATUS(api.adm_serial_write_multi(reader, blocks, 2, count, &used, &diagnostic), OOA_CORRUPT);
    CHECK(!used && diagnostic.status == OOA_CORRUPT && remaining(reader) == count - 2);
    a[2 * (count - 1)] = 0;
    STATUS(api.adm_serial_write_multi(reader, blocks, 2, count, &used, NULL), OOA_OK);
    CHECK(used == count - 2 && !remaining(reader));
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));
    STATUS(api.adm_serial_write_multi(reader, NULL, 0, 1, &used, NULL), OOA_END);
    CHECK(!used);
    STATUS(api.adm_serial_pull(reader, 6, &frame, &metadata, NULL), OOA_NEED_INPUT);
    CHECK(!frame && !metadata);
    STATUS(api.adm_serial_finish(reader, NULL), OOA_OK);
    STATUS(api.adm_serial_finish(reader, NULL), OOA_OK);
    STATUS(api.adm_serial_pull(reader, 6, &frame, &metadata, NULL), OOA_OK);
    ooa_frame_info info = INIT(ooa_frame_info);
    STATUS(api.frame_info(frame, &info), OOA_OK);
    CHECK(info.start_sample == 0 && info.epoch == epoch && info.scene_bound);
    ooa_frame* tail = NULL;
    STATUS(api.adm_serial_pull(reader, count, &tail, NULL, NULL), OOA_OK);
    STATUS(api.frame_info(tail, &info), OOA_OK);
    CHECK(info.start_sample == 6 && info.sample_count == count - 6 && info.epoch == epoch);
    api.frame_release(tail);
    tail = frame;
    ooa_adm_metadata* extra = metadata;
    STATUS(api.adm_serial_pull(reader, 1, &tail, &extra, NULL), OOA_END);
    CHECK(!tail && !extra);
    api.adm_serial_destroy(reader);
    check_fir_frame(frame, metadata, 1);
}

static void check_serial_fir_flow(void) {
    static const char update[] =
        SADM_FRAME("2", "00004", "intermediate") "timeReference='local'><changedIDs>"
        "<audioProgrammeIDRef status='changed'>APR_1001</audioProgrammeIDRef>"
        "<audioChannelFormatIDRef status='extended'>AC_00031001</audioChannelFormatIDRef>"
        "</changedIDs></frameFormat>" SADM_METADATA SADM_PROGRAMME("second") SADM_CHANNEL("2", "-30") SADM_END_FRAME;
    static const char gap[] =
        SADM_FRAME("4", "00012", "intermediate") "timeReference='local'/></frameHeader></frame>";
    const float pcm[] = {0, .25f, 0, -.5f, 0, .75f, 0, -1, 0, .125f, 0, -.375f, 0, .625f, 0, -.875f};
    ooa_adm_serial_config live = {.struct_size = sizeof(live), .sample_rate = 48000, .epoch = epoch,
                                   .channels = 2, .transport_id = "TP_0002"};
    ooa_adm_serial_reader* reader = NULL;
    ooa_adm_serial_view view = INIT(ooa_adm_serial_view);
    ooa_frame* frame = NULL;
    ooa_adm_metadata* metadata = NULL;
    uint32_t used = UINT32_MAX;
    STATUS(api.adm_serial_create(&live, &reader, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1, &view, NULL), OOA_OK);
    STATUS(api.adm_serial_write(reader, pcm, 4, &used, NULL), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_serial_pull(reader, 4, &frame, &metadata, NULL), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_serial_finish(reader, NULL), OOA_INVALID_ARGUMENT);
    CHECK(!frame && !metadata && !used && remaining(reader) == 4);
    STATUS(api.adm_serial_read(reader, pcm, 4, &frame, NULL), OOA_OK);
    api.frame_release(frame);
    api.adm_serial_destroy(reader);

    live.required_flags = OOA_ADM_SERIAL_FIR | OOA_ADM_MATRIX_CONTROLS;
    live.struct_size = offsetof(ooa_adm_serial_config, matrix_max_delay_samples) + sizeof(uint32_t) - 1;
    STATUS(api.adm_serial_create(&live, &reader, NULL), OOA_ABI_MISMATCH);
    CHECK(!reader);
    ++live.struct_size;
    STATUS(api.adm_serial_create(&live, &reader, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1, &view, NULL), OOA_OK);
    STATUS(api.adm_serial_read(reader, pcm, 4, &frame, NULL), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_serial_write(reader, pcm, 4, NULL, NULL), OOA_INVALID_ARGUMENT);
    CHECK(!frame && remaining(reader) == 4);
    STATUS(api.adm_serial_write(reader, pcm, 2, &used, NULL), OOA_OK);
    CHECK(used == 2);
    STATUS(api.adm_serial_finish(reader, NULL), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)update, sizeof(update) - 1, &view, NULL), OOA_INVALID_ARGUMENT);
    CHECK(remaining(reader) == 2);
    STATUS(api.adm_serial_write(reader, pcm + 4, 4, &used, NULL), OOA_OK);
    CHECK(used == 2 && !remaining(reader));
    STATUS(api.adm_serial_write(reader, pcm, 1, &used, NULL), OOA_END);
    CHECK(!used);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)update, sizeof(update) - 1, &view, NULL), OOA_OK);
    STATUS(api.adm_serial_write(reader, pcm + 8, 4, &used, NULL), OOA_OK);
    CHECK(used == 4);

    /* Losing frame 3 seals the two queued intervals. The input snapshot
       is now absent while each output still owns its original programme. */
    STATUS(api.adm_serial_push(reader, (const uint8_t*)gap, sizeof(gap) - 1, &view, NULL), OOA_OK);
    CHECK(view.status == OOA_ADM_SERIAL_WAITING && view.epoch == epoch + 1 && view.start_sample == 12);
    STATUS(api.adm_serial_metadata(reader, &metadata), OOA_NOT_FOUND);
    STATUS(api.adm_serial_pull(reader, 4, NULL, &metadata, NULL), OOA_INVALID_ARGUMENT);
    ooa_frame_info info = INIT(ooa_frame_info);
    for (unsigned n = 0; n < 2; ++n) {
        STATUS(api.adm_serial_write(reader, pcm, 4, &used, NULL), OOA_NEED_OUTPUT);
        CHECK(!used && remaining(reader) == 4);
        STATUS(api.adm_serial_pull(reader, 8, &frame, &metadata, NULL), OOA_OK);
        STATUS(api.frame_info(frame, &info), OOA_OK);
        CHECK(info.scene_bound && info.epoch == epoch && info.start_sample == n * 4 && info.sample_count == 4);
        ooa_adm_programme_view programme = INIT(ooa_adm_programme_view);
        STATUS(api.adm_programme(metadata, 0, &programme), OOA_OK);
        CHECK(programme.name && !strcmp(programme.name, n ? "second" : "first"));
        ooa_signal_view signal = INIT(ooa_signal_view);
        STATUS(api.frame_signal(frame, 0, &signal), OOA_OK);
        CHECK(signal.sample_count == 4 && signal.sample_stride);
        for (unsigned i = 0; i < 4; ++i)
            CHECK(signal.samples[i * signal.sample_stride] == pcm[8 * n + 2 * i + 1]);
        api.frame_release(frame);
        api.adm_metadata_release(metadata);
    }
    STATUS(api.adm_serial_write(reader, pcm, 4, &used, NULL), OOA_OK);
    CHECK(used == 4);
    STATUS(api.adm_serial_finish(reader, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1,
                               &view, NULL), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_serial_pull(reader, 4, &frame, &metadata, NULL), OOA_OK);
    STATUS(api.frame_info(frame, &info), OOA_OK);
    CHECK(!metadata && !info.scene_bound && !info.signal_count && !info.element_count);
    CHECK(info.epoch == epoch + 1 && info.start_sample == 12 && info.sample_count == 4);
    api.frame_release(frame);
    STATUS(api.adm_serial_pull(reader, 1, &frame, NULL, NULL), OOA_END);
    STATUS(api.adm_serial_reset(reader), OOA_OK);
    STATUS(api.adm_serial_pull(reader, 1, &frame, NULL, NULL), OOA_NEED_INPUT);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1, &view, NULL), OOA_OK);
    CHECK(view.epoch == epoch + 2 && remaining(reader) == 4);
    STATUS(api.adm_serial_write(reader, pcm, 4, &used, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)update, sizeof(update) - 1, &view, NULL), OOA_OK);
    STATUS(api.adm_serial_write(reader, pcm + 8, 4, &used, NULL), OOA_OK);
    STATUS(api.adm_serial_finish(reader, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)gap, sizeof(gap) - 1, &view, NULL), OOA_INVALID_ARGUMENT);
    const char* id = NULL;
    uint32_t change = 0;
    STATUS(api.adm_serial_change(reader, 0, &id, &change), OOA_OK);
    CHECK(!strcmp(id, "APR_1001") && change == OOA_ADM_SERIAL_CHANGED);
    api.adm_serial_destroy(reader);

    /* One mapped UID, delay bound 1, two wings of 3599, one output
       sample, and the 1800 nonzero positive kernel coefficients. */
    ooa_adm_limits limits = INIT(ooa_adm_limits);
    limits.max_matrix_delay_bytes = 7200 * sizeof(float) + 1800 * sizeof(double) - 1;
    live.matrix_max_delay_samples = 1;
    live.limits = &limits;
    STATUS(api.adm_serial_create(&live, &reader, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1, &view, NULL),
           OOA_LIMIT_EXCEEDED);
    api.adm_serial_destroy(reader);
    ++limits.max_matrix_delay_bytes;
    limits.max_compiled_items = 1;
    STATUS(api.adm_serial_create(&live, &reader, NULL), OOA_OK);
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1, &view, NULL), OOA_OK);
    STATUS(api.adm_serial_write(reader, pcm, 4, &used, NULL), OOA_OK);
    CHECK(used == 4);
    /* A second queued item exceeds the metadata budget. The previous
       segment still drains at the negotiated one-sample output capacity. */
    STATUS(api.adm_serial_push(reader, (const uint8_t*)update, sizeof(update) - 1, &view, NULL), OOA_LIMIT_EXCEEDED);
    STATUS(api.adm_serial_finish(reader, NULL), OOA_OK);
    for (unsigned i = 0; i < 4; ++i) {
        STATUS(api.adm_serial_pull(reader, 4, &frame, NULL, NULL), OOA_OK);
        ooa_signal_view signal = INIT(ooa_signal_view);
        STATUS(api.frame_signal(frame, 0, &signal), OOA_OK);
        CHECK(signal.sample_count == 1 && signal.samples[0] == pcm[2 * i + 1]);
        api.frame_release(frame);
    }
    STATUS(api.adm_serial_pull(reader, 4, &frame, NULL, NULL), OOA_END);
    api.adm_serial_destroy(reader);
}

static void check_serial_fir(const char* directory) {
    source data = load(directory, "matrix-delay.wav");
    const ooa_adm_input input = {.struct_size = sizeof(input), .context = &data,
                                 .read_at = read_at, .byte_count = data.size};
    const ooa_adm_config file = {.struct_size = sizeof(file), .required_flags = OOA_ADM_SERIAL_FIR};
    ooa_adm_reader* reader = NULL;
    STATUS(api.adm_reader_open(&input, &file, &reader, NULL), OOA_UNSUPPORTED);
    CHECK(!reader);
    free(data.bytes);
    if (api.abi_minor < 60) {
        ooa_adm_serial_reader* serial = NULL;
        const ooa_adm_serial_config live = {.struct_size = sizeof(live), .sample_rate = 48000,
                                            .channels = 2, .required_flags = OOA_ADM_SERIAL_FIR};
        STATUS(api.adm_serial_create(&live, &serial, NULL), OOA_UNSUPPORTED);
        CHECK(!serial);
        return;
    }
    check_serial_fir_flow();
    check_serial_fir_multi(directory);
}
#endif

int main(int argc, char** argv) {
    CHECK(argc == 2);
    STATUS(ooa_get_api(OOA_ABI_MAJOR, 53, sizeof(api), &api), OOA_OK);
    CHECK(api.abi_minor >= 53 && api.written_size >= offsetof(ooa_api_v1, adm_serial_read_multi) +
          sizeof(api.adm_serial_read_multi) && api.adm_reader_open_multi && api.adm_serial_read_multi);
#if OOA_ABI_MINOR >= 60
    if (api.abi_minor >= 60) {
        CHECK(api.written_size >= offsetof(ooa_api_v1, adm_serial_finish) + sizeof(api.adm_serial_finish));
        CHECK(api.adm_serial_write && api.adm_serial_write_multi && api.adm_serial_pull && api.adm_serial_finish);
    } else {
        CHECK(api.written_size <= offsetof(ooa_api_v1, adm_serial_write));
        CHECK(!api.adm_serial_write && !api.adm_serial_write_multi && !api.adm_serial_pull && !api.adm_serial_finish);
    }
#endif
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_ADM_READ};
    ooa_capability_info capability = INIT(ooa_capability_info);
    STATUS(api.query_capability(&query, &capability), OOA_OK);
    if (!strcmp(argv[1], "--disabled")) {
        CHECK(!capability.supported);
        ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
        ooa_adm_reader* reader = NULL;
        STATUS(api.adm_reader_open_multi(NULL, 0, NULL, &reader, &diagnostic), OOA_UNSUPPORTED);
        CHECK(!reader && diagnostic.status == OOA_UNSUPPORTED);
        ooa_frame* frame = NULL;
        STATUS(api.adm_serial_read_multi(NULL, NULL, 0, 1, &frame, &diagnostic), OOA_UNSUPPORTED);
        CHECK(!frame && diagnostic.status == OOA_UNSUPPORTED);
#if OOA_ABI_MINOR >= 60
        if (api.abi_minor >= 60) {
            uint32_t used = UINT32_MAX;
            STATUS(api.adm_serial_write(NULL, NULL, 1, &used, &diagnostic), OOA_UNSUPPORTED);
            CHECK(!used && diagnostic.status == OOA_UNSUPPORTED);
            used = UINT32_MAX;
            STATUS(api.adm_serial_write_multi(NULL, NULL, 0, 1, &used, &diagnostic), OOA_UNSUPPORTED);
            CHECK(!used && diagnostic.status == OOA_UNSUPPORTED);
            ooa_adm_metadata* metadata = NULL;
            STATUS(api.adm_serial_pull(NULL, 1, &frame, &metadata, &diagnostic), OOA_UNSUPPORTED);
            CHECK(!frame && !metadata && diagnostic.status == OOA_UNSUPPORTED);
            STATUS(api.adm_serial_finish(NULL, &diagnostic), OOA_UNSUPPORTED);
            CHECK(diagnostic.status == OOA_UNSUPPORTED);
        }
#endif
        if (api.adm_matrix_term)
            STATUS(api.adm_matrix_term(NULL, 0, 0, NULL), OOA_UNSUPPORTED);
#if OOA_ABI_MINOR >= 55
        if (api.adm_matrix_block)
            STATUS(api.adm_matrix_block(NULL, 0, 0, NULL), OOA_UNSUPPORTED);
#endif
        return 0;
    }
    CHECK(capability.supported);
#if OOA_ABI_MINOR >= 60
    check_serial_fir(argv[1]);
#endif
#if OOA_ABI_MINOR >= 59
    check_matrix_fir(argv[1]);
#endif
#if OOA_ABI_MINOR >= 58
    check_matrix_controls(argv[1]);
#endif
#if OOA_ABI_MINOR >= 57
    if (api.abi_minor >= 57) {
        CHECK(api.adm_matrix_bus && api.adm_matrix_bus_term && api.adm_matrix_bus_block);
        check_matrix_bus(argv[1]);
    }
#endif
    check_files(argv[1]);
    check_live(argv[1]);
    if (api.abi_minor >= 54) {
        CHECK(api.adm_matrix_term);
        check_matrix_snapshot(argv[1]);
    }
    if (api.abi_minor >= 55) {
#if OOA_ABI_MINOR >= 55
        CHECK(api.adm_matrix_block);
#endif
        check_matrix_timing(argv[1], 0);
        check_matrix_timing(argv[1], 1);
    }
    return 0;
}
