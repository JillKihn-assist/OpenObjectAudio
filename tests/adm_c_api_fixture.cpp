// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <string_view>

namespace {

void put(std::string& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
}

std::string chunk(std::string_view tag, std::string_view payload) {
    std::string bytes(tag);
    put(bytes, payload.size(), 4);
    bytes.append(payload);
    if (payload.size() % 2 != 0) bytes.push_back('\0');
    return bytes;
}

std::string row(unsigned track, std::string_view uid, std::string_view channel, std::string_view pack) {
    std::string bytes;
    put(bytes, track, 2);
    return bytes.append(uid).append(channel).append("_00").append(pack).append(1, '\0');
}

constexpr std::array<std::int16_t, 8> stereo{8192, -16384, 4096, -8192, -8192, 16384, -4096, 8192};

void write_bw64(const std::filesystem::path& path, std::string_view rows, std::string_view xml = {},
                unsigned channels = 2, std::span<const std::int16_t> words = stereo) {
    constexpr unsigned sample_rate = 48000;
    constexpr unsigned sample_bytes = 2;

    std::string pcm;
    for (const auto word : words) put(pcm, static_cast<std::uint16_t>(word), sample_bytes);
    std::string fmt;
    put(fmt, 1, 2);
    put(fmt, channels, 2);
    put(fmt, sample_rate, 4);
    put(fmt, sample_rate * channels * sample_bytes, 4);
    put(fmt, channels * sample_bytes, 2);
    put(fmt, 8 * sample_bytes, 2);
    std::string chna;
    put(chna, channels, 2);
    put(chna, channels, 2);
    chna.append(rows);

    constexpr auto sentinel = std::numeric_limits<std::uint32_t>::max();
    std::string data("data");
    put(data, sentinel, 4);
    data.append(pcm);
    auto contents = chunk("fmt ", fmt) + data + chunk("chna", chna);
    if (!xml.empty()) contents += chunk("axml", xml);

    std::string ds64;
    put(ds64, 4 + 36 + contents.size(), 8); // WAVE signature, ds64 chunk and remaining chunks.
    put(ds64, pcm.size(), 8);
    put(ds64, words.size() / channels, 8);
    put(ds64, 0, 4);

    std::string file("BW64");
    put(file, sentinel, 4);
    file += "WAVE" + chunk("ds64", ds64) + contents;
    std::ofstream output(path, std::ios::binary);
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.write(file.data(), static_cast<std::streamsize>(file.size()));
    output.close();
}

// XML order differs from programme ID order. Two object-path occurrences
// share physical track 2; the bed has its own track and an explicit silent slot.
// The point traverses +30 to -30 degrees between source samples 1.25 and 3.75.
constexpr std::string_view programmes = R"(<audioFormatExtended version="ITU-R_BS.2076-2">
<audioProgramme audioProgrammeID="APR_1002" audioProgrammeName="Bed" start="01:00:01.00000" end="01:00:01.00002S48000">
  <audioContentIDRef>ACO_1002</audioContentIDRef>
</audioProgramme>
<audioProgramme audioProgrammeID="APR_1001" audioProgrammeName="Point" start="01:00:00.00000" end="01:00:00.00008S48000">
  <audioContentIDRef>ACO_1001</audioContentIDRef>
</audioProgramme>
<audioContent audioContentID="ACO_1001" audioContentName="Point">
  <audioObjectIDRef>AO_1001</audioObjectIDRef><audioObjectIDRef>AO_1001</audioObjectIDRef>
</audioContent>
<audioContent audioContentID="ACO_1002" audioContentName="Bed"><audioObjectIDRef>AO_1002</audioObjectIDRef></audioContent>
<audioObject audioObjectID="AO_1001" audioObjectName="Point" start="00:00:00.000005S192000" duration="00:00:00.00005S96000">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000002</audioTrackUIDRef>
</audioObject>
<audioObject audioObjectID="AO_1002" audioObjectName="Bed">
  <audioPackFormatIDRef>AP_00011001</audioPackFormatIDRef>
  <audioTrackUIDRef>ATU_00000001</audioTrackUIDRef><audioTrackUIDRef>ATU_00000000</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Point">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Point">
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000001" rtime="00:00:00.00000" duration="00:00:00.00000">
    <position coordinate="azimuth">30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000002" rtime="00:00:00.00000" duration="00:00:00.00005S96000">
    <position coordinate="azimuth">-30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
</audioChannelFormat>
<audioPackFormat audioPackFormatID="AP_00011001" audioPackFormatName="Bed">
  <audioChannelFormatIDRef>AC_00011001</audioChannelFormatIDRef>
  <audioChannelFormatIDRef>AC_00011002</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00011001" audioChannelFormatName="Bed Left">
  <frequency typeDefinition="highPass">160</frequency>
  <audioBlockFormat audioBlockFormatID="AB_00011001_00000001">
    <speakerLabel>private:unmapped</speakerLabel><speakerLabel>M+030</speakerLabel><speakerLabel>private:unmapped</speakerLabel>
    <position coordinate="azimuth">30</position><position coordinate="azimuth" bound="min">15</position>
    <position coordinate="azimuth" bound="max">45</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
</audioChannelFormat>
<audioChannelFormat audioChannelFormatID="AC_00011002" audioChannelFormatName="Bed Right">
  <audioBlockFormat audioBlockFormatID="AB_00011002_00000001">
    <speakerLabel>M-030</speakerLabel><position coordinate="azimuth">-30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)";

