// SPDX-License-Identifier: Apache-2.0
// Long-stream lifetime of the IAMF reader and the OAR renderer through ooa.h.
// A generated LPCM stream carries an object that moves and fades within each
// temporal unit and is back where it started at each unit's end, and a stereo
// bed in a second mix presentation. One process reads it again and again:
// reset and replayed in other chunk sizes, recovering from a corrupt OBU,
// starting at other units, switching presentations, and with frames held past
// their reader. Every decoded sample must equal its LPCM word, and every
// rendered sample must repeat bit for bit wherever the same unit is read again.
#include <ooa/ooa.h>

#include "fixtures/iamf_stream.hpp"
#include "lifetime_support.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
using lifetime::Digest;
using lifetime::view;
using namespace iamf_fixture;

constexpr std::uint32_t frame = 960, trim_start = 17, trim_end = 23, max_channels = 10;
constexpr unsigned position_id = 0, gain_id = 30, output_gain_id = 31;
constexpr std::uint32_t object_presentation = 0, bed_presentation = 200;
ooa_api_v1 api{};

// Channel 0 is the object, 1 and 2 the bed's left and right.
std::int16_t word(unsigned channel, std::uint64_t t) {
    const auto mixed = static_cast<std::uint32_t>(t * 2654435761u + (channel + 1) * 0x9e3779b9u);
    return static_cast<std::int16_t>(static_cast<int>(mixed >> 18) - 8192);
}

float sample(unsigned channel, std::uint64_t t) { return static_cast<float>(word(channel, t)) / 32768.0f; }

Bytes descriptors() {
    MixElement object;
    object.element_id = 0;
    object.mix_gain_id = gain_id;
    object.position_id = position_id;
    object.default_positions = {{30, 0, 127}};
    MixElement bed;
    bed.element_id = 20;
    bed.mix_gain_id = 40;
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(0, 1, {0}));
    append(out, channel_element(20, 1, {1}, 1, 1));
    append(out, mix_presentation_obu(object_presentation, 48000, std::vector<MixElement>{object}, output_gain_id,
                                     {{"en-us", "Moving object"}}));
    append(out, mix_presentation_obu(bed_presentation, 48000, std::vector<MixElement>{bed}, 41,
                                     {{"en-us", "Stereo bed"}}));
    return out;
}

// Each unit starts at +30 degrees and 0 dB, moves to its own direction while
// fading and returns. A ramp's last sample falls short of its end value, so
// every unit closes with a held step: renderer state is then the same at each
// unit boundary whether the renderer read the units before it or starts there.
Bytes unit_bytes(unsigned unit, unsigned count) {
    Bytes out = obu(temporal_delimiter, {});
    const Polar home{30, 0, 127};
    const Polar away{static_cast<int>(unit * 53 % 220) - 110, static_cast<int>(unit % 3) * 15, 127};
    append(out, polar_block(position_id, {{frame / 4, 0, {home}},
                                          {frame / 4, 3, {away}},
                                          {frame / 4, 3, {home}},
                                          {frame / 4, 0, {home}}}));
    const auto depth = static_cast<std::int16_t>(-512 * static_cast<int>(1 + unit % 4));
    append(out, gain_block(gain_id, {{frame / 2, 1, 0, depth}, {frame / 4, 3, 0, 0}, {frame / 4, 0, 0, 0}}));
    append(out, gain_block(output_gain_id, {{frame, 0, 0, 0}}));
    std::vector<std::int16_t> object(frame), bed(2 * frame);
    for (unsigned n = 0; n < frame; ++n) {
        const auto t = std::uint64_t{unit} * frame + n;
        object[n] = word(0, t);
        bed[2 * n] = word(1, t);
        bed[2 * n + 1] = word(2, t);
    }
    const unsigned start = unit == 0 ? trim_start : 0, end = unit == count - 1 ? trim_end : 0;
    append(out, lpcm_frame(0, object, end, start));
    append(out, lpcm_frame(1, bed, end, start));
    return out;
}

