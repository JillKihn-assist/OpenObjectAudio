/* SPDX-License-Identifier: Apache-2.0 */
/* A minimal player host: what a player does with an E-AC-3/JOC file through
   ooa.h alone. It indexes the file's access units and lists its programmes
   (access_unit_probe), plays a programme to a named layout with the native
   renderer, seeks by resetting the decoder and renderer and feeding pre-roll
   access units, switches the target layout mid-stream and drains. Every
   operation is compared with playing the whole file once, sample by sample.

   player_host [OPTIONS] FILE             plays an E-AC-3 file as it is
   player_host [OPTIONS] --repeat N FILE  FILE is one JOC access unit; plays N
                                          copies with consecutive JOC sequence
                                          counts
   --seek-exact P     seeks with P or more access units of pre-roll must give
                      continuous playback's samples from the target on
   --switch-exact W   switches whose new renderer first renders W or more
                      retained frames must give continuous rendering's samples

   After a restart the output differs from continuous playback until two
   histories are rebuilt. The decoder's (filters and JOC interpolation) takes
   less than one access unit. The renderer's is its OAMD gain ramp: a renderer
   that starts cold differs in its gains, and each update that begins before
   the previous ramp reaches its target carries the fraction 1 - k / (D + 1) of
   that difference forward, k being the samples of the D + 1 sample ramp
   already consumed; an update after a completed ramp leaves none. The host
   reads the updates from the frames it renders, prints the carried fraction
   beside the measured differences for seeks with 0 to 4 access units of
   pre-roll and for target switches whose new renderer first renders 0 to 4
   retained frames, and checks that the output agrees once nothing is carried
   and the decoder has caught up. Byte chunking and 200 seek and reset cycles
   must change nothing. */
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);             \
            exit(1);                                                               \
        }                                                                          \
    } while (0)
#define INIT(type) {.struct_size = sizeof(type)}
#define NEVER INT64_MAX
#define MAX_WARM 4

static ooa_api_v1 api;

typedef struct {
    unsigned char* bytes;
    size_t size;
    size_t* offsets; /* count + 1 entries: where each access unit starts, then the end */
    uint32_t count, samples_per_unit, sample_rate, programmes;
} Stream;

/* Audio on the source sample clock: sample t of channel c lives at
   pcm[(t - first) * channels + c]; written marks the samples written. */
typedef struct {
    float* pcm;
    unsigned char* written;
    int64_t first, length;
    uint32_t channels;
} Output;

/* The OAMD updates one renderer has seen since it started, in order. */
typedef struct {
    int64_t begin, end;
} Ramp;
typedef struct {
    int started;
    int64_t start; /* First sample of the first frame this renderer rendered. */
    Ramp* ramps;
    uint32_t count, capacity;
} RampLog;

static unsigned char* read_file(const char* path, size_t* size) {
    FILE* file = fopen(path, "rb");
    CHECK(file);
    CHECK(fseek(file, 0, SEEK_END) == 0);
    const long length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    unsigned char* bytes = malloc((size_t)length);
    CHECK(bytes && fread(bytes, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    *size = (size_t)length;
    return bytes;
}

static void update_eac3_crc(unsigned char* bytes, size_t count) {
    uint16_t crc = 0;
    for (size_t i = 2; i < count - 2; ++i) {
        crc ^= (uint16_t)(bytes[i] << 8);
        for (int bit = 0; bit < 8; ++bit)
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000) ? 0x8005 : 0));
    }
    bytes[count - 2] = (unsigned char)(crc >> 8);
    bytes[count - 1] = (unsigned char)crc;
}

static void write_bits(unsigned char* bytes, uint64_t bit, unsigned count, uint32_t value) {
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t at = bit + i;
        const unsigned char mask = (unsigned char)(0x80u >> (at % 8));
        if (value >> (count - 1 - i) & 1)
            bytes[at / 8] |= mask;
        else
            bytes[at / 8] &= (unsigned char)~mask;
    }
}

/* The bit of the JOC sequence count in one access unit: the inspect intent
   locates the JOC payload (TS 103 420: dmix_config, num_objs, ext_config and
   the clip gain precede sequence_count). */
