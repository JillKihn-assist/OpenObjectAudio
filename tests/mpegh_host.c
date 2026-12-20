// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define END_FIELD(T, field) (offsetof(T, field) + sizeof(((T*)0)->field))

static ooa_api_v1 api;
static const uint64_t epoch = UINT64_C(0x10000002a);

/* MHAS label 5. The middle AU (VARIABLE[0]) contributes only its overlap
   to the last SHORT frame. PCM probes below use fixtures/mpegh_fd.reference. */
static const uint8_t stream[] = {
    0x38, 0x10, 0x07, 0x0b, 0x19, 0x00, 0x80, 0x02, 0x02, 0x00,
    0xe1, 0x58, 0x10, 0x02, 0xa0, 0x60,
    0x58, 0x10, 0x07, 0x88, 0x06, 0x2f, 0x03, 0xa9, 0xa0, 0x60,
    0xe1, 0x58, 0x10, 0x02, 0xa4, 0x00,
    0x58, 0x10, 0x19, 0x88, 0x0c, 0x90, 0x9c, 0x17, 0xd8, 0x5f, 0x2d, 0x16, 0x88, 0xdc,
    0x90, 0x8b, 0x28, 0xc0, 0x00, 0x03, 0xf1, 0xa4, 0x78, 0xf5, 0xbf, 0x37, 0x3e, 0xc0,
    0xe1, 0x58, 0x10, 0x02, 0x81, 0x30,
    0x58, 0x10, 0x07, 0x88, 0x06, 0x2f, 0x03, 0xa9, 0xa0, 0x60
};
static const uint32_t offsets[] = {0, 10, 16, 26, 32, 60, 66, sizeof(stream)};

static ooa_mpegh_reader* create(ooa_mpegh_config config, ooa_status expected) {
    ooa_mpegh_reader* reader = (ooa_mpegh_reader*)1;
    CHECK(api.mpegh_create(&config, &reader) == expected);
    CHECK((reader != NULL) == (expected == OOA_OK));
    return reader;
}

static void push(ooa_mpegh_reader* reader, const uint8_t* data, uint32_t size, ooa_mpegh_block* block,
                 ooa_status expected, uint32_t bytes) {
    uint32_t used = UINT32_MAX;
    ooa_status status = api.mpegh_push(reader, data, size, &used, block);
    if (status != expected || used != bytes) {
        fprintf(stderr, "push(%u) returned %d and consumed %u, expected %d and %u\n",
                size, status, used, expected, bytes);
        exit(1);
    }
}

/* Capacities end on field boundaries. A pre-1.70 library only knows trim_end. */
static void check_view(const ooa_mpegh_block* b, size_t capacity) {
    const size_t full_size = api.abi_minor >= 70 ? sizeof(*b) : END_FIELD(ooa_mpegh_block, trim_end);
    CHECK(b->struct_size == capacity && b->required_size >= full_size);
    CHECK(b->written_size == (capacity < full_size ? capacity : full_size));
    for (size_t i = capacity; i < sizeof(*b); ++i) CHECK(((const unsigned char*)b)[i] == 0xa5);
}

static void samples(const ooa_mpegh_block* b, const double expected[3][2]) {
    const uint32_t probes[] = {0, 321, b->frames - 1};
    CHECK(b->pcm && b->sample_rate == 48000 && b->channels == 2);
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned ch = 0; ch < 2; ++ch)
            CHECK(fabs(b->pcm[2 * probes[i] + ch] - expected[i][ch]) < 5e-8);
}

