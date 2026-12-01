// SPDX-License-Identifier: Apache-2.0
#include "ooa/iamf_reader.hpp"

extern "C" {
#include <IAMF_decoder.h>
#include <IAMF_observer.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <utility>

namespace ooa {
namespace {

constexpr unsigned obu_sequence_header = 31;
constexpr unsigned obu_codec_config = 0;
constexpr unsigned obu_audio_element = 1;
constexpr unsigned obu_mix_presentation = 2;
constexpr unsigned obu_audio_frame = 5;        // Explicit substream ID.
constexpr unsigned obu_audio_frame_id0 = 6;    // 6..23 carry substream IDs 0..17.
constexpr unsigned obu_audio_frame_id17 = 23;
constexpr unsigned obu_max_size = 2u << 20; // IAMF section 3.2: an OBU is at most 2 MB.

bool audio_frame(unsigned type) { return type >= obu_audio_frame && type <= obu_audio_frame_id17; }

std::optional<std::uint64_t> read_leb128(std::span<const std::uint8_t> bytes, std::size_t& i) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 56; shift += 7) {
        if (i >= bytes.size()) return std::nullopt;
        const auto byte = bytes[i++];
        value |= std::uint64_t(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return value;
    }
    return std::nullopt;
}

struct Obu {
    unsigned type{};
    std::size_t header{};  // Header byte and obu_size.
    std::size_t payload{}; // obu_size: optional header fields and the payload.
    std::size_t body{};    // Offset of the payload proper from the start of the OBU.
    std::size_t size() const { return header + payload; }
};

enum class Framing { complete, need_more, invalid_size, invalid_header, too_large };

// One OBU header (IAMF section 3.2): obu_type, obu_redundant_copy, a flag that
// is obu_trimming_status_flag on audio frames, obu_extension_flag and
// obu_size; then the trim counts and the extension header when flagged. The
// optional fields lie inside obu_size. leb128 values longer than 8 bytes are invalid.
Framing frame_obu(std::span<const std::uint8_t> bytes, Obu& obu) {
    if (bytes.empty()) return Framing::need_more;
    obu.type = bytes[0] >> 3;
    std::uint64_t size = 0;
    std::size_t i = 1;
    for (unsigned shift = 0;; shift += 7, ++i) {
        if (i >= bytes.size()) return Framing::need_more;
        if (i > 8) return Framing::invalid_size;
        size |= std::uint64_t(bytes[i] & 0x7f) << shift;
        if (!(bytes[i] & 0x80)) break;
    }
    obu.header = i + 1;
    if (size + obu.header > obu_max_size) return Framing::too_large;
    obu.payload = static_cast<std::size_t>(size);
    if (bytes.size() - obu.header < obu.payload) return Framing::need_more;
    const auto within = bytes.first(obu.size());
    std::size_t at = obu.header;
    if (audio_frame(obu.type) && (bytes[0] & 0x02))
        if (!read_leb128(within, at) || !read_leb128(within, at)) return Framing::invalid_header;
    if (bytes[0] & 0x01) {
        const auto extension = read_leb128(within, at);
        if (!extension || *extension > within.size() - at) return Framing::invalid_header;
        at += static_cast<std::size_t>(*extension);
    }
    obu.body = at;
    return Framing::complete;
}

// The fields of an audio element descriptor this adapter checks (IAMF section 3.6).
struct AudioElement {
    std::uint64_t id{}, codec{};
    unsigned type{};
    std::vector<std::uint64_t> substreams;
    unsigned layers{}; // Channel elements: num_layers of the scalable channel layout.
};

// Skips a ParamDefinition() (IAMF section 3.6.1).
bool skip_param_definition(std::span<const std::uint8_t> p, std::size_t& i) {
    if (!read_leb128(p, i) || !read_leb128(p, i) || i >= p.size()) return false;
    const bool mode = p[i++] & 0x80;
    if (mode) return true;
    const auto duration = read_leb128(p, i), constant = read_leb128(p, i);
    if (!duration || !constant) return false;
    if (*constant) return true;
    const auto count = read_leb128(p, i);
    if (!count || *count > p.size()) return false;
    for (std::uint64_t k = 0; k < *count; ++k)
        if (!read_leb128(p, i)) return false;
    return true;
}

std::optional<AudioElement> parse_audio_element(std::span<const std::uint8_t> p) {
    AudioElement e;
    std::size_t i = 0;
    const auto id = read_leb128(p, i);
    if (!id || i >= p.size()) return std::nullopt;
    e.id = *id;
    e.type = p[i++] >> 5;
    const auto codec = read_leb128(p, i), substreams = read_leb128(p, i);
    if (!codec || !substreams || *substreams > p.size()) return std::nullopt;
    e.codec = *codec;
    for (std::uint64_t k = 0; k < *substreams; ++k) {
        const auto s = read_leb128(p, i);
        if (!s) return std::nullopt;
        e.substreams.push_back(*s);
    }
    const auto parameters = read_leb128(p, i);
    if (!parameters || *parameters > p.size()) return std::nullopt;
    for (std::uint64_t k = 0; k < *parameters; ++k) {
        const auto type = read_leb128(p, i);
        if (!type) return std::nullopt;
        if (*type == 1) { // DEMIXING: definition, then dmixp_mode and default_w bytes.
            if (!skip_param_definition(p, i) || i + 2 > p.size()) return std::nullopt;
            i += 2;
        } else if (*type == 2) { // RECON_GAIN
            if (!skip_param_definition(p, i)) return std::nullopt;
        } else {
            const auto size = read_leb128(p, i);
            if (!size || *size > p.size() - i) return std::nullopt;
            i += static_cast<std::size_t>(*size);
        }
    }
    if (e.type == 0) { // CHANNEL_BASED: scalable_channel_layout_config
        if (i >= p.size()) return std::nullopt;
        e.layers = p[i] >> 5;
    }
    return e;
}

IamfAnimation animation(std::uint32_t value) {
    return value == IAMF_OBSERVED_LINEAR ? IamfAnimation::linear
           : value == IAMF_OBSERVED_BEZIER ? IamfAnimation::bezier
                                            : IamfAnimation::step;
}

IamfParameterType parameter_type(std::uint32_t type) {
    if (type == 0) return IamfParameterType::mix_gain;
    if (type == 3 || type == 6) return IamfParameterType::polar;
    return IamfParameterType::cartesian;
}

// a * b / c rounded down, with remainder, for b and c below 2^32.
std::pair<std::uint64_t, std::uint64_t> scale(std::uint64_t a, std::uint32_t b, std::uint32_t c) {
    const std::uint64_t whole = a / c, rest = a % c;
    return {whole * b + rest * b / c, rest * b % c};
}

} // namespace

struct IamfReader::State {
    IamfReaderConfig config;
    IAMF_DecoderHandle decoder{};
    bool configured{}, finished{}, failed{};
    std::vector<std::uint8_t> buffer;
    std::uint64_t consumed{};        // Stream bytes handed to libiamf.
    std::uint64_t unit_offset{};     // First byte of the unit being decoded.
    std::uint64_t units{};
    std::int64_t next_sample{};
    std::vector<IamfElementInfo> elements;
    std::optional<std::uint32_t> presentation;
    std::optional<IamfDiagnostic> observer_failure;
    IamfDiagnostic diagnostic;
    IamfFrame pending;
    std::deque<IamfFrame> ready;
    // Subblocks of each parameter, keyed by parameter ID, and the sample where
    // the last delivered parameter block ends.
    struct Timeline {
        std::int64_t end_sample{};
        std::vector<IamfSubblock> subblocks;
    };
    std::map<std::uint32_t, Timeline> timelines;
    std::vector<float> scratch;
    std::vector<std::uint64_t> codec_configs;                       // Descriptor IDs seen so far.
    std::map<std::uint64_t, std::vector<std::uint64_t>> substreams; // Audio element -> substream IDs.
    // Data OBUs libiamf took since it last completed a temporal unit.
    std::set<std::uint64_t> unit_substreams;
    bool unit_open{};

    explicit State(IamfReaderConfig c) : config(c) { open(); }
    ~State() { close(); }

    void open() {
        decoder = IAMF_decoder_open();
        if (!decoder) return;
        IAMF_decoder_set_profile(decoder, IA_PROFILE_ADVANCED_2);
        IAMF_decoder_output_layout_set_sound_system(decoder, SOUND_SYSTEM_A);
        IAMF_decoder_peak_limiter_enable(decoder, 0);
        if (config.mix_presentation_id) IAMF_decoder_set_mix_presentation_id(decoder, *config.mix_presentation_id);
        IAMF_Observer observer{};
        observer.user = this;
        observer.presentation = [](void* user, std::uint32_t id, const IAMF_ObservedElement* e, std::uint32_t n) {
            static_cast<State*>(user)->on_presentation(id, std::span(e, n));
        };
        observer.element_frame = [](void* user, const IAMF_ObservedElementFrame* frame) {
            static_cast<State*>(user)->on_element(*frame);
        };
        observer.presentation_frame = [](void* user, const IAMF_ObservedParameter* g, std::uint32_t n,
                                         std::uint32_t frames) {
            static_cast<State*>(user)->on_presentation_frame(std::span(g, n), frames);
        };
        IAMF_decoder_set_observer(decoder, &observer);
    }
    void close() {
        if (decoder) IAMF_decoder_close(decoder);
        decoder = nullptr;
    }

    IamfStatus fail(IamfStage stage, IamfStatus status, std::uint64_t offset, std::string message,
                    int error = 0, std::optional<std::uint32_t> element = {}) {
        failed = true;
        diagnostic = {stage, status, offset, element, error, std::move(message)};
        return status;
    }

    void observer_fail(IamfStage stage, IamfStatus status, std::string message,
                       std::optional<std::uint32_t> element = {}) {
        if (!observer_failure) observer_failure = IamfDiagnostic{stage, status, unit_offset, element, 0, std::move(message)};
    }

    void on_presentation(std::uint32_t id, std::span<const IAMF_ObservedElement> observed) {
        presentation = id;
        elements.clear();
        std::uint64_t channels = 0;
        for (const auto& e : observed) {
            IamfElementInfo info;
            info.id = e.element_id;
            info.type = e.type == IAMF_OBSERVED_OBJECT_BASED ? IamfElementType::object_based
                        : e.type == IAMF_OBSERVED_SCENE_BASED ? IamfElementType::scene_based
                                                              : IamfElementType::channel_based;
            info.channels = e.channels;
            info.sample_rate = e.sampling_rate;
            info.samples_per_frame = e.samples_per_frame;
            if (e.loudspeaker_layout >= 0) info.loudspeaker_layout = static_cast<std::uint32_t>(e.loudspeaker_layout);
            info.sub_mix = e.sub_mix_index;
            info.headphones_rendering_mode = e.headphones_rendering_mode;
            info.binaural_filter_profile = e.binaural_filter_profile;
            info.mix_gain_parameter_id = e.mix_gain_parameter_id;
            // The descriptor's flag says whether a position exists; parameter ID 0 is a valid ID.
            if (e.has_position) info.position_parameter_id = e.position_parameter_id;
            if (e.gain_offset_enabled) info.gain_offset_db = e.gain_offset_db;
            channels += e.channels;
            elements.push_back(info);
        }
        std::ranges::sort(elements, {}, &IamfElementInfo::id);
        if (elements.size() > config.max_elements)
            observer_fail(IamfStage::element, IamfStatus::resource_limit, "too many audio elements");
        else if (channels > config.max_channels)
            observer_fail(IamfStage::element, IamfStatus::resource_limit, "too many element channels");
        for (const auto& e : elements) {
            if (e.sample_rate != 48000)
                observer_fail(IamfStage::codec, IamfStatus::unsupported, "only 48 kHz LPCM is implemented", e.id);
            if (e.channels == 0)
                observer_fail(IamfStage::element, IamfStatus::invalid_data, "element without channels", e.id);
            if (e.channels > 255)
                observer_fail(IamfStage::element, IamfStatus::resource_limit, "more than 255 channels in an element", e.id);
        }
    }

    const IamfElementInfo* element(std::uint32_t id) const {
        auto it = std::ranges::find(elements, id, &IamfElementInfo::id);
        return it == elements.end() ? nullptr : &*it;
    }

    // Appends newly delivered subblocks to the parameter's timeline and returns
    // every subblock overlapping [first, first + count) on the element's clock.
    // libiamf hands over a whole parameter block when it starts; the block
    // starts at the first sample of that frame, or where the previous block of
    // the same parameter ends. Ticks become samples relative to the block
    // start, rounded down (IAMF section 7.5).
    IamfParameter parameter(const IAMF_ObservedParameter& observed, std::int64_t first, std::uint32_t count,
                            std::uint32_t sample_rate) {
        IamfParameter result;
        result.id = observed.parameter_id;
        result.rate = observed.parameter_rate;
        result.type = parameter_type(observed.parameter_type);
        result.defaulted = observed.defaulted != 0;
        if (!result.rate || !sample_rate) return result;
        const auto samples = [&](std::uint64_t ticks) {
            return static_cast<std::int64_t>(scale(ticks, sample_rate, result.rate).first);
        };
        const auto end = first + count;
        auto convert = [&](const IAMF_ObservedSubblock& s) {
            IamfSubblock out;
            out.animation = animation(s.animation);
            out.count = std::min<std::uint32_t>(s.count, 2);
            for (std::uint32_t k = 0; k < out.count; ++k)
                for (std::uint32_t c = 0; c < 3; ++c) {
                    const auto& v = s.values[k][c];
                    out.values[k][c] = {v.start, v.end, v.control, v.control_relative_time};
                }
            return out;
        };
        if (result.defaulted) {
            if (observed.subblock_count) {
                auto held = convert(observed.subblocks[0]);
                held.begin_sample = held.block_start_sample = first;
                held.end_sample = end;
                held.duration_ticks = scale(count, result.rate, sample_rate).first;
                result.subblocks.push_back(held);
            }
            timelines.erase(result.id);
            return result;
        }
        auto& timeline = timelines[result.id];
        if (observed.subblock_count) {
            const auto block = std::max(first, timeline.end_sample);
            std::erase_if(timeline.subblocks, [&](const IamfSubblock& s) { return s.end_sample <= first; });
            std::uint64_t ticks = 0;
            for (std::uint32_t i = 0; i < observed.subblock_count; ++i) {
                auto s = convert(observed.subblocks[i]);
                s.block_start_sample = block;
                s.begin_tick = ticks;
                s.duration_ticks = observed.subblocks[i].duration;
                s.begin_sample = block + samples(ticks);
                ticks += s.duration_ticks;
                s.end_sample = block + samples(ticks);
                timeline.subblocks.push_back(s);
            }
            timeline.end_sample = block + samples(ticks);
        }
        // A subblock shorter than a sample applies to no sample.
        for (const auto& s : timeline.subblocks)
            if (s.begin_sample < s.end_sample && s.begin_sample < end && s.end_sample > first)
                result.subblocks.push_back(s);
        return result;
    }

    void on_element(const IAMF_ObservedElementFrame& f) {
        const auto* info = element(f.element->element_id);
        if (!info) return observer_fail(IamfStage::element, IamfStatus::invalid_data, "unknown element");
        if (pending.elements.empty()) {
            pending.info.sample_rate = info->sample_rate;
            pending.info.sample_count = f.frames;
            if (f.skip || f.padding) {
                pending.info.codec_valid.begin = f.skip;
                pending.info.codec_valid.end = f.frames - std::min(f.padding, f.frames);
            }
        } else if (f.frames != pending.info.sample_count || info->sample_rate != pending.info.sample_rate) {
            return observer_fail(IamfStage::element, IamfStatus::unsupported,
                                 "elements of one unit differ in frame length or rate", info->id);
        }
        if (f.channels != info->channels)
            return observer_fail(IamfStage::element, IamfStatus::invalid_data, "channel count changed", info->id);
        IamfElementFrame out;
        out.element_id = info->id;
        for (std::uint32_t c = 0; c < f.channels; ++c) {
            SignalPlane plane{iamf_signal_id(info->id, c), {}};
            const float* first = f.samples + std::size_t(c) * f.stride;
            plane.samples.assign(first, first + f.frames);
            out.planes.push_back(std::move(plane));
        }
        const auto start = next_sample + f.second_skip;
        const auto span = f.frames - std::min(f.frames, f.second_skip + f.second_padding);
        out.mix_gain = parameter(f.mix_gain, start, span, info->sample_rate);
        if (info->position_parameter_id) out.position = parameter(f.position, start, span, info->sample_rate);
        pending.elements.push_back(std::move(out));
    }

    void on_presentation_frame(std::span<const IAMF_ObservedParameter> gains, std::uint32_t frames) {
        IamfFrame frame = std::move(pending);
        pending = {};
        frame.unit = units++;
        frame.source_byte_offset = unit_offset;
        frame.info.epoch = config.epoch;
        frame.info.start_sample = next_sample;
        if (frame.elements.empty()) frame.info.sample_count = frames;
        for (const auto& g : gains)
            frame.output_mix_gains.push_back(parameter(g, next_sample, frames, frame.info.sample_rate));
        std::ranges::sort(frame.elements, {}, &IamfElementFrame::element_id);
        bind(frame);
        next_sample += frame.info.sample_count;
        ready.push_back(std::move(frame));
    }

    // Binding to the scene model. Every element must be representable exactly,
    // or the frame carries the reason and no scene.
    void bind(IamfFrame& frame) {
        auto refuse = [&](std::string message, std::optional<std::uint32_t> id = {}) {
            frame.binding_error = IamfDiagnostic{IamfStage::binding, IamfStatus::unsupported,
                                                 frame.source_byte_offset, id, 0, std::move(message)};
        };
        auto constant_gain = [&](const IamfParameter& p, double& db) {
            if (p.subblocks.empty()) return p.defaulted;
            db = p.subblocks.front().values[0][0].start;
            return std::ranges::all_of(p.subblocks, [&](const IamfSubblock& s) {
                return s.animation == IamfAnimation::step && s.values[0][0].start == db;
            });
        };
        for (const auto& g : frame.output_mix_gains) {
            double db = 0;
            if (!constant_gain(g, db) || db != 0) return refuse("output mix gain other than a constant 0 dB");
        }
        SceneFrameData data;
        data.info = frame.info;
        for (const auto& e : frame.elements) {
            const auto& info = *element(e.element_id);
            double db = 0;
            if (!constant_gain(e.mix_gain, db)) return refuse("animated element mix gain", info.id);
            db += info.gain_offset_db.value_or(0);
            for (const auto& plane : e.planes) data.planes.push_back(plane);
            if (info.type == IamfElementType::scene_based)
                return refuse("scene-based elements have no scene-model type", info.id);
            if (info.type == IamfElementType::channel_based) {
                if (db != 0) return refuse("gain on a channel element", info.id);
                DirectSpeakers bed;
                if (info.loudspeaker_layout == 0 && e.planes.size() == 1)
                    bed.layout = {Speaker{SpeakerRole::centre}};
                else if (info.loudspeaker_layout == 1 && e.planes.size() == 2)
                    bed.layout = {Speaker{SpeakerRole::front_left}, Speaker{SpeakerRole::front_right}};
                else
                    return refuse("channel layouts other than mono and stereo", info.id);
                for (const auto& plane : e.planes) bed.signals.push_back(plane.id);
                data.elements.push_back({iamf_element_id(info.id, 0), std::move(bed)});
                continue;
            }
            if (!e.position || e.position->type != IamfParameterType::polar)
                return refuse("object element without a polar position", info.id);
            const double gain = std::pow(10.0, db / 20);
            for (std::uint32_t k = 0; k < e.planes.size(); ++k) {
                MonoObject object{e.planes[k].id, {}, {}};
                bool initial = false;
                for (const auto& s : e.position->subblocks) {
                    if (s.animation == IamfAnimation::bezier || k >= s.count)
                        return refuse("bezier or missing object position", info.id);
                    const auto& v = s.values[k];
                    // A held position is a step to it. A moving one follows the great
                    // circle (IAMF section 7.5.2); ADM ramps interpolate gains instead.
                    if (s.animation == IamfAnimation::linear &&
                        (v[0].start != v[0].end || v[1].start != v[1].end || v[2].start != v[2].end))
                        return refuse("moving polar position: IAMF moves along the great circle, "
                                      "the scene model's ramps interpolate loudspeaker gains",
                                      info.id);
                    AdmPolarRamp ramp;
                    ramp.first = ramp.last = {v[0].start, v[1].start, v[2].start, gain};
                    ramp.begin_sample = ramp.end_sample = s.begin_sample;
                    if (!initial) {
                        object.initial = ramp;
                        initial = true;
                    } else {
                        object.updates.push_back(ramp);
                    }
                }
                if (!initial) return refuse("object position does not cover the frame", info.id);
                data.elements.push_back({iamf_element_id(info.id, k), std::move(object)});
            }
        }
        auto scene = SceneFrame::create(data);
        if (!scene) return refuse("scene frame rejected the binding (error " + std::to_string(int(scene.error)) + ")");
        frame.scene = std::move(scene.frame);
    }

    // Scans descriptor OBUs before libiamf sees them: profiles, codecs, references and layers.
    IamfStatus check_descriptor(const Obu& obu, std::span<const std::uint8_t> payload, std::uint64_t offset) {
        if (obu.type == obu_sequence_header) {
            if (payload.size() < 6 || std::memcmp(payload.data(), "iamf", 4) != 0)
                return fail(IamfStage::obu, IamfStatus::invalid_data, offset, "IA sequence header without iamf code");
            if (payload[4] > IA_PROFILE_ADVANCED_2 && payload[5] > IA_PROFILE_ADVANCED_2)
                return fail(IamfStage::obu, IamfStatus::unsupported, offset, "IA profile beyond Advanced-2");
        } else if (obu.type == obu_codec_config) {
            std::size_t i = 0;
            const auto id = read_leb128(payload, i);
            if (!id || i + 4 > payload.size())
                return fail(IamfStage::codec, IamfStatus::invalid_data, offset, "truncated codec config");
            const std::string_view codec(reinterpret_cast<const char*>(payload.data() + i), 4);
            if (codec != "ipcm")
                return fail(IamfStage::codec, IamfStatus::unsupported, offset,
                            "codec " + std::string(codec) + " is outside the LPCM subset");
            codec_configs.push_back(*id);
        } else if (obu.type == obu_audio_element) {
            const auto e = parse_audio_element(payload);
            if (!e) return fail(IamfStage::obu, IamfStatus::invalid_data, offset, "truncated audio element");
            const auto id = static_cast<std::uint32_t>(e->id);
            if (std::ranges::find(codec_configs, e->codec) == codec_configs.end())
                return fail(IamfStage::obu, IamfStatus::invalid_data, offset,
                            "audio element references an unknown codec config", 0, id);
            // libiamf decodes only the layer that matches its output layout, so a
            // scalable element would arrive as that layer alone.
            if (e->type == 0 && e->layers == 0)
                return fail(IamfStage::obu, IamfStatus::invalid_data, offset, "channel element without layers", 0, id);
            if (e->type == 0 && e->layers != 1)
                return fail(IamfStage::element, IamfStatus::unsupported, offset,
                            "channel element with " + std::to_string(e->layers) +
                                " scalable layers; only single-layer channel elements are implemented",
                            0, id);
            substreams[e->id] = e->substreams;
        } else if (obu.type == obu_mix_presentation) {
            // mix_presentation_id, count_label, num_sub_mixes, then the first
            // sub-mix's element IDs; checked when no labels precede them.
            std::size_t i = 0;
            const auto id = read_leb128(payload, i);
            const auto labels = read_leb128(payload, i);
            const auto sub_mixes = read_leb128(payload, i);
            const auto count = read_leb128(payload, i);
            const auto element = read_leb128(payload, i);
            if (!id || !labels || !sub_mixes || !count)
                return fail(IamfStage::obu, IamfStatus::invalid_data, offset, "truncated mix presentation");
            if (!*sub_mixes || !*count)
                return fail(IamfStage::obu, IamfStatus::invalid_data, offset, "mix presentation without elements");
            if (!*labels && element && !substreams.contains(*element))
                return fail(IamfStage::obu, IamfStatus::invalid_data, offset,
                            "mix presentation references an unknown audio element", 0,
                            static_cast<std::uint32_t>(*element));
        }
        return IamfStatus::ok;
    }

    // Length of the leading complete OBUs, after checking their framing.
    IamfStatus complete_prefix(std::size_t& length) {
        length = 0;
        while (length < buffer.size()) {
            Obu obu;
            const auto span = std::span(buffer).subspan(length);
            switch (frame_obu(span, obu)) {
            case Framing::need_more:
                return IamfStatus::ok;
            case Framing::invalid_size:
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed + length, "obu_size longer than 8 bytes");
            case Framing::invalid_header:
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed + length,
                            "OBU trimming or extension fields run past obu_size");
            case Framing::too_large:
                return fail(IamfStage::obu, IamfStatus::resource_limit, consumed + length, "OBU larger than 2 MB");
            case Framing::complete:
                break;
            }
            if (!configured) {
                const auto status =
                    check_descriptor(obu, span.subspan(obu.body, obu.size() - obu.body), consumed + length);
                if (status != IamfStatus::ok) return status;
            }
            length += obu.size();
        }
        return IamfStatus::ok;
    }

    bool required(std::uint64_t substream) {
        return std::ranges::any_of(elements, [&](const IamfElementInfo& e) {
            return std::ranges::find(substreams[e.id], substream) != substreams[e.id].end();
        });
    }

    // Records the audio frames libiamf took in [begin, end) of the buffer that
    // belong to the selected presentation: a temporal unit not yet completed.
    void note_taken(std::size_t begin, std::size_t end) {
        while (begin < end) {
            Obu obu;
            const auto span = std::span(buffer).subspan(begin, end - begin);
            if (frame_obu(span, obu) != Framing::complete) return;
            if (audio_frame(obu.type)) {
                std::optional<std::uint64_t> id;
                if (obu.type == obu_audio_frame) {
                    std::size_t i = obu.body;
                    id = read_leb128(span.first(obu.size()), i);
                } else {
                    id = obu.type - obu_audio_frame_id0;
                }
                if (id && required(*id)) {
                    unit_open = true;
                    unit_substreams.insert(*id);
                }
            }
            begin += obu.size();
        }
    }

    // At the end of the stream, a temporal unit whose audio frames libiamf
    // started to receive but never completed is truncation; libiamf itself
    // drops it without an error.
    IamfStatus check_last_unit() {
        if (!unit_open) return IamfStatus::ok;
        std::string missing;
        for (const auto& e : elements)
            for (auto s : substreams[e.id])
                if (!unit_substreams.contains(s)) missing += (missing.empty() ? "" : ", ") + std::to_string(s);
        return fail(IamfStage::obu, IamfStatus::invalid_data, unit_offset,
                    "stream ends inside temporal unit " + std::to_string(units) + "; missing substreams " + missing);
    }

    IamfStatus after_call(int result, std::uint64_t offset) {
        if (observer_failure) {
            auto d = *observer_failure;
            return fail(d.stage, d.status, d.byte_offset, d.message, 0, d.element_id);
        }
        if (result < 0 && result != IAMF_ERR_BUFFER_TOO_SMALL)
            return fail(configured ? IamfStage::element : IamfStage::obu, IamfStatus::invalid_data, offset,
                        "libiamf rejected the stream", result);
        return IamfStatus::ok;
    }

    IamfStatus run(bool at_end) {
        std::size_t length = 0;
        if (const auto status = complete_prefix(length); status != IamfStatus::ok) return status;
        std::size_t used = 0;
        if (!configured && length) {
            std::uint32_t taken = 0;
            const int result = IAMF_decoder_configure(decoder, buffer.data(), static_cast<std::uint32_t>(length), &taken);
            if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
            // libiamf keeps the descriptors it consumed, also when it needs more input.
            used = taken;
            consumed += taken;
            if (result == IAMF_OK) {
                if (!presentation) return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "no mix presentation");
                configured = true;
                unit_offset = consumed;
                IAMF_StreamInfo* stream = IAMF_decoder_get_stream_info(decoder);
                const std::size_t samples = stream ? std::max<std::uint32_t>(stream->max_frame_size, 1) : 48000;
                if (stream) IAMF_decoder_free_stream_info(stream);
                scratch.assign(samples * 2 * 2, 0.0f);
            }
        }
        while (configured && used < length) {
            std::uint32_t taken = 0;
            const int result = IAMF_decoder_decode(decoder, buffer.data() + used,
                                                   static_cast<std::uint32_t>(length - used), &taken, scratch.data());
            if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
            if (!taken) break;
            // libiamf stops parsing right after the OBU that completes a unit.
            note_taken(used, used + taken);
            used += taken;
            consumed += taken;
            if (result > 0) {
                unit_offset = consumed;
                unit_open = false;
                unit_substreams.clear();
            }
        }
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(used));
        if (buffer.size() > config.max_buffered_bytes)
            return fail(IamfStage::obu, IamfStatus::resource_limit, consumed, "incomplete OBU beyond the buffer limit");
        if (at_end) {
            if (!configured) return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "descriptors incomplete");
            if (!buffer.empty())
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "truncated OBU at end of stream");
            for (;;) {
                std::uint32_t taken = 0;
                const int result = IAMF_decoder_decode(decoder, nullptr, 0, &taken, scratch.data());
                if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
                if (result <= 0) break;
                unit_open = false;
                unit_substreams.clear();
            }
            if (const auto status = check_last_unit(); status != IamfStatus::ok) return status;
            finished = true;
        }
        return IamfStatus::ok;
    }
};

