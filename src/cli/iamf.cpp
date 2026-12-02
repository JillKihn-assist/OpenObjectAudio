// SPDX-License-Identifier: Apache-2.0
#include "iamf.hpp"
#include <ooa/oar_renderer.hpp>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>

namespace cli {
namespace fs = std::filesystem;
using json::array;
using json::object;
using json::value;
using namespace ooa;

namespace {
const std::map<std::string, OarTarget> targets{{"2.0", OarTarget::stereo},          {"5.1", OarTarget::surround_5_1},
                                               {"7.1", OarTarget::surround_7_1},    {"5.1.4", OarTarget::surround_5_1_4},
                                               {"7.1.4", OarTarget::surround_7_1_4}, {"binaural", OarTarget::binaural}};
constexpr std::size_t chunk_bytes = 1 << 20;

const char *name(IamfElementType type) {
    return type == IamfElementType::channel_based ? "channel_based"
           : type == IamfElementType::scene_based ? "scene_based"
                                                  : "object_based";
}
const char *name(IamfStage stage) {
    static constexpr const char *names[] = {"obu", "codec", "element", "binding"};
    return names[static_cast<int>(stage)];
}
const char *name(IamfStatus status) {
    static constexpr const char *names[] = {"ok",          "need_input",     "end_of_stream", "invalid_data",
                                            "unsupported", "resource_limit", "invalid_state", "not_found"};
    return names[static_cast<int>(status)];
}
const char *name(IamfAnimation animation) {
    return animation == IamfAnimation::step ? "step" : animation == IamfAnimation::linear ? "linear" : "bezier";
}
const char *name(IamfParameterType type) {
    return type == IamfParameterType::mix_gain ? "mix_gain" : type == IamfParameterType::polar ? "polar" : "cartesian";
}
template <class T> value optional(const std::optional<T> &v) { return v ? value(*v) : value(nullptr); }

object diagnostic_row(const IamfDiagnostic &d, const char *operation) {
    return {{"type", "diagnostic"},
            {"operation", operation},
            {"format", "iamf"},
            {"stage", name(d.stage)},
            {"status", name(d.status)},
            {"byte_offset", d.byte_offset},
            {"element_id", optional(d.element_id)},
            {"decoder_error", d.decoder_error},
            {"message", d.message}};
}
[[noreturn]] void fail(const IamfDiagnostic &d, const char *operation) {
    emit(std::cerr, diagnostic_row(d, operation));
    throw std::runtime_error(std::string(operation) + ": " + d.message);
}

// Reads a file in chunks; a raw IAMF file is one stream of OBUs.
class Source {
  public:
    explicit Source(const fs::path &path) : file_(path, std::ios::binary) {
        if (!file_) throw std::runtime_error("cannot open " + path.string());
    }
    bool read(std::vector<std::uint8_t> &chunk) {
        chunk.resize(chunk_bytes);
        file_.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        chunk.resize(static_cast<std::size_t>(file_.gcount()));
        if (file_.bad()) throw std::runtime_error("IAMF read failed");
        return !chunk.empty();
    }

  private:
    std::ifstream file_;
};

// The descriptors and, for each mix presentation, why IamfReader would not
// decode it. The answer is the reader's own: iamf_presentation_support(), then
// a reader configured for that presentation on the descriptor OBUs alone, so
// libiamf's IA profile checks count as well. A presentation listed as
// renderable is the one reading delivers.
struct Catalogue {
    IamfDescriptors descriptors;
    std::map<std::uint32_t, std::optional<IamfDiagnostic>> refusals;

