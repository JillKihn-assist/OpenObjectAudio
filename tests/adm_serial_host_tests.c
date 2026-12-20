// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>
#include "fixtures/adm_serial.h"

#include <math.h>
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
static const uint64_t epoch = UINT64_C(4294967301);
static const float pcm[] = {-.5f, .25f, -.25f, .125f, .5f, -.75f, .75f, -.125f, -.5f, .25f};

static const char update[] =
    SADM_FRAME("2", "00004", "intermediate") "timeReference='local' countToFull='3'><changedIDs>"
    "<audioProgrammeIDRef status='changed'>APR_1001</audioProgrammeIDRef>"
    "<audioChannelFormatIDRef status='extended'>AC_00031001</audioChannelFormatIDRef>"
    "</changedIDs></frameFormat>" SADM_METADATA SADM_PROGRAMME("second") SADM_CHANNEL("2", "-30") SADM_END_FRAME;
static const char missing_static[] =
    SADM_FRAME("4_02", "00012", "divided") "timeReference='local' numMetadataChunks='2'/>"
    SADM_METADATA SADM_CHANNEL("4", "45") SADM_END_FRAME;
static const char first_chunk[] =
    SADM_FRAME("5_01", "00016", "divided") "timeReference='local' numMetadataChunks='2' countToSameChunk='2'>"
    "<chunkAdmElement>audioProgramme</chunkAdmElement><chunkAdmElement>audioContent</chunkAdmElement>"
    "<chunkAdmElement>audioObject</chunkAdmElement><chunkAdmElement>audioPackFormat</chunkAdmElement>"
    "<chunkAdmElement>audioTrackUID</chunkAdmElement></frameFormat>"
    SADM_TRANSPORTS SADM_METADATA SADM_STATIC_ELEMENTS SADM_END_FRAME;
static const char last_chunk[] =
    SADM_FRAME("5_02", "00016", "divided") "timeReference='local' numMetadataChunks='2'/>"
    SADM_METADATA SADM_CHANNEL("5", "15") SADM_END_FRAME;

static void text_is(const char* actual, const char* expected) {
    if (!actual || strcmp(actual, expected)) {
        fprintf(stderr, "expected '%s', got '%s'\n", expected, actual ? actual : "(absent)");
        exit(1);
    }
}

static void check_scene(const ooa_frame* scene, const ooa_adm_metadata* metadata,
                        uint64_t expected_epoch, int64_t start, uint32_t count, const float* input) {
    ooa_frame_info info = INIT(ooa_frame_info);
    STATUS(api.frame_info(scene, &info), OOA_OK);
    CHECK(info.profile == OOA_SCENE_PROFILE && info.sample_rate == 48000 && info.epoch == expected_epoch);
    CHECK(info.start_sample == start && info.sample_count == count);
    CHECK(info.scene_bound == (metadata != NULL));
    if (!metadata) {
        CHECK(!info.element_count && !info.signal_count && !info.update_count);
        return;
    }
    CHECK(info.element_count == 1 && info.signal_count == 1 && info.update_count == 1);
#if OOA_ABI_MINOR >= 52
    if (api.abi_minor >= 52) {
        ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
        STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
        text_is(view.transport_id, "TP_0002");
    }
#endif
    ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
    ooa_element_view object = INIT(ooa_element_view);
    ooa_signal_view signal = INIT(ooa_signal_view);
    STATUS(api.adm_binding(metadata, 0, &binding), OOA_OK);
    STATUS(api.frame_element(scene, 0, &object), OOA_OK);
    STATUS(api.frame_signal(scene, 0, &signal), OOA_OK);
    text_is(binding.uid, "ATU_00000001");
    CHECK(binding.physical_track_known && binding.physical_track == 2);
    CHECK(object.kind == OOA_OBJECT && object.element_id == binding.element_id);
    CHECK(object.signal_count == 1 && object.signal_ids[0] == binding.signal_id);
    CHECK(signal.signal_id == binding.signal_id && signal.sample_count == count && signal.sample_stride);
    for (uint32_t i = 0; i < count; ++i)
        CHECK(signal.samples[i * signal.sample_stride] == input[2 * i + 1]);
}