static void packets(ooa_mpegh_reader* reader, uint64_t current, int split) {
    static const double first[][2] = {{0.010971034925, 0}, {0.010789738226, 0}, {-0.088320502665, 0}};
    static const double last[][2] = {
        {0.007228865787, -0.009529363436}, {0.031183253082, 0.024561555018}, {-0.031526340249, 0.000573857419}
    };
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    for (unsigned i = 0; i + 1 < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        const uint32_t end = offsets[i + 1];
        const int frame = i && !(i % 2);
        uint32_t pos = offsets[i];
        if (split) {
            while (pos + 1 < end) {
                push(reader, stream + pos, 1, &b, OOA_NEED_INPUT, 1);
                ++pos;
            }
        }
        /* The following packet stays with the caller, even on NEED_INPUT. */
        push(reader, stream + pos, sizeof(stream) - pos, &b, frame ? OOA_OK : OOA_NEED_INPUT, end - pos);
        if (!frame) continue;
        check_view(&b, sizeof(b));
#if OOA_ABI_MINOR >= 70
        if (api.abi_minor >= 70) {
            CHECK(b.cicp_layout == 2 && b.channels == 2 && b.speaker_roles);
            CHECK(b.cicp_speakers && b.cicp_speakers[0] == 0 && b.cicp_speakers[1] == 1);
            CHECK(b.speaker_roles[0] == OOA_FRONT_LEFT && b.speaker_roles[1] == OOA_FRONT_RIGHT);
        }
#endif
        CHECK(b.epoch == current && b.label == 5 && b.independent && !b.preroll_count);
        CHECK(b.source_byte_offset == offsets[i] && b.source_bytes == end - offsets[i]);
        CHECK(b.access_unit == i / 2 - 1 && b.start_sample == (i == 2 ? 0 : 928));
        if (i == 2) {
            CHECK(b.trim_start == 96 && !b.trim_end && b.frames == 928);
            samples(&b, first);
        } else if (i == 4) {
            CHECK(b.trim_start == 1024 && !b.trim_end && !b.frames && !b.pcm);
        } else {
            CHECK(!b.trim_start && b.trim_end == 304 && b.frames == 720);
            samples(&b, last);
        }
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    push(reader, stream, sizeof(stream), &b, OOA_INVALID_STATE, 0);
}

static void errors(ooa_mpegh_reader* reader) {
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    const uint8_t sync[] = {0xc0, 0x01, 0xa4};
    CHECK(api.mpegh_reset(reader, epoch + 1) == OOA_OK);
    push(reader, stream, sizeof(stream), &b, OOA_NEED_INPUT, 10);
    push(reader, stream + 16, 10, &b, OOA_OK, 10);
    push(reader, sync, 2, &b, OOA_NEED_INPUT, 2);
    push(reader, sync + 2, 1, &b, OOA_CORRUPT, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_CORRUPT);
    push(reader, stream, sizeof(stream), &b, OOA_CORRUPT, 0);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_CORRUPT && d.message && d.message[0]);
    CHECK(d.stage == OOA_STAGE_FRAMING && d.epoch == epoch + 1 && d.byte_known && d.source_byte_offset == 20);
    CHECK(d.au_known && d.access_unit == 1 && d.sample_known && d.sample == 1024);

    /* Escape both length extensions. Only the header has arrived at EOF. */
    const uint8_t large[] = {0x07, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    CHECK(api.mpegh_reset(reader, epoch + 2) == OOA_OK);
    push(reader, large, 1, &b, OOA_NEED_INPUT, 1);
    push(reader, large + 1, sizeof(large) - 1, &b, OOA_NEED_INPUT, sizeof(large) - 1);
    CHECK(api.mpegh_finish(reader, &b) == OOA_TRUNCATED);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_FRAMING && !d.source_byte_offset);
    CHECK(api.mpegh_reset(reader, epoch + 3) == OOA_OK);
    push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
    push(reader, stream + 10, 6, &b, OOA_NEED_INPUT, 6);
    CHECK(api.mpegh_finish(reader, &b) == OOA_TRUNCATED);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_BASE && d.source_byte_offset == 16);
    CHECK(api.mpegh_reset(reader, epoch + 4) == OOA_OK);
    push(reader, stream + 16, 10, &b, OOA_CORRUPT, 0); /* New epoch requires a config. */
    CHECK(api.mpegh_reset(reader, epoch + 5) == OOA_OK);
    push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
    const uint8_t dependent[] = {0x58, 0x10, 0x01, 0x00};
    push(reader, dependent, sizeof(dependent), &b, OOA_UNSUPPORTED, 0);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED);
    CHECK(d.stage == OOA_STAGE_BASE && d.source_byte_offset == 10 && !d.access_unit);
    CHECK(api.mpegh_reset(reader, epoch + 6) == OOA_OK);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_OK);
}

