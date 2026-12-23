// SPDX-License-Identifier: Apache-2.0
// Stable ABI acceptance host. tools/abi_acceptance.py compiles this file once
// against each installed SDK header (ABI 1.8 or later) and runs every binary
// on every library. Each line of stdout is one JSON record:
//   {"fact": ...}   what this host saw (library, table, capability answers)
//   {"check": ...}  a contract rule with its result and source line
//   {"probe": ...}  a status sequence that must not depend on the host header;
//                   the tool compares probes across hosts and libraries
// The host never stops at a failed check, so one run lists every failure.
#include <ooa/ooa.h>
#include "../../../examples/loaded_library.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(OOA_ABI_MAJOR == 1 && OOA_ABI_MINOR >= 8, "the acceptance host needs an ABI 1.8 or later header");

#define INIT(type) {.struct_size = sizeof(type)}
#define TABLE_HEAD offsetof(ooa_api_v1, query_capability)
#define SLOT sizeof(void*)
#define CAP_PROBES 256u

static unsigned failures;

static void json_string(const char* s) {
    putchar('"');
    for (; s && *s; ++s) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c < 0x20) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}

static void record(const char* kind, const char* id, int line, const char* extra, const char* fmt, va_list args) {
    char detail[1024];
    vsnprintf(detail, sizeof(detail), fmt, args);
    printf("{\"%s\":", kind);
    json_string(id);
    printf(",\"line\":%d%s,\"detail\":", line, extra);
    json_string(detail);
    puts("}");
    fflush(stdout);
}

static int check(const char* id, int ok, int line, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    record("check", id, line, ok ? ",\"ok\":true" : ",\"ok\":false", fmt, args);
    va_end(args);
    failures += !ok;
    return ok;
}

// A probe's detail holds only values that a stable library reproduces for
// every host: statuses, counts, positions and digests, never addresses.
static void probe(const char* id, int line, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    record("probe", id, line, "", fmt, args);
    va_end(args);
}

#define CHECK(id, cond, ...) check(id, !!(cond), __LINE__, __VA_ARGS__)
#define PROBE(id, ...) probe(id, __LINE__, __VA_ARGS__)

typedef struct {
    uint64_t value;
} digest;

static void mix(digest* d, const void* data, size_t bytes) {
    const unsigned char* p = (const unsigned char*)data;
    for (size_t i = 0; i < bytes; ++i) d->value = (d->value ^ p[i]) * 1099511628211u;
}

static void mix_u64(digest* d, uint64_t v) { mix(d, &v, sizeof(v)); }

typedef struct {
    unsigned char* data;
    uint32_t size;
} bytes;

static bytes load(const char* dir, const char* name) {
    bytes b = {NULL, 0};
    char path[4096];
    if (!dir || snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) return b;
    FILE* file = fopen(path, "rb");
    if (!file) return b;
    if (fseek(file, 0, SEEK_END) == 0) {
        const long n = ftell(file);
        if (n > 0 && n < (1L << 26) && fseek(file, 0, SEEK_SET) == 0) {
            b.data = (unsigned char*)malloc((size_t)n);
            if (b.data && fread(b.data, 1, (size_t)n, file) == (size_t)n) b.size = (uint32_t)n;
        }
    }
    fclose(file);
    if (!b.size) {
        free(b.data);
        b.data = NULL;
    }
    return b;
}

// The table entry is usable only when the library wrote the whole pointer.
static int present(const ooa_api_v1* api, size_t end) { return api->written_size >= end; }
#define HAS(api, field) (present(api, offsetof(ooa_api_v1, field) + sizeof((api)->field)) && (api)->field)

/* --- Version negotiation and the function table ------------------------- */

// Bytes the library writes for a capacity: whole header fields, then whole
// function pointers, never more than its own table.
static uint32_t expected_written(uint32_t capacity, uint32_t required) {
    if (capacity >= required) return required;
    if (capacity < TABLE_HEAD) return capacity / 4 * 4;
    return (uint32_t)(TABLE_HEAD + (capacity - TABLE_HEAD) / SLOT * SLOT);
}