static uint64_t joc_sequence_bit(const unsigned char* unit, size_t size) {
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.intent = OOA_INSPECT;
    config.input_mode = OOA_ACCESS_UNIT;
    ooa_decoder* decoder = NULL;
    CHECK(api.decoder_create(&config, &decoder) == OOA_OK);
    ooa_input input = INIT(ooa_input);
    input.bytes = unit;
    input.byte_count = size;
    uint64_t consumed = 0;
    CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == size);
    ooa_frame* frame = NULL;
    CHECK(api.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED);
    ooa_stream_config pending = INIT(ooa_stream_config);
    CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK);
    CHECK(api.decoder_accept_config(decoder, pending.config_id, 0) == OOA_OK);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_OK && frame);
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.joc_decoded && info.inspect_joc_source.known &&
          !info.inspect_joc_source.word_swapped);
    const uint64_t bit = info.inspect_joc_source.source_bit_offset + 3 + 6 + 3 + 3 + 5;
    api.frame_release(frame);
    api.decoder_destroy(decoder);
    return bit;
}

static Stream repeat_unit(const unsigned char* unit, size_t size, uint32_t count) {
    Stream s = {0};
    s.size = size * count;
    s.bytes = malloc(s.size);
    CHECK(s.bytes);
    const uint64_t bit = joc_sequence_bit(unit, size);
    for (uint32_t k = 0; k < count; ++k) {
        unsigned char* copy = s.bytes + (size_t)k * size;
        memcpy(copy, unit, size);
        write_bits(copy, bit, 10, k % 1023 + 1);
        update_eac3_crc(copy, size);
    }
    return s;
}

/* Where each access unit starts, by probing unit after unit. */
static void index_units(Stream* s) {
    size_t capacity = 64, at = 0;
    s->offsets = malloc(capacity * sizeof(size_t));
    CHECK(s->offsets);
    s->count = 0;
    while (at < s->size) {
        ooa_probe_input in = INIT(ooa_probe_input);
        in.bytes = s->bytes + at;
        in.byte_count = s->size - at;
        in.at_end = 1;
        ooa_access_unit_info unit = INIT(ooa_access_unit_info);
        CHECK(api.access_unit_probe(&in, &unit) == OOA_OK && unit.byte_count > 0);
        if (!s->count) {
            s->samples_per_unit = unit.sample_count;
            s->sample_rate = unit.sample_rate;
            s->programmes = unit.programme_count;
        }
        CHECK(unit.sample_count == s->samples_per_unit && unit.sample_rate == s->sample_rate);
        if (s->count + 2 > capacity) {
            capacity *= 2;
            s->offsets = realloc(s->offsets, capacity * sizeof(size_t));
            CHECK(s->offsets);
        }
        s->offsets[s->count++] = at;
        at += (size_t)unit.byte_count;
    }
    s->offsets[s->count] = s->size;
}

static Output output_new(const Stream* s, uint32_t channels) {
    Output o = {0};
    o.channels = channels;
    o.first = -4 * (int64_t)s->samples_per_unit;
    o.length = ((int64_t)s->count + 8) * s->samples_per_unit;
    /* Without channels the samples are allocated by the first frame recorded. */
    o.pcm = channels ? calloc((size_t)o.length * channels, sizeof(float)) : NULL;
    o.written = calloc((size_t)o.length, 1);
    CHECK((o.pcm || !channels) && o.written);
    return o;
}

static void output_free(Output* o) {
    free(o->pcm);
    free(o->written);
    o->pcm = NULL;
    o->written = NULL;
}

static void ramp_log_clear(RampLog* log) {
    log->started = 0;
    log->count = 0;
}

/* Records the updates of a frame the renderer renders: the update in effect
   when the renderer starts, then each update that begins within a frame. */