using Reader = std::unique_ptr<ooa_iamf_reader, decltype(api.iamf_reader_destroy)>;
using Frame = std::unique_ptr<const ooa_frame, decltype(api.frame_release)>;
using Renderer = std::unique_ptr<ooa_renderer, decltype(api.renderer_destroy)>;

ooa_iamf_config config(std::uint32_t presentation, std::uint64_t epoch, unsigned first_unit) {
    auto result = view<ooa_iamf_config>();
    result.presentation_id_known = 1;
    result.presentation_id = presentation;
    result.epoch = epoch;
    result.start_sample = std::int64_t{first_unit} * frame;
    return result;
}

Reader create(std::uint32_t presentation, std::uint64_t epoch) {
    const auto c = config(presentation, epoch, 0);
    ooa_iamf_reader* raw{};
    CHECK(api.iamf_reader_create(&c, &raw) == OOA_OK && raw);
    return {raw, api.iamf_reader_destroy};
}

struct Target {
    std::uint32_t preset, channels;
};
constexpr std::array targets{Target{OOA_STEREO, 2}, Target{OOA_5_1, 6}, Target{OOA_7_1, 8}, Target{OOA_5_1_4, 10}};

struct Output {
    Renderer renderer{nullptr, api.renderer_destroy};
    std::array<std::uint32_t, max_channels> roles{};
    std::array<std::array<float, frame>, max_channels> pcm{};
};
using Outputs = std::array<Output, targets.size()>;

// A renderer serves one reader generation and epoch, so each starts from its
// generation's first frame.
void create_renderers(Outputs& outputs, const ooa_frame* first) {
    for (std::size_t i = 0; i < targets.size(); ++i) {
        auto& output = outputs[i];
        auto config = view<ooa_oar_config>();
        config.target = targets[i].preset;
        ooa_renderer* raw{};
        CHECK(api.oar_create(&config, first, &raw, nullptr) == OOA_OK && raw);
        output.renderer.reset(raw);
        auto info = view<ooa_oar_info>();
        CHECK(api.oar_info(raw, &info) == OOA_OK);
        CHECK(info.channel_count == targets[i].channels && info.delay_samples == 0 && info.tail_samples == 0);
        for (std::uint32_t ch = 0; ch < targets[i].channels; ++ch) {
            auto channel = view<ooa_oar_channel_view>();
            CHECK(api.oar_channel(raw, ch, &channel) == OOA_OK);
            output.roles[ch] = channel.speaker_known ? channel.speaker.role : std::uint32_t{OOA_CUSTOM};
        }
        CHECK(output.roles[0] == OOA_FRONT_LEFT && output.roles[1] == OOA_FRONT_RIGHT);
    }
}

// Speaker renderers have no tail; draining closes them.
void close_renderers(Outputs& outputs) {
    for (std::size_t i = 0; i < targets.size(); ++i) {
        auto& output = outputs[i];
        if (!output.renderer) continue;
        auto buffer = view<ooa_audio_buffer>();
        buffer.channel_count = targets[i].channels;
        auto result = view<ooa_render_result>();
        CHECK(api.renderer_drain_audio(output.renderer.get(), &buffer, &result) == OOA_END &&
              result.committed_frames == 0);
        output.renderer.reset();
    }
}

struct Valid {
    std::uint32_t begin, end;
};
Valid valid(const ooa_range& range) { return {range.begin_known ? range.begin : 0, range.end_known ? range.end : frame}; }

// One decoded unit as the visitor sees it.
struct Unit {
    unsigned index{};
    std::uint32_t presentation{};
    Valid range{};
    const ooa_frame* frame{};
    const Outputs* outputs{};
};