static int zero(const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return 0;
    return 1;
}

static int untouched(const unsigned char* p, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i)
        if (p[i] != 0xa5) return 0;
    return 1;
}

static void negotiate(ooa_api_v1* api) {
    const size_t table = sizeof(ooa_api_v1);
    unsigned char* raw = (unsigned char*)malloc(table + 64);
    if (!raw) exit(3);
    CHECK("negotiate.null_table", ooa_get_api(1, 1, (uint32_t)table, NULL) == OOA_INVALID_ARGUMENT,
          "ooa_get_api with a null table must return OOA_INVALID_ARGUMENT");

    memset(raw, 0xa5, table + 64);
    const ooa_status own = ooa_get_api(1, OOA_ABI_MINOR, (uint32_t)table, raw);
    printf("{\"fact\":\"request\",\"minor\":%u,\"status\":%d}\n", OOA_ABI_MINOR, own);
    if (own == OOA_ABI_MISMATCH) {
        CHECK("negotiate.mismatch_clears", zero(raw, table) && untouched(raw, table, table + 64),
              "a rejected request must zero exactly the given capacity (%u bytes)", (unsigned)table);
        memset(raw, 0xa5, table + 64);
        const ooa_status fallback = ooa_get_api(1, 1, (uint32_t)table, raw);
        CHECK("negotiate.fallback", fallback == OOA_OK, "requesting ABI 1.1 returned %d", fallback);
        if (fallback != OOA_OK) {
            printf("{\"fatal\":\"no function table\",\"line\":%d}\n", __LINE__);
            exit(2);
        }
    } else if (!CHECK("negotiate.header_minor", own == OOA_OK, "requesting the header ABI 1.%u returned %d",
                      OOA_ABI_MINOR, own)) {
        printf("{\"fatal\":\"no function table\",\"line\":%d}\n", __LINE__);
        exit(2);
    }
    memcpy(api, raw, table);
    const uint32_t minor = api->abi_minor, written = api->written_size, required = api->required_size;
    const char* path = ooa_loaded_library(api);
    printf("{\"fact\":\"abi\",\"header_minor\":%u,\"library_minor\":%u,\"table_bytes\":%u,"
           "\"written\":%u,\"required\":%u,\"pointer_bytes\":%u,\"library\":",
           OOA_ABI_MINOR, minor, (unsigned)table, written, required, (unsigned)SLOT);
    json_string(path);
    puts("}");
    CHECK("negotiate.version", api->abi_major == 1 && (own == OOA_OK ? minor >= OOA_ABI_MINOR : minor < OOA_ABI_MINOR),
          "abi %u.%u after a request for 1.%u returned %d", api->abi_major, minor, OOA_ABI_MINOR, own);
    CHECK("table.header", api->struct_size == table && written <= table && required >= written &&
          written >= TABLE_HEAD + SLOT, "struct_size %u written %u required %u for capacity %u",
          api->struct_size, written, required, (unsigned)table);
    CHECK("table.complete", minor < OOA_ABI_MINOR || written == table,
          "a library at ABI 1.%u wrote %u of the %u-byte table of header 1.%u", minor, written, (unsigned)table,
          OOA_ABI_MINOR);
    CHECK("table.slot_aligned", written >= TABLE_HEAD && (written - TABLE_HEAD) % SLOT == 0,
          "written_size %u does not end on a function pointer", written);
    CHECK("table.tail_untouched", untouched(raw, written, table + 64),
          "bytes after written_size %u were modified", written);
    unsigned null_slots = 0, first_null = 0;
    for (size_t at = TABLE_HEAD; at + SLOT <= written; at += SLOT) {
        void* slot;
        memcpy(&slot, raw + at, SLOT);
        if (!slot && !null_slots++) first_null = (unsigned)at;
    }
    CHECK("table.pointers", !null_slots, "%u null entries inside written_size, first at offset %u", null_slots,
          first_null);
    CHECK("table.loaded_library", path && *path, "the module holding query_capability has no file name");

    // Capacity sweep across the header, the first entry, and both table ends.
    const uint32_t capacities[] = {19, 20, (uint32_t)TABLE_HEAD - 1, (uint32_t)TABLE_HEAD,
                                   (uint32_t)(TABLE_HEAD + SLOT - 1), (uint32_t)(TABLE_HEAD + SLOT),
                                   (uint32_t)table - 1, (uint32_t)table, (uint32_t)table + 1,
                                   required - 1, required, required + 1};
    unsigned char* sweep = (unsigned char*)malloc((size_t)required + table + 128);
    if (!sweep) exit(3);
    for (size_t i = 0; i < sizeof(capacities) / sizeof(*capacities); ++i) {
        const uint32_t capacity = capacities[i];
        memset(sweep, 0xa5, (size_t)required + table + 128);
        const ooa_status s = ooa_get_api(1, 1, capacity, sweep);
        uint32_t head[3] = {0, 0, 0};
        memcpy(head, sweep, capacity < 12 ? capacity : 12);
        if (capacity < 20) {
            CHECK("negotiate.short_capacity", s == OOA_ABI_MISMATCH && zero(sweep, capacity) &&
                  untouched(sweep, capacity, capacity + 16),
                  "capacity %u returned %d", capacity, s);
            continue;
        }
        const uint32_t expect = expected_written(capacity, required);
        CHECK("negotiate.capacity", s == OOA_OK && head[0] == capacity && head[1] == expect && head[2] == required &&
              untouched(sweep, expect, (size_t)capacity + 16),
              "capacity %u: status %d struct_size %u written %u (expected %u) required %u", capacity, s, head[0],
              head[1], expect, head[2]);
    }
    free(sweep);

    memset(raw, 0xa5, table + 64);
    ooa_status s = ooa_get_api(1, minor + 1, (uint32_t)table, raw);
    CHECK("negotiate.future_minor", s == OOA_ABI_MISMATCH && zero(raw, table),
          "requesting 1.%u from a 1.%u library returned %d", minor + 1, minor, s);
    memset(raw, 0xa5, table + 64);
    s = ooa_get_api(2, 0, (uint32_t)table, raw);
    CHECK("negotiate.other_major", s == OOA_ABI_MISMATCH && zero(raw, table), "requesting 2.0 returned %d", s);
    free(raw);
}

