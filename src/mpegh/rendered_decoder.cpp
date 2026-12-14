// SPDX-License-Identifier: Apache-2.0
#include "rendered_decoder.hpp"

#include <mpeghdec/mpeghUIManager.h>
#include <mpeghdec/mpeghdecoder.h>

#include <mmtisobmff/configdescriptor/mha_decoderconfigrecord.h>
#include <mmtisobmff/logging.h>
#include <mmtisobmff/reader/input.h>
#include <mmtisobmff/reader/reader.h>
#include <mmtisobmff/reader/trackreader.h>

#include <algorithm>
#include <array>
#include <exception>
#include <limits>
#include <utility>

namespace ooa::mpegh {
namespace {

using Role = SpeakerRole;

// mpeghdec's "Loudspeaker Geometry table" for the labels the profile layouts
// use, with the OOA role of each.
struct Label {
    std::string_view name;
    Role role;
    double azimuth, elevation;
};
constexpr std::array labels{
    Label{"M_L030", Role::front_left, 30, 0},       Label{"M_R030", Role::front_right, -30, 0},
    Label{"M_000", Role::centre, 0, 0},             Label{"LFE1", Role::lfe, 0, 0},
    Label{"M_L110", Role::surround_left, 110, 0},   Label{"M_R110", Role::surround_right, -110, 0},
    Label{"M_L135", Role::rear_left, 135, 0},       Label{"M_R135", Role::rear_right, -135, 0},
    Label{"M_L090", Role::side_left, 90, 0},        Label{"M_R090", Role::side_right, -90, 0},
    Label{"M_L060", Role::wide_left, 60, 0},        Label{"M_R060", Role::wide_right, -60, 0},
    Label{"U_L030", Role::top_front_left, 30, 35},  Label{"U_R030", Role::top_front_right, -30, 35},
    Label{"U_L090", Role::top_side_left, 90, 35},   Label{"U_R090", Role::top_side_right, -90, 35},
    Label{"U_L110", Role::top_rear_left, 110, 35},  Label{"U_R110", Role::top_rear_right, -110, 35},
    Label{"U_L135", Role::top_rear_left, 135, 35},  Label{"U_R135", Role::top_rear_right, -135, 35},
};

struct LayoutRow {
    std::int32_t index;
    std::string_view name;
    std::array<std::string_view, 16> channels;
};
// Channel orders from mpeghdec's "Loudspeaker CICP index table".
constexpr std::array<LayoutRow, 7> layouts{{
    {2, "stereo", {"M_L030", "M_R030"}},
    {6, "5.1", {"M_L030", "M_R030", "M_000", "LFE1", "M_L110", "M_R110"}},
    {190, "7.1", {"M_L030", "M_R030", "M_000", "LFE1", "M_L135", "M_R135", "M_L090", "M_R090"}},
    {16, "5.1+4H (U+-110)",
     {"M_L030", "M_R030", "M_000", "LFE1", "M_L110", "M_R110", "U_L030", "U_R030", "U_L110", "U_R110"}},
    {144, "5.1+4H (U+-135)",
     {"M_L030", "M_R030", "M_000", "LFE1", "M_L110", "M_R110", "U_L030", "U_R030", "U_L135", "U_R135"}},
    {19, "7.1+4H",
     {"M_L030", "M_R030", "M_000", "LFE1", "M_L135", "M_R135", "M_L090", "M_R090", "U_L030", "U_R030",
      "U_L135", "U_R135"}},
    {300, "9.1+6H",
     {"M_L030", "M_R030", "M_000", "LFE1", "M_L135", "M_R135", "M_L090", "M_R090", "M_L060", "M_R060",
      "U_L030", "U_R030", "U_L135", "U_R135", "U_L090", "U_R090"}},
}};
constexpr std::array<std::int32_t, layouts.size()> profile_indices{2, 6, 190, 16, 144, 19, 300};

// One rendered frame holds at most 3072 samples per channel (mpeghdecoder.h);
// mpeghdec renders at most 24 channels (CICP 13).
constexpr std::size_t max_frame_samples = 3072, max_channels = 24;

HANDLE_MPEGH_DECODER_CONTEXT decoder(void* handle) { return static_cast<HANDLE_MPEGH_DECODER_CONTEXT>(handle); }
HANDLE_MPEGH_UI_MANAGER ui(void* handle) { return static_cast<HANDLE_MPEGH_UI_MANAGER>(handle); }

Status status(MPEGH_DECODER_ERROR error) {
    switch (error) {
    case MPEGH_DEC_OK: return Status::ok;
    case MPEGH_DEC_FEED_DATA: return Status::need_input;
    case MPEGH_DEC_NULLPTR_ERROR: return Status::invalid_argument;
    case MPEGH_DEC_OUT_OF_MEMORY: return Status::out_of_memory;
    case MPEGH_DEC_BUFFER_ERROR: return Status::buffer_error;
    case MPEGH_DEC_PROCESS_ERROR: return Status::process_error;
    case MPEGH_DEC_UNSUPPORTED_PARAM: return Status::unsupported;
    case MPEGH_DEC_NEEDS_RESTART: return Status::needs_restart;
    }
    return Status::process_error;
}

UiStatus ui_status(MPEGH_UI_ERROR error) {
    switch (error) {
    case MPEGH_UI_OK: return UiStatus::ok;
    case MPEGH_UI_NOT_ALLOWED: return UiStatus::not_allowed;
    case MPEGH_UI_INVALID_PARAM:
    case MPEGH_UI_INVALID_STATE: return UiStatus::invalid;
    case MPEGH_UI_PARSE_ERROR: return UiStatus::parse_error;
    case MPEGH_UI_OK_BUT_NO_VALID_DATA: return UiStatus::no_valid_data;
    default: return UiStatus::failed;
    }
}

} // namespace

std::optional<TargetLayout> target_layout(std::int32_t index) {
    const auto row = std::ranges::find(layouts, index, &LayoutRow::index);
    if (row == layouts.end()) return std::nullopt;
    TargetLayout layout{index, row->name, {}};
    for (const auto name : row->channels) {
        if (name.empty()) break;
        const auto label = std::ranges::find(labels, name, &Label::name);
        Speaker speaker{label->role, PolarPosition{label->azimuth, label->elevation, 1.0}, 0};
        if (label->role == Role::lfe) speaker.position.reset();
        layout.channels.push_back({name, speaker});
    }
    return layout;
}

std::span<const std::int32_t> profile_layouts() noexcept { return profile_indices; }

SpeakerLayout speakers(const TargetLayout& layout) {
    SpeakerLayout out;
    for (const auto& channel : layout.channels) out.push_back(channel.speaker);
    return out;
}

Mp4Result read_mpegh_mp4(std::span<const std::uint8_t> file) {
    using namespace mmt::isobmff;
    Mp4Result result;
    try {
        disableLogging();
        auto buffer = std::make_shared<ilo::ByteBuffer>(file.begin(), file.end());
        CIsobmffReader reader(std::make_unique<CIsobmffMemoryInput>(buffer));
        for (const auto& info : reader.trackInfos()) {
            if (info.codec != Codec::mpegh_mhm && info.codec != Codec::mpegh_mha) continue;
            auto track_reader = reader.trackByIndex<CMpeghTrackReader>(info.trackIndex);
            if (!track_reader) continue;
            Mp4Track& track = result.track;
            track.coding_name = ilo::toString(info.codingName);
            track.timescale = info.timescale;
            track.duration = info.duration;
            track.sample_rate = track_reader->sampleRate();
            for (const auto& edit : info.editList) track.edits.push_back({edit.segmentDuration, edit.mediaTime});
            if (const auto record = track_reader->mhaDecoderConfigRecord()) {
                track.mha_config.assign(record->mpegh3daConfig().begin(), record->mpegh3daConfig().end());
                track.profile_level = record->mpegh3daProfileLevelIndication();
                track.reference_layout = record->referenceChannelLayout();
            }
            CSample sample{info.maxSampleSize};
            for (auto extra = track_reader->nextSample(sample); !sample.empty();
                 extra = track_reader->nextSample(sample)) {
                track.samples.push_back({std::vector<std::uint8_t>(sample.rawData.begin(), sample.rawData.end()),
                                         extra.timestamp.ptsValue(), sample.duration, sample.isSyncSample});
            }
            if (track.samples.size() != info.sampleCount) {
                result.detail = "the track's sample table and its samples disagree";
                return result;
            }
            result.status = Mp4Status::ok;
            return result;
        }
        result.status = Mp4Status::no_mpegh_track;
    } catch (const std::exception& error) {
        result = {};
        result.detail = error.what();
    }
    return result;
}

namespace {

class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}
    std::optional<std::uint64_t> read(unsigned bits) {
        if (bits > 64 || bits > bytes_.size() * 8 - position_) return std::nullopt;
        std::uint64_t value = 0;
        for (unsigned i = 0; i < bits; ++i, ++position_)
            value = value << 1 | ((bytes_[position_ / 8] >> (7 - position_ % 8)) & 1u);
        return value;
    }
    // escapedValue() of ISO/IEC 23008-3.
    std::optional<std::uint64_t> escaped(unsigned first, unsigned second, unsigned third) {
        auto value = read(first);
        if (!value || *value != (1ull << first) - 1) return value;
        const auto more = read(second);
        if (!more) return std::nullopt;
        *value += *more;
        if (*more != (1ull << second) - 1) return value;
        const auto last = read(third);
        if (!last) return std::nullopt;
        return *value + *last;
    }
    std::size_t position() const noexcept { return position_; }
    void skip_bytes(std::size_t count) { position_ += count * 8; }
    std::size_t remaining_bytes() const noexcept { return bytes_.size() - position_ / 8; }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_{};
};