static void check_motion(const ooa_frame* scene, int64_t begin, double first, double last) {
    ooa_update_view motion = INIT(ooa_update_view);
    STATUS(api.frame_update(scene, 0, &motion), OOA_OK);
    CHECK(motion.kind == OOA_ADM_POLAR && motion.absolute_time_known);
    CHECK(motion.begin_sample == begin);
    if (first != last) CHECK(motion.end_sample == begin + 4);
    CHECK(motion.first.position.x == first && motion.last.position.x == last);
}

static uint32_t remaining(const ooa_adm_serial_reader* reader) {
    uint32_t count = UINT32_MAX;
    STATUS(api.adm_serial_remaining(reader, &count), OOA_OK);
    return count;
}

static ooa_adm_serial_view push(ooa_adm_serial_reader* reader, const char* document) {
    /* The XML is a byte range borrowed only during push. */
    const size_t size = strlen(document);
    uint8_t* xml = malloc(size);
    CHECK(xml);
    memcpy(xml, document, size);
    ooa_adm_serial_view view = INIT(ooa_adm_serial_view);
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    const ooa_status result = api.adm_serial_push(reader, xml, size, &view, &diagnostic);
    free(xml);
    if (result != OOA_OK) {
        fprintf(stderr, "push returned %d: %s\n", (int)result, diagnostic.message);
        exit(1);
    }
    CHECK(remaining(reader) == view.sample_count);
    return view;
}

static ooa_frame* read_pcm(ooa_adm_serial_reader* reader, const float* samples, uint32_t capacity) {
    ooa_frame* scene = NULL;
    STATUS(api.adm_serial_read(reader, samples, capacity, &scene, NULL), OOA_OK);
    CHECK(scene);
    return scene;
}

static void check_waiting(ooa_adm_serial_reader* reader, ooa_adm_serial_view view,
                          uint64_t expected_epoch, int64_t start) {
    CHECK(view.status == OOA_ADM_SERIAL_WAITING && view.epoch == expected_epoch);
    CHECK(view.start_sample == start && view.sample_count == 4);
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_serial_metadata(reader, &metadata), OOA_NOT_FOUND);
    CHECK(!metadata);
    ooa_frame* scene = read_pcm(reader, pcm, 4);
    check_scene(scene, NULL, expected_epoch, start, 4, NULL);
    api.frame_release(scene);
}

