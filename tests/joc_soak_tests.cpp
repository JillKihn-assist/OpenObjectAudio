// SPDX-License-Identifier: Apache-2.0
// Repeated pre-roll, cancellation, target switch and reset over the
// self-written JOC room stream, with the decoded signals compared with one
// continuous decode and the heap's high-water mark between checkpoints.
// See tests/STREAM_LIFETIME.md.
#include <ooa/ooa.h>

#include "fixtures/ffmpeg/mono_frame.hpp"
#include "joc_room_layouts.hpp"
#include "lifetime_support.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// glibc without ASan: count every heap block the process holds, so the peak
// inside a call is seen, not only at the points the test samples. Shared
// libraries resolve malloc to these definitions before libc's.
#if defined(__linux__) && defined(__GLIBC__) && !defined(OOA_TEST_ASAN_ALLOCATOR)
#define OOA_SOAK_HEAP_HOOK
#include <atomic>
#include <malloc.h>
#include <unistd.h>

extern "C" {
void* __libc_malloc(std::size_t);
void __libc_free(void*);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* __libc_memalign(std::size_t, std::size_t);
}

namespace heap_hook {
std::atomic<std::int64_t> live{0}, high{0}, ever{0};
std::atomic<std::uint64_t> blocks{0};

void* grew(void* block) {
    if (!block) return block;
    blocks.fetch_add(1, std::memory_order_relaxed);
    const auto size = static_cast<std::int64_t>(malloc_usable_size(block));
    const auto now = live.fetch_add(size, std::memory_order_relaxed) + size;
    auto seen = high.load(std::memory_order_relaxed);
    while (now > seen && !high.compare_exchange_weak(seen, now, std::memory_order_relaxed)) {
    }
    seen = ever.load(std::memory_order_relaxed);
    while (now > seen && !ever.compare_exchange_weak(seen, now, std::memory_order_relaxed)) {
    }
    return block;
}
void shrink(void* block) {
    if (block) live.fetch_sub(static_cast<std::int64_t>(malloc_usable_size(block)), std::memory_order_relaxed);
}
} // namespace heap_hook

extern "C" {
void* malloc(std::size_t size) noexcept { return heap_hook::grew(__libc_malloc(size)); }
void free(void* block) noexcept {
    heap_hook::shrink(block);
    __libc_free(block);
}
void* calloc(std::size_t count, std::size_t size) noexcept { return heap_hook::grew(__libc_calloc(count, size)); }
void* realloc(void* old, std::size_t size) noexcept {
    const auto before = old ? static_cast<std::int64_t>(malloc_usable_size(old)) : 0;
    void* block = __libc_realloc(old, size);
    if (!block && size) return block; // The old block stays allocated.
    heap_hook::live.fetch_sub(before, std::memory_order_relaxed);
    return heap_hook::grew(block);
}
void* memalign(std::size_t alignment, std::size_t size) noexcept {
    return heap_hook::grew(__libc_memalign(alignment, size));
}
void* aligned_alloc(std::size_t alignment, std::size_t size) noexcept { return memalign(alignment, size); }
int posix_memalign(void** out, std::size_t alignment, std::size_t size) noexcept {
    if (!alignment || alignment % sizeof(void*) || (alignment & (alignment - 1))) return 22; // EINVAL
    void* block = memalign(alignment, size);
    if (!block) return 12; // ENOMEM
    *out = block;
    return 0;
}
void* valloc(std::size_t size) noexcept { return memalign(static_cast<std::size_t>(sysconf(_SC_PAGESIZE)), size); }
void* pvalloc(std::size_t size) noexcept {
    const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    return memalign(page, (size + page - 1) / page * page);
}
}
#endif