// usacSamplingFrequencyIndex table (ISO/IEC 23003-3).
constexpr std::array<std::uint32_t, 31> sampling_rates{
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350, 0, 0, 57600,
    51200, 40000, 38400, 34150, 28800, 25600, 20000, 19200, 17075, 14400, 12800, 9600, 0, 0, 0};

} // namespace

std::optional<StreamConfig> read_stream_config(std::span<const std::uint8_t> access_unit) {
    constexpr std::uint64_t mpegh3da_config = 1;
    BitReader packets(access_unit);
    while (packets.remaining_bytes() > 0) {
        const auto type = packets.escaped(3, 8, 8);
        const auto label = packets.escaped(2, 8, 32);
        const auto length = packets.escaped(11, 24, 24);
        if (!type || !label || !length || packets.position() % 8 != 0 || *length > packets.remaining_bytes())
            return std::nullopt;
        if (*type == mpegh3da_config) {
            const auto start = packets.position() / 8;
            BitReader config(access_unit.subspan(start, static_cast<std::size_t>(*length)));
            const auto profile = config.read(8);
            const auto index = config.read(5);
            if (!profile || !index) return std::nullopt;
            StreamConfig out{static_cast<std::uint8_t>(*profile), 0, static_cast<std::uint32_t>(*label), {}};
            if (*index == 0x1f) {
                const auto rate = config.read(24);
                if (!rate) return std::nullopt;
                out.sample_rate = static_cast<std::uint32_t>(*rate);
            } else {
                out.sample_rate = sampling_rates[*index];
            }
            // coreSbrFrameLengthIndex, cfg_reserved, receiverDelayCompensation.
            if (!config.read(5)) return std::nullopt;
            const auto layout_type = config.read(2);
            if (!layout_type) return std::nullopt;
            if (*layout_type == 0) {
                const auto layout = config.read(6);
                if (!layout) return std::nullopt;
                out.reference_layout = static_cast<std::uint8_t>(*layout);
            }
            return out;
        }
        packets.skip_bytes(static_cast<std::size_t>(*length));
    }
    return std::nullopt;
}