static void ramp_log_frame(RampLog* log, const ooa_frame* frame, int64_t base) {
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK);
    const int first = !log->started;
    if (first) {
        log->started = 1;
        log->start = base + info.start_sample;
    }
    for (uint32_t i = 0; i < info.update_count; ++i) {
        ooa_update_view view = INIT(ooa_update_view);
        CHECK(api.frame_update(frame, i, &view) == OOA_OK);
        if (!(view.activation == OOA_UPDATE || (first && view.activation == OOA_INITIAL)))
            continue;
        const Ramp ramp = {base + view.begin_sample, base + view.end_sample};
        CHECK(ramp.end >= ramp.begin);
        int seen = 0;
        for (uint32_t k = 0; k < log->count; ++k) {
            if (log->ramps[k].begin == ramp.begin) {
                CHECK(log->ramps[k].end == ramp.end);
                seen = 1;
            }
        }
        if (seen)
            continue;
        CHECK(!log->count || log->ramps[log->count - 1].begin < ramp.begin);
        if (log->count == log->capacity) {
            log->capacity = log->capacity ? 2 * log->capacity : 64;
            log->ramps = realloc(log->ramps, log->capacity * sizeof(Ramp));
            CHECK(log->ramps);
        }
        log->ramps[log->count++] = ramp;
    }
}

/* The first source sample from which a renderer started cold renders what a
   renderer that saw the whole stream renders: the end of the first ramp that
   completes before the next update begins (a ramp of D samples reaches its
   target at begin + D; the next update needs to begin after that sample), or
   the renderer's first sample when that ramp ended earlier. */
static int64_t ramp_settled(const RampLog* log) {
    for (uint32_t i = 0; i < log->count; ++i) {
        const Ramp* r = &log->ramps[i];
        if (r->end == r->begin || i + 1 == log->count || log->ramps[i + 1].begin > r->end)
            return r->end > log->start ? r->end : log->start;
    }
    return NEVER;
}

/* The fraction of a cold start's gain difference still carried at sample
   `until`: an update beginning k samples into the previous ramp of D + 1
   samples keeps 1 - k / (D + 1) of it, a completed ramp none. */
static double carried(const RampLog* log, int64_t until) {
    if (!log->count)
        return 1;
    const Ramp* first = &log->ramps[0];
    if (first->end == first->begin || first->end < log->start)
        return 0;
    double fraction = 1;
    for (uint32_t i = 1; i < log->count && log->ramps[i].begin <= until; ++i) {
        const Ramp* previous = &log->ramps[i - 1];
        const int64_t length = previous->end - previous->begin + 1;
        const int64_t consumed = log->ramps[i].begin - previous->begin;
        fraction *= consumed >= length ? 0 : 1 - (double)consumed / (double)length;
    }
    return fraction;
}

typedef struct {
    ooa_decoder* decoder;
    ooa_renderer* renderer;
    uint32_t layout, programme, channels;
    uint64_t epoch;
    int64_t base;      /* Source sample of the decoder's sample zero. */
    int64_t keep_from; /* Output before this source sample is discarded. */
    Output* out;
    Output* decoded; /* Optional: the decoded signals of every frame. */
    RampLog ramps;
    /* The last frames rendered, oldest first, kept for a target switch. */
    ooa_frame* history[MAX_WARM];
    uint32_t history_count;
    /* A target switch: from the first frame starting at or after switch_sample,
       a new renderer for switch_layout writes to switch_out; it first renders
       the last `warm` retained frames and discards that output. */
    uint32_t switch_layout, warm, switched;
    int64_t switch_sample, switched_at;
    Output* switch_out;
} Player;

static ooa_renderer* make_renderer(uint32_t layout, uint32_t sample_rate, uint64_t epoch, uint32_t* channels) {
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_OAMD_PROFILE;
    config.sample_rate = sample_rate;
    config.epoch = epoch;
    config.layout = layout;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK && renderer);
    uint32_t n = 0;
    ooa_speaker_view view = INIT(ooa_speaker_view);
    while (api.renderer_speaker(renderer, n, &view) == OOA_OK)
        ++n;
    *channels = n;
    return renderer;
}

/* Renders one frame (or drains when frame is NULL) into out, keeping the
   samples at or after keep_from when keep is set. */