/* --- Capability semantics ----------------------------------------------- */

static void capabilities(const ooa_api_v1* api) {
    int statuses[CAP_PROBES];
    int supported[CAP_PROBES];
    const char* version = NULL;
    unsigned outside = 0, bad_output = 0, versions = 0;
    for (uint32_t id = 0; id < CAP_PROBES; ++id) {
        ooa_capability_query q = INIT(ooa_capability_query);
        q.feature = id;
        ooa_capability_info info = INIT(ooa_capability_info);
        statuses[id] = api->query_capability(&q, &info);
        supported[id] = -1;
        if (statuses[id] == OOA_OK) {
            supported[id] = (int)info.supported;
            bad_output += info.struct_size != sizeof(info) || info.written_size > sizeof(info) ||
                          info.required_size < info.written_size || info.supported > 1 ||
                          info.written_size < offsetof(ooa_capability_info, library_version) + sizeof(void*) ||
                          !info.library_version;
            if (info.library_version) {
                if (!version) version = info.library_version;
                else versions += strcmp(version, info.library_version) != 0;
            }
        } else if (statuses[id] != OOA_UNSUPPORTED) {
            ++outside;
        }
    }
    printf("{\"fact\":\"capabilities\",\"version\":");
    json_string(version);
    printf(",\"status\":[");
    for (uint32_t id = 0; id < CAP_PROBES; ++id) printf("%s%d", id ? "," : "", statuses[id]);
    printf("],\"supported\":[");
    for (uint32_t id = 0; id < CAP_PROBES; ++id) printf("%s%d", id ? "," : "", supported[id]);
    puts("]}");
    CHECK("capability.status_domain", !outside, "%u zero-flag queries returned neither OOA_OK nor OOA_UNSUPPORTED",
          outside);
    CHECK("capability.output", !bad_output, "%u recognised features wrote an inconsistent ooa_capability_info",
          bad_output);
    CHECK("capability.version", version && !versions, "%u features reported a different library_version",
          versions);

    ooa_capability_query q = INIT(ooa_capability_query);
    ooa_capability_info info = INIT(ooa_capability_info);
    q.feature = UINT32_MAX;
    ooa_status s = api->query_capability(&q, &info);
    CHECK("capability.unknown_feature", s == OOA_UNSUPPORTED, "feature 0xffffffff returned %d", s);
    q.feature = OOA_CAP_DECODE;
    q.required_flags = 0x80000000u;
    s = api->query_capability(&q, &info);
    CHECK("capability.unknown_flag", s == OOA_UNSUPPORTED, "an unknown required flag returned %d", s);
    q.required_flags = 0;
    s = api->query_capability(NULL, &info);
    CHECK("capability.null_query", s == OOA_INVALID_ARGUMENT, "a null query returned %d", s);
    s = api->query_capability(&q, NULL);
    CHECK("capability.null_info", s == OOA_INVALID_ARGUMENT, "a null output returned %d", s);
    q.struct_size = offsetof(ooa_capability_query, feature) + sizeof(q.feature) - 1;
    s = api->query_capability(&q, &info);
    CHECK("capability.short_query", s == OOA_ABI_MISMATCH, "a query ending inside feature returned %d", s);
    q.struct_size = sizeof(q);

    unsigned char out[sizeof(ooa_capability_info) + 16];
    const uint32_t header = 3 * sizeof(uint32_t), through = offsetof(ooa_capability_info, supported) + 4;
    const uint32_t sizes[] = {header - 1, header, through};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        memset(out, 0xa5, sizeof(out));
        memcpy(out, &sizes[i], sizeof(sizes[i]));
        s = api->query_capability(&q, (ooa_capability_info*)(void*)out);
        uint32_t head[3];
        memcpy(head, out, sizeof(head));
        if (sizes[i] < header)
            CHECK("capability.short_info", s == OOA_ABI_MISMATCH, "an output of %u bytes returned %d", sizes[i], s);
        else
            CHECK("capability.short_info", s == OOA_OK && head[1] == sizes[i] && untouched(out, sizes[i], sizeof(out)),
                  "an output of %u bytes returned %d with written_size %u", sizes[i], s, head[1]);
    }
}