std::string_view to_string(Status s) noexcept {
    switch (s) {
    case Status::ok: return "ok";
    case Status::need_input: return "need_input";
    case Status::invalid_argument: return "invalid_argument";
    case Status::buffer_error: return "buffer_error";
    case Status::process_error: return "process_error";
    case Status::needs_restart: return "needs_restart";
    case Status::out_of_memory: return "out_of_memory";
    case Status::unsupported: return "unsupported";
    }
    return "unknown";
}

RenderedDecoder::RenderedDecoder(void* handle)
    : handle_(handle), scratch_(max_frame_samples * max_channels) {}

std::unique_ptr<RenderedDecoder> RenderedDecoder::create(std::int32_t target_index) {
    void* handle = mpeghdecoder_init(target_index);
    if (!handle) return nullptr;
    return std::unique_ptr<RenderedDecoder>(new RenderedDecoder(handle));
}

RenderedDecoder::~RenderedDecoder() { mpeghdecoder_destroy(decoder(handle_)); }

Status RenderedDecoder::set_mha_config(std::span<const std::uint8_t> config) {
    if (config.empty() || config.size() > std::numeric_limits<std::uint32_t>::max()) return Status::invalid_argument;
    return status(mpeghdecoder_setMhaConfig(decoder(handle_), config.data(), static_cast<std::uint32_t>(config.size())));
}

Status RenderedDecoder::configure(const Mp4Track& track) {
    if (track.coding_name != "mha1" && track.coding_name != "mha2") return Status::ok;
    return set_mha_config(track.mha_config);
}

Status RenderedDecoder::set_parameter(Parameter parameter, int value) {
    static constexpr MPEGH_DECODER_PARAMETER map[]{
        MPEGH_DEC_PARAM_TARGET_REFERENCE_LEVEL, MPEGH_DEC_PARAM_EFFECT_TYPE, MPEGH_DEC_PARAM_BOOST_FACTOR,
        MPEGH_DEC_PARAM_ATTENUATION_FACTOR, MPEGH_DEC_PARAM_ALBUM_MODE};
    return status(mpeghdecoder_setParam(decoder(handle_), map[static_cast<int>(parameter)], value));
}