void check_frame(const ooa_frame* raw, std::uint32_t presentation, std::uint64_t epoch, unsigned unit,
                 unsigned access_unit, unsigned count, Valid& range) {
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(raw, &info) == OOA_OK);
    CHECK(info.profile == OOA_IAMF_PROFILE && info.presentation_id == presentation && info.epoch == epoch);
    CHECK(info.access_unit == access_unit && info.start_sample == std::int64_t{unit} * frame);
    CHECK(info.sample_rate == 48000 && info.sample_count == frame && info.scene_bound);
    range = valid(info.codec_valid);
    CHECK(range.begin == (unit == 0 ? trim_start : 0) && range.end == (unit == count - 1 ? frame - trim_end : frame));
    auto native = view<ooa_iamf_frame_view>();
    CHECK(api.iamf_frame(raw, &native) == OOA_OK && native.element_count == 1 && native.binding_status == OOA_OK);
    const unsigned first_channel = presentation == bed_presentation ? 1 : 0;
    const std::uint32_t signals = presentation == bed_presentation ? 2 : 1;
    CHECK(info.signal_count == signals);
    for (std::uint32_t c = 0; c < signals; ++c) {
        auto signal = view<ooa_signal_view>();
        CHECK(api.frame_signal(raw, c, &signal) == OOA_OK);
        CHECK(signal.samples && signal.sample_stride && signal.sample_count == frame);
        for (auto n = range.begin; n < range.end; ++n)
            CHECK(signal.samples[std::size_t{n} * signal.sample_stride] ==
                  sample(first_channel + c, std::uint64_t{unit} * frame + n));
    }
}

void render(const ooa_frame* raw, Outputs& outputs, const Unit& unit, bool retry = false) {
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(raw, &info) == OOA_OK);
    for (std::size_t i = 0; i < targets.size(); ++i) {
        auto& output = outputs[i];
        std::array<float*, max_channels> planes{};
        for (std::uint32_t ch = 0; ch < targets[i].channels; ++ch) {
            planes[ch] = output.pcm[ch].data();
            std::fill_n(planes[ch], frame, std::numeric_limits<float>::quiet_NaN());
        }
        const ooa_audio_buffer buffer{sizeof(ooa_audio_buffer), targets[i].channels, frame, planes.data(), nullptr};
        if (retry) lifetime::short_output(api, output.renderer.get(), raw, buffer, frame);
        auto result = view<ooa_render_result>();
        CHECK(api.renderer_process(output.renderer.get(), raw, &buffer, &result) == OOA_OK);
        CHECK(result.output_frames == frame && result.committed_frames == frame && result.required_frames == frame);
        CHECK(result.start_sample == info.start_sample && result.epoch == info.epoch && !result.filter_tail);
        const auto out = valid(result.codec_valid);
        CHECK(out.begin == unit.range.begin && out.end == unit.range.end);
        for (std::uint32_t ch = 0; ch < targets[i].channels; ++ch) {
            for (auto n = unit.range.begin; n < unit.range.end; ++n) {
                const float value = output.pcm[ch][n];
                CHECK(std::isfinite(value));
                // The final quarter holds the object at M+030 and 0 dB.
                // Allow one sample for the last position update.
                const bool bed = unit.presentation == bed_presentation;
                if (!bed && n <= 3 * frame / 4) continue;
                const auto t = std::uint64_t{unit.index} * frame + n;
                const float expected = output.roles[ch] == OOA_FRONT_LEFT          ? sample(bed ? 1 : 0, t)
                                       : bed && output.roles[ch] == OOA_FRONT_RIGHT ? sample(2, t)
                                                                                    : 0.0f;
                CHECK(std::abs(value - expected) < 2e-5f);
            }
        }
    }
}

// Units [first, last) of one reader generation, pushed after its descriptors
// in chunks of the given size. A corrupt OBU may stand before one unit.
struct Segment {
    std::uint32_t presentation;
    std::uint64_t epoch;
    unsigned first, last;
    std::uint32_t chunk;
    std::optional<unsigned> corrupt_before{};
};