/* Independent seed then two dependent frames from fixtures/mpegh_history.py.
   The middle AU is fully trimmed but primes both overlap and arithmetic
   contexts. The following left channel resets its arithmetic context. */
static void dependent_history(void) {
    static const uint8_t seed[] = {
        0x58, 0x10, 15, 0x88, 0x0e, 0x28, 0x00, 0x18, 0x2d, 0x19, 0x51,
        0x2d, 0x29, 0x00, 0xb9, 0x35, 0x19, 0x50
    };
    static const uint8_t prior[] = {
        0x58, 0x10, 16, 0x08, 0x0e, 0x29, 0x00, 0xe7, 0x90, 0x71, 0x6e,
        0x9e, 0x02, 0x0a, 0xbb, 0x3f, 0xf6, 0x24, 0x9a
    };
    static const uint8_t target[] = {
        0x58, 0x10, 25, 0x08, 0x20, 0x33, 0x68, 0xa1, 0x00, 0x2c, 0xc7,
        0x0a, 0xd7, 0xff, 0x41, 0xae, 0x9a, 0x0a, 0x2a, 0x52, 0x80, 0x36, 0x66,
        0xca, 0xe6, 0xca, 0x7e, 0xe0
    };
    const double probes[][2] = {
        {-0.007437590704, -0.005765767268}, {0.000224975289, -0.002359807659}, {0.007449320185, -0.014957261675}
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM};
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    float pcm[2048];
    for (unsigned trim = 0; trim <= 1; ++trim) {
        CHECK(api.mpegh_reset(reader, trim) == OOA_OK);
        push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
        push(reader, seed, sizeof(seed), &b, OOA_OK, sizeof(seed));
        CHECK(b.independent && b.frames == 1024);
        if (trim) push(reader, stream + 26, 6, &b, OOA_NEED_INPUT, 6);
        for (unsigned i = 0; i < sizeof(prior); ++i)
            push(reader, prior + i, 1, &b, i + 1 == sizeof(prior) ? OOA_OK : OOA_NEED_INPUT, 1);
        CHECK(!b.independent && b.frames == (trim ? 0 : 1024) && (b.pcm == NULL) == trim);
        push(reader, target, sizeof(target), &b, OOA_OK, sizeof(target));
        CHECK(!b.independent && b.access_unit == 2 && b.start_sample == (trim ? 1024 : 2048));
        CHECK(b.frames == 1024 && b.epoch == trim);
        samples(&b, probes);
        if (trim) CHECK(!memcmp(pcm, b.pcm, sizeof(pcm)));
        else memcpy(pcm, b.pcm, sizeof(pcm));
        CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    }
    CHECK(api.mpegh_reset(reader, 2) == OOA_OK);
    push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
    push(reader, prior, sizeof(prior), &b, OOA_UNSUPPORTED, 0);
    api.mpegh_destroy(reader);
}

/* LONG_START, two groups of 2+6 short transforms, LONG_STOP. The
   interleaved probes come from direct cosine summation. */
