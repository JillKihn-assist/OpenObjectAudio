// SPDX-License-Identifier: Apache-2.0
// Consume AAC-LC through ooa.h only. Compare spectral lines to a windowed
// inverse MDCT and check noise substitution across substreams and resets.
#include <ooa/ooa.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                                     \
    do {                                                                                                \
        if (!(expr)) {                                                                                  \
            fprintf(stderr, "%s:%d (%s): %s\n", __FILE__, __LINE__, fixture, #expr);                   \
            exit(1);                                                                                    \
        }                                                                                               \
    } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

enum { frame = 1024, units = 8, trim = 113 };
static const char *directory, *fixture = "startup";
static ooa_api_v1 api;
static ooa_iamf_reader* reader;
static uint64_t epoch;
static float raw_bed[units][6][frame];
static unsigned compared, matched;
static double peak_error;

typedef struct {
    uint8_t* data;
    uint32_t size;
} bytes;

static bytes load(const char* name) {
    fixture = name;
    char path[2048];
    const int n = snprintf(path, sizeof(path), "%s/%s", directory, name);
    CHECK(n > 0 && (size_t)n < sizeof(path));
    FILE* file = fopen(path, "rb");
    CHECK(file && !fseek(file, 0, SEEK_END));
    const long size = ftell(file);
    CHECK(size > 0 && (unsigned long)size <= UINT32_MAX && !fseek(file, 0, SEEK_SET));
    bytes b = {malloc((size_t)size), (uint32_t)size};
    CHECK(b.data && fread(b.data, 1, b.size, file) == b.size);
    fclose(file);
    return b;
}

static ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    const bytes* b = context;
    if (offset > b->size || size > b->size - offset) return OOA_IO_ERROR;
    memcpy(dst, b->data + offset, (size_t)size);
    return OOA_OK;
}

typedef struct {
    unsigned channels, layout, streams, rate;
} bed;
static const bed mono = {1, 0, 1, 44100}, stereo = {2, 1, 1, 48000}, surround = {6, 2, 4, 48000};

static void catalogue(bytes b, bed source, ooa_status expected) {
    const ooa_probe_input probe = {sizeof(probe), 0, b.data, b.size, 1, 0};
    ooa_iamf_catalogue* c = NULL;
    CHECK(api.iamf_catalogue_create(&probe, &c, NULL) == OOA_OK && c);
    ooa_iamf_presentation_view p = INIT(ooa_iamf_presentation_view);
    CHECK(api.iamf_presentation(c, 0, &p) == OOA_OK && p.id == 100 && p.support == expected);
    if (expected == OOA_UNSUPPORTED) {
        CHECK(p.support_stage == OOA_STAGE_IAMF_CODEC && p.support_element_known && p.support_element == 10);
    } else {
        ooa_iamf_codec_view codec = INIT(ooa_iamf_codec_view);
        CHECK(api.iamf_codec(c, 0, &codec) == OOA_OK && codec.decoded && !strcmp(codec.codec, "mp4a"));
        CHECK(codec.samples_per_frame == frame && codec.roll_distance == -1);
        CHECK(codec.sample_rate_known && codec.sample_rate == source.rate);
        ooa_iamf_audio_element_view e = INIT(ooa_iamf_audio_element_view);
        CHECK(api.iamf_audio_element(c, 0, &e) == OOA_OK && e.id == 10 && e.codec_config_id == codec.id);
        CHECK(e.channels == source.channels && e.substream_count == source.streams);
    }
    api.iamf_catalogue_release(c);
}

typedef float noise_planes[2][units * frame];

typedef struct {
    bed source;
    unsigned first, next;
    int mp4;
    noise_planes* noise;
} run;

static run begin(bed source, unsigned first, int mp4) {
    ooa_iamf_config config = INIT(ooa_iamf_config);
    config.presentation_id_known = 1;
    config.presentation_id = 100;
    config.start_sample = first * frame;
    config.epoch = ++epoch;
    if (reader) {
        CHECK(api.iamf_reader_reset(reader, &config) == OOA_OK);
    } else {
        CHECK(api.iamf_reader_create(&config, &reader) == OOA_OK && reader);
    }
    const run r = {source, first, first, mp4, NULL};
    return r;
}

/* SCE and left: k=0, gain 192. Right: k=1, gain 188, negative.
   The active spectral line is present on all channels at the two ends,
   and on one coded channel at a time in between. */
static double block(unsigned u, unsigned coded, unsigned n) {
    if (u != 0 && u != units - 1 && u != coded + 1) return 0;
    const double pi = 3.141592653589793;
    const int right = coded == 1 || coded == 3;
    const double window = sin(pi * (n + 0.5) / (2 * frame));
    const double basis = cos(pi * (n + 0.5 + frame / 2) * (right + 0.5) / (double)frame);
    return (right ? -0.125 : 0.25) * window * basis;
}