// An obu_size whose LEB128 runs past eight bytes.
Bytes corrupt_obu() {
    Bytes bytes{obu_type_byte(parameter_block)};
    bytes.insert(bytes.end(), 8, 0x80);
    bytes.push_back(0x01);
    return bytes;
}

struct Fed {
    ooa_status status{OOA_OK};
    unsigned received{};
    std::uint64_t corrupt_offset{};
};

template<class Visit>
Fed feed(ooa_iamf_reader* reader, Outputs& outputs, const Segment& segment, unsigned count, Visit&& visit) {
    Fed fed;
    Bytes pending = descriptors();
    std::size_t at = 0;
    std::uint64_t appended = pending.size();
    unsigned next = segment.first;
    bool corrupted = false;
    const auto refill = [&] {
        if (at > (1u << 16)) {
            pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(at));
            at = 0;
        }
        while (pending.size() - at < segment.chunk && next < segment.last) {
            if (segment.corrupt_before == next && !corrupted) {
                fed.corrupt_offset = appended;
                const auto bad = corrupt_obu();
                append(pending, bad);
                appended += bad.size();
                corrupted = true;
            }
            const auto unit = unit_bytes(next++, count);
            append(pending, unit);
            appended += unit.size();
        }
    };
    const auto receive = [&] {
        for (;;) {
            ooa_frame* raw{};
            const auto status = api.iamf_reader_receive(reader, &raw);
            if (status != OOA_OK) {
                CHECK(!raw && (status == OOA_NEED_INPUT || status == OOA_END));
                return status;
            }
            const Frame owned{raw, api.frame_release};
            Unit unit{segment.first + fed.received, segment.presentation, {}, raw, &outputs};
            CHECK(unit.index < segment.last);
            check_frame(raw, segment.presentation, segment.epoch, unit.index, fed.received, count, unit.range);
            if (fed.received == 0) create_renderers(outputs, raw);
            render(raw, outputs, unit);
            visit(unit);
            ++fed.received;
        }
    };
    for (;;) {
        refill();
        if (at == pending.size()) break;
        const auto n = static_cast<std::uint32_t>(std::min<std::size_t>(segment.chunk, pending.size() - at));
        std::uint32_t consumed{};
        const auto status = api.iamf_reader_push(reader, pending.data() + at, n, &consumed);
        if (status < 0) {
            if (!corrupted)
                throw std::runtime_error("iamf_reader_push " + std::to_string(status) + " epoch " +
                                         std::to_string(segment.epoch) + " received " + std::to_string(fed.received));
            fed.status = status;
            return fed;
        }
        CHECK(status == OOA_OK || status == OOA_NEED_INPUT || status == OOA_NEED_OUTPUT);
        CHECK(consumed <= n && (status == OOA_NEED_OUTPUT || consumed == n));
        const auto before = fed.received;
        CHECK(receive() == OOA_NEED_INPUT);
        CHECK(consumed > 0 && fed.received - before == (status == OOA_NEED_INPUT ? 0u : 1u));
        at += consumed;
    }
    const auto finished = api.iamf_reader_finish(reader);
    CHECK(finished == OOA_OK || finished == OOA_END);
    CHECK(receive() == OOA_END);
    CHECK(fed.received == segment.last - segment.first);
    return fed;
}

// Every valid decoded and rendered sample, in time order.
struct StreamDigest {
    std::array<std::array<Digest, max_channels>, targets.size()> outputs;
    unsigned units{};
    bool operator==(const StreamDigest&) const = default;

    void add(const Unit& unit) {
        for (std::size_t i = 0; i < targets.size(); ++i)
            for (std::uint32_t ch = 0; ch < targets[i].channels; ++ch)
                for (auto n = unit.range.begin; n < unit.range.end; ++n)
                    outputs[i][ch].add_sample((*unit.outputs)[i].pcm[ch][n]);
        ++units;
    }
};

