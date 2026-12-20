// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INIT(type) {.struct_size = sizeof(type)}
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

typedef struct {
    FILE* file;
    int fail;
    uint64_t failed_offset;
} source;

static ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    source* data = context;
    CHECK(data->file && size);
    if (data->fail) {
        data->failed_offset = offset;
        return OOA_IO_ERROR;
    }
    CHECK(fseek(data->file, (long)offset, SEEK_SET) == 0);
    CHECK(fread(dst, 1, (size_t)size, data->file) == size);
    return OOA_OK;
}

static const struct {
    const char *id, *name;
    uint32_t track;
} choices[] = {{"TP_0002", "Alternate", 1}, {"TP_0001", "Main", 2}};

typedef struct {
    unsigned count;
    ooa_status result;
    char ids[2][sizeof("TP_0001")];
} catalogue;

static ooa_status OOA_CALL collect(void* context, const char* id, const char* name, uint32_t tracks, uint32_t uids) {
    catalogue* list = context;
    const unsigned i = list->count++;
    CHECK(i < 2 && id && !strcmp(id, choices[i].id));
    CHECK(name && !strcmp(name, choices[i].name) && tracks == 2 && uids == 2);
    memcpy(list->ids[i], id, sizeof(list->ids[i]));
    return list->result;
}

static void check_enumeration(const ooa_adm_input* input, catalogue* list) {
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    STATUS(api.adm_file_transports(input, NULL, NULL, list, &diagnostic), OOA_INVALID_ARGUMENT);
    const ooa_adm_limits limits = {.struct_size = sizeof(limits), .max_axml_bytes = 32};
    STATUS(api.adm_file_transports(input, &limits, collect, list, &diagnostic), OOA_LIMIT_EXCEEDED);
    CHECK(!list->count && diagnostic.status == OOA_LIMIT_EXCEEDED);

    source* data = input->context;
    const ooa_adm_limits metadata_only = {.struct_size = sizeof(metadata_only), .max_pcm_bytes_per_read = 1};
    STATUS(api.adm_file_transports(input, &metadata_only, collect, list, &diagnostic), OOA_OK);
    CHECK(list->count == 2);
    list->count = 0;
    data->fail = 1;
    data->failed_offset = UINT64_MAX;
    STATUS(api.adm_file_transports(input, NULL, collect, list, &diagnostic), OOA_IO_ERROR);
    CHECK(!list->count && diagnostic.status == OOA_IO_ERROR && diagnostic.stage == OOA_ADM_STAGE_CONTAINER);
    CHECK(diagnostic.byte_known && data->failed_offset != UINT64_MAX && diagnostic.byte_offset == data->failed_offset);
    data->fail = 0;

    const ooa_status results[] = {OOA_END, OOA_INVALID_STATE, OOA_OK};
    for (unsigned i = 0; i < sizeof(results) / sizeof(results[0]); ++i) {
        list->count = 0;
        list->result = results[i];
        STATUS(api.adm_file_transports(input, NULL, collect, list, &diagnostic), results[i]);
        CHECK(diagnostic.status == results[i] && !diagnostic.byte_known);
        CHECK(list->count == (results[i] == OOA_OK ? 2u : 1u));
    }
}