static ooa_status render(Player* p, const ooa_frame* frame, int keep) {
    enum { max_channels = 16 };
    uint32_t capacity = 4096;
    if (frame)
        ramp_log_frame(&p->ramps, frame, p->base);
    for (;;) {
        float* planes[max_channels];
        float* storage = malloc((size_t)capacity * p->channels * sizeof(float));
        CHECK(storage && p->channels <= max_channels);
        for (uint32_t c = 0; c < p->channels; ++c)
            planes[c] = storage + (size_t)c * capacity;
        ooa_audio_buffer buffer = {sizeof(buffer), p->channels, capacity, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        const ooa_status status = frame ? api.renderer_process(p->renderer, frame, &buffer, &result)
                                        : api.renderer_drain(p->renderer, &result);
        if (status == OOA_BUFFER_TOO_SMALL) {
            capacity = result.required_frames;
            free(storage);
            continue;
        }
        if ((status == OOA_OK || status == OOA_END) && keep) {
            for (uint32_t i = 0; i < result.output_frames; ++i) {
                const int64_t t = p->base + result.start_sample + i;
                if (t < p->keep_from)
                    continue;
                const int64_t at = t - p->out->first;
                CHECK(at >= 0 && at < p->out->length);
                for (uint32_t c = 0; c < p->channels; ++c)
                    p->out->pcm[(size_t)at * p->channels + c] = planes[c][i];
                p->out->written[at] = 1;
            }
        }
        free(storage);
        return status;
    }
}

static void record_decoded(Player* p, const ooa_frame* frame) {
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.signal_count > 0);
    if (!p->decoded->pcm) {
        p->decoded->channels = info.signal_count;
        p->decoded->pcm = calloc((size_t)p->decoded->length * info.signal_count, sizeof(float));
        CHECK(p->decoded->pcm);
    }
    CHECK(info.signal_count == p->decoded->channels);
    for (uint32_t c = 0; c < info.signal_count; ++c) {
        ooa_signal_view view = INIT(ooa_signal_view);
        CHECK(api.frame_signal(frame, c, &view) == OOA_OK && view.sample_count == info.sample_count);
        for (uint32_t i = 0; i < view.sample_count; ++i) {
            const int64_t at = p->base + info.start_sample + i - p->decoded->first;
            CHECK(at >= 0 && at < p->decoded->length);
            p->decoded->pcm[(size_t)at * p->decoded->channels + c] = view.samples[(size_t)i * view.sample_stride];
            p->decoded->written[at] = 1;
        }
    }
}

static void forget_history(Player* p) {
    for (uint32_t i = 0; i < p->history_count; ++i)
        api.frame_release(p->history[i]);
    p->history_count = 0;
}

static void retain(Player* p, ooa_frame* frame) {
    if (p->history_count == MAX_WARM) {
        api.frame_release(p->history[0]);
        memmove(p->history, p->history + 1, (MAX_WARM - 1) * sizeof(p->history[0]));
        --p->history_count;
    }
    p->history[p->history_count++] = frame;
}

static void receive_all(Player* p) {
    for (;;) {
        ooa_frame* frame = NULL;
        const ooa_status status = api.decoder_receive(p->decoder, &frame);
        if (status == OOA_NEED_INPUT || status == OOA_END)
            return;
        if (status == OOA_CONFIG_CHANGED) {
            ooa_stream_config pending = INIT(ooa_stream_config);
            CHECK(api.decoder_pending_config(p->decoder, &pending) == OOA_OK);
            CHECK(api.decoder_accept_config(p->decoder, pending.config_id, p->epoch) == OOA_OK);
            if (!p->renderer) {
                p->renderer = make_renderer(p->layout, pending.sample_rate, p->epoch, &p->channels);
                ramp_log_clear(&p->ramps);
            }
            CHECK(p->channels == p->out->channels);
            continue;
        }
        CHECK(status == OOA_OK && frame);
        if (p->decoded)
            record_decoded(p, frame);
        if (p->switch_layout && !p->switched) {
            ooa_frame_info info = INIT(ooa_frame_info);
            CHECK(api.frame_info(frame, &info) == OOA_OK);
            if (p->base + info.start_sample >= p->switch_sample) {
                api.renderer_destroy(p->renderer);
                p->renderer = make_renderer(p->switch_layout, info.sample_rate, p->epoch, &p->channels);
                ramp_log_clear(&p->ramps);
                p->out = p->switch_out;
                CHECK(p->warm <= p->history_count);
                for (uint32_t i = p->history_count - p->warm; i < p->history_count; ++i)
                    CHECK(render(p, p->history[i], 0) == OOA_OK);
                p->switched = 1;
                p->switched_at = p->keep_from = p->base + info.start_sample;
            }
        }
        CHECK(render(p, frame, 1) == OOA_OK);
        retain(p, frame);
    }
}