static unsigned supports(const ooa_api_v1* api, uint32_t feature) {
    ooa_capability_query q = INIT(ooa_capability_query);
    q.feature = feature;
    ooa_capability_info info = INIT(ooa_capability_info);
    return api->query_capability(&q, &info) == OOA_OK && info.supported;
}

static void diagnostic_text(char* text, size_t n, const ooa_diagnostic* d) {
    snprintf(text, n, "diag=%d/%u/%d byte=%u:%llu au=%u:%llu backend=%u/%u/%d", d->status, d->stage, d->detail,
             d->byte_known, (unsigned long long)(d->byte_known ? d->source_byte_offset : 0), d->au_known,
             (unsigned long long)(d->au_known ? d->access_unit : 0), d->backend_known, d->backend_stage,
             d->backend_detail);
}

/* --- Host-created frames and the scene renderer -------------------------- */

static void frames(const ooa_api_v1* api) {
    ooa_frame* frame = (ooa_frame*)(uintptr_t)1;
    ooa_status s = api->frame_create(NULL, &frame);
    CHECK("backend.frame_null", s == OOA_INVALID_ARGUMENT && !frame, "frame_create(NULL) returned %d", s);

    const float left[] = {0.25f, 0, -0.125f}, right[] = {-0.5f, 0.75f};
    const uint64_t ids[] = {13, 29};
    const ooa_plane_desc planes[] = {{sizeof(ooa_plane_desc), 13, left, 2}, {sizeof(ooa_plane_desc), 29, right, 1}};
    const ooa_speaker speakers[] = {{.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_LEFT},
                                    {.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_RIGHT}};
    ooa_element_desc bed = INIT(ooa_element_desc);
    bed.kind = OOA_DIRECT_SPEAKERS;
    bed.element_id = 7;
    bed.signal_ids = ids;
    bed.signal_count = 2;
    bed.speakers = (ooa_array){speakers, 2, sizeof(*speakers)};
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.sample_rate = 0;
    desc.sample_count = 2;
    desc.planes = (ooa_array){planes, 2, sizeof(*planes)};
    desc.elements = (ooa_array){&bed, 1, sizeof(bed)};
    frame = (ooa_frame*)(uintptr_t)1;
    s = api->frame_create(&desc, &frame);
    PROBE("backend.frame_zero_rate", "status=%d handle=%d", s, frame != NULL);
    CHECK("backend.frame_zero_rate", s < 0 && !frame, "a zero sample rate returned %d", s);

    desc.sample_rate = 48000;
    frame = NULL;
    s = api->frame_create(&desc, &frame);
    if (!CHECK("call.frame_create", s == OOA_OK && frame, "frame_create returned %d", s)) return;
    const float pcm[2][2] = {{0.25f, -0.125f}, {-0.5f, 0.75f}};
    unsigned mismatched = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        ooa_signal_view signal = INIT(ooa_signal_view);
        s = api->frame_signal(frame, i, &signal);
        mismatched += s != OOA_OK || signal.sample_count != 2 || signal.signal_id != ids[i] || !signal.samples ||
                      signal.samples[0] != pcm[i][0] || signal.samples[signal.sample_stride] != pcm[i][1];
    }
    CHECK("call.frame_roundtrip", !mismatched, "%u of 2 planes differ from the host's samples", mismatched);
    ooa_signal_view signal = INIT(ooa_signal_view);
    s = api->frame_signal(frame, 2, &signal);
    PROBE("backend.frame_signal_range", "status=%d", s);

    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.sample_rate = 48000;
    cfg.layout = OOA_STEREO;
    ooa_renderer* renderer = (ooa_renderer*)(uintptr_t)1;
    s = api->renderer_create(NULL, &renderer);
    CHECK("backend.renderer_null", s == OOA_INVALID_ARGUMENT && !renderer, "renderer_create(NULL) returned %d", s);
    renderer = (ooa_renderer*)(uintptr_t)1;
    s = api->renderer_create(&cfg, &renderer);
    const unsigned available = supports(api, OOA_CAP_SCENE_RENDER);
    PROBE("backend.renderer_stereo", "available=%u status=%d", available, s);
    if (!available) {
        CHECK("backend.renderer_disabled", s == OOA_UNSUPPORTED && !renderer,
              "renderer_create without scene rendering returned %d", s);
    } else if (CHECK("call.renderer_create", s == OOA_OK && renderer, "renderer_create returned %d", s)) {
        float out[2][4];
        memset(out, 0, sizeof(out));
        float* channels[] = {out[0], out[1]};
        ooa_audio_buffer buffer = {sizeof(buffer), 2, 4, channels, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        s = api->renderer_process(renderer, NULL, &buffer, &result);
        PROBE("backend.renderer_null_frame", "status=%d", s);
        CHECK("backend.renderer_null_frame", s == OOA_INVALID_ARGUMENT, "a null frame returned %d", s);
        s = api->renderer_process(renderer, frame, &buffer, &result);
        CHECK("call.render_stereo", s == OOA_OK && result.output_frames == 2 && out[0][0] == pcm[0][0] &&
              out[0][1] == pcm[0][1] && out[1][0] == pcm[1][0] && out[1][1] == pcm[1][1],
              "status %d with %u frames", s, result.output_frames);
        api->renderer_destroy(renderer);
    }
    api->frame_release(frame);
}