static void check_flow(ooa_adm_serial_reader* reader) {
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    ooa_adm_serial_view short_view = {.struct_size = offsetof(ooa_adm_serial_view, sample_count)};
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1,
                               &short_view, NULL), OOA_ABI_MISMATCH);
    CHECK(remaining(reader) == 0);
    ooa_adm_serial_view view = push(reader, adm_serial_full);
    CHECK(view.status == OOA_ADM_SERIAL_PRESENTED && view.type == OOA_ADM_SERIAL_FULL);
    CHECK(view.counter == 1 && view.start_sample == 0 && view.sample_count == 4 && view.epoch == epoch);
    CHECK(view.time_reference == OOA_ADM_SERIAL_LOCAL && view.transport_tracks && !view.count_to_full_known);
    text_is(view.frame_format_id, "FF_00000001");
    text_is(view.flow_id, SADM_FLOW);
    text_is(view.start, "16:00:00.00000S48000");
    text_is(view.duration, SADM_DURATION);

    ooa_adm_metadata* original = NULL;
    ooa_adm_programme_view programme = INIT(ooa_adm_programme_view);
    STATUS(api.adm_serial_metadata(reader, &original), OOA_OK);
    STATUS(api.adm_programme(original, 0, &programme), OOA_OK);
    float input[] = {pcm[0], NAN};
    ooa_frame* scene = NULL;
    STATUS(api.adm_serial_read(reader, input, 1, &scene, &diagnostic), OOA_CORRUPT);
    CHECK(!scene && diagnostic.stage == OOA_ADM_STAGE_READER && remaining(reader) == 4);
    input[1] = pcm[1];
    ooa_frame* held = read_pcm(reader, input, 1);
    input[1] = 0;
    STATUS(api.adm_serial_push(reader, (const uint8_t*)update, sizeof(update) - 1, &view, &diagnostic),
           OOA_INVALID_ARGUMENT);
    CHECK(diagnostic.stage == OOA_ADM_STAGE_READER && remaining(reader) == 3);
    scene = read_pcm(reader, pcm + 2, 4); /* Only three samples belong to this interval. */
    check_scene(scene, original, epoch, 1, 3, pcm + 2);
    api.frame_release(scene);
    scene = held;
    STATUS(api.adm_serial_read(reader, pcm, 4, &scene, NULL), OOA_END);
    CHECK(!scene);

    view = push(reader, update);
    CHECK(view.status == OOA_ADM_SERIAL_PRESENTED && view.type == OOA_ADM_SERIAL_INTERMEDIATE);
    CHECK(view.counter == 2 && !view.transport_tracks && view.start_sample == 4 && view.epoch == epoch);
    CHECK(view.count_to_full_known && view.count_to_full == 3 && view.change_count == 2);
    const char* id = NULL;
    uint32_t change = 0;
    STATUS(api.adm_serial_change(reader, 0, &id, &change), OOA_OK);
    text_is(id, "APR_1001");
    CHECK(change == OOA_ADM_SERIAL_CHANGED);
    STATUS(api.adm_serial_change(reader, 1, &id, &change), OOA_OK);
    text_is(id, "AC_00031001");
    CHECK(change == OOA_ADM_SERIAL_EXTENDED);
    STATUS(api.adm_serial_change(reader, 2, &id, &change), OOA_NOT_FOUND);
    ooa_adm_metadata* current = NULL;
    ooa_adm_programme_view changed = INIT(ooa_adm_programme_view);
    STATUS(api.adm_serial_metadata(reader, &current), OOA_OK);
    STATUS(api.adm_programme(current, 0, &changed), OOA_OK);
    text_is(changed.name, "second");
    scene = read_pcm(reader, pcm, 4);
    check_scene(scene, current, epoch, 4, 4, pcm);
    check_motion(scene, 4, 30, -30);
    api.frame_release(scene);
    api.adm_metadata_release(current);

    /* Frame 3 was lost. The last chunk of frame 4 cannot reuse frame 2's
       objects, but its sample time still uses the known programme origin. */
    check_waiting(reader, push(reader, missing_static), epoch + 1, 12);
    view = push(reader, first_chunk);
    CHECK(view.type == OOA_ADM_SERIAL_DIVIDED && view.status == OOA_ADM_SERIAL_PARTIAL);
    CHECK(view.chunk == 1 && view.chunk_count == 2 && view.epoch == epoch + 1 && view.sample_count == 0);
    CHECK(view.count_to_same_chunk_known && view.count_to_same_chunk == 2 && view.chunk_element_count == 5);
    STATUS(api.adm_serial_chunk_element(reader, 0, &id), OOA_OK);
    text_is(id, "audioProgramme");
    STATUS(api.adm_serial_chunk_element(reader, 4, &id), OOA_OK);
    text_is(id, "audioTrackUID");
    STATUS(api.adm_serial_chunk_element(reader, 5, &id), OOA_NOT_FOUND);
    view = push(reader, last_chunk);
    CHECK(view.status == OOA_ADM_SERIAL_RESYNCHRONISED && view.chunk == 2 && !view.transport_tracks);
    CHECK(view.epoch == epoch + 1 && view.start_sample == 16 && view.sample_count == 4);
    STATUS(api.adm_serial_metadata(reader, &current), OOA_OK);
    scene = read_pcm(reader, pcm, 2);
    check_scene(scene, current, epoch + 1, 16, 2, pcm);
    check_motion(scene, 16, 15, 15);
    api.frame_release(scene);
    api.adm_metadata_release(current);

    /* Reset drops unread PCM and the programme origin. */
    STATUS(api.adm_serial_reset(reader), OOA_OK);
    CHECK(remaining(reader) == 0);
    check_waiting(reader, push(reader, update), epoch + 2, INT64_C(16) * 3600 * 48000 + 4);
    /* An invalid document drops the last good snapshot. The next update,
       even with the expected counter, must wait for a new complete frame. */
    short_view.struct_size = offsetof(ooa_adm_serial_view, chunk);
    short_view.chunk = UINT32_MAX;
    STATUS(api.adm_serial_push(reader, (const uint8_t*)adm_serial_full, sizeof(adm_serial_full) - 1,
                               &short_view, NULL), OOA_OK);
    CHECK(short_view.status == OOA_ADM_SERIAL_RESYNCHRONISED && short_view.epoch == epoch + 3);
    CHECK(short_view.sample_count == 4 && short_view.written_size == short_view.struct_size &&
          short_view.required_size >= sizeof(short_view) && short_view.chunk == UINT32_MAX);
    api.frame_release(read_pcm(reader, pcm, 4));
    const uint8_t broken[] = "<frame>";
    STATUS(api.adm_serial_push(reader, broken, sizeof(broken) - 1, &view, &diagnostic), OOA_CORRUPT);
    CHECK(diagnostic.status == OOA_CORRUPT && diagnostic.stage == OOA_ADM_STAGE_XML && diagnostic.message_bytes);
    check_waiting(reader, push(reader, update), epoch + 4, INT64_C(16) * 3600 * 48000 + 4);
    api.adm_serial_destroy(reader);
    text_is(programme.name, "first");
    check_scene(held, original, epoch, 0, 1, pcm);
    api.frame_release(held);
    api.adm_metadata_release(original);
}