    std::optional<IamfDiagnostic> refusal(std::uint32_t id) const {
        const auto it = refusals.find(id);
        return it == refusals.end() ? iamf_presentation_support(descriptors, id) : it->second;
    }
};

Catalogue describe(const fs::path &path, const char *operation) {
    Source source(path);
    std::vector<std::uint8_t> bytes, chunk;
    Catalogue catalogue;
    auto &descriptors = catalogue.descriptors;
    IamfDiagnostic d;
    for (;;) {
        const bool more = source.read(chunk);
        bytes.insert(bytes.end(), chunk.begin(), chunk.end());
        const auto status = describe_iamf(bytes, !more, descriptors, d);
        if (status == IamfStatus::ok) break;
        if (status != IamfStatus::need_input) fail(d, operation);
    }
    // The descriptor OBUs and a temporal delimiter, which ends them for libiamf.
    bytes.resize(descriptors.descriptor_bytes);
    bytes.insert(bytes.end(), {std::uint8_t(4 << 3), 0});
    for (const auto &p : descriptors.presentations) {
        auto reason = iamf_presentation_support(descriptors, p.id);
        if (!reason) {
            IamfReader reader({.mix_presentation_id = p.id});
            auto status = reader.push(bytes);
            if (status == IamfStatus::ok || status == IamfStatus::need_input) status = reader.finish();
            if (status != IamfStatus::ok && status != IamfStatus::end_of_stream) reason = reader.diagnostic();
        }
        catalogue.refusals[p.id] = std::move(reason);
    }
    return catalogue;
}

array labels(const std::vector<IamfLabel> &values) {
    array out;
    for (const auto &l : values) out.push_back(object{{"language", l.language}, {"text", l.text}});
    return out;
}
object codec_row(const IamfCodecDescriptor &c) {
    return {{"type", "codec_config"},
            {"codec_config_id", c.id},
            {"codec", c.codec},
            {"samples_per_frame", c.samples_per_frame},
            {"roll_distance", c.roll_distance},
            {"sample_rate", optional(c.sample_rate)},
            {"sample_size", optional(c.sample_size)}};
}
object element_row(const IamfElementDescriptor &e, const IamfDescriptors &all) {
    const auto codec = std::ranges::find(all.codecs, e.codec_config_id, &IamfCodecDescriptor::id);
    array substreams;
    for (auto s : e.substreams) substreams.push_back(s);
    return {{"type", "audio_element"},
            {"element_id", e.id},
            {"element_type", name(e.type)},
            {"codec_config_id", e.codec_config_id},
            {"codec", codec == all.codecs.end() ? value(nullptr) : value(codec->codec)},
            {"substreams", std::move(substreams)},
            {"channels", e.channels},
            {"layers", e.type == IamfElementType::channel_based ? value(e.layers) : value(nullptr)},
            {"loudspeaker_layout", optional(e.loudspeaker_layout)}};
}
object presentation_row(const IamfPresentationDescriptor &p, const Catalogue &catalogue) {
    array sub_mixes;
    for (const auto &sub : p.sub_mixes) {
        array elements, layouts;
        for (const auto &e : sub.elements) {
            array annotations;
            for (const auto &a : e.annotations) annotations.push_back(value(a));
            elements.push_back(object{{"element_id", e.element_id},
                                      {"annotations", std::move(annotations)},
                                      {"headphones_rendering_mode", e.headphones_rendering_mode},
                                      {"binaural_filter_profile", e.binaural_filter_profile},
                                      {"mix_gain_parameter_id", e.mix_gain_parameter_id},
                                      {"default_mix_gain_db", e.default_mix_gain_db}});
        }
        for (const auto &l : sub.layouts)
            layouts.push_back(object{{"layout_type", l.layout_type}, {"sound_system", optional(l.sound_system)}});
        sub_mixes.push_back(object{{"elements", std::move(elements)},
                                   {"output_mix_gain_parameter_id", sub.output_mix_gain_parameter_id},
                                   {"default_output_mix_gain_db", sub.default_output_mix_gain_db},
                                   {"layouts", std::move(layouts)}});
    }
    const auto reason = catalogue.refusal(p.id);
    return {{"type", "presentation"},
            {"presentation", p.id},
            {"annotations", labels(p.annotations)},
            {"sub_mixes", std::move(sub_mixes)},
            {"renderable", !reason},
            {"reason", reason ? value(reason->message) : value(nullptr)}};
}
object parameter_row(const IamfParameter &p) {
    array subblocks;
    for (const auto &s : p.subblocks) {
        array values;
        for (std::uint32_t k = 0; k < s.count; ++k) {
            array object_values;
            for (const auto &v : s.values[k]) object_values.push_back(array{v.start, v.end});
            values.push_back(std::move(object_values));
        }
        subblocks.push_back(object{{"begin_sample", s.begin_sample},
                                   {"end_sample", s.end_sample},
                                   {"block_start_sample", s.block_start_sample},
                                   {"begin_tick", s.begin_tick},
                                   {"duration_ticks", s.duration_ticks},
                                   {"animation", name(s.animation)},
                                   {"values", std::move(values)}});
    }
    return {{"id", p.id},
            {"rate", p.rate},
            {"parameter_type", name(p.type)},
            {"defaulted", p.defaulted},
            {"subblocks", std::move(subblocks)}};
}
object unit_row(const IamfFrame &f) {
    array elements, gains;
    for (const auto &e : f.elements) {
        array signals;
        for (const auto &plane : e.planes) signals.push_back(static_cast<std::uint64_t>(plane.id));
        elements.push_back(object{{"element_id", e.element_id},
                                  {"signal_ids", std::move(signals)},
                                  {"mix_gain", parameter_row(e.mix_gain)},
                                  {"position", e.position ? value(parameter_row(*e.position)) : value(nullptr)}});
    }
    for (const auto &g : f.output_mix_gains) gains.push_back(parameter_row(g));
    return {{"type", "unit"},
            {"unit", f.unit},
            {"source_byte_offset", f.source_byte_offset},
            {"start_sample", f.info.start_sample},
            {"sample_count", f.info.sample_count},
            {"codec_valid", object{{"begin", optional(f.info.codec_valid.begin)}, {"end", optional(f.info.codec_valid.end)}}},
            {"elements", std::move(elements)},
            {"output_mix_gains", std::move(gains)},
            {"binding", f.scene ? value("bound") : value(f.binding_error ? f.binding_error->message : "unbound")}};
}
object speaker_row(const OarChannel &channel) {
    if (!channel.speaker) return {{"role", nullptr}, {"name", channel.name}, {"custom_id", 0}, {"polar", nullptr}};
    ooa_speaker s{};
    s.struct_size = sizeof s;
    s.role = static_cast<uint32_t>(channel.speaker->role);
    s.position_known = channel.speaker->position.has_value();
    if (channel.speaker->position) {
        s.azimuth = channel.speaker->position->azimuth;
        s.elevation = channel.speaker->position->elevation;
        s.distance = channel.speaker->position->distance;
    }
    auto row = speaker(s).as_object();
    row["label"] = channel.name;
    return row;
}

// Renders the selected presentation and writes one WAVE: each frame's valid
// samples, inputs outside the valid range silenced so that they leave no
// trace, and after the last valid sample the renderer's tail.
class Render {
  public:
    Render(const IamfRequest &r, Outputs &outputs, std::ostream &report) : request_(r), outputs_(outputs), report_(report) {}