Status RenderedDecoder::push(std::span<const std::uint8_t> access_unit, std::uint64_t pts, std::uint32_t timescale) {
    if (access_unit.empty() || access_unit.size() > std::numeric_limits<std::uint32_t>::max() || timescale == 0)
        return Status::invalid_argument;
    return status(mpeghdecoder_processTimescale(decoder(handle_), access_unit.data(),
                                                static_cast<std::uint32_t>(access_unit.size()), pts, timescale));
}

Status RenderedDecoder::receive(RenderedFrame& frame) {
    MPEGH_DECODER_OUTPUT_INFO info{};
    const auto result = status(mpeghdecoder_getSamples(decoder(handle_), scratch_.data(),
                                                       static_cast<std::uint32_t>(scratch_.size()), &info));
    if (result != Status::ok) return result;
    if (info.numChannels <= 0 || static_cast<std::size_t>(info.numChannels) > max_channels ||
        info.numSamplesPerChannel < 0 || static_cast<std::size_t>(info.numSamplesPerChannel) > max_frame_samples)
        return Status::process_error;
    frame.channels = static_cast<std::uint32_t>(info.numChannels);
    frame.samples = static_cast<std::uint32_t>(info.numSamplesPerChannel);
    frame.sample_rate = static_cast<std::uint32_t>(info.sampleRate);
    frame.ticks = info.ticks;
    frame.pts_ns = info.pts;
    frame.loudness = info.loudness;
    frame.concealed = info.isConcealed;
    frame.pcm.assign(scratch_.begin(), scratch_.begin() + std::size_t{frame.channels} * frame.samples);
    return Status::ok;
}

Status RenderedDecoder::finish() { return status(mpeghdecoder_flushAndGet(decoder(handle_))); }

Status RenderedDecoder::reset() { return status(mpeghdecoder_flush(decoder(handle_))); }

UiManager::UiManager(void* handle) : handle_(handle) {}

std::unique_ptr<UiManager> UiManager::create() {
    void* handle = mpegh_UI_Manager_Open();
    if (!handle) return nullptr;
    return std::unique_ptr<UiManager>(new UiManager(handle));
}

UiManager::~UiManager() { mpegh_UI_Manager_Close(ui(handle_)); }

UiStatus UiManager::feed(std::span<const std::uint8_t> access_unit) {
    if (access_unit.empty() || access_unit.size() > std::numeric_limits<unsigned int>::max())
        return UiStatus::invalid;
    // The UI manager takes a mutable buffer; update() must see the same bytes.
    fed_.assign(access_unit.begin(), access_unit.end());
    return ui_status(mpegh_UI_FeedMHAS(ui(handle_), fed_.data(), static_cast<unsigned int>(fed_.size())));
}

UiStatus UiManager::apply(std::string_view action_xml) {
    if (action_xml.size() > std::numeric_limits<unsigned int>::max()) return UiStatus::invalid;
    unsigned int flags = 0;
    return ui_status(mpegh_UI_ApplyXmlAction(ui(handle_), action_xml.data(),
                                              static_cast<unsigned int>(action_xml.size()), &flags));
}

UiStatus UiManager::update(std::vector<std::uint8_t>& access_unit) {
    if (fed_.empty() || !std::ranges::equal(access_unit, fed_)) return UiStatus::invalid;
    // The rewritten frame is at most the input plus 256 bytes (mpeghUIManager.h).
    const std::size_t original = access_unit.size();
    access_unit.resize(original + 256);
    unsigned int length = static_cast<unsigned int>(original);
    const auto result = ui_status(mpegh_UI_UpdateMHAS(ui(handle_), access_unit.data(),
                                                       static_cast<unsigned int>(access_unit.size()), &length));
    access_unit.resize(result == UiStatus::ok && length <= access_unit.size() ? length : original);
    fed_.clear();
    return result;
}

std::optional<std::string> UiManager::scene(bool force) {
    std::string xml;
    std::array<char, 4096> chunk{};
    unsigned int flags_in = force ? MPEGH_UI_FORCE_UPDATE : 0;
    for (;;) {
        unsigned int flags_out = 0;
        chunk.fill('\0');
        if (mpegh_UI_GetXmlSceneState(ui(handle_), chunk.data(), static_cast<unsigned int>(chunk.size() - 1),
                                      flags_in, &flags_out) != MPEGH_UI_OK)
            return std::nullopt;
        if (flags_out & MPEGH_UI_NO_CHANGE) return std::nullopt;
        xml += chunk.data();
        if (!(flags_out & MPEGH_UI_INCOMPLETE_XML)) return xml;
        flags_in = 0;
    }
}

} // namespace ooa::mpegh
