// SPDX-License-Identifier: Apache-2.0
#include <ooa/adm_reader.hpp>
#include <ooa/adm_writer.hpp>
#include <ooa/renderer.hpp>

#include <cmath>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef OOA_TEST_COEXISTENCE
void check_coexistence();
#endif

namespace {

void check(bool condition, const char* description) {
    if (!condition)
        throw std::runtime_error(description);
}

const ooa::AdmElementSource& track_source(const ooa::AdmMetadata& metadata, std::uint32_t track) {
    for (const auto& source : metadata.elements) {
        if (source.physical_track == track)
            return source;
    }
    throw std::runtime_error("missing source track");
}

void check_pcm(const ooa::SceneFrame& frame, const ooa::AdmMetadata& metadata,
               std::int64_t start, std::uint64_t epoch, float left, float right) {
    const auto& data = frame.data();
    check(data.info.sample_rate == 48'000 && data.info.start_sample == start &&
          data.info.sample_count == 1 && data.info.epoch == epoch, "incorrect frame clock");
    check(data.elements.size() == 2 && data.planes.size() == 2, "incorrect scene shape");
    const auto* l = frame.plane(track_source(metadata, 1).signal);
    const auto* r = frame.plane(track_source(metadata, 2).signal);
    check(l && r && l != r && l->samples.size() == 1 && r->samples.size() == 1 &&
          l->samples[0] == left && r->samples[0] == right, "incorrect source PCM");
}

void check_render(ooa::EarRenderer& renderer, const ooa::SceneFrame& frame, float left, float right) {
    const auto result = renderer.process(frame);
    check(result.error == ooa::RenderError::none && result.audio.has_value(), "render failed");
    const auto& audio = *result.audio;
    check(audio.layout.size() == 2 && audio.layout[0].role == ooa::SpeakerRole::front_left &&
          audio.layout[1].role == ooa::SpeakerRole::front_right &&
          audio.info.start_sample == frame.data().info.start_sample &&
          audio.info.sample_count == frame.data().info.sample_count &&
          audio.info.epoch == frame.data().info.epoch && audio.planes.size() == 2 &&
          audio.planes[0].size() == 1 && audio.planes[1].size() == 1 &&
          std::abs(audio.planes[0][0] - left) < 1e-6f &&
          std::abs(audio.planes[1][0] - right) < 1e-6f, "incorrect stereo output");
}

void check_reader(const std::filesystem::path& path) {
    ooa::AdmReaderOptions options;
    options.epoch = 7;
    auto reader = ooa::AdmReader::open(path, options);
    const auto metadata = reader->metadata();
    check(metadata && metadata->source_frames == 4 && metadata->readable_frames == 4 &&
          metadata->sample_rate == 48'000 && metadata->channels == 2 &&
          metadata->bits_per_sample == 16 && metadata->elements.size() == 2, "incorrect source metadata");
    auto first = reader->read(1);
    check(first && reader->position() == 1, "incorrect position after reading");
    reader->seek(2, 9);
    auto later = reader->read(1);
    check(later && reader->position() == 3, "incorrect position after seeking");
    reader->seek(metadata->readable_frames, 10);
    check(!reader->read(5) && !reader->read(1) && reader->position() == 4, "incorrect EOF");
    reader.reset();

    const auto& left_source = track_source(*metadata, 1);
    const auto& right_source = track_source(*metadata, 2);
    check(metadata->profile == "adm_direct_polar_v1" && !metadata->axml &&
          left_source.uid && right_source.uid && left_source.element != right_source.element &&
          left_source.channel_id == "AC_00010001" && right_source.channel_id == "AC_00010002",
          "incorrect retained channel binding");
    check_pcm(*first, *metadata, 0, 7, 0.25f, -0.5f);
    check_pcm(*later, *metadata, 2, 9, -0.25f, 0.5f);

    auto layout = ooa::make_layout(ooa::LayoutPreset::stereo);
    check(static_cast<bool>(ooa::validate_layout(layout)), "invalid stereo target");
    auto renderer = ooa::EarRenderer::create(std::move(layout), metadata->sample_rate, 7);
    check(renderer.error == ooa::RenderError::none && renderer.renderer &&
          renderer.renderer->supports_adm_direct_speakers(), "renderer setup failed");
    check_render(*renderer.renderer, *first, 0.25f, -0.5f);
    renderer.renderer->reset(9);
    check_render(*renderer.renderer, *later, -0.25f, 0.5f);
}

void check_xml_error(const std::filesystem::path& path) {
    std::unique_ptr<std::istream> stream = std::make_unique<std::ifstream>(path, std::ios::binary);
    check(static_cast<bool>(*stream), "missing invalid AXML fixture");
    try {
        const auto reader = ooa::AdmReader::open(std::move(stream));
    } catch (const ooa::AdmReaderError& error) {
        const auto& diagnostic = error.diagnostic();
        check(diagnostic.kind == ooa::AdmErrorKind::invalid_data && diagnostic.stage == ooa::AdmStage::xml &&
              diagnostic.xml_line && *diagnostic.xml_line > 0, "incorrect typed XML diagnostic");
        return;
    }
    throw std::runtime_error("accepted invalid AXML");
}

void check_catalogue(const std::filesystem::path& path) {
    ooa::AdmReaderLimits limits;
    limits.max_pcm_bytes_per_read = 1;
    limits.max_binding_work = 1;
    const auto catalogue = ooa::AdmReader::read_catalogue(path, limits);
    check(catalogue.sample_rate == 48'000 && catalogue.channels == 2 &&
          catalogue.bits_per_sample == 16 && catalogue.source_frames == 4, "incorrect catalogue source format");
    check(catalogue.programmes.size() == 2 && catalogue.programmes[0].id == "APR_1002" &&
          catalogue.programmes[1].id == "APR_1001" && catalogue.default_programme == "APR_1001" &&
          catalogue.programmes[1].end == "01:00:00.00008S48000", "incorrect programme catalogue");
}

// Writes a stereo bed through the installed SDK and reads it back.
void check_writer() {
    std::random_device random;
    const auto path = std::filesystem::temp_directory_path() /
                      ("ooa-installed-adm-" + std::to_string(random()) + ".wav");
    ooa::AdmWriterDescription description;
    description.sample_format = ooa::AdmWriterSampleFormat::int16;
    description.items.emplace_back(ooa::AdmWriterBed{"Stereo", "0+2+0"});
    description.programmes.push_back({"Main", {0}});
    const float left[]{0.25f, -0.25f}, right[]{-0.5f, 0.5f};
    const float* planes[]{left, right};
    auto writer = ooa::AdmWriter::create(path, std::move(description));
    writer->write(planes, 2);
    const auto result = writer->finish();
    writer.reset();
    try {
        auto reader = ooa::AdmReader::open(path);
        const auto metadata = reader->metadata();
        check(metadata->readable_frames == 2 && metadata->declared_programme_frames == 2 &&
              metadata->selected_programme == result.programme_ids.at(0), "incorrect written programme");
        const auto& l = track_source(*metadata, 1);
        const auto& r = track_source(*metadata, 2);
        check(l.uid == result.tracks.at(0).uid && r.uid == result.tracks.at(1).uid, "incorrect written tracks");
        const auto frame = reader->read(2);
        check(frame && frame->plane(l.signal)->samples == std::vector<float>{0.25f, -0.25f} &&
              frame->plane(r.signal)->samples == std::vector<float>{-0.5f, 0.5f}, "incorrect written PCM");
    } catch (...) {
        std::filesystem::remove(path);
        throw;
    }
    std::filesystem::remove(path);
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected the path to the ADM fixture directory");
        const std::filesystem::path fixtures{argv[1]};
#ifdef OOA_TEST_COEXISTENCE
        check_coexistence();
#endif
        check_reader(fixtures / "common-stereo.wav");
        check_xml_error(fixtures / "invalid-axml.wav");
        check_catalogue(fixtures / "programmes.wav");
        check_writer();
#ifdef OOA_TEST_COEXISTENCE
        check_coexistence();
#endif
        std::cout << "ADM SDK catalogue, read, seek, retained frames, stereo rendering and writing verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