namespace {
using lifetime::Digest;
using lifetime::view;
using room::Layout;
using room::layouts;

constexpr std::uint32_t rate = 48000, au_samples = 1536, delay = 577, tail_length = 1152;
constexpr std::int64_t pts_origin = 7093;
constexpr std::uint64_t byte_origin = 20;
constexpr unsigned max_joc_sequence = 1023, first_joc_sequence = 1019;
constexpr std::uint32_t reference_units = 48, max_preroll = 4, max_retained = 4;
constexpr std::uint32_t no_restart = std::numeric_limits<std::uint32_t>::max();
ooa_api_v1 api{};

using Bytes = std::vector<std::uint8_t>;
using Decoder = std::unique_ptr<ooa_decoder, decltype(api.decoder_destroy)>;
using Frame = std::unique_ptr<const ooa_frame, decltype(api.frame_release)>;
using Renderer = std::unique_ptr<ooa_renderer, decltype(api.renderer_destroy)>;

// The heap the process holds now and the highest value since the last mark.
// ASan builds see the live bytes at every sample() call, other builds nothing.
struct Heap {
    std::int64_t sampled_high{};
    static constexpr bool exact =
#ifdef OOA_SOAK_HEAP_HOOK
        true;
#else
        false;
#endif
    static constexpr bool available =
#if defined(OOA_SOAK_HEAP_HOOK) || defined(OOA_TEST_ASAN_ALLOCATOR)
        true;
#else
        false;
#endif
    static std::int64_t now() {
#if defined(OOA_SOAK_HEAP_HOOK)
        return heap_hook::live.load(std::memory_order_relaxed);
#elif defined(OOA_TEST_ASAN_ALLOCATOR)
        return static_cast<std::int64_t>(__sanitizer_get_current_allocated_bytes());
#else
        return 0;
#endif
    }
    static std::uint64_t blocks() {
#ifdef OOA_SOAK_HEAP_HOOK
        return heap_hook::blocks.load(std::memory_order_relaxed);
#else
        return 0;
#endif
    }
    void sample() { sampled_high = std::max(sampled_high, now()); }
    void raise(std::int64_t value) {
        sampled_high = std::max(sampled_high, value);
#ifdef OOA_SOAK_HEAP_HOOK
        auto seen = heap_hook::high.load(std::memory_order_relaxed);
        while (value > seen && !heap_hook::high.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
        }
#endif
    }
    void mark() {
        sampled_high = now();
#ifdef OOA_SOAK_HEAP_HOOK
        heap_hook::high.store(sampled_high, std::memory_order_relaxed);
#endif
    }
    std::int64_t high() const {
#ifdef OOA_SOAK_HEAP_HOOK
        return heap_hook::high.load(std::memory_order_relaxed);
#else
        return sampled_high;
#endif
    }
};
Heap heap;

// The rise above the heap at the start of each kind of operation.
enum Op {
    op_open, op_unit, op_config_unit, op_restart, op_render, op_render_first, op_switch, op_switch_create, op_drain, op_cancel,
    op_destroy, op_count
};
constexpr std::array<std::string_view, op_count> op_names{
    "open", "unit", "unit_with_config", "restart", "render", "render_after_reset", "switch", "switch_new_renderer", "drain", "cancel",
    "decoder_create"};
std::uint64_t config_events{};
struct OpStats {
    std::uint64_t count{}, blocks{};
    std::int64_t peak{}, net_max{std::numeric_limits<std::int64_t>::min()};
};
std::array<OpStats, op_count> op_stats{};

// Measurements nest: an inner one leaves the outer one's high-water mark
// covering both.
struct Measure {
    Op op;
    std::int64_t base, outer_high;
    std::uint64_t blocks, configs;
    explicit Measure(Op kind)
        : op{kind}, base{Heap::now()}, outer_high{heap.high()}, blocks{Heap::blocks()}, configs{config_events} {
        heap.mark();
    }
    ~Measure() {
        heap.sample();
        if (op == op_unit && configs != config_events) op = op_config_unit;
        auto& stats = op_stats[op];
        ++stats.count;
        stats.blocks += Heap::blocks() - blocks;
        stats.peak = std::max(stats.peak, heap.high() - base);
        stats.net_max = std::max(stats.net_max, Heap::now() - base);
        heap.raise(outer_high);
    }
};

// Deterministic choices; the seed and the iteration count name a run.
struct Random {
    std::uint64_t state;
    std::uint32_t below(std::uint32_t n) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<std::uint32_t>((state >> 33) % n);
    }
    bool one_in(std::uint32_t n) { return below(n) == 0; }
};

struct Stream {
    Bytes packet;
    int sequence_bit{};
    const Bytes& unit(std::uint32_t au, std::uint32_t restart);
};

unsigned sequence_of(std::uint32_t au, std::uint32_t restart) {
    return au >= restart ? (au - restart) % max_joc_sequence + 1
                         : (first_joc_sequence - 1 + au % max_joc_sequence) % max_joc_sequence + 1;
}

const Bytes& Stream::unit(std::uint32_t au, std::uint32_t restart) {
    eac3_fixture::write(packet, sequence_bit, 10, sequence_of(au, restart));
    eac3_fixture::update_crc(packet);
    return packet;
}

int joc_sequence_bit(const Bytes& bytes) {
    auto config = view<ooa_decoder_config>();
    config.intent = OOA_INSPECT;
    config.input_mode = OOA_ACCESS_UNIT;
    ooa_decoder* raw_decoder{};
    CHECK(api.decoder_create(&config, &raw_decoder) == OOA_OK);
    const Decoder decoder{raw_decoder, api.decoder_destroy};
    auto input = view<ooa_input>();
    input.bytes = bytes.data();
    input.byte_count = bytes.size();
    std::uint64_t consumed{};
    CHECK(api.decoder_push(raw_decoder, &input, &consumed) == OOA_OK && consumed == bytes.size());
    ooa_frame* raw{};
    CHECK(api.decoder_receive(raw_decoder, &raw) == OOA_CONFIG_CHANGED);
    auto pending = view<ooa_stream_config>();
    CHECK(api.decoder_pending_config(raw_decoder, &pending) == OOA_OK);
    CHECK(api.decoder_accept_config(raw_decoder, pending.config_id, 0) == OOA_OK);
    CHECK(api.decoder_receive(raw_decoder, &raw) == OOA_OK && raw);
    const Frame frame{raw, api.frame_release};
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(raw, &info) == OOA_OK && info.joc_decoded && info.inspect_joc_source.known &&
          !info.inspect_joc_source.word_swapped);
    // TS 103 420: dmix_config, num_objs, ext_config and clip gain precede sequence_count.
    return static_cast<int>(info.inspect_joc_source.source_bit_offset) + 3 + 6 + 3 + 3 + 5;
}