IamfReader::IamfReader(IamfReaderConfig config) : state_(std::make_unique<State>(config)) {}
IamfReader::~IamfReader() = default;

IamfStatus IamfReader::push(std::span<const std::uint8_t> bytes) {
    auto& s = *state_;
    if (!s.decoder) return s.fail(IamfStage::obu, IamfStatus::resource_limit, s.consumed, "libiamf decoder unavailable");
    if (s.failed || s.finished) return IamfStatus::invalid_state;
    s.buffer.insert(s.buffer.end(), bytes.begin(), bytes.end());
    const auto status = s.run(false);
    if (status != IamfStatus::ok) return status;
    return s.ready.empty() ? IamfStatus::need_input : IamfStatus::ok;
}

IamfStatus IamfReader::finish() {
    auto& s = *state_;
    if (s.failed || s.finished) return IamfStatus::invalid_state;
    const auto status = s.run(true);
    if (status != IamfStatus::ok) return status;
    return s.ready.empty() ? IamfStatus::end_of_stream : IamfStatus::ok;
}

std::optional<IamfFrame> IamfReader::pop() {
    auto& ready = state_->ready;
    if (ready.empty()) return std::nullopt;
    auto frame = std::move(ready.front());
    ready.pop_front();
    return frame;
}

void IamfReader::reset() {
    auto config = state_->config;
    state_.reset();
    state_ = std::make_unique<State>(config);
}

const std::vector<IamfElementInfo>& IamfReader::elements() const noexcept { return state_->elements; }
std::optional<std::uint32_t> IamfReader::mix_presentation_id() const noexcept { return state_->presentation; }
const IamfDiagnostic& IamfReader::diagnostic() const noexcept { return state_->diagnostic; }

} // namespace ooa