static void check_configuration(const ooa_adm_input* input) {
    ooa_adm_reader* reader = NULL;
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    ooa_adm_config config = {.struct_size = offsetof(ooa_adm_config, transport_id), .transport_id = "TP_0001"};
    /* An ABI 1.51 caller supplies no selection, even if the next bytes look like a valid ID. */
    STATUS(api.adm_reader_open(input, &config, &reader, &diagnostic), OOA_UNSUPPORTED);
    CHECK(!reader && diagnostic.stage == OOA_ADM_STAGE_XML);
    config.required_flags = OOA_ADM_SELECT_TRANSPORT;
    STATUS(api.adm_reader_open(input, &config, &reader, NULL), OOA_ABI_MISMATCH);
    config.struct_size = sizeof(config);
    config.required_flags = 0;
    STATUS(api.adm_reader_open(input, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_ADM_SELECT_AXML | OOA_ADM_SELECT_TRANSPORT;
    source* data = input->context;
    data->fail = 1;
    STATUS(api.adm_reader_open(input, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    data->fail = 0;
    config.required_flags = OOA_ADM_SELECT_TRANSPORT;
    config.transport_id = NULL;
    STATUS(api.adm_reader_open(input, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.transport_id = "";
    STATUS(api.adm_reader_open(input, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.transport_id = "TP_9999";
    STATUS(api.adm_reader_open(input, &config, &reader, &diagnostic), OOA_NOT_FOUND);
    CHECK(!reader && diagnostic.status == OOA_NOT_FOUND && diagnostic.stage == OOA_ADM_STAGE_BINDING);
}

static uint32_t check_block(ooa_adm_reader* reader, unsigned choice, uint32_t start, uint64_t epoch) {
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_read(reader, 144, &frame, NULL), OOA_OK);
    ooa_adm_metadata* metadata = NULL;
    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    CHECK(view.xml_carrier == OOA_ADM_XML_SXML && view.serial_documents == 3 && view.serial_document == start / 48 + 1);
    CHECK(view.transport_id && !strcmp(view.transport_id, choices[choice].id));
    CHECK(view.selected_programme && !strcmp(view.selected_programme, "APR_1001") && view.element_count == 1);
    STATUS(api.adm_binding(metadata, 0, &binding), OOA_OK);
    CHECK(binding.uid && !strcmp(binding.uid, "ATU_00000001") && !binding.chna_row_known);
    CHECK(binding.physical_track_known && binding.physical_track == choices[choice].track);

    ooa_frame_info info = INIT(ooa_frame_info);
    ooa_signal_view signal = INIT(ooa_signal_view);
    STATUS(api.frame_info(frame, &info), OOA_OK);
    CHECK(info.epoch == epoch && info.start_sample == start && info.sample_rate == 48000);
    CHECK(info.sample_count && info.sample_count <= 48 - start % 48 && info.scene_bound && info.signal_count == 1);
    STATUS(api.frame_signal(frame, 0, &signal), OOA_OK);
    CHECK(signal.signal_id == binding.signal_id && signal.sample_count == info.sample_count && signal.sample_stride);
    for (uint32_t i = 0; i < signal.sample_count; ++i) {
        const int n = (int)(start + i);
        const float expected = choices[choice].track == 1 ? -(n + 1) / 256.f :
                               (n % 2 ? -1 : 1) * (n + 257) / 512.f;
        CHECK(signal.samples[i * signal.sample_stride] == expected);
    }
    api.adm_metadata_release(metadata);
    api.frame_release(frame);
    return start + info.sample_count;
}

static void check_selection(const ooa_adm_input* input, unsigned choice, char* id) {
    const ooa_adm_config config = {.struct_size = sizeof(config), .programme_id = "APR_1001", .transport_id = id,
        .required_flags = OOA_ADM_SELECT_TRANSPORT | (choice ? OOA_ADM_SELECT_SXML : 0)};
    ooa_adm_reader* reader = NULL;
    STATUS(api.adm_reader_open(input, &config, &reader, NULL), OOA_OK);
    id[0] = '\0'; /* The host's ID is borrowed only during open. */
    ooa_adm_metadata* first = NULL;
    STATUS(api.adm_reader_metadata(reader, &first), OOA_OK);
    ooa_adm_metadata_view view = {.struct_size = offsetof(ooa_adm_metadata_view, transport_id), .transport_id = id};
    STATUS(api.adm_metadata_info(first, &view), OOA_OK);
    CHECK(view.written_size == view.struct_size && view.required_size >= sizeof(view) && view.transport_id == id);
    view.struct_size = sizeof(view);
    STATUS(api.adm_metadata_info(first, &view), OOA_OK);
    CHECK(view.written_size >= offsetof(ooa_adm_metadata_view, transport_id) + sizeof(view.transport_id));
    CHECK(view.serial_document == 1 && view.readable_frames == 144);

    uint32_t start = 0;
    while (start < 144) start = check_block(reader, choice, start, 0);
    STATUS(api.adm_reader_seek(reader, 57, 2, NULL), OOA_OK);
    start = 57;
    while (start < 144) start = check_block(reader, choice, start, 2);
    api.adm_reader_destroy(reader);
    CHECK(view.transport_id && !strcmp(view.transport_id, choices[choice].id));
    api.adm_metadata_release(first);
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    STATUS(ooa_get_api(OOA_ABI_MAJOR, 52, sizeof(api), &api), OOA_OK);
    CHECK(api.abi_minor >= 52 && api.written_size >= offsetof(ooa_api_v1, adm_file_transports) +
          sizeof(api.adm_file_transports) && api.adm_file_transports);
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_ADM_READ};
    ooa_capability_info capability = INIT(ooa_capability_info);
    STATUS(api.query_capability(&query, &capability), OOA_OK);
    source data = {0};
    ooa_adm_input input = {.struct_size = sizeof(input), .context = &data, .read_at = read_at, .byte_count = 1};
    catalogue list = {0};
    if (!strcmp(argv[1], "--disabled")) {
        CHECK(!capability.supported);
        ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
        STATUS(api.adm_file_transports(&input, NULL, collect, &list, &diagnostic), OOA_UNSUPPORTED);
        CHECK(!list.count && diagnostic.status == OOA_UNSUPPORTED);
        const ooa_adm_config config = {.struct_size = sizeof(config), .required_flags = OOA_ADM_SELECT_TRANSPORT,
            .transport_id = "TP_0001"};
        ooa_adm_reader* reader = NULL;
        STATUS(api.adm_reader_open(&input, &config, &reader, &diagnostic), OOA_UNSUPPORTED);
        CHECK(!reader && diagnostic.status == OOA_UNSUPPORTED);
        return 0;
    }
    CHECK(capability.supported);
    data.file = fopen(argv[1], "rb");
    CHECK(data.file && fseek(data.file, 0, SEEK_END) == 0);
    const long length = ftell(data.file);
    CHECK(length > 0);
    input.byte_count = (uint64_t)length;
    check_enumeration(&input, &list);
    check_configuration(&input);
    for (unsigned i = 0; i < list.count; ++i)
        check_selection(&input, i, list.ids[i]);
    CHECK(fclose(data.file) == 0);
    return 0;
}
