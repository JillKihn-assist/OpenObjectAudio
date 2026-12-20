// SPDX-License-Identifier: Apache-2.0
#include <adm/adm.hpp>
#include <adm/utilities/id_assignment.hpp>
#include <adm/utilities/object_creation.hpp>
#include <adm/write.hpp>
#include <bw64/bw64.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {
using namespace adm;
enum class Scene { decimal, fractional, spatial };

void author(const std::filesystem::path& path, Scene scene) {
    // A 32 kHz metadata tick spans 1.5 PCM samples in both time formats.
    auto stamp = [scene](int ticks) -> Time {
        if (scene == Scene::decimal) return std::chrono::nanoseconds{31250 * ticks};
        return FractionalTime{ticks, 32000};
    };
    auto document = Document::create();
    auto programme = AudioProgramme::create(AudioProgrammeName{"Two crossings"});
    auto content = AudioContent::create(AudioContentName{"Motion"});
    programme->addReference(content);
    auto polar = createSimpleObject("Polar");
    auto cube = createSimpleObject("Cartesian");
    constexpr std::array ticks{0, 673, 1685, 2715, 3341};
    constexpr std::array levels{1., .75, .5, .125};
    for (auto object : {polar.audioObject, cube.audioObject}) {
        content->addReference(object);
        object->set(Duration{stamp(ticks.back())});
    }
    polar.audioObject->set(Start{stamp(25)});
    cube.audioObject->set(Start{stamp(42)});
    if (scene != Scene::decimal) {
        polar.audioObject->set(Gain::fromLinear(.5));
        cube.audioObject->set(Gain::fromLinear(.25));
    }
    for (std::size_t i = 0; i < levels.size(); ++i) {
        const float side = i % 2 ? -1.f : 1.f;
        auto p = SphericalPosition{Azimuth{side * 30.f}};
        auto c = CartesianPosition{X{side}, Y{1.f}, Z{0.f}};
        if (scene == Scene::spatial) {
            const float k = static_cast<float>(i);
            p = SphericalPosition{Azimuth{side * (30.f + k * 35.f)}, Elevation{k * 12.f}};
            c = CartesianPosition{X{side * .625f}, Y{.75f - k * .5f}, Z{k * .25f}};
        }
        auto block = [&](const SimpleObjectHolder& object, auto position) {
            AudioBlockFormatObjects b{position, Rtime{stamp(ticks[i])},
                                      Duration{stamp(ticks[i + 1] - ticks[i])},
                                      Gain::fromLinear(levels[i])};
            if (i == 2)
                b.set(JumpPosition{JumpPositionFlag{true}, InterpolationLength{std::chrono::milliseconds{10}}});
            if (i == 3) b.set(JumpPosition{JumpPositionFlag{true}});
            object.audioChannelFormat->add(b);
        };
        block(polar, p);
        block(cube, c);
    }
    document->add(programme);
    reassignIds(document);
    std::ostringstream xml;
    writeXml(xml, document);
    auto metadata = xml.str();
    if (scene != Scene::decimal) {
        // libadm 0.14 omits the version attribute required for fractional time.
        const std::string tag = "<audioFormatExtended>";
        metadata.replace(metadata.find(tag), tag.size(), R"(<audioFormatExtended version="ITU-R_BS.2076-2">)");
    }
    auto chna = std::make_shared<bw64::ChnaChunk>();
    auto bind = [&](std::uint16_t track, const SimpleObjectHolder& object) {
        chna->addAudioId({track, formatId(object.audioTrackUid->get<AudioTrackUidId>()),
                          formatId(object.audioTrackFormat->get<AudioTrackFormatId>()),
                          formatId(object.audioPackFormat->get<AudioPackFormatId>())});
    };
    bind(2, polar);
    bind(1, cube);
    auto file = bw64::writeFile(path.string(), 2, 48000, 24, chna);
    std::vector<float> pcm;
    for (int n = 0; n < 5123; ++n) {
        pcm.push_back(((n * 499) % 2017 - 1008) / 8192.f);
        pcm.push_back(((n * 787) % 1999 - 999) / 8192.f);
    }
    file->write(pcm.data(), pcm.size() / 2);
    file->setAxmlChunk(std::make_shared<bw64::AxmlChunk>(metadata));
    file->close();
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2 || !std::filesystem::create_directories(argv[1])) {
        std::cerr << "usage: adm_objects_author NEW_DIRECTORY\n";
        return 1;
    }
    const std::filesystem::path directory{argv[1]};
    author(directory / "decimal.wav", Scene::decimal);
    author(directory / "fractional.wav", Scene::fractional);
    author(directory / "spatial.wav", Scene::spatial);
}