static void push(Player* p, const unsigned char* bytes, size_t size, size_t chunk) {
    size_t at = 0;
    while (at < size) {
        ooa_input input = INIT(ooa_input);
        input.bytes = bytes + at;
        input.byte_count = size - at < chunk ? size - at : chunk;
        input.epoch = p->epoch;
        uint64_t consumed = 0;
        const ooa_status status = api.decoder_push(p->decoder, &input, &consumed);
        CHECK(status == OOA_OK || status == OOA_NEED_OUTPUT);
        at += (size_t)consumed;
        receive_all(p);
    }
}

static void finish(Player* p) {
    CHECK(api.decoder_finish(p->decoder) == OOA_OK);
    receive_all(p);
    if (p->renderer) {
        ooa_status status;
        do
            status = render(p, NULL, 1);
        while (status == OOA_OK);
        CHECK(status == OOA_END);
    }
}

static Player open_player(uint32_t programme, uint32_t layout, Output* out, uint64_t epoch) {
    Player p = {0};
    p.programme = programme;
    p.layout = layout;
    p.out = out;
    p.epoch = epoch;
    p.keep_from = INT64_MIN;
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.input_mode = OOA_BYTE_STREAM;
    config.intent = OOA_COMPLETE_SCENE;
    config.presentation_source_id = programme;
    config.epoch = epoch;
    CHECK(api.decoder_create(&config, &p.decoder) == OOA_OK);
    return p;
}

static void close_player(Player* p) {
    forget_history(p);
    free(p->ramps.ramps);
    api.renderer_destroy(p->renderer);
    api.decoder_destroy(p->decoder);
}

/* Seeks: new epoch, decoder and renderer reset, then units from first on,
   keeping the output from source sample keep_from. */
static void seek(Player* p, const Stream* s, uint32_t first, int64_t keep_from) {
    ++p->epoch;
    CHECK(api.decoder_reset(p->decoder, p->epoch) == OOA_OK);
    if (p->renderer)
        CHECK(api.renderer_reset(p->renderer, p->epoch) == OOA_OK);
    ramp_log_clear(&p->ramps);
    forget_history(p);
    p->base = (int64_t)first * s->samples_per_unit;
    p->keep_from = keep_from;
}

static Output play_all(const Stream* s, uint32_t layout, uint32_t channels, size_t chunk, Output* decoded) {
    Output out = output_new(s, channels);
    Player p = open_player(0, layout, &out, 1);
    p.decoded = decoded;
    push(&p, s->bytes, s->size, chunk);
    finish(&p);
    close_player(&p);
    return out;
}

/* The largest difference between a and b over the source samples both wrote
   from `from` on, and the first sample from which they agree exactly. */
typedef struct {
    double max_abs;
    int64_t identical_from, compared;
} Difference;

static Difference compare(const Output* a, const Output* b, int64_t from) {
    Difference d = {0, from, 0};
    CHECK(a->channels == b->channels && a->first == b->first && a->length == b->length);
    for (int64_t t = from; t - a->first < a->length; ++t) {
        const int64_t i = t - a->first;
        if (i < 0 || !a->written[i] || !b->written[i])
            continue;
        ++d.compared;
        for (uint32_t c = 0; c < a->channels; ++c) {
            const double e = fabs((double)a->pcm[i * a->channels + c] - b->pcm[i * a->channels + c]);
            if (e > 0)
                d.identical_from = t + 1;
            if (e > d.max_abs)
                d.max_abs = e;
        }
    }
    return d;
}

/* How the stream's OAMD updates follow each other: the ramp lengths, the
   distance between update starts, and how many updates begin before the
   previous ramp reaches its target. */
static void print_ramps(const RampLog* log) {
    CHECK(log->count > 0);
    int64_t ramp_min = NEVER, ramp_max = 0, gap_min = NEVER, gap_max = 0;
    uint32_t overlapping = 0;
    for (uint32_t i = 0; i < log->count; ++i) {
        const int64_t ramp = log->ramps[i].end - log->ramps[i].begin;
        ramp_min = ramp < ramp_min ? ramp : ramp_min;
        ramp_max = ramp > ramp_max ? ramp : ramp_max;
        if (i + 1 < log->count) {
            const int64_t gap = log->ramps[i + 1].begin - log->ramps[i].begin;
            gap_min = gap < gap_min ? gap : gap_min;
            gap_max = gap > gap_max ? gap : gap_max;
            overlapping += log->ramps[i + 1].begin <= log->ramps[i].end && ramp > 0;
        }
    }
    printf("OAMD updates %u: ramps %lld-%lld samples, %lld-%lld samples apart, %u begin before the previous ramp "
           "reaches its target\n",
           log->count, (long long)ramp_min, (long long)ramp_max, (long long)gap_min, (long long)gap_max,
           overlapping);
}