static void verify(run* r, ooa_frame* f) {
    const unsigned u = r->next++;
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(u < units && api.frame_info(f, &info) == OOA_OK && info.scene_bound);
    CHECK(info.epoch == epoch && info.presentation_id == 100 && info.access_unit == u - r->first);
    CHECK(info.start_sample == u * frame && info.sample_count == frame && info.sample_rate == r->source.rate);
    CHECK((info.codec_valid.begin_known ? info.codec_valid.begin : 0) == (u == 0 ? frame : 0));
    CHECK((info.codec_valid.end_known ? info.codec_valid.end : frame) == (u == units - 1 ? frame - trim : frame));
    ooa_iamf_element_view e = INIT(ooa_iamf_element_view);
    CHECK(api.iamf_element(f, 0, &e) == OOA_OK && e.element_id == 10 && e.type == OOA_IAMF_CHANNEL);
    CHECK(e.loudspeaker_layout_known && e.loudspeaker_layout == r->source.layout);
    CHECK(info.signal_count == r->source.channels && e.signal_count == info.signal_count);
    /* Plane order L R C LFE Ls Rs. The two pairs precede both SCEs on the wire. */
    static const unsigned coded[] = {0, 1, 4, 5, 2, 3};
    for (unsigned p = 0; p < info.signal_count; ++p) {
        ooa_signal_view signal = INIT(ooa_signal_view);
        CHECK(api.frame_signal(f, e.first_signal + p, &signal) == OOA_OK);
        CHECK(signal.samples && signal.sample_count == frame && signal.sample_stride);
        for (unsigned n = 0; n < frame; ++n) {
            const float x = signal.samples[n * signal.sample_stride];
            if (r->noise) {
                if (p == 2 || p == 3) (*r->noise)[p - 2][u * frame + n] = x;
                else CHECK(x == raw_bed[u][p][n]); /* Unchanged coupled streams. */
                continue;
            }
            double ref = block(u, coded[p], n);
            if (u > r->first) ref += block(u - 1, coded[p], n + frame);
            const double error = fabs(x - ref);
            if (!(error <= 1e-6)) {
                fprintf(stderr, "%s: unit %u, plane %u, sample %u: %.9g vs %.9g\n", fixture, u, p, n, x, ref);
                exit(1);
            }
            ++compared;
            if (error > peak_error) peak_error = error;
            if (r->mp4 && (u > r->first || !r->first)) {
                CHECK(x == raw_bed[u][p][n]);
                ++matched;
            }
            if (!r->mp4 && r->source.channels == 6) raw_bed[u][p][n] = x;
        }
    }
}

static ooa_status take(run* r) {
    for (;;) {
        ooa_frame* f = NULL;
        const ooa_status s = api.iamf_reader_receive(reader, &f);
        if (s != OOA_OK) return s;
        CHECK(f);
        verify(r, f);
        api.frame_release(f);
    }
}

static ooa_status push(run* r, const uint8_t* data, uint32_t size, uint32_t chunk) {
    while (size) {
        uint32_t used = 0, count = size < chunk ? size : chunk;
        const ooa_status s = api.iamf_reader_push(reader, data, count, &used);
        if (s < 0) return s;
        CHECK(used && used <= count);
        CHECK(used < count ? s == OOA_NEED_OUTPUT : (s == OOA_OK || s == OOA_NEED_INPUT));
        CHECK(take(r) == OOA_NEED_INPUT);
        data += used;
        size -= used;
    }
    return OOA_OK;
}

static void finish(run* r) {
    const ooa_status s = api.iamf_reader_finish(reader);
    CHECK(s == OOA_OK || s == OOA_END);
    CHECK(take(r) == OOA_END && r->next == units);
}

static void raw(const char* name, bed source, uint32_t chunk, ooa_status expected) {
    bytes b = load(name);
    catalogue(b, source, expected == OOA_UNSUPPORTED ? expected : OOA_OK);
    run r = begin(source, 0, 0);
    CHECK(push(&r, b.data, b.size, chunk) == expected);
    if (expected == OOA_OK) {
        finish(&r);
    } else {
        ooa_diagnostic d = INIT(ooa_diagnostic);
        CHECK(api.iamf_reader_diagnostic(reader, &d) == OOA_OK && d.status == expected && d.epoch == epoch);
        CHECK(d.byte_known && d.source_byte_offset < b.size);
        if (expected == OOA_UNSUPPORTED) {
            CHECK(!r.next && d.stage == OOA_STAGE_IAMF_CODEC && d.element_known && d.element_index == 10);
        } else {
            CHECK(r.next == 2 && d.stage == OOA_STAGE_IAMF_ELEMENT);
        }
        CHECK(take(&r) == OOA_INVALID_STATE);
    }
    free(b.data);
}