    void frame(const IamfFrame &f, const std::vector<IamfElementInfo> &elements) {
        if (!renderer_) open(f, elements);
        if (pending_) write_frame(*pending_, false);
        pending_ = f;
        const auto begin = f.info.codec_valid.begin.value_or(0), end = f.info.codec_valid.end.value_or(f.info.sample_count);
        if (begin || end < f.info.sample_count)
            for (auto &e : pending_->elements)
                for (auto &plane : e.planes) {
                    std::fill(plane.samples.begin(), plane.samples.begin() + begin, 0.0f);
                    std::fill(plane.samples.begin() + end, plane.samples.end(), 0.0f);
                }
    }
    void finish() {
        if (!pending_) throw std::runtime_error("input produced no frames");
        write_frame(*pending_, true);
        pending_.reset();
        wave_->close();
        emit(report_, {{"type", "segment_end"}, {"file", segment_.filename().string()}, {"samples", wave_->samples()}});
    }
    std::uint64_t exported() const { return exported_; }

  private:
    void open(const IamfFrame &f, const std::vector<IamfElementInfo> &elements) {
        OarDiagnostic d;
        renderer_ = OarRenderer::create({targets.at(request_.target), f.info.sample_rate, f.info.sample_count}, elements, d);
        if (!renderer_) {
            emit(std::cerr, {{"type", "diagnostic"}, {"operation", "renderer_create"}, {"format", "iamf"},
                             {"element_id", optional(d.element_id)}, {"oar_error", d.oar_error}, {"message", d.message}});
            throw std::runtime_error("renderer_create: " + d.message);
        }
        array speakers;
        std::vector<uint32_t> roles;
        for (const auto &c : renderer_->channels()) {
            speakers.push_back(speaker_row(c));
            if (c.speaker) roles.push_back(static_cast<uint32_t>(c.speaker->role));
        }
        const auto mask = roles.size() == renderer_->channels().size() ? ordered_mask(roles) : 0;
        segment_ = request_.output;
        wave_ = std::make_unique<WaveFile>(outputs_.stage(segment_), static_cast<int>(f.info.sample_rate),
                                           static_cast<int>(renderer_->channels().size()), mask);
        emit(report_, {{"type", "segment"},
                       {"config", 1},
                       {"file", segment_.filename().string()},
                       {"channels", renderer_->channels().size()},
                       {"rate", f.info.sample_rate},
                       {"wave_mask", renderer_->channels().size() > 2 ? mask : 0},
                       {"speakers", std::move(speakers)},
                       {"signal_ids", nullptr},
                       {"target", request_.target},
                       {"delay_samples", renderer_->delay_samples()},
                       {"tail_samples", renderer_->tail_samples()},
                       {"position_update_samples", renderer_->position_update_samples()}});
    }
    void write(const std::vector<std::vector<float>> &planes, std::int64_t source, std::uint32_t offset,
               std::uint32_t count, array &slices) {
        if (!count) return;
        std::vector<Plane> view;
        for (const auto &p : planes) view.push_back({p.data(), 1});
        slices.push_back(object{{"source_sample", source + offset}, {"output_sample", wave_->samples()}, {"samples", count}});
        wave_->append(view, offset, count);
        exported_ += count;
    }
    void write_frame(const IamfFrame &f, bool last) {
        std::vector<std::vector<float>> out;
        if (renderer_->render(f, out) != OarStatus::ok) render_failure("renderer_render");
        const auto n = f.info.sample_count;
        const auto begin = f.info.codec_valid.begin.value_or(0), end = f.info.codec_valid.end.value_or(n);
        const auto tail = renderer_->tail_samples();
        auto row = unit_row(f);
        array slices;
        if (!last) {
            write(out, f.info.start_sample, begin, end - begin, slices);
        } else {
            // The response to the last valid sample runs tail_samples further:
            // through the silenced rest of this frame, then the drained blocks.
            const auto stop = std::min<std::uint64_t>(n, std::uint64_t(end) + tail);
            write(out, f.info.start_sample, begin, static_cast<std::uint32_t>(stop - begin), slices);
            const auto remaining = static_cast<std::uint32_t>(std::uint64_t(end) + tail - stop);
            std::vector<std::vector<float>> drained;
            if (renderer_->drain(drained) != OarStatus::ok) render_failure("renderer_drain");
            write(drained, f.info.start_sample + n, 0, std::min<std::uint32_t>(remaining, drained.empty() ? 0 : static_cast<std::uint32_t>(drained[0].size())), slices);
        }
        row["render"] = object{{"delay_samples", renderer_->delay_samples()}, {"tail_samples", tail}, {"last", last}};
        row["written"] = std::move(slices);
        emit(report_, std::move(row));
    }
    [[noreturn]] void render_failure(const char *operation) {
        const auto &d = renderer_->diagnostic();
        emit(std::cerr, {{"type", "diagnostic"}, {"operation", operation}, {"format", "iamf"},
                         {"element_id", optional(d.element_id)}, {"oar_error", d.oar_error}, {"message", d.message}});
        throw std::runtime_error(std::string(operation) + ": " + d.message);
    }

