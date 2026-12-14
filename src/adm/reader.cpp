// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_reader.hpp"

#include "bw64_source.hpp"
#include "reader_detail.hpp"

#include <adm/document.hpp>
#include <adm/elements/audio_programme.hpp>

#include <algorithm>
#include <array>
#include <istream>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace ooa {
namespace adm_detail {

AdmErrorKind public_kind(XmlErrorKind kind) {
    switch (kind) {
    case XmlErrorKind::invalid: return AdmErrorKind::invalid_data;
    case XmlErrorKind::unsupported: return AdmErrorKind::unsupported;
    case XmlErrorKind::resource_limit: return AdmErrorKind::resource_limit;
    }
    std::terminate();
}

AdmErrorKind public_kind(BindingErrorKind kind) {
    switch (kind) {
    case BindingErrorKind::missing_programme: return AdmErrorKind::missing_programme;
    case BindingErrorKind::invalid:
    case BindingErrorKind::contradictory: return AdmErrorKind::invalid_data;
    case BindingErrorKind::ambiguous: return AdmErrorKind::ambiguous_binding;
    case BindingErrorKind::unsupported: return AdmErrorKind::unsupported;
    case BindingErrorKind::resource_limit: return AdmErrorKind::resource_limit;
    case BindingErrorKind::invalid_request: return AdmErrorKind::invalid_argument;
    }
    std::terminate();
}

namespace {

std::optional<std::string> time_text(const std::optional<SourceTime>& time) {
    return time ? std::optional(time->text) : std::nullopt;
}

} // namespace

std::vector<AdmProgrammeInfo> programme_infos(const ParsedDocument& document) {
    std::vector<AdmProgrammeInfo> programmes;
    for (const auto& programme : document.definitions->getElements<adm::AudioProgramme>()) {
        auto id = adm::formatId(programme->get<adm::AudioProgrammeId>());
        const auto& source = document.elements.at(id);
        programmes.push_back({std::move(id), programme->get<adm::AudioProgrammeName>().get(),
                              time_text(source.start), time_text(source.end)});
    }
    return programmes;
}

std::shared_ptr<const AdmMetadata> make_metadata(const CompiledTimeline& timeline) {
    const auto& bound = timeline.presentation();
    const auto& document = *bound.document;
    auto metadata = std::make_shared<AdmMetadata>();
    metadata->diffuse = timeline.diffuse();
    for (const auto& group : bound.complementary_groups)
        metadata->complementary_groups.push_back({group.members, group.chosen});
    metadata->sample_rate = bound.source.sample_rate;
    metadata->channels = bound.source.channels;
    metadata->bits_per_sample = bound.source.bits_per_sample;
    metadata->floating_point = bound.source.floating_point;
    metadata->valid_bits_per_sample = bound.source.signal_bits();
    metadata->source_frames = bound.source.frame_count;
    metadata->readable_frames = bound.readable_frames;
    metadata->declared_programme_frames = bound.declared_frames;
    metadata->selected_programme = bound.programme;
    metadata->explicit_version = document.explicit_version;
    if (!document.axml.empty()) {
        metadata->axml = std::shared_ptr<const std::string>(bound.document, &document.axml);
    }
    metadata->programmes = programme_infos(document);
    metadata->elements.reserve(bound.items.size());
    for (const auto& item : bound.items) {
        AdmElementSource element;
        element.element = item.element;
        element.signal = item.signal;
        if (item.content) {
            element.content = AdmPathOccurrence{item.content->id, item.content->occurrence};
        }
        element.object_path.reserve(item.objects.size());
        for (const auto& node : item.objects) {
            element.object_path.push_back(
                {node.id, node.occurrence,
                 node.alternative.empty() ? std::nullopt : std::optional<std::string>(node.alternative)});
        }
        element.pack_path = item.pack_path;
        element.pack_instance = item.pack_instance;
        element.slot = item.slot;
        element.channel_id = bound.channels.at(item.channel_index).id;
        element.uid = item.uid;
        if (item.track) {
            element.physical_track = item.track->track_index;
            element.chna_row = item.track->row;
        }
        metadata->elements.push_back(std::move(element));
    }
    return metadata;
}

} // namespace adm_detail