void write_height_bed(const std::filesystem::path& path) {
    constexpr std::array labels{"M+030", "M-030", "M+000", "LFE1", "M+090", "M-090", "M+135", "M-135", "U+090", "U-090"};
    constexpr std::array azimuths{30, -30, 0, 0, 90, -90, 135, -135, 90, -90};
    std::string uids, channels, definitions, assignments;
    std::array<std::int16_t, labels.size() * 2> words{};
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const auto ch = "AC_0001100" + std::to_string(i);
        const std::string uid = std::string("ATU_0000000") + "123456789a"[i];
        uids += "<audioTrackUIDRef>" + uid + "</audioTrackUIDRef>";
        channels += "<audioChannelFormatIDRef>" + ch + "</audioChannelFormatIDRef>";
        definitions += "<audioChannelFormat audioChannelFormatID='" + ch + "' audioChannelFormatName='" +
            labels[i] + "'>" + (i == 3 ? "<frequency typeDefinition='lowPass'>120</frequency>" : "") +
            "<audioBlockFormat><speakerLabel>" + labels[i] + "</speakerLabel>" +
            "<position coordinate='azimuth'>" + std::to_string(azimuths[i]) + "</position>" +
            "<position coordinate='elevation'>" + (i >= 8 ? "30" : "0") + "</position>" +
            "</audioBlockFormat></audioChannelFormat>";
        assignments.insert(0, row(i + 1, uid, ch, "AP_00011001"));
        words[i] = static_cast<std::int16_t>(1024 * (i + 1));
        words[labels.size() + i] = -words[i];
    }
    const auto xml = "<audioFormatExtended version='ITU-R_BS.2076-2'>"
        "<audioObject audioObjectID='AO_1001' audioObjectName='Height bed'>"
        "<audioPackFormatIDRef>AP_00011001</audioPackFormatIDRef>" + uids + "</audioObject>"
        "<audioPackFormat audioPackFormatID='AP_00011001' audioPackFormatName='Height bed'>" +
        channels + "</audioPackFormat>" + definitions + "</audioFormatExtended>";
    write_bw64(path, assignments, xml, labels.size(), words);
}