    const IamfRequest &request_;
    Outputs &outputs_;
    std::ostream &report_;
    std::unique_ptr<OarRenderer> renderer_;
    std::unique_ptr<WaveFile> wave_;
    fs::path segment_;
    std::optional<IamfFrame> pending_;
    std::uint64_t exported_{};
};

std::uint32_t select(const IamfRequest &request, const Catalogue &catalogue, const char *operation) {
    const auto &d = catalogue.descriptors;
    if (d.presentations.empty())
        fail({IamfStage::obu, IamfStatus::invalid_data, d.descriptor_bytes, {}, 0, "no mix presentation"}, operation);
    // Without a choice, the first mix presentation in the stream.
    const auto id = request.presentation.value_or(d.presentations.front().id);
    if (auto reason = catalogue.refusal(id)) {
        if (reason->status == IamfStatus::not_found) {
            std::string available;
            for (const auto &p : d.presentations) available += (available.empty() ? "" : ", ") + std::to_string(p.id);
            reason->message += "; the stream has " + available;
        }
        fail(*reason, operation);
    }
    return id;
}
} // namespace

bool iamf_target(const std::string &target) { return targets.contains(target); }

void iamf_tracks(const fs::path &input) {
    const auto catalogue = describe(input, "tracks");
    const auto &d = catalogue.descriptors;
    const bool supported = std::ranges::any_of(d.presentations, [&](const auto &p) { return !catalogue.refusal(p.id); });
    emit(std::cout, {{"type", "track"},
                     {"stream", 0},
                     {"media_type", "audio"},
                     {"codec", "iamf"},
                     {"codec_supported", supported},
                     {"sample_rate", d.codecs.empty() ? value(nullptr) : optional(d.codecs.front().sample_rate)},
                     {"channels", nullptr},
                     {"title", nullptr},
                     {"language", nullptr},
                     {"default", true}});
}

void iamf_presentations(const IamfRequest &request) {
    const auto catalogue = describe(request.input, "programmes");
    for (const auto &p : catalogue.descriptors.presentations) emit(std::cout, presentation_row(p, catalogue));
}

void iamf_consume(const IamfRequest &request) {
    const bool inspect = request.command == "inspect";
    const char *operation = inspect ? "inspect" : "render";
    const auto catalogue = describe(request.input, operation);
    const auto &d = catalogue.descriptors;
    const auto id = select(request, catalogue, operation);
    std::unique_ptr<Outputs> outputs;
    std::ofstream file;
    std::ostream *report = &std::cout;
    if (!request.output.empty()) {
        outputs = std::make_unique<Outputs>(request.output, request.overwrite);
        const fs::path path = inspect ? request.output : request.output + ".jsonl";
        if (fs::exists(path) && fs::equivalent(path, request.input)) throw std::runtime_error("output aliases input");
        if (!inspect && fs::exists(request.output) && fs::equivalent(request.output, request.input))
            throw std::runtime_error("output aliases input");
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(outputs->stage(path));
        report = &file;
    }
    emit(*report, {{"type", "input"},
                   {"format", "iamf"},
                   {"stream", 0},
                   {"presentation", id},
                   {"presentation_selected", request.presentation.has_value()},
                   {"intent", operation},
                   {"byte_coordinates", "file"},
                   {"export_extent", "valid_samples_then_renderer_tail"}});
    emit(*report, {{"type", "sequence"}, {"primary_profile", d.primary_profile}, {"additional_profile", d.additional_profile},
                   {"descriptor_bytes", d.descriptor_bytes}});
    for (const auto &c : d.codecs) emit(*report, codec_row(c));
    for (const auto &e : d.elements) emit(*report, element_row(e, d));
    for (const auto &p : d.presentations) emit(*report, presentation_row(p, catalogue));

    IamfReader reader({.mix_presentation_id = id, .epoch = 1});
    std::optional<Render> render;
    if (!inspect) render.emplace(request, *outputs, *report);
    bool configured = false;
    std::uint64_t units = 0;
    auto take = [&] {
        while (auto f = reader.pop()) {
            if (!configured) {
                array elements;
                for (const auto &e : reader.elements())
                    elements.push_back(object{{"element_id", e.id},
                                              {"element_type", name(e.type)},
                                              {"channels", e.channels},
                                              {"sample_rate", e.sample_rate},
                                              {"samples_per_frame", e.samples_per_frame},
                                              {"sub_mix", e.sub_mix},
                                              {"loudspeaker_layout", optional(e.loudspeaker_layout)},
                                              {"headphones_rendering_mode", e.headphones_rendering_mode},
                                              {"binaural_filter_profile", e.binaural_filter_profile},
                                              {"mix_gain_parameter_id", e.mix_gain_parameter_id},
                                              {"position_parameter_id", optional(e.position_parameter_id)},
                                              {"gain_offset_db", optional(e.gain_offset_db)}});
                emit(*report, {{"type", "configuration"}, {"presentation", *reader.mix_presentation_id()},
                               {"elements", std::move(elements)}});
                configured = true;
            }
            ++units;
            if (render)
                render->frame(*f, reader.elements());
            else
                emit(*report, unit_row(*f));
        }
    };
    Source source(request.input);
    std::vector<std::uint8_t> chunk;
    while (source.read(chunk)) {
        const auto status = reader.push(chunk);
        if (status != IamfStatus::ok && status != IamfStatus::need_input) fail(reader.diagnostic(), operation);
        take();
    }
    const auto status = reader.finish();
    if (status != IamfStatus::ok && status != IamfStatus::end_of_stream) fail(reader.diagnostic(), operation);
    take();
    if (!units) throw std::runtime_error("input produced no frames");
    if (render) render->finish();
    emit(*report, {{"type", "end"}, {"units", units}, {"exported_samples", render ? render->exported() : 0}});
    if (outputs) {
        file.close();
        outputs->publish();
    }
}

json::object iamf_capabilities() {
    array names;
    for (const auto &[target, _] : targets) names.push_back(value(target));
    return {{"codecs", array{"ipcm"}},
            {"sample_rates", array{48000}},
            {"targets", std::move(names)},
            {"max_sub_mixes", 2},
            {"renderer", "liboar"},
            {"selection", "--presentation ID (default: the first mix presentation)"}};
}
} // namespace cli