int main(int argc, char** argv) {
    CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    ooa_capability_query query = INIT(ooa_capability_query);
    ooa_capability_info info = INIT(ooa_capability_info);
    query.feature = OOA_CAP_JOC;
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    if (!info.supported) {
        printf("this library does not decode JOC; nothing to play\n");
        return 77;
    }
    uint32_t seek_exact = UINT32_MAX, switch_exact = UINT32_MAX;
    int arg = 1;
    for (; arg + 1 < argc && strncmp(argv[arg], "--", 2) == 0 && strcmp(argv[arg], "--repeat") != 0; arg += 2) {
        if (strcmp(argv[arg], "--seek-exact") == 0)
            seek_exact = (uint32_t)atoi(argv[arg + 1]);
        else if (strcmp(argv[arg], "--switch-exact") == 0)
            switch_exact = (uint32_t)atoi(argv[arg + 1]);
        else
            CHECK(!"unknown option");
    }
    Stream s = {0};
    if (argc - arg == 3 && strcmp(argv[arg], "--repeat") == 0) {
        size_t size = 0;
        unsigned char* unit = read_file(argv[arg + 2], &size);
        s = repeat_unit(unit, size, (uint32_t)atoi(argv[arg + 1]));
        free(unit);
    } else {
        CHECK(argc - arg == 1);
        s.bytes = read_file(argv[arg], &s.size);
    }
    index_units(&s);
    printf("access units %u, %u samples each at %u Hz, programmes %u\n", s.count, s.samples_per_unit,
           s.sample_rate, s.programmes);
    CHECK(s.count >= 8 && s.programmes >= 1);
    const int64_t unit = s.samples_per_unit;

    const uint32_t layout = OOA_5_1_4, channels = 10;
    /* The whole file once, keeping the decoded signals and the updates. */
    Output reference = output_new(&s, channels), decoded_reference = output_new(&s, 0);
    {
        Player p = open_player(0, layout, &reference, 1);
        p.decoded = &decoded_reference;
        push(&p, s.bytes, s.size, s.size);
        finish(&p);
        print_ramps(&p.ramps);
        close_player(&p);
    }

    /* Byte chunking changes nothing. */
    const size_t chunks[] = {1, 7, 4096};
    for (size_t i = 0; i < sizeof(chunks) / sizeof(chunks[0]); ++i) {
        Output chunked = play_all(&s, layout, channels, chunks[i], NULL);
        const Difference d = compare(&reference, &chunked, reference.first);
        printf("chunks of %zu bytes: max difference %g over %lld samples\n", chunks[i], d.max_abs,
               (long long)d.compared);
        CHECK(d.max_abs == 0 && d.compared > 0);
        output_free(&chunked);
    }

    /* Seeks to the start of access unit k with p units of pre-roll. The spans
       count source samples from the restart, the start of unit k - p. */
    const uint32_t targets[] = {1, 2, 3, s.count / 3, s.count / 2, s.count - 5};
    int64_t decoder_span = 0;
    printf("seek target | pre-roll units | max difference from the target | decoded signals identical after | "
           "gain difference carried to the target | output identical after\n");
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        const uint32_t k = targets[i];
        for (uint32_t pre = 0; pre <= 4 && pre <= k; ++pre) {
            Output out = output_new(&s, channels), decoded = output_new(&s, 0);
            Player p = open_player(0, layout, &out, 1);
            p.decoded = &decoded;
            const int64_t restart = (int64_t)(k - pre) * unit, at = (int64_t)k * unit;
            seek(&p, &s, k - pre, restart);
            push(&p, s.bytes + s.offsets[k - pre], s.size - s.offsets[k - pre], 4096);
            finish(&p);
            const Difference rendered = compare(&reference, &out, restart);
            const Difference signals = compare(&decoded_reference, &decoded, restart);
            const Difference target = compare(&reference, &out, at);
            const int64_t settled = ramp_settled(&p.ramps);
            const int64_t expected = settled > signals.identical_from ? settled : signals.identical_from;
            printf("%u | %u | %g | %lld | %.3g | %lld\n", k, pre, target.max_abs,
                   (long long)(signals.identical_from - restart), carried(&p.ramps, at),
                   (long long)(rendered.identical_from - restart));
            CHECK(rendered.compared > 0 && signals.compared > 0);
            /* The decoder catches up within one access unit. From the later of
               that and a completed ramp on, the output is continuous playback's. */
            CHECK(signals.identical_from - restart < unit);
            CHECK(rendered.identical_from <= expected);
            if (expected <= at)
                CHECK(target.max_abs == 0);
            if (pre >= seek_exact)
                CHECK(target.max_abs == 0);
            decoder_span = signals.identical_from - restart > decoder_span ? signals.identical_from - restart
                                                                            : decoder_span;
            close_player(&p);
            output_free(&out);
            output_free(&decoded);
        }
    }
    printf("decoded signals identical at most %lld samples after the restart\n", (long long)decoder_span);

    /* A target switch from 5.1.4 to 9.1.6 at the frame that starts access unit
       k: a new renderer, first rendering the last `warm` frames (discarded). */
    Output reference_916 = play_all(&s, OOA_9_1_6, 16, s.size, NULL);
    printf("target switch at sample | retained frames rendered first | max difference from the switch | "
           "gain difference carried to the switch | output identical after the renderer's first sample\n");
    for (uint32_t warm = 0; warm <= MAX_WARM; ++warm) {
        Output before = output_new(&s, channels), after = output_new(&s, 16);
        Player p = open_player(0, layout, &before, 1);
        p.switch_layout = OOA_9_1_6;
        p.switch_sample = (int64_t)(s.count / 2) * unit;
        p.switch_out = &after;
        p.warm = warm;
        push(&p, s.bytes, s.size, 4096);
        finish(&p);
        CHECK(p.switched);
        const int64_t start = p.ramps.start, settled = ramp_settled(&p.ramps);
        const Difference d = compare(&reference_916, &after, p.switched_at);
        const Difference from_start = compare(&reference_916, &after, start);
        printf("%lld | %u | %g | %.3g | %lld\n", (long long)p.switched_at, warm, d.max_abs,
               carried(&p.ramps, p.switched_at), (long long)(from_start.identical_from - start));
        CHECK(d.compared > 0);
        CHECK(d.identical_from <= (settled > p.switched_at ? settled : p.switched_at));
        if (settled <= p.switched_at)
            CHECK(d.max_abs == 0);
        if (warm >= switch_exact)
            CHECK(d.max_abs == 0);
        close_player(&p);
        output_free(&before);
        output_free(&after);
    }

    /* Many seek and reset cycles on one decoder and renderer give the same
       samples every time. */
    {
        Output out = output_new(&s, channels), first = output_new(&s, channels);
        Player p = open_player(0, layout, &out, 1);
        const uint32_t k = s.count / 2, pre = 2;
        const int64_t at = (int64_t)k * unit;
        for (int cycle = 0; cycle < 200; ++cycle) {
            memset(out.written, 0, (size_t)out.length);
            seek(&p, &s, k - pre, at);
            push(&p, s.bytes + s.offsets[k - pre], s.offsets[k + 2] - s.offsets[k - pre], 4096);
            if (!cycle) {
                memcpy(first.pcm, out.pcm, (size_t)out.length * channels * sizeof(float));
                memcpy(first.written, out.written, (size_t)out.length);
                continue;
            }
            const Difference d = compare(&first, &out, at);
            CHECK(d.max_abs == 0 && d.compared > 0);
        }
        const Difference d = compare(&reference, &first, at);
        printf("200 seek and reset cycles: identical; %lld samples compared, %g from continuous playback\n",
               (long long)d.compared, d.max_abs);
        close_player(&p);
        output_free(&out);
        output_free(&first);
    }
    output_free(&reference);
    output_free(&decoded_reference);
    output_free(&reference_916);
    free(s.bytes);
    free(s.offsets);
    return 0;
}