using Signals = std::array<std::span<const float>, 2>;

Signals signals_of(const ooa_frame* frame, const ooa_frame_info& info) {
    CHECK(info.signal_count == 2 && info.base_decoded && info.joc_decoded && info.oamd_decoded &&
          info.signals_reconstructed && info.scene_bound);
    Signals rows{};
    for (std::uint32_t i = 0; i < rows.size(); ++i) {
        auto signal = view<ooa_signal_view>();
        CHECK(api.frame_signal(frame, i, &signal) == OOA_OK);
        CHECK(signal.samples && signal.sample_stride == 1 && signal.sample_count == info.sample_count);
        rows[i] = {signal.samples, signal.sample_count};
    }
    return rows;
}

Digest digest_of(const ooa_frame* frame) {
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(frame, &info) == OOA_OK);
    Digest digest;
    digest.add(info.epoch);
    digest.add(info.config_id);
    digest.add(static_cast<std::uint64_t>(info.start_sample));
    for (const auto& row : signals_of(frame, info))
        for (float sample : row) digest.add_sample(sample);
    return digest;
}

// Decodes AUs [first, last] of the stream in one session and appends the
// signals, or only the drained tail, to rows.
void decode(Stream& stream, std::uint32_t first, std::uint32_t last, std::uint32_t restart, bool tail_only,
            std::vector<std::array<std::vector<float>, 2>>& units, std::array<std::vector<float>, 2>& tail) {
    auto config = view<ooa_decoder_config>();
    config.intent = OOA_COMPLETE_SCENE;
    config.input_mode = OOA_ACCESS_UNIT;
    config.epoch = 1;
    ooa_decoder* raw_decoder{};
    CHECK(api.decoder_create(&config, &raw_decoder) == OOA_OK);
    const Decoder decoder{raw_decoder, api.decoder_destroy};
    std::uint64_t epoch = 1;
    bool configured = false;
    const auto take = [&](const ooa_frame* frame) {
        auto info = view<ooa_frame_info>();
        CHECK(api.frame_info(frame, &info) == OOA_OK);
        const auto rows = signals_of(frame, info);
        if (info.filter_tail) {
            for (unsigned row = 0; row < 2; ++row) tail[row].insert(tail[row].end(), rows[row].begin(), rows[row].end());
        } else if (!tail_only) {
            CHECK(info.sample_count == au_samples);
            units.push_back({std::vector<float>(rows[0].begin(), rows[0].end()),
                             std::vector<float>(rows[1].begin(), rows[1].end())});
        }
    };
    const auto receive = [&] {
        for (;;) {
            ooa_frame* raw{};
            const auto status = api.decoder_receive(raw_decoder, &raw);
            if (status == OOA_NEED_INPUT || status == OOA_END) return;
            if (status == OOA_CONFIG_CHANGED) {
                auto pending = view<ooa_stream_config>();
                CHECK(api.decoder_pending_config(raw_decoder, &pending) == OOA_OK);
                CHECK(pending.delay_samples == delay && pending.tail_samples == tail_length);
                // Only the last configuration's tail counts.
                for (auto& row : tail) row.clear();
                if (configured) ++epoch;
                configured = true;
                CHECK(api.decoder_accept_config(raw_decoder, pending.config_id, epoch) == OOA_OK);
                continue;
            }
            CHECK(status == OOA_OK && raw);
            const Frame frame{raw, api.frame_release};
            take(raw);
        }
    };
    for (auto au = first; au <= last; ++au) {
        const auto bytes = stream.unit(au, restart);
        auto input = view<ooa_input>();
        input.bytes = bytes.data();
        input.byte_count = bytes.size();
        input.epoch = epoch;
        input.offset_known = 1;
        input.source_byte_offset = byte_origin + std::uint64_t(au) * bytes.size();
        if (au == first) input.pts = {pts_origin + std::int64_t(first) * au_samples, {1, rate}, 1, 0};
        std::uint64_t consumed{};
        CHECK(api.decoder_push(raw_decoder, &input, &consumed) == OOA_OK && consumed == bytes.size());
        receive();
    }
    CHECK(api.decoder_finish(raw_decoder) == OOA_OK);
    receive();
    CHECK(tail[0].size() == tail_length && tail[1].size() == tail_length);
}