// The Cartesian object moves from the front-left to the front-right corner of
// the loudspeaker cube over samples 0 to 4. The labelled DirectSpeakers channel
// routes by label; the unlabelled one sits at the rear-left corner.
constexpr std::string_view cartesian = R"(<audioFormatExtended version="ITU-R_BS.2076-3">
<audioObject audioObjectID="AO_1001" audioObjectName="Corner to corner">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef>
</audioObject>
<audioObject audioObjectID="AO_1002" audioObjectName="Bed">
  <audioPackFormatIDRef>AP_00011001</audioPackFormatIDRef>
  <audioTrackUIDRef>ATU_00000002</audioTrackUIDRef><audioTrackUIDRef>ATU_00000003</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Corner to corner">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Corner to corner">
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000001" rtime="00:00:00.00000" duration="00:00:00.00000">
    <cartesian>1</cartesian><position coordinate="X">-1</position><position coordinate="Y">1</position>
    <position coordinate="Z">0</position>
  </audioBlockFormat>
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000002" rtime="00:00:00.00000" duration="00:00:00.00004S48000">
    <cartesian>1</cartesian><position coordinate="X">1</position><position coordinate="Y">1</position>
    <position coordinate="Z">0</position>
  </audioBlockFormat>
</audioChannelFormat>
<audioPackFormat audioPackFormatID="AP_00011001" audioPackFormatName="Bed">
  <audioChannelFormatIDRef>AC_00011001</audioChannelFormatIDRef>
  <audioChannelFormatIDRef>AC_00011002</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00011001" audioChannelFormatName="Left">
  <audioBlockFormat audioBlockFormatID="AB_00011001_00000001">
    <speakerLabel>M+030</speakerLabel><cartesian>1</cartesian>
    <position coordinate="X">-1</position><position coordinate="Y">1</position><position coordinate="Z">0</position>
  </audioBlockFormat>
</audioChannelFormat>
<audioChannelFormat audioChannelFormatID="AC_00011002" audioChannelFormatName="Rear corner">
  <audioBlockFormat audioBlockFormatID="AB_00011002_00000001">
    <cartesian>1</cartesian>
    <position coordinate="X">-1</position><position coordinate="Y">-1</position><position coordinate="Z">0</position>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)";

constexpr std::array<std::int16_t, 12> three{8192, 4096, -4096, 8192, 4096, -4096,
                                               8192, 4096, -4096, 8192, 4096, -4096};

// A point at +30 degrees grows into a 60 by 20 degree source with depth 0.25
// over samples 0 to 4.
constexpr std::string_view extent = R"(<audioFormatExtended version="ITU-R_BS.2076-2">
<audioObject audioObjectID="AO_1001" audioObjectName="Growing">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Growing">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Growing">
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000001" rtime="00:00:00.00000" duration="00:00:00.00000">
    <position coordinate="azimuth">30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000002" rtime="00:00:00.00000" duration="00:00:00.00004S48000">
    <position coordinate="azimuth">30</position><position coordinate="elevation">0</position>
    <width>60</width><height>20</height><depth>0.25</depth>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)";

constexpr std::array<std::int16_t, 4> mono{8192, 8192, 8192, 8192};

// A source at +15 degrees, channel locked, is released over samples 0 to 4 to
// a lock with maxDistance 0.1, within which no 5.1 loudspeaker lies.
constexpr std::string_view channel_lock = R"(<audioFormatExtended version="ITU-R_BS.2076-2">
<audioObject audioObjectID="AO_1001" audioObjectName="Locked">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Locked">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Locked">
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000001" rtime="00:00:00.00000" duration="00:00:00.00000">
    <position coordinate="azimuth">15</position><position coordinate="elevation">0</position>
    <channelLock>1</channelLock>
  </audioBlockFormat>
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000002" rtime="00:00:00.00000" duration="00:00:00.00004S48000">
    <position coordinate="azimuth">15</position><position coordinate="elevation">0</position>
    <channelLock maxDistance="0.1">1</channelLock>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)";