namespace {

using namespace adm_detail;

using SourceName = std::optional<std::string>;

std::string source_name(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

AdmErrorKind public_kind(Bw64ErrorKind kind) {
    switch (kind) {
    case Bw64ErrorKind::corrupt: return AdmErrorKind::invalid_data;
    case Bw64ErrorKind::unsupported: return AdmErrorKind::unsupported;
    case Bw64ErrorKind::resource_limit: return AdmErrorKind::resource_limit;
    case Bw64ErrorKind::io: return AdmErrorKind::io;
    case Bw64ErrorKind::invalid_argument: return AdmErrorKind::invalid_argument;
    }
    std::terminate();
}

[[noreturn]] void fail(AdmErrorKind kind, AdmStage stage, const SourceName& source,
                       const char* message, XmlLocation where = {}) {
    AdmDiagnostic diagnostic{kind, stage, message, source, {}, {}, {}, where.chna_row};
    if (where.line != 0) {
        diagnostic.byte_offset = where.byte;
        diagnostic.xml_line = where.line;
        diagnostic.xml_column = where.column;
    }
    throw AdmReaderError(std::move(diagnostic));
}

template <class Operation>
decltype(auto) with_container(const SourceName& source, Operation&& operation) {
    try {
        return std::forward<Operation>(operation)();
    } catch (const Bw64Error& error) {
        throw AdmReaderError({public_kind(error.kind), AdmStage::container, error.what(), source,
                              error.offset, {}, {}, {}});
    }
}

template <class Operation>
decltype(auto) with_binding(AdmStage stage, const SourceName& source, Operation&& operation) {
    try {
        return std::forward<Operation>(operation)();
    } catch (const BindingError& error) {
        fail(public_kind(error.kind), stage, source, error.what(), error.where);
    }
}

Bw64Limits container_limits(const AdmReaderLimits& limits, const SourceName& source,
                            std::size_t max_pcm_bytes = Bw64Limits{}.max_pcm_bytes) {
    const std::array<std::size_t, 16> all_limits{
        limits.max_axml_bytes, limits.max_xml_expanded_name_bytes, limits.max_xml_nodes,
        limits.max_xml_depth, limits.max_graph_depth, limits.max_expanded_paths,
        limits.max_time_digits, limits.max_binding_work, limits.max_compiled_blocks,
        limits.max_compiled_items, limits.max_endpoint_checks, limits.max_frame_metadata_bytes,
        limits.max_container_chunks, limits.max_chna_slots, limits.max_ds64_entries,
        limits.max_pcm_bytes_per_read};
    if (std::ranges::find(all_limits, std::size_t{0}) != all_limits.end()) {
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, source,
             "ADM reader limits must be positive");
    }
    return {limits.max_axml_bytes, limits.max_chna_slots, limits.max_ds64_entries,
            limits.max_container_chunks, max_pcm_bytes};
}

Bw64Limits reader_container_limits(const AdmReaderLimits& limits, const SourceName& source) {
    // Encoded PCM is at most one quarter of the combined read payload:
    // one interleaved float per channel and two planar copies per channel.
    return container_limits(limits, source,
                            std::min(Bw64Limits{}.max_pcm_bytes, limits.max_pcm_bytes_per_read / 4));
}

std::uint32_t frame_capacity(const PcmFormat& format, const AdmReaderLimits& limits,
                             const SourceName& source) {
    const std::size_t channels = format.channels;
    const std::size_t encoded = channels * (format.bits_per_sample / 8);
    const std::size_t interleaved = channels * sizeof(float);
    const std::size_t planar = 2 * (channels + 1) * sizeof(float);
    const auto capacity = limits.max_pcm_bytes_per_read / (encoded + interleaved + planar);
    if (capacity == 0) {
        fail(AdmErrorKind::resource_limit, AdmStage::reader, source,
             "ADM PCM payload limit cannot hold one frame");
    }
    return static_cast<std::uint32_t>(
        std::min<std::size_t>(capacity, std::numeric_limits<std::uint32_t>::max()));
}

ParsedDocument read_document(Bw64Source& input, const AdmReaderLimits& limits,
                            const SourceName& source) {
    auto axml = input.take_axml();
    if (!axml && (input.has_bxml() || input.has_sxml())) {
        fail(AdmErrorKind::unsupported, AdmStage::container, source,
             "ADM input uses an alternative XML carrier without AXML");
    }
    if (axml && axml->empty()) {
        fail(AdmErrorKind::invalid_data, AdmStage::xml, source, "ADM AXML chunk is empty");
    }
    if (!input.has_chna()) {
        fail(AdmErrorKind::unsupported, AdmStage::container, source, "ADM input lacks a CHNA chunk");
    }
    if (!axml && input.chna().empty()) {
        fail(AdmErrorKind::unsupported, AdmStage::container, source,
             "ADM input has neither AXML nor CHNA track assignments");
    }
    const XmlLimits xml_limits{limits.max_axml_bytes, limits.max_xml_depth, limits.max_xml_nodes,
        limits.max_graph_depth, limits.max_expanded_paths, limits.max_time_digits,
        limits.max_xml_expanded_name_bytes};
    try {
        return parse_document(std::move(axml).value_or(std::string{}), input.chna(), xml_limits);
    } catch (const XmlError& error) {
        fail(public_kind(error.kind), AdmStage::xml, source, error.what(), error.where);
    }
}

CompiledTimeline prepare_timeline(Bw64Source& input, AdmReaderOptions& options,
                                  const SourceName& source) {
    const auto& limits = options.limits;
    auto document = std::make_shared<const ParsedDocument>(read_document(input, limits, source));
    auto presentation = with_binding(AdmStage::binding, source, [&] {
        return compile_presentation(std::move(document), input.format(),
                                    std::move(options.programme_id), {limits.max_binding_work},
                                    options.complementary_objects);
    });
    return with_binding(AdmStage::timeline, source, [&] {
        return compile_timeline(std::move(presentation),
                                {limits.max_compiled_blocks, limits.max_compiled_items,
                                 limits.max_endpoint_checks, limits.max_frame_metadata_bytes});
    });
}

SignalId adm_signal(const SceneElement& element) {
    if (const auto* object = std::get_if<MonoObject>(&element.content)) {
        return object->signal;
    }
    return std::get<AdmDirectSpeaker>(element.content).signal;
}

} // namespace