// The rendered valid samples of chosen units of the object presentation.
struct Captures {
    std::map<unsigned, std::array<std::array<std::vector<float>, max_channels>, targets.size()>> units;

    void want(unsigned first, unsigned last) {
        for (auto u = first; u < last; ++u) units[u];
    }
    void record(const Unit& unit) {
        const auto found = units.find(unit.index);
        if (found == units.end()) return;
        for (std::size_t i = 0; i < targets.size(); ++i)
            for (std::uint32_t ch = 0; ch < targets[i].channels; ++ch)
                found->second[i][ch].assign((*unit.outputs)[i].pcm[ch].begin() + unit.range.begin,
                                            (*unit.outputs)[i].pcm[ch].begin() + unit.range.end);
    }
    void compare(const Unit& unit) const {
        const auto& recorded = units.at(unit.index);
        for (std::size_t i = 0; i < targets.size(); ++i)
            for (std::uint32_t ch = 0; ch < targets[i].channels; ++ch) {
                CHECK(recorded[i][ch].size() == unit.range.end - unit.range.begin);
                for (auto n = unit.range.begin; n < unit.range.end; ++n)
                    CHECK(recorded[i][ch][n - unit.range.begin] == (*unit.outputs)[i].pcm[ch][n]);
            }
    }
};

// Reset with a bed frame queued, then destroy the same reader with an
// object frame queued while the host still owns its predecessor.
void cancel_queued(unsigned count, const Captures& captures) {
    Bytes stream = descriptors();
    append(stream, unit_bytes(0, count));
    const auto first_end = stream.size();
    append(stream, unit_bytes(1, count));
    const auto second_end = stream.size();
    append(stream, unit_bytes(2, count));
    lifetime::cancellation_cycles(frame, [&] {
        auto reader = create(bed_presentation, 1);
        auto queue = [&](std::size_t at, std::size_t begin, std::size_t end) {
            std::uint32_t consumed{};
            CHECK(api.iamf_reader_push(reader.get(), stream.data() + at,
                                       static_cast<std::uint32_t>(stream.size() - at), &consumed) == OOA_NEED_OUTPUT);
            // The last selected substream can precede the physical TU end.
            at += consumed;
            CHECK(at > begin && at <= end);
            CHECK(api.iamf_reader_push(reader.get(), stream.data() + at,
                                       static_cast<std::uint32_t>(stream.size() - at), &consumed) == OOA_NEED_OUTPUT &&
                  consumed == 0);
            return at;
        };
        CHECK(queue(0, 0, first_end) == first_end); // The bed is the last substream.
        const auto next = config(object_presentation, 2, 0);
        CHECK(api.iamf_reader_reset(reader.get(), &next) == OOA_OK);
        ooa_frame* raw{};
        CHECK(api.iamf_reader_receive(reader.get(), &raw) == OOA_NEED_INPUT && !raw);
        const auto at = queue(0, 0, first_end);
        CHECK(api.iamf_reader_receive(reader.get(), &raw) == OOA_OK && raw);
        const Frame held{raw, api.frame_release};
        Outputs outputs;
        create_renderers(outputs, raw);
        queue(at, first_end, second_end);
        reader.reset();
        Unit unit{0, object_presentation, {}, held.get(), &outputs};
        check_frame(held.get(), object_presentation, 2, 0, 0, count, unit.range);
        render(held.get(), outputs, unit, true);
        captures.compare(unit);
    });
}

void reset(ooa_iamf_reader* reader, Outputs& outputs, std::uint32_t presentation, std::uint64_t epoch,
           unsigned first_unit) {
    close_renderers(outputs);
    const auto c = config(presentation, epoch, first_unit);
    CHECK(api.iamf_reader_reset(reader, &c) == OOA_OK);
}