/* --- Decoder sessions ---------------------------------------------------- */

static void frame_digest(const ooa_api_v1* api, const ooa_frame* frame, digest* d, uint64_t* samples) {
    ooa_frame_info info = INIT(ooa_frame_info);
    if (api->frame_info(frame, &info) != OOA_OK) return;
    mix_u64(d, info.sample_rate);
    mix_u64(d, (uint64_t)info.start_sample);
    for (uint32_t i = 0; i < info.signal_count; ++i) {
        ooa_signal_view v = INIT(ooa_signal_view);
        if (api->frame_signal(frame, i, &v) != OOA_OK || !v.samples) continue;
        mix_u64(d, v.signal_id);
        for (uint32_t n = 0; n < v.sample_count; ++n) mix(d, &v.samples[(size_t)n * v.sample_stride], sizeof(float));
        *samples += v.sample_count;
    }
}

// Byte-stream decode to the end. Returns the status sequence in text.
static void decode(const ooa_api_v1* api, const bytes* input, const char* id, int line) {
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.input_mode = OOA_BYTE_STREAM;
    config.intent = OOA_BASE_AUDIO;
    config.epoch = 5;
    ooa_decoder* dec = NULL;
    ooa_status s = api->decoder_create(&config, &dec);
    if (s != OOA_OK) {
        probe(id, line, "create=%d", s);
        return;
    }
    ooa_input in = INIT(ooa_input);
    in.bytes = input->data;
    in.byte_count = input->size;
    in.epoch = 5;
    uint64_t consumed = 0;
    const ooa_status pushed = api->decoder_push(dec, &in, &consumed);
    const ooa_status finished = api->decoder_finish(dec);
    digest d = {14695981039346656037u};
    uint64_t samples = 0;
    unsigned frames = 0, configs = 0;
    ooa_status last = OOA_OK;
    for (unsigned i = 0; i < 256; ++i) {
        ooa_frame* frame = NULL;
        last = api->decoder_receive(dec, &frame);
        if (last == OOA_CONFIG_CHANGED) {
            ooa_stream_config pending = INIT(ooa_stream_config);
            if (api->decoder_pending_config(dec, &pending) != OOA_OK ||
                api->decoder_accept_config(dec, pending.config_id, 5) != OOA_OK)
                break;
            ++configs;
        } else if (last == OOA_OK && frame) {
            ++frames;
            frame_digest(api, frame, &d, &samples);
            api->frame_release(frame);
        } else {
            break;
        }
    }
    ooa_diagnostic diag = INIT(ooa_diagnostic);
    char text[256] = "diag=none";
    if (api->decoder_diagnostic(dec, &diag) == OOA_OK) diagnostic_text(text, sizeof(text), &diag);
    probe(id, line, "push=%d consumed=%llu finish=%d configs=%u frames=%u samples=%llu end=%d pcm=%016llx %s", pushed,
          (unsigned long long)consumed, finished, configs, frames, (unsigned long long)samples, last,
          (unsigned long long)d.value, text);
    api->decoder_destroy(dec);
}