// A source at the front left loudspeaker, which a polar zone excludes, and a
// Cartesian zone over the rear that excludes nothing near it.
constexpr std::string_view zones = R"(<audioFormatExtended version="ITU-R_BS.2076-2">
<audioObject audioObjectID="AO_1001" audioObjectName="Excluded">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Excluded">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Excluded">
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000001" rtime="00:00:00.00000" duration="00:00:00.00004S48000">
    <position coordinate="azimuth">30</position><position coordinate="elevation">0</position>
    <zoneExclusion>
      <zone minElevation="-10" maxElevation="10" minAzimuth="20" maxAzimuth="40">Front left</zone>
      <zone minX="-1" maxX="1" minY="-1" maxY="-0.5" minZ="-1" maxZ="1">Rear</zone>
    </zoneExclusion>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)";

// A centre source fully diverged over 30 degrees: the 5.1 front pair alone.
constexpr std::string_view divergence = R"(<audioFormatExtended version="ITU-R_BS.2076-2">
<audioObject audioObjectID="AO_1001" audioObjectName="Diverged">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Diverged">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Diverged">
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000001" rtime="00:00:00.00000" duration="00:00:00.00004S48000">
    <position coordinate="azimuth">0</position><position coordinate="elevation">0</position>
    <objectDivergence azimuthRange="30">1</objectDivergence>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)";

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: ooa_adm_c_api_fixture <fixture-dir>\n";
        return 2;
    }
    try {
        const std::filesystem::path dir(argv[1]);
        std::filesystem::create_directories(dir);
        write_bw64(dir / "common-stereo.wav", row(2, "ATU_00000009", "AC_00010002", "AP_00010002") +
                                                       row(1, "ATU_0000000A", "AC_00010001", "AP_00010002"));
        const auto assignments = row(2, "ATU_00000002", "AC_00031001", "AP_00031001") +
                                 std::string(40, '\0') +
                                 row(1, "ATU_00000001", "AC_00011001", "AP_00011001");
        write_bw64(dir / "programmes.wav", assignments, programmes);
        std::string unreadable_point(programmes);
        unreadable_point.insert(unreadable_point.find("  <audioBlockFormat audioBlockFormatID=\"AB_00031001"),
                                "  <frequency typeDefinition=\"highPass\">160</frequency>\n");
        write_bw64(dir / "unreadable-default.wav", assignments, unreadable_point);
        auto unreadable_both = unreadable_point;
        // Make the Bed block head-locked while retaining its DirectSpeakers binding.
        const auto bed_block = unreadable_both.find("  <audioBlockFormat audioBlockFormatID=\"AB_00011001");
        unreadable_both.insert(unreadable_both.find('>', bed_block) + 1,
                               "\n    <headLocked>1</headLocked>");
        write_bw64(dir / "unreadable-programmes.wav", assignments, unreadable_both);
        const auto begin = unreadable_point.find("<audioProgramme");
        unreadable_point.erase(begin, unreadable_point.find("<audioContent ", begin) - begin);
        write_bw64(dir / "unreadable-root.wav", assignments, unreadable_point);
        write_height_bed(dir / "height-bed.wav");
        write_bw64(dir / "cartesian.wav", row(1, "ATU_00000001", "AC_00031001", "AP_00031001") +
                                              row(2, "ATU_00000002", "AC_00011001", "AP_00011001") +
                                              row(3, "ATU_00000003", "AC_00011002", "AP_00011001"),
                   cartesian, 3, three);
        write_bw64(dir / "extent.wav", row(1, "ATU_00000001", "AC_00031001", "AP_00031001"), extent, 1, mono);
        write_bw64(dir / "channel-lock.wav", row(1, "ATU_00000001", "AC_00031001", "AP_00031001"), channel_lock, 1,
                   mono);
        write_bw64(dir / "divergence.wav", row(1, "ATU_00000001", "AC_00031001", "AP_00031001"), divergence, 1, mono);
        write_bw64(dir / "zones.wav", row(1, "ATU_00000001", "AC_00031001", "AP_00031001"), zones, 1, mono);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