static void grouped_windows(void) {
    static const uint8_t data[] = {
        0x58, 0x10, 8, 0x8a, 0x06, 0x2e, 0x03, 0xaa, 0xc0, 0x3d, 0xc0,
        0x58, 0x10, 16, 0x0c, 0x1b, 0xf1, 0x48, 0x70, 0x4f, 0x55, 0x45,
        0xd6, 0x9c, 0x36, 0x93, 0x84, 0x3d, 0x54, 0xd8,
        0x58, 0x10, 8, 0x0e, 0x06, 0x2d, 0x01, 0x0d, 0x68, 0x08, 0x00
    };
    static const double expected[][3][2] = {
        {{0.000033870495, -0.000021467796}, {0.008524072579, 0.016578341216}, {-0.044160251332, 0.027989648962}},
        {{-0.044228057328, 0.027690710174}, {-0.059850358661, -0.017998416220}, {0, 0}},
        {{0, 0}, {0.000251467352, -0.000077284891}, {0.055809143137, 0.022080132161}}
    };
    ooa_mpegh_config config = {.struct_size = sizeof(config), .input_mode = OOA_BYTE_STREAM};
    ooa_mpegh_reader* reader = create(config, OOA_OK);
    ooa_mpegh_block block = {.struct_size = sizeof(block)};
    push(reader, stream, 10, &block, OOA_NEED_INPUT, 10);
    unsigned offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned bytes = 3 + data[offset + 2];
        push(reader, data + offset, bytes - 1, &block, OOA_NEED_INPUT, bytes - 1);
        push(reader, data + offset + bytes - 1, sizeof(data) - offset - bytes + 1, &block, OOA_OK, 1);
        CHECK(block.source_byte_offset == 10 + offset && block.source_bytes == bytes);
        CHECK(block.access_unit == i && block.start_sample == i * 1024 && block.frames == 1024);
        samples(&block, expected[i]);
        if (i == 1) {
            CHECK(fabs(block.pcm[1200] + 0.001735948641) < 5e-8);
            CHECK(fabs(block.pcm[1201] + 0.001245970641) < 5e-8);
        }
        offset += bytes;
    }
    CHECK(api.mpegh_finish(reader, &block) == OOA_END);
    api.mpegh_destroy(reader);
}

/* fixtures/mpegh_tns.py AU 0 has common TNS, AU 1 switches
   to a KBD tail with individual left and right filters. */