// Continuous decoding from the first AU through more than one cycle of the
// 10-bit JOC sequence count. Each AU decodes to what the same position of
// the next cycle decodes to once the decoder has warmed up, so the cycle
// gives continuous playback's signals at every AU. An AU after a restart
// carries the sequence count of a continuous AU and is compared with it.
struct Reference {
    std::uint32_t steady_unit{};
    std::vector<std::array<std::vector<float>, 2>> units;
    float at(unsigned row, std::int64_t sample, std::uint32_t restart) const {
        const auto shifted = sample + delay;
        CHECK(shifted >= 0);
        const auto au = static_cast<std::uint32_t>(shifted / au_samples);
        const auto residue = (sequence_of(au, restart) + max_joc_sequence - first_joc_sequence) % max_joc_sequence;
        const auto unit = residue < steady_unit ? residue + max_joc_sequence : residue;
        return units[unit][row][static_cast<std::size_t>(shifted % au_samples)];
    }
};

Reference continuous(Stream& stream) {
    Reference reference;
    std::array<std::vector<float>, 2> tail;
    constexpr std::uint32_t total = max_joc_sequence + reference_units;
    decode(stream, 0, total - 1, no_restart, false, reference.units, tail);
    CHECK(reference.units.size() == total);
    // The first AU from which every AU decodes like the same AU a cycle later.
    std::uint32_t steady = reference_units;
    while (steady > 0 && reference.units[steady - 1] == reference.units[steady - 1 + max_joc_sequence]) --steady;
    CHECK(steady + 8 < reference_units);
    reference.steady_unit = steady;
    for (std::uint32_t u = steady; u < steady + max_joc_sequence; ++u)
        CHECK(sequence_of(u, no_restart) == sequence_of(u + max_joc_sequence, no_restart));
    return reference;
}

// Largest absolute difference and the number of samples compared.
struct Error {
    double max{};
    std::uint64_t samples{};
    void add(double difference) {
        max = std::max(max, difference);
        ++samples;
    }
};

// Signal error from a seek target or a JOC restart on: the target AU, the
// next one, and every later AU.
using Distance = std::array<Error, 3>;

struct Tally {
    std::array<Distance, max_preroll + 1> seek{};
    Distance restart{};
    // Tails after one fed AU, and after more.
    std::array<Error, 2> drain_tail{}, restart_tail{};
    Error routing, held;
    std::array<std::uint64_t, max_retained + 1> switches{};
    std::array<std::uint64_t, max_preroll + 1> seeks{};
    std::uint64_t aus{}, frames{}, restarts{}, drains{}, cancels{}, destroys{}, pending_resets{}, byte_stream{}, tails_skipped{};
};

struct Output {
    Renderer renderer{nullptr, api.renderer_destroy};
    std::vector<std::array<float, au_samples>> pcm;
    bool fresh{};

    void prepare(const Layout& layout, std::uint64_t epoch) {
        fresh = true;
        if (renderer) {
            CHECK(api.renderer_reset(renderer.get(), epoch) == OOA_OK);
            return;
        }
        pcm.resize(layout.channels);
        auto config = view<ooa_render_config>();
        config.profile = OOA_OAMD_PROFILE;
        config.layout = layout.preset;
        config.sample_rate = rate;
        config.epoch = epoch;
        config.cold_start_first_target = 1;
        ooa_renderer* raw{};
        CHECK(api.renderer_create(&config, &raw) == OOA_OK);
        renderer.reset(raw);
    }

    // Returns the largest difference from the default routing of the two
    // beds. Samples before the configuration's first stay silent.
    double render(const Layout& layout, const ooa_frame* frame, const ooa_frame_info& info, const Signals& signals,
                  std::int64_t config_start) {
        std::array<float*, 16> planes{};
        for (std::uint32_t ch = 0; ch < layout.channels; ++ch) {
            planes[ch] = pcm[ch].data();
            std::fill_n(planes[ch], info.sample_count, std::numeric_limits<float>::quiet_NaN());
        }
        const ooa_audio_buffer buffer{sizeof(ooa_audio_buffer), layout.channels, au_samples, planes.data(), nullptr};
        auto result = view<ooa_render_result>();
        {
            Measure measure{fresh ? op_render_first : op_render};
            CHECK(api.renderer_process(renderer.get(), frame, &buffer, &result) == OOA_OK);
        }
        fresh = false;
        CHECK(result.committed_frames == info.sample_count && result.output_frames == info.sample_count &&
              result.start_sample == info.start_sample && result.epoch == info.epoch);
        double worst{};
        for (unsigned ch = 0; ch < layout.channels; ++ch)
            for (std::uint32_t i = 0; i < info.sample_count; ++i) {
                float expected = 0.f;
                if ((ch == layout.left || ch == layout.right) && info.start_sample + std::int64_t(i) >= config_start)
                    expected = signals[ch == layout.right][i] * layout.gain;
                const auto sample = pcm[ch][i];
                CHECK(std::isfinite(sample));
                worst = std::max(worst, double(std::abs(sample - expected)));
            }
        return worst;
    }
};