struct AdmReader::Impl {
    template <class Source>
    Impl(Source&& source, SourceName name, AdmReaderOptions options)
        : source_name(std::move(name)), input(with_container(source_name, [&] {
              return Bw64Source(std::forward<Source>(source),
                                reader_container_limits(options.limits, source_name));
          })), max_frames(frame_capacity(input.format(), options.limits, source_name)),
          timeline(prepare_timeline(input, options, source_name)),
          metadata(make_metadata(timeline)), epoch(options.epoch) {
        for (const auto& element : metadata->elements) {
            tracks.try_emplace(element.signal, element.physical_track);
        }
    }

    SourceName source_name;
    Bw64Source input;
    std::uint32_t max_frames;
    CompiledTimeline timeline;
    std::shared_ptr<const AdmMetadata> metadata;
    std::uint64_t epoch;
    std::uint64_t position{};
    std::map<SignalId, std::optional<std::uint32_t>> tracks;
    std::vector<float> interleaved;

    PlannedFrame plan(std::uint32_t frames) const {
        return with_binding(AdmStage::timeline, source_name, [&] {
            return timeline.plan_frame(static_cast<std::int64_t>(position), frames);
        });
    }

    void seek_source(std::uint64_t sample) {
        with_container(source_name, [&] { input.seek(sample); });
    }
};