static void tns_windows(void) {
    static const uint8_t common[] = {
        0x98, 0x0e, 0x3f, 0x79, 0x03, 0xc0, 0x80, 0x23, 0xda, 0x00, 0x06, 0x0b,
        0x46, 0x54, 0x4b, 0x4a, 0x40, 0x2e, 0x4d, 0x46, 0x54
    };
    static const uint8_t separate[] = {
        0x1b, 0x16, 0x1d, 0x20, 0x07, 0x87, 0xc2, 0x00, 0x1e, 0x00, 0x20, 0x1e,
        0x00, 0x1e, 0xe9, 0xe7, 0xeb, 0x8f, 0xd6, 0x35, 0x10, 0x05, 0x81, 0x32,
        0x07, 0x68, 0x68, 0x22, 0x5c, 0xc0
    };
    const double first[][2] = {
        {0.000008398909, -0.000001440789}, {0.001838200871, 0.002686048122}, {-0.010950473117, 0.001878496517}
    };
    const double second[][2] = {
        {-0.011057715055, 0.002028312088}, {-0.004522711676, -0.012231174007}, {0.000869630451, -0.007931710234}
    };
    ooa_mpegh_config cfg = {.struct_size = sizeof(cfg), .input_mode = OOA_ACCESS_UNIT,
                            .raw_config = stream + 3, .raw_config_bytes = 7};
    ooa_mpegh_reader* reader = create(cfg, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(reader, common, sizeof(common), &b, OOA_OK, sizeof(common));
    CHECK(b.independent && b.frames == 1024 && !b.start_sample);
    samples(&b, first);
    push(reader, separate, sizeof(separate), &b, OOA_OK, sizeof(separate));
    CHECK(!b.independent && b.frames == 1024 && b.start_sample == 1024);
    samples(&b, second);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}

static void raw_samples(void) {
    /* AudioPreRoll begins with the same configuration at bit 15 and
       VARIABLE[0] at bit 107. Current L,R are (20,+1,188), (31,+1,184).
       The second AU uses (20,-1,184), (31,+1,180). */
    uint8_t config[] = {0x0b, 0x19, 0x00, 0x80, 0x02, 0x16, 0x60, 0x20, 0x00};
    const uint8_t pre[] = {
        0xc4, 0xb2, 0x16, 0x32, 0x01, 0x00, 0x04, 0x2c, 0xc0, 0x40, 0x00, 0x20, 0x03, 0x30, 0x80, 0xc9,
        0x09, 0xc1, 0x7d, 0x85, 0xf2, 0xd1, 0x68, 0x8d, 0xc9, 0x08, 0xb2, 0x8c, 0x00, 0x00, 0x3f, 0x1a,
        0x47, 0x8f, 0x5b, 0xf3, 0x73, 0xec, 0x02, 0x08, 0x8b, 0xc0, 0x03, 0xf1, 0x75, 0xc0, 0x01, 0xfd, 0x90
    };
    const uint8_t next[] = {0x84, 0x11, 0x17, 0x00, 0x07, 0xe2, 0xcb, 0x40, 0x03, 0xfb, 0x20};
    const double first[][2] = {
        {0.007226752778, -0.009493869241}, {-0.018553540982, 0.037150922823}, {-0.085560074958, -0.046284534582}
    };
    const double second[][2] = {
        {-0.091156490778, -0.041990181775}, {-0.075437953447, -0.043525890433}, {0.042712892738, -0.023170832509}
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    config[0] = 15;
    create(c, OOA_UNSUPPORTED);
    config[0] = 11;
    --c.raw_config_bytes;
    create(c, OOA_CORRUPT);
    ++c.raw_config_bytes;
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    memset(config, 0, sizeof(config));
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(reader, NULL, 0, &b, OOA_INVALID_ARGUMENT, 0);
    push(reader, NULL, 1, &b, OOA_INVALID_ARGUMENT, 0);
    b.struct_size = END_FIELD(ooa_mpegh_block, pcm) - 1;
    push(reader, pre, sizeof(pre), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = sizeof(b);
    push(reader, pre, sizeof(pre), &b, OOA_OK, sizeof(pre));
    CHECK(!b.epoch && !b.label && !b.source_byte_offset && b.source_bytes == sizeof(pre));
    CHECK(!b.access_unit && !b.start_sample && b.frames == 1024 && b.preroll_count == 1);
    samples(&b, first);
    /* The 1.69 view ends at trim_end. */
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, trim_end);
    push(reader, next, sizeof(next), &b, OOA_OK, sizeof(next));
    check_view(&b, END_FIELD(ooa_mpegh_block, trim_end));
    CHECK(b.access_unit == 1 && b.start_sample == 1024 && b.frames == 1024 && !b.preroll_count);
    CHECK(b.source_byte_offset == sizeof(pre) && b.source_bytes == sizeof(next) && !b.trim_start && !b.trim_end);
    samples(&b, second);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    CHECK(api.mpegh_reset(reader, epoch) == OOA_OK);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, pcm);
    push(reader, pre, sizeof(pre), &b, OOA_OK, sizeof(pre));
    check_view(&b, END_FIELD(ooa_mpegh_block, pcm));
    CHECK(b.epoch == epoch && !b.start_sample && !b.access_unit);
    samples(&b, first);
    push(reader, next, sizeof(next) - 1, &b, OOA_CORRUPT, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_BASE && d.source_byte_offset == sizeof(pre));
    api.mpegh_destroy(reader);
}

#if OOA_ABI_MINOR >= 70
static void bed(unsigned enabled) {
    /* fixtures/mpegh_bed.py config(6), frames(6)[0]. */
    static const uint8_t config[] = {0x0c, 0x19, 0x01, 0x80, 0x0a, 0x32, 0x00, 0x04, 0x80, 0x00};
    static const uint8_t au[] = {
        0x88, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c, 0x16, 0x80, 0x40, 0x3a, 0xeb,
        0x40, 0x08, 0x46, 0x04, 0x09, 0x16, 0x80, 0x78, 0x35, 0xa0, 0x1d, 0x8f, 0x60
    };
    static const struct { uint32_t role, bin; } channels[] = {
        {OOA_FRONT_LEFT, 4}, {OOA_FRONT_RIGHT, 5}, {OOA_CENTRE, 6},
        {OOA_LFE, 1}, {OOA_SURROUND_LEFT, 8}, {OOA_SURROUND_RIGHT, 9}
    };
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_MPEGH_FD_BED};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.required_flags = OOA_MPEGH_FD_BED;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);

    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT, .epoch = epoch,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED;
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, speaker_roles) - 1;
    push(reader, au, sizeof(au), &b, OOA_ABI_MISMATCH, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
    CHECK(((const unsigned char*)&b)[END_FIELD(ooa_mpegh_block, speaker_roles) - 1] == 0xa5);
    b.struct_size = END_FIELD(ooa_mpegh_block, speaker_roles);
    push(reader, au, sizeof(au), &b, OOA_OK, sizeof(au));
    check_view(&b, END_FIELD(ooa_mpegh_block, speaker_roles));
    CHECK(b.epoch == epoch && !b.access_unit && !b.source_byte_offset && b.source_bytes == sizeof(au));
    CHECK(b.independent && !b.start_sample && b.frames == 1024 && b.sample_rate == 48000);
    CHECK(b.cicp_layout == 6 && b.channels == 6 && b.speaker_roles && b.pcm);
    /* Direct sine-windowed IMDCT. Scale 180 gives 2^20 / (32768 * 1024) = 1/32. */
    const double step = acos(-1.0) / 1024;
    for (unsigned ch = 0; ch < b.channels; ++ch) {
        CHECK(b.cicp_speakers && b.cicp_speakers[ch] == ch);
        CHECK(b.speaker_roles[ch] == channels[ch].role);
        const unsigned k = channels[ch].bin;
        const double gain = (k % 2 ? -pow(2.0, 4.0 / 3.0) : 1.0) / 32;
        for (unsigned n = 0; n < b.frames; ++n) {
            const double value = gain * cos(step * (n + 512.5) * (k + 0.5)) * sin(step * (n + 0.5) / 2);
            CHECK(fabs(b.pcm[n * b.channels + ch] - value) < 5e-8);
        }
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}
#endif

int main(int argc, char** argv) {
    CHECK(argc == 2 && (!strcmp(argv[1], "0") || !strcmp(argv[1], "1")));
    const unsigned enabled = argv[1][0] == '1';
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 66, sizeof(api), &api) == OOA_OK);
    CHECK(api.abi_minor >= 66 && api.written_size >= END_FIELD(ooa_api_v1, mpegh_diagnostic));
    CHECK(api.mpegh_create && api.mpegh_destroy && api.mpegh_push && api.mpegh_finish &&
          api.mpegh_reset && api.mpegh_diagnostic);
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_MPEGH_FD};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.feature = OOA_CAP_MPEGH_FD_DEPENDENT;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.feature = OOA_CAP_MPEGH_FD_SHORT;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.feature = OOA_CAP_MPEGH_FD_KBD;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
#if OOA_ABI_MINOR >= 69
    if (api.abi_minor >= 69) {
        query.feature = OOA_CAP_MPEGH_FD_SEPARATE;
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    }
#endif
    query.feature = OOA_CAP_MPEGH_FD_TNS;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.required_flags = 1;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
#if OOA_ABI_MINOR >= 70
    if (api.abi_minor >= 70) bed(enabled);
#endif

    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM, .epoch = epoch};
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        c.input_mode = OOA_ACCESS_UNIT;
        c.raw_config = stream + 3;
        c.raw_config_bytes = 7;
        create(c, OOA_UNSUPPORTED);
        return 0;
    }
    c.required_flags = 1;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = 0;
    c.input_mode = OOA_ACCESS_UNIT;
    create(c, OOA_INVALID_ARGUMENT);
    c.raw_config = stream + 3;
    c.raw_config_bytes = 7;
    c.struct_size = END_FIELD(ooa_mpegh_config, raw_config_bytes) - 1;
    create(c, OOA_ABI_MISMATCH);
    c.struct_size = sizeof(c);
    c.input_mode = OOA_BYTE_STREAM;
    create(c, OOA_INVALID_ARGUMENT);
    c.struct_size = END_FIELD(ooa_mpegh_config, epoch);
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    packets(reader, epoch, 0);
    errors(reader);
    packets(reader, epoch + 6, 1);
    api.mpegh_destroy(reader);
    raw_samples();
    dependent_history();
    grouped_windows();
    tns_windows();
    return 0;
}