// The frames a host keeps for a new renderer, newest last, without
// allocating while it plays.
struct Retained {
    std::array<Frame, max_retained> frames{Frame{nullptr, api.frame_release}, Frame{nullptr, api.frame_release},
                                          Frame{nullptr, api.frame_release}, Frame{nullptr, api.frame_release}};
    std::size_t next{}, count{};
    void add(const ooa_frame* frame) {
        api.frame_retain(frame);
        frames[next].reset(frame);
        next = (next + 1) % max_retained;
        count = std::min<std::size_t>(count + 1, max_retained);
    }
    const ooa_frame* newest(std::size_t back) const { // back < count
        return frames[(next + max_retained - 1 - back) % max_retained].get();
    }
    void clear() {
        for (auto& frame : frames) frame.reset();
        next = count = 0;
    }
};

using Rows = std::array<std::vector<float>, 2>;

struct Player {
    Stream& stream;
    const Reference& reference;
    Tally& tally;
    Random& random;
    Decoder decoder{nullptr, api.decoder_destroy};
    std::uint32_t mode{OOA_ACCESS_UNIT};
    std::uint64_t epoch{100}, config_id{}, stale_config_id{};
    std::array<Output, layouts.size()> outputs{};
    std::size_t layout{};
    bool configured{}, rendering{};
    // The segment: the AU fed first, the AU from which signals are compared
    // and the AU at which the JOC sequence restarts.
    std::uint32_t origin{}, anchor{}, preroll{}, restart{no_restart};
    bool anchor_is_restart{};
    std::int64_t config_start{};
    Retained retained;
    std::vector<std::pair<Frame, Digest>> held;
    // Tails collected while playing, compared once the measurement ends.
    Rows restart_tail, drain_tail;

    Player(Stream& s, const Reference& r, Tally& t, Random& g) : stream{s}, reference{r}, tally{t}, random{g} {
        held.reserve(2);
        for (auto* rows : {&restart_tail, &drain_tail})
            for (auto& row : *rows) row.reserve(tail_length);
    }

    void create_decoder() {
        Measure measure{op_destroy};
        decoder.reset();
        mode = random.one_in(3) ? OOA_BYTE_STREAM : OOA_ACCESS_UNIT;
        auto config = view<ooa_decoder_config>();
        config.intent = OOA_COMPLETE_SCENE;
        config.input_mode = mode;
        config.epoch = ++epoch;
        ooa_decoder* raw{};
        CHECK(api.decoder_create(&config, &raw) == OOA_OK);
        decoder.reset(raw);
        config_id = stale_config_id = 0; // Configuration IDs belong to one decoder.
        retained.clear();
        configured = rendering = false;
    }

    void on_config() {
        auto pending = view<ooa_stream_config>();
        CHECK(api.decoder_pending_config(decoder.get(), &pending) == OOA_OK);
        CHECK(pending.config_id > config_id && pending.delay_samples == delay && pending.tail_samples == tail_length);
        if (stale_config_id)
            CHECK(api.decoder_accept_config(decoder.get(), stale_config_id, epoch) == OOA_INVALID_ARGUMENT);
        if (configured) {
            // A JOC restart: the new configuration starts at the restart AU
            // with a new epoch, and the old configuration's frames no longer
            // serve a new renderer.
            CHECK(pending.access_unit == restart - origin &&
                  pending.start_sample == std::int64_t(pending.access_unit) * au_samples);
            ++epoch;
            retained.clear();
            anchor = restart;
            anchor_is_restart = true;
            ++tally.restarts;
        } else {
            CHECK(pending.access_unit == 0 && pending.start_sample == 0);
        }
        CHECK(api.decoder_accept_config(decoder.get(), pending.config_id, epoch) == OOA_OK);
        outputs[layout].prepare(layouts[layout], epoch);
        stale_config_id = config_id;
        config_id = pending.config_id;
        config_start = pending.start_sample;
        configured = rendering = true;
        ++config_events;
        heap.sample();
    }