static void decoder(const ooa_api_v1* api, const char* fixtures) {
    ooa_decoder* dec = (ooa_decoder*)(uintptr_t)1;
    ooa_status s = api->decoder_create(NULL, &dec);
    CHECK("backend.decoder_null", s == OOA_INVALID_ARGUMENT && !dec, "decoder_create(NULL) returned %d", s);
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.intent = OOA_BASE_AUDIO;
    dec = (ooa_decoder*)(uintptr_t)1;
    s = api->decoder_create(&config, &dec);
    const unsigned available = supports(api, OOA_CAP_DECODE);
    PROBE("backend.decoder_create", "available=%u status=%d", available, s);
    if (!available) {
        CHECK("backend.decoder_disabled", s == OOA_UNSUPPORTED && !dec,
              "decoder_create without a decoding backend returned %d", s);
        return;
    }
    if (!CHECK("call.decoder_create", s == OOA_OK && dec, "decoder_create returned %d", s)) return;
    ooa_input in = INIT(ooa_input);
    const unsigned char one = 0;
    in.bytes = &one;
    in.byte_count = 1;
    in.pts = (ooa_time){0, {1, 0}, 1, 0};
    uint64_t consumed = 7;
    s = api->decoder_push(dec, &in, &consumed);
    CHECK("backend.decoder_bad_time", s == OOA_INVALID_ARGUMENT && !consumed,
          "a zero time base denominator returned %d and consumed %llu", s, (unsigned long long)consumed);
    api->decoder_destroy(dec);

    bytes ac3 = load(fixtures, "c_api_mono.ac3");
    if (!ac3.size) {
        PROBE("call.decode_ac3", "fixture=missing");
        return;
    }
    decode(api, &ac3, "call.decode_ac3", __LINE__);
    for (uint32_t i = 8; i < ac3.size; ++i) ac3.data[i] ^= 0x5a;
    decode(api, &ac3, "backend.decode_corrupt_ac3", __LINE__);
    free(ac3.data);
}