void checkpoint(bool measure, std::string_view phase, std::uint32_t cycle, std::uint64_t unit) {
    if (measure) lifetime::checkpoint(phase, cycle, "unit", unit);
}

struct Progress {
    bool measure;
    std::uint32_t cycle;
    unsigned count;
    unsigned next{1};
    void operator()(unsigned done) {
        if (next <= 4 && done == std::uint64_t{count} * next / 4) {
            checkpoint(measure, "steady", cycle, done);
            ++next;
        }
    }
};
} // namespace

int main(int argc, char** argv) try {
    if (argc > 2) throw std::runtime_error("usage: ooa_iamf_lifetime_tests [UNITS_PER_CYCLE]");
    const bool measure = argc == 2;
    const unsigned count = measure ? lifetime::parse_count(argv[1], 24) : 24;
    CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    checkpoint(measure, "baseline", 0, 0);

    // Units read again after resets: two from a third of the way, two past
    // the middle, the first two and the last two, and the held units.
    const unsigned third = count / 3, past_middle = count / 2 + 1;
    const std::array<std::pair<unsigned, unsigned>, 4> ranges{
        {{past_middle, past_middle + 2}, {third, third + 2}, {count - 2, count}, {0, 2}}};
    const std::array<unsigned, 2> held_units{count / 4, count - 1};
    Captures captures;
    for (const auto& [first, last] : ranges) captures.want(first, last);
    for (const auto u : held_units) captures.want(u, u + 1);
    std::array<Frame, 2> held{Frame{nullptr, api.frame_release}, Frame{nullptr, api.frame_release}};

    // Cycle 1: one pass in 4096-byte chunks records the reference.
    Outputs outputs;
    auto reader = create(object_presentation, 1);
    StreamDigest reference;
    {
        Progress progress{measure, 1, count};
        feed(reader.get(), outputs, {object_presentation, 1, 0, count, 4096}, count, [&](const Unit& unit) {
            reference.add(unit);
            captures.record(unit);
            for (std::size_t h = 0; h < held.size(); ++h) {
                if (unit.index != held_units[h]) continue;
                api.frame_retain(unit.frame);
                held[h].reset(unit.frame);
            }
            progress(unit.index + 1);
        });
        CHECK(reference.units == count && held[0] && held[1]);
    }

    // Cycle 2: reset and replay in 1021-byte chunks.
    {
        reset(reader.get(), outputs, object_presentation, 2, 0);
        StreamDigest digest;
        Progress progress{measure, 2, count};
        feed(reader.get(), outputs, {object_presentation, 2, 0, count, 1021}, count, [&](const Unit& unit) {
            digest.add(unit);
            progress(unit.index + 1);
        });
        CHECK(digest == reference);
    }

    // Cycle 3: a corrupt OBU halfway fails the reader, which stays failed
    // until a reset starting at the first unit it did not deliver.
    {
        reset(reader.get(), outputs, object_presentation, 3, 0);
        StreamDigest digest;
        Progress progress{measure, 3, count};
        const auto visit = [&](const Unit& unit) {
            digest.add(unit);
            progress(unit.index + 1);
        };
        const unsigned bad_unit = count / 2;
        Segment corrupt{object_presentation, 3, 0, count, 777};
        corrupt.corrupt_before = bad_unit;
        const auto failed = feed(reader.get(), outputs, corrupt, count, visit);
        CHECK(failed.status == OOA_CORRUPT && failed.received <= bad_unit && failed.received + 1 >= bad_unit);
        auto diagnostic = view<ooa_diagnostic>();
        CHECK(api.iamf_reader_diagnostic(reader.get(), &diagnostic) == OOA_OK);
        CHECK(diagnostic.status == OOA_CORRUPT && diagnostic.stage == OOA_STAGE_IAMF_OBU && diagnostic.epoch == 3);
        CHECK(diagnostic.byte_known && diagnostic.source_byte_offset == failed.corrupt_offset);
        const std::uint8_t byte = 0;
        std::uint32_t consumed = 1;
        CHECK(api.iamf_reader_push(reader.get(), &byte, 1, &consumed) == OOA_INVALID_STATE && consumed == 0);
        ooa_frame* raw{};
        CHECK(api.iamf_reader_receive(reader.get(), &raw) == OOA_INVALID_STATE && !raw);
        CHECK(api.iamf_reader_finish(reader.get()) == OOA_INVALID_STATE);
        checkpoint(measure, "failed", 3, failed.received);
        reset(reader.get(), outputs, object_presentation, 4, failed.received);
        feed(reader.get(), outputs, {object_presentation, 4, failed.received, count, 4096}, count, visit);
        CHECK(digest == reference);
    }

    // Cycle 4: start at other units, each with a new epoch and new renderers.
    {
        std::uint64_t epoch = 10;
        for (const auto& [first, last] : ranges) {
            reset(reader.get(), outputs, object_presentation, epoch, first);
            feed(reader.get(), outputs, {object_presentation, epoch++, first, last, 1500}, count,
                 [&](const Unit& unit) { captures.compare(unit); });
        }
        checkpoint(measure, "seeks", 4, count);
    }

    // Cycle 5: switch to the bed presentation and back.
    {
        reset(reader.get(), outputs, object_presentation, 20, third);
        feed(reader.get(), outputs, {object_presentation, 20, third, third + 2, 2048}, count,
             [&](const Unit& unit) { captures.compare(unit); });
        reset(reader.get(), outputs, bed_presentation, 21, third + 2);
        feed(reader.get(), outputs, {bed_presentation, 21, third + 2, third + 6, 2048}, count, [](const Unit&) {});
        reset(reader.get(), outputs, object_presentation, 22, past_middle);
        feed(reader.get(), outputs, {object_presentation, 22, past_middle, past_middle + 2, 2048}, count,
             [&](const Unit& unit) { captures.compare(unit); });
        checkpoint(measure, "presentation_switch", 5, past_middle + 2);
    }

    // Cycle 6: the reader and renderers go; each held frame keeps its samples
    // and its descriptors, and renders as before with a renderer of its own.
    close_renderers(outputs);
    reader.reset();
    checkpoint(measure, "sessions_destroyed_frames_held", 6, count);
    for (std::size_t h = 0; h < held.size(); ++h) {
        Unit unit{held_units[h], object_presentation, {}, held[h].get(), &outputs};
        check_frame(held[h].get(), object_presentation, 1, unit.index, unit.index, count, unit.range);
        create_renderers(outputs, held[h].get());
        render(held[h].get(), outputs, unit);
        captures.compare(unit);
        close_renderers(outputs);
    }
    for (auto& frame_ref : held) lifetime::release_held(api, frame_ref);
    checkpoint(measure, "held_frames_released", 6, count);

    // Cycle 7: a fresh reader in 8192-byte chunks.
    {
        auto fresh = create(object_presentation, 30);
        StreamDigest digest;
        Progress progress{measure, 7, count};
        lifetime::LiveAllocations live;
        feed(fresh.get(), outputs, {object_presentation, 30, 0, count, 8192}, count, [&](const Unit& unit) {
            digest.add(unit);
            if (unit.index >= count / 2) live.observe();
            progress(unit.index + 1);
        });
        live.check("streaming", targets.front().channels * frame);
        CHECK(digest == reference);
        close_renderers(outputs);
    }
    checkpoint(measure, "fresh_sessions_destroyed", 7, count);
    cancel_queued(count, captures);
    checkpoint(measure, "cancelled", 7, count);
    if (measure) {
        std::cout << "units_per_cycle=" << count;
        for (std::size_t i = 0; i < targets.size(); ++i)
            std::cout << " pcm" << targets[i].channels << "_ch0_digest=" << std::hex << reference.outputs[i][0].value
                      << std::dec;
        std::cout << std::endl;
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