    void consume(const ooa_frame* frame) {
        auto info = view<ooa_frame_info>();
        CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == epoch && info.config_id == config_id);
        CHECK(info.codec_valid.begin_known && info.codec_valid.end_known);
        const auto begin = std::int64_t(origin) * au_samples + info.start_sample;
        CHECK(!info.pts.valid || info.pts.ticks * info.pts.time_base.num * rate ==
                                     (pts_origin + begin) * info.pts.time_base.den);
        const auto signals = signals_of(frame, info);
        ++tally.frames;
        if (info.filter_tail) {
            // A restart's old tail follows the AU before the restart.
            auto& rows = restart != no_restart && begin < std::int64_t(restart) * au_samples ? restart_tail : drain_tail;
            for (unsigned row = 0; row < 2; ++row) {
                CHECK(rows[row].size() + info.sample_count <= tail_length);
                rows[row].insert(rows[row].end(), signals[row].begin(), signals[row].end());
            }
        } else {
            for (auto i = info.codec_valid.begin; i < info.codec_valid.end; ++i) {
                const auto sample = begin + std::int64_t(i);
                const auto from = std::int64_t(anchor) * au_samples;
                if (sample < from) continue;
                const auto distance = std::min<std::int64_t>((sample - from) / au_samples, 2);
                auto& error = (anchor_is_restart ? tally.restart : tally.seek[preroll])[static_cast<std::size_t>(distance)];
                for (unsigned row = 0; row < 2; ++row)
                    error.add(std::abs(double(signals[row][static_cast<std::size_t>(i)]) -
                                       reference.at(row, sample, restart)));
            }
        }
        if (rendering) tally.routing.add(outputs[layout].render(layouts[layout], frame, info, signals, config_start));
        heap.sample();
        if (!info.filter_tail) {
            retained.add(frame);
            if (held.size() < 2 && random.one_in(64)) {
                api.frame_retain(frame);
                held.emplace_back(Frame{frame, api.frame_release}, digest_of(frame));
            }
        }
    }

    // Receive until the decoder needs input; END only after finish.
    ooa_status pump() {
        for (;;) {
            ooa_frame* raw{};
            const auto status = api.decoder_receive(decoder.get(), &raw);
            heap.sample();
            if (status == OOA_NEED_INPUT || status == OOA_END) {
                CHECK(!raw);
                return status;
            }
            if (status == OOA_CONFIG_CHANGED) {
                CHECK(!raw);
                on_config();
                continue;
            }
            CHECK(status == OOA_OK && raw);
            const Frame frame{raw, api.frame_release};
            consume(raw);
        }
    }

    void push(std::span<const std::uint8_t> bytes, std::uint64_t offset, bool first) {
        while (!bytes.empty()) {
            auto input = view<ooa_input>();
            input.bytes = bytes.data();
            input.byte_count = bytes.size();
            input.epoch = epoch;
            input.offset_known = 1;
            input.source_byte_offset = byte_origin + offset;
            if (first) input.pts = {pts_origin + std::int64_t(origin) * au_samples, {1, rate}, 1, 0};
            std::uint64_t consumed{};
            const auto status = api.decoder_push(decoder.get(), &input, &consumed);
            heap.sample();
            if (status == OOA_NEED_OUTPUT) {
                CHECK(consumed < bytes.size());
                pump();
            } else {
                CHECK(status == OOA_OK && consumed == bytes.size());
            }
            bytes = bytes.subspan(static_cast<std::size_t>(consumed));
            offset += consumed;
            first = first && !consumed;
        }
    }

    void feed(std::uint32_t au, std::size_t limit = std::numeric_limits<std::size_t>::max()) {
        const auto& bytes = stream.unit(au, restart);
        const auto all = std::span{bytes}.first(std::min(limit, bytes.size()));
        const auto offset = std::uint64_t(au) * bytes.size();
        const bool first = au == origin;
        if (mode == OOA_ACCESS_UNIT) {
            push(all, offset, first);
        } else {
            // Byte streams: split each syncframe once at a varying byte.
            const auto split = 1 + random.below(static_cast<std::uint32_t>(bytes.size() - 1));
            push(all.first(std::min<std::size_t>(split, all.size())), offset, first);
            if (split < all.size()) {
                pump();
                push(all.subspan(split), offset + split, false);
            }
        }
        ++tally.aus;
    }

    void reset_session() {
        CHECK(api.decoder_reset(decoder.get(), ++epoch) == OOA_OK);
        ooa_frame* raw{};
        CHECK(api.decoder_receive(decoder.get(), &raw) == OOA_NEED_INPUT && !raw);
        retained.clear();
        configured = rendering = false;
    }

    // A new renderer for another layout first renders some retained frames,
    // the ones a host keeps for that purpose, then takes over.
    void switch_target() {
        auto next_index = static_cast<std::size_t>(random.below(static_cast<std::uint32_t>(layouts.size() - 1)));
        if (next_index >= layout) ++next_index;
        Measure measure{outputs[next_index].renderer ? op_switch : op_switch_create};
        switch_to(next_index);
    }

    void switch_to(std::size_t next) {
        layout = next;
        const auto& target = layouts[layout];
        outputs[layout].prepare(target, epoch);
        const auto warm = random.below(static_cast<std::uint32_t>(retained.count) + 1);
        for (auto back = warm; back-- > 0;) {
            const auto* frame = retained.newest(back);
            auto info = view<ooa_frame_info>();
            CHECK(api.frame_info(frame, &info) == OOA_OK);
            tally.routing.add(outputs[layout].render(target, frame, info, signals_of(frame, info), config_start));
        }
        ++tally.switches[warm];
    }

    // The tail a decoder drains after `last` once it has decoded the four
    // AUs before it, or nothing when the session saw fewer than `history`.
    void compare_tail(Rows& rows, std::uint32_t last, std::uint32_t first_fed, std::uint32_t restart_at,
                      std::array<Error, 2>& errors) {
        if (rows[0].empty()) return;
        CHECK(rows[0].size() == tail_length && rows[1].size() == tail_length);
        const auto from = restart_at <= last ? std::max(restart_at, last >= 4 ? last - 4 : 0u) : last - 4;
        std::vector<std::array<std::vector<float>, 2>> unused;
        Rows expected;
        decode(stream, from, last, restart_at, true, unused, expected);
        // A restart less than four AUs before `last` leaves the reference
        // decoder colder than the session; those tails are not compared.
        if (restart_at <= last && restart_at + 4 > last) {
            ++tally.tails_skipped;
        } else {
            auto& error = errors[last > first_fed];
            for (unsigned row = 0; row < 2; ++row)
                for (std::size_t i = 0; i < tail_length; ++i)
                    error.add(std::abs(double(rows[row][i]) - double(expected[row][i])));
        }
        for (auto& row : rows) row.clear();
    }

    void verify_held() {
        for (const auto& [frame, digest] : held) tally.held.add(digest_of(frame.get()) == digest ? 0. : 1.);
    }

    void segment(std::uint32_t iteration) {
        if (!decoder || random.one_in(24)) {
            if (decoder) ++tally.destroys;
            create_decoder();
        } else {
            Measure measure{op_cancel};
            reset_session();
        }
        if (mode == OOA_BYTE_STREAM) ++tally.byte_stream;
        verify_held();
        if (!held.empty() && iteration % 37 == 0) held.erase(held.begin());

        const auto target = max_preroll + random.below(1u << 20);
        preroll = random.below(max_preroll + 1);
        origin = target - preroll;
        anchor = target;
        anchor_is_restart = false;
        const auto length = 1 + random.below(40);
        const auto last = target + length - 1;
        restart = length >= 3 && random.one_in(6) ? target + 1 + random.below(length - 2) : no_restart;
        const auto switch_at = random.one_in(2) ? origin + random.below(last - origin + 1) : no_restart;
        ++tally.seeks[preroll];

        // Sometimes cancel while the first configuration waits.
        if (random.one_in(16)) {
            {
                Measure measure{op_open};
                // Whole syncframes without receiving: the configuration stays pending.
                const auto count = mode == OOA_BYTE_STREAM ? 2u : 1u;
                for (auto au = origin; au < origin + count; ++au)
                    push(stream.unit(au, restart), std::uint64_t(au) * stream.packet.size(), au == origin);
                tally.aus += count;
                ooa_frame* raw{};
                CHECK(api.decoder_receive(decoder.get(), &raw) == OOA_CONFIG_CHANGED && !raw);
                auto pending = view<ooa_stream_config>();
                CHECK(api.decoder_pending_config(decoder.get(), &pending) == OOA_OK);
                stale_config_id = pending.config_id;
            }
            ++tally.pending_resets;
            ++tally.cancels;
            return;
        }

        {
            Measure measure{op_open};
            feed(origin);
            pump();
        }
        for (auto au = origin + 1; au <= last; ++au) {
            if (au == switch_at && configured) switch_target();
            {
                Measure measure{au == restart ? op_restart : op_unit};
                feed(au);
                pump();
            }
            if (restart_tail[0].size() == tail_length)
                compare_tail(restart_tail, restart - 1, origin, no_restart, tally.restart_tail);
        }
        if (random.one_in(2)) {
            {
                Measure measure{op_drain};
                CHECK(api.decoder_finish(decoder.get()) == OOA_OK);
                CHECK(pump() == OOA_END);
                auto drain = view<ooa_render_result>();
                CHECK(api.renderer_drain(outputs[layout].renderer.get(), &drain) == OOA_END && drain.output_frames == 0);
            }
            compare_tail(drain_tail, last, restart != no_restart ? restart : origin, restart, tally.drain_tail);
            ++tally.drains;
        } else {
            // Leave all of the next syncframe behind, or part of it in a byte stream.
            Measure measure{op_cancel};
            const auto size = stream.packet.size();
            const bool partial = mode == OOA_BYTE_STREAM && random.one_in(2);
            feed(last + 1, partial ? 1 + random.below(static_cast<std::uint32_t>(size - 1)) : size);
            ++tally.cancels;
        }
        if (restart_tail[0].size() == tail_length)
            compare_tail(restart_tail, restart - 1, origin, no_restart, tally.restart_tail);
        // A cancellation can cut a restart's old tail short.
        CHECK(drain_tail[0].empty());
        for (auto& row : restart_tail) row.clear();
    }

    void teardown() {
        retained.clear();
        held.clear();
        decoder.reset();
        for (auto& output : outputs) output.renderer.reset();
        configured = rendering = false;
        stale_config_id = 0;
    }
};