/* --- TrueHD reader --------------------------------------------------------- */

typedef struct {
    digest pcm;
    unsigned blocks, frames, oks, needs;
    ooa_status error;
    uint32_t consumed;
} truehd_run;

static void truehd_block(truehd_run* r, const ooa_truehd_block* b) {
    ++r->blocks;
    r->frames += b->frames;
    mix_u64(&r->pcm, (uint64_t)b->output_sample);
    mix_u64(&r->pcm, b->channels);
    mix_u64(&r->pcm, b->substream_mask);
    for (uint32_t c = 0; c < b->channels && b->planes; ++c) mix(&r->pcm, b->planes[c], b->frames * sizeof(float));
    for (uint32_t c = 0; c < b->channels && b->slots; ++c) mix(&r->pcm, &b->slots[c], sizeof(ooa_slot));
    for (uint32_t c = 0; c < b->channels && b->speaker_roles; ++c) mix_u64(&r->pcm, b->speaker_roles[c]);
}

static truehd_run truehd_decode(const ooa_api_v1* api, ooa_truehd_config c, const bytes* input, uint32_t chunk,
                                ooa_diagnostic* diag) {
    truehd_run r = {{14695981039346656037u}, 0, 0, 0, 0, OOA_OK, 0};
    if (diag) diag->struct_size = 0;
    ooa_truehd_reader* reader = NULL;
    ooa_status s = api->truehd_create(&c, &reader);
    if (s != OOA_OK) {
        r.error = s;
        return r;
    }
    while (r.consumed < input->size) {
        uint32_t n = input->size - r.consumed, used = 0;
        if (chunk && n > chunk) n = chunk;
        ooa_truehd_block b = INIT(ooa_truehd_block);
        s = api->truehd_push(reader, input->data + r.consumed, n, &used, &b);
        r.consumed += used;
        if (s == OOA_OK) {
            ++r.oks;
            truehd_block(&r, &b);
        } else if (s == OOA_NEED_INPUT) {
            ++r.needs;
        } else {
            r.error = s;
            break;
        }
        if (!used && s != OOA_OK) break;
    }
    for (unsigned i = 0; r.error == OOA_OK && i < 64; ++i) {
        ooa_truehd_block b = INIT(ooa_truehd_block);
        s = api->truehd_finish(reader, &b);
        if (s == OOA_OK) truehd_block(&r, &b);
        else if (s != OOA_END) r.error = s;
        if (s != OOA_OK) break;
    }
    if (diag) {
        *diag = (ooa_diagnostic)INIT(ooa_diagnostic);
        if (api->truehd_diagnostic(reader, diag) != OOA_OK) diag->struct_size = 0;
    }
    api->truehd_destroy(reader);
    return r;
}

static void truehd_probe(const ooa_api_v1* api, const char* id, int line, ooa_truehd_config c, const bytes* input,
                         uint32_t chunk) {
    ooa_diagnostic diag;
    const truehd_run r = truehd_decode(api, c, input, chunk, &diag);
    char text[256] = "diag=none";
    if (diag.struct_size) diagnostic_text(text, sizeof(text), &diag);
    probe(id, line, "error=%d consumed=%u blocks=%u frames=%u pcm=%016llx %s", r.error, r.consumed, r.blocks,
          r.frames, (unsigned long long)r.pcm.value, text);
}

static ooa_truehd_config truehd_config(uint32_t presentation) {
    ooa_truehd_config c = INIT(ooa_truehd_config);
    c.epoch = 9;
    c.presentation = presentation;
    c.layout = OOA_TRUEHD_SIGNALS;
    return c;
}