AdmReaderError::AdmReaderError(AdmDiagnostic diagnostic)
    : std::runtime_error(diagnostic.message), diagnostic_(std::move(diagnostic)) {}
AdmReaderError::~AdmReaderError() noexcept = default;

AdmReader::AdmReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AdmReader::~AdmReader() noexcept = default;

AdmCatalogue AdmReader::read_catalogue(const std::filesystem::path& path,
                                       const AdmReaderLimits& limits) {
    const SourceName source(source_name(path));
    auto input = with_container(source, [&] { return Bw64Source(path, container_limits(limits, source)); });
    const auto document = read_document(input, limits, source);
    const auto& format = input.format();
    return {format.sample_rate, format.channels, format.bits_per_sample, format.frame_count,
            programme_infos(document), default_programme_id(document)};
}

std::unique_ptr<AdmReader> AdmReader::open(const std::filesystem::path& path,
                                          AdmReaderOptions options) {
    return std::unique_ptr<AdmReader>(new AdmReader(
        std::make_unique<Impl>(path, source_name(path), std::move(options))));
}

std::unique_ptr<AdmReader> AdmReader::open(std::unique_ptr<std::istream> stream,
                                          AdmReaderOptions options) {
    return std::unique_ptr<AdmReader>(new AdmReader(
        std::make_unique<Impl>(std::move(stream), std::nullopt, std::move(options))));
}

std::uint64_t AdmReader::position() const noexcept { return impl_->position; }
std::shared_ptr<const AdmMetadata> AdmReader::metadata() const noexcept { return impl_->metadata; }

void AdmReader::seek(std::uint64_t sample, std::uint64_t new_epoch) {
    if (sample > impl_->metadata->readable_frames) {
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, impl_->source_name,
             "ADM seek is past readable EOF");
    }
    impl_->seek_source(sample);
    impl_->position = sample;
    impl_->epoch = new_epoch;
}

std::shared_ptr<const SceneFrame> AdmReader::read(std::uint32_t max_frames) {
    auto& state = *impl_;
    if (max_frames == 0) {
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, state.source_name,
             "ADM read requires positive frame capacity");
    }
    if (state.position == state.metadata->readable_frames) {
        return {};
    }

    auto plan = state.plan(std::min(max_frames, state.max_frames));
    const std::size_t channels = state.metadata->channels;
    state.interleaved.resize(std::size_t{plan.sample_count} * channels);
    // A previous read may have consumed PCM before frame construction threw.
    if (state.input.position() != state.position) {
        state.seek_source(state.position);
    }
    const auto frames = with_container(state.source_name, [&] { return state.input.read(state.interleaved); });
    if (frames < plan.sample_count) {
        plan = state.plan(static_cast<std::uint32_t>(frames));
    }

    SceneFrameData data;
    data.info = {state.epoch, state.metadata->sample_rate, static_cast<std::int64_t>(state.position),
                 plan.sample_count, {}};
    data.elements = std::move(plan.elements);
    std::set<SignalId> signals;
    for (const auto& element : data.elements) {
        signals.insert(adm_signal(element));
    }
    data.planes.reserve(signals.size());
    for (const auto signal : signals) {
        SignalPlane plane{signal, std::vector<float>(plan.sample_count)};
        if (const auto track = state.tracks.at(signal)) {
            const std::size_t channel = *track - 1;
            for (std::size_t frame = 0; frame < plan.sample_count; ++frame) {
                plane.samples[frame] = state.interleaved[frame * channels + channel];
            }
        }
        data.planes.push_back(std::move(plane));
    }
    auto result = SceneFrame::create(data);
    if (!result) {
        throw std::logic_error("compiled ADM timeline produced an invalid scene frame (FrameError " +
                               std::to_string(static_cast<unsigned>(result.error)) + ")");
    }
    state.position += plan.sample_count;
    return std::move(result.frame);
}

} // namespace ooa