int main(int argc, char** argv) {
    CHECK(argc == 1 || (argc == 2 && !strcmp(argv[1], "--disabled")));
    STATUS(ooa_get_api(OOA_ABI_MAJOR, 50, sizeof(api), &api), OOA_OK);
    CHECK(api.abi_minor >= 50 && api.written_size >=
          offsetof(ooa_api_v1, adm_serial_chunk_element) + sizeof(api.adm_serial_chunk_element));
    CHECK(api.adm_serial_create && api.adm_serial_destroy && api.adm_serial_push && api.adm_serial_read &&
          api.adm_serial_remaining && api.adm_serial_reset && api.adm_serial_metadata &&
          api.adm_serial_change && api.adm_serial_chunk_element);
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_ADM_READ};
    ooa_capability_info capability = INIT(ooa_capability_info);
    STATUS(api.query_capability(&query, &capability), OOA_OK);
    char transport[] = "TP_0002";
    const ooa_adm_serial_config config = {.struct_size = sizeof(config), .sample_rate = 48000, .channels = 2,
        .programme_id = "APR_1001", .transport_id = transport, .epoch = epoch};
    ooa_adm_serial_reader* reader = NULL;
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    if (argc == 2) {
        CHECK(!capability.supported);
        STATUS(api.adm_serial_create(&config, &reader, &diagnostic), OOA_UNSUPPORTED);
        CHECK(!reader && diagnostic.status == OOA_UNSUPPORTED);
        return 0;
    }
    CHECK(capability.supported);
    STATUS(api.adm_serial_create(&config, &reader, &diagnostic), OOA_OK);
    memcpy(transport, "TP_0001", sizeof(transport));
    check_flow(reader);
    return 0;
}