void print(std::string_view name, const Error& error) {
    std::cout << ' ' << name << "_max=" << error.max << ' ' << name << "_samples=" << error.samples;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc < 2 || argc > 4)
        throw std::runtime_error("usage: ooa_joc_soak_tests FIXTURE.ec3 [ITERATIONS [SEED]]");
    std::uint32_t iterations = 96;
    const bool measure = argc >= 3;
    if (measure) iterations = lifetime::parse_count(argv[2], 96);
    Random random{argc == 4 ? lifetime::parse_count(argv[3], 0) : 47};
    CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    std::ifstream file{argv[1], std::ios::binary};
    CHECK(file);
    Stream stream{Bytes{std::istreambuf_iterator<char>(file), {}}};
    stream.sequence_bit = joc_sequence_bit(stream.packet);
    if (measure) lifetime::checkpoint("baseline", 0, "iteration", 0);
    const auto reference = continuous(stream);

    Tally tally;
    Player player{stream, reference, tally, random};
    // A quiet point every 32 iterations: everything released, the heap
    // returns to the size of the second one.
    constexpr std::uint32_t quiet_every = 32;
    std::int64_t first_quiet{-1}, quiet_growth{}, quiet_last{};
    std::uint32_t quiet_points{};
    for (std::uint32_t i = 1; i <= iterations; ++i) {
        player.segment(i);
        if (i % quiet_every == 0) {
            player.teardown();
            quiet_last = Heap::now();
            // The first points include one-time initialization.
            if (++quiet_points == 2) first_quiet = quiet_last;
            if (quiet_points > 2) quiet_growth = std::max(quiet_growth, quiet_last - first_quiet);
            if (measure && i % (quiet_every * 64) == 0) lifetime::checkpoint("quiet", 0, "iteration", i);
        }
    }
    player.teardown();
    if (measure) lifetime::checkpoint("finished", 0, "iteration", iterations);

    std::cout << "iterations=" << iterations << " aus=" << tally.aus << " frames=" << tally.frames
              << " steady_unit=" << reference.steady_unit << " byte_stream_segments=" << tally.byte_stream
              << " restarts=" << tally.restarts << " drains=" << tally.drains << " cancels=" << tally.cancels
              << " pending_config_resets=" << tally.pending_resets << " decoders_recreated=" << tally.destroys << '\n';
    for (std::uint32_t p = 0; p <= max_preroll; ++p) {
        std::cout << "seek preroll=" << p << " seeks=" << tally.seeks[p];
        print("target_au", tally.seek[p][0]);
        print("next_au", tally.seek[p][1]);
        print("later", tally.seek[p][2]);
        std::cout << '\n';
    }
    std::cout << "restart";
    print("restart_au", tally.restart[0]);
    print("next_au", tally.restart[1]);
    print("later", tally.restart[2]);
    print("old_tail_after_one_au", tally.restart_tail[0]);
    print("old_tail", tally.restart_tail[1]);
    std::cout << "\ndrain";
    print("tail_after_one_au", tally.drain_tail[0]);
    print("tail", tally.drain_tail[1]);
    std::cout << " tails_skipped=" << tally.tails_skipped;
    std::cout << "\nrender";
    print("routing", tally.routing);
    for (std::uint32_t w = 0; w <= max_retained; ++w) std::cout << " switches_retained_" << w << '=' << tally.switches[w];
    print("held_mismatch", tally.held);
    std::cout << '\n';
    if (Heap::available) {
        std::cout << "heap source=" << (Heap::exact ? "glibc_every_block" : "asan_api_returns")
                  << " quiet_points=" << quiet_points << " quiet_baseline_bytes=" << first_quiet
                  << " quiet_last_bytes=" << quiet_last << " quiet_growth_bytes=" << quiet_growth;
#ifdef OOA_SOAK_HEAP_HOOK
        const auto ever = heap_hook::ever.load(std::memory_order_relaxed);
        std::cout << " process_peak_bytes=" << ever << " peak_above_quiet_bytes=" << ever - first_quiet;
#endif
        std::cout << '\n';
        for (std::size_t op = 0; op < op_count; ++op) {
            const auto& stats = op_stats[op];
            if (!stats.count) continue;
            std::cout << "heap op=" << op_names[op] << " count=" << stats.count
                      << " peak_above_start_bytes=" << stats.peak << " net_max_bytes=" << stats.net_max;
            if (Heap::exact) std::cout << " blocks_per_op=" << double(stats.blocks) / double(stats.count);
            std::cout << '\n';
        }
    } else {
        std::cout << "heap unavailable\n";
    }

    // Pre-roll of one AU or more, and every AU after a restart's first,
    // reproduce continuous decoding; the beds route without error.
    for (std::uint32_t p = 1; p <= max_preroll; ++p)
        for (const auto& error : tally.seek[p]) CHECK(error.max == 0.);
    CHECK(tally.seek[0][1].max == 0. && tally.seek[0][2].max == 0.);
    CHECK(tally.restart[1].max == 0. && tally.restart[2].max == 0.);
    CHECK(tally.drain_tail[1].max == 0. && tally.restart_tail[1].max == 0.);
    CHECK(tally.routing.max <= 1e-7 && tally.held.max == 0.);
    // One stereo float32 block of slack, as in the lifetime tests.
    CHECK(quiet_points >= 3 && quiet_growth <= std::int64_t(2 * au_samples * sizeof(float)));
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