/* Independent mono PNS bands carry equal energy, with no shared noise
   vector. Compare the normalized inner product over valid PCM only. */
static void independent_noise(void) {
    bytes b = load("pns.iamf");
    noise_planes pcm[2];
    for (unsigned pass = 0; pass < 2; ++pass) {
        run r = begin(surround, 0, 0);
        r.noise = &pcm[pass];
        CHECK(push(&r, b.data, b.size, pass ? 13 : UINT32_MAX) == OOA_OK);
        finish(&r);
    }
    free(b.data);
    CHECK(!memcmp(pcm[0], pcm[1], sizeof(noise_planes)));
    double xx = 0, xy = 0, yy = 0;
    for (unsigned i = frame; i < units * frame - trim; ++i) {
        const double x = pcm[0][0][i], y = pcm[0][1][i];
        xx += x * x;
        xy += x * y;
        yy += y * y;
    }
    CHECK(xx > 0 && yy > 0);
    const double correlation = xy / sqrt(xx * yy);
    printf("AAC-LC mono PNS: normalized correlation %.9g, exact replay after reset\n", correlation);
    CHECK(fabs(correlation) < 0.9);
}

static void track(const char* name, unsigned fragmented) {
    bytes b = load(name);
    ooa_iamf_mp4_input input = INIT(ooa_iamf_mp4_input);
    input.context = &b;
    input.read_at = read_at;
    input.byte_count = b.size;
    ooa_iamf_mp4* file = NULL;
    CHECK(api.iamf_mp4_open(&input, &file, NULL) == OOA_OK && file);
    ooa_iamf_mp4_track_view t = INIT(ooa_iamf_mp4_track_view);
    CHECK(api.iamf_mp4_track(file, 0, &t) == OOA_OK && t.readable && t.fragmented == fragmented);
    CHECK(t.timescale == surround.rate && t.sample_count == units && t.roll_known && t.roll_distance == -1);
    ooa_iamf_mp4_edit_view edit = INIT(ooa_iamf_mp4_edit_view);
    CHECK(api.iamf_mp4_edit(file, 0, 0, &edit) == OOA_OK && edit.media_time == frame);
    CHECK(edit.segment_duration == (units - 1) * frame - trim);
    /* Seek across the fragment boundary. Only the pre-roll unit lacks
       overlap. Every later frame must equal uninterrupted decoding. */
    ooa_iamf_mp4_locate_view pos = INIT(ooa_iamf_mp4_locate_view);
    CHECK(api.iamf_mp4_locate(file, 0, 4 * frame + 59, &pos) == OOA_OK && pos.sample == 4);
    CHECK(pos.preroll_sample == 3 && pos.preroll_decode_time == 3 * frame);
    for (int seek = 0; seek < 2; ++seek) {
        run r = begin(surround, seek ? (unsigned)pos.preroll_sample : 0, 1);
        CHECK(t.descriptor_bytes <= UINT32_MAX);
        CHECK(push(&r, t.descriptors, (uint32_t)t.descriptor_bytes, UINT32_MAX) == OOA_OK);
        for (unsigned u = r.first; u < units; ++u) {
            ooa_iamf_mp4_sample_view sample = INIT(ooa_iamf_mp4_sample_view);
            CHECK(api.iamf_mp4_sample(file, 0, u, &sample) == OOA_OK && sample.decode_time == u * frame);
            CHECK(sample.duration == (u == units - 1 ? frame - trim : frame));
            CHECK(sample.offset <= b.size && sample.size <= b.size - sample.offset);
            CHECK(push(&r, b.data + sample.offset, sample.size, sample.size) == OOA_OK);
        }
        finish(&r);
    }
    api.iamf_mp4_release(file);
    free(b.data);
}

int main(int argc, char** argv) {
    CHECK(argc == 2 && ooa_get_api(OOA_ABI_MAJOR, 5, sizeof(api), &api) == OOA_OK);
    directory = argv[1];
    raw("mono.iamf", mono, 1, OOA_OK);
    raw("stereo.iamf", stereo, 17, OOA_OK);
    raw("length.iamf", stereo, UINT32_MAX, OOA_UNSUPPORTED);
    raw("roll.iamf", stereo, UINT32_MAX, OOA_UNSUPPORTED);
    raw("config.iamf", stereo, UINT32_MAX, OOA_UNSUPPORTED);
    raw("damaged.iamf", surround, UINT32_MAX, OOA_CORRUPT);
    raw("surround.iamf", surround, UINT32_MAX, OOA_OK);
    track("plain.mp4", 0);
    track("fragmented.mp4", 1);
    independent_noise();
    api.iamf_reader_destroy(reader);
    printf("AAC-LC: %u samples including trims and replay, peak error %.9g, %u exact MP4/raw matches\n",
           compared, peak_error, matched);
    return 0;
}