static void truehd(const ooa_api_v1* api, const char* fixtures) {
    if (!HAS(api, truehd_create) || !HAS(api, truehd_diagnostic)) {
        PROBE("backend.truehd_entries", "absent");
        return;
    }
    ooa_truehd_reader* reader = (ooa_truehd_reader*)(uintptr_t)1;
    ooa_status s = api->truehd_create(NULL, &reader);
    CHECK("backend.truehd_null", s == OOA_INVALID_ARGUMENT && !reader, "truehd_create(NULL) returned %d", s);
    const unsigned available = supports(api, OOA_CAP_TRUEHD_DECODE);
    ooa_truehd_config c = truehd_config(OOA_TRUEHD_TWO);
    reader = (ooa_truehd_reader*)(uintptr_t)1;
    s = api->truehd_create(&c, &reader);
    PROBE("backend.truehd_create", "available=%u status=%d", available, s);
    if (!available) {
        CHECK("backend.truehd_disabled", s == OOA_UNSUPPORTED && !reader, "truehd_create returned %d", s);
        return;
    }
    if (!CHECK("call.truehd_create", s == OOA_OK && reader, "truehd_create returned %d", s)) return;
    api->truehd_destroy(reader);

    bytes mixed = load(fixtures, "mixed.thd"), timeline = load(fixtures, "timeline.thd");
    if (!mixed.size || !timeline.size) {
        PROBE("call.truehd_fixtures", "missing");
        free(mixed.data);
        free(timeline.data);
        return;
    }
    static const char* const names[] = {"call.truehd_two", "call.truehd_six", "call.truehd_eight"};
    for (uint32_t p = OOA_TRUEHD_TWO; p <= OOA_TRUEHD_EIGHT; ++p)
        truehd_probe(api, names[p], __LINE__, truehd_config(p), &mixed, 0);

    const ooa_truehd_config fourth = truehd_config(OOA_TRUEHD_FOURTH);
    const truehd_run whole = truehd_decode(api, fourth, &timeline, 0, NULL);
    const truehd_run chunks = truehd_decode(api, fourth, &timeline, 7, NULL);
    PROBE("call.truehd_fourth", "error=%d blocks=%u frames=%u pcm=%016llx", whole.error, whole.blocks, whole.frames,
          (unsigned long long)whole.pcm.value);
    CHECK("call.truehd_chunking", whole.error == OOA_OK && chunks.error == OOA_OK && whole.blocks &&
          whole.pcm.value == chunks.pcm.value && whole.frames == chunks.frames,
          "whole input: %d, %u frames; 7-byte chunks: %d, %u frames", whole.error, whole.frames, chunks.error,
          chunks.frames);

    // Errors reported by the backend: truncation, corruption and a refused presentation.
    bytes cut = {timeline.data, timeline.size / 2 + 3};
    ooa_diagnostic diag;
    const truehd_run truncated = truehd_decode(api, fourth, &cut, 0, &diag);
    CHECK("backend.truehd_truncated", truncated.error == OOA_TRUNCATED && diag.struct_size &&
          diag.status == OOA_TRUNCATED && diag.epoch == fourth.epoch && diag.byte_known,
          "finish after %u of %u bytes returned %d, diagnostic status %d", cut.size, timeline.size, truncated.error,
          diag.status);
    truehd_probe(api, "backend.truehd_truncated", __LINE__, fourth, &cut, 0);
    for (uint32_t i = 16; i < 48 && i < timeline.size; ++i) timeline.data[i] ^= 0xff;
    truehd_probe(api, "backend.truehd_corrupt", __LINE__, fourth, &timeline, 0);
    truehd_probe(api, "backend.truehd_auto", __LINE__, truehd_config(OOA_TRUEHD_AUTO), &mixed, 0);
    free(mixed.data);
    free(timeline.data);
}

int main(int argc, char** argv) {
    const char* fixtures = argc > 1 ? argv[1] : NULL;
    ooa_api_v1 api;
    memset(&api, 0, sizeof(api));
    negotiate(&api);
    capabilities(&api);
    frames(&api);
    decoder(&api, fixtures);
    truehd(&api, fixtures);
    printf("{\"done\":true,\"failures\":%u}\n", failures);
    return failures ? 1 : 0;
}
