// SPDX-License-Identifier: Apache-2.0
#include "xml_arena.hpp"
#include <adm/common_definitions.hpp>
#include <adm/private/xml_parser.hpp>
#include <adm/private/rapidxml_utils.hpp>
#include <iomanip>
#include <adm/elements.hpp>
#include <adm/document.hpp>
#include <chrono>
#include <future>
#include <iostream>
#include <sstream>

using namespace ooa::adm_detail;
namespace {
constexpr XmlLimits limits{8u << 20, 64, 80000, 64, 100000, 128, 16u << 20};
void require(bool result, const char* what) {
    if (!result)
        throw std::runtime_error(what);
}
auto parse(std::string input, std::span<const ChnaEntry> rows = {}, XmlLimits budget = limits) {
    return parse_document(std::move(input), rows, budget);
}
std::string afe(std::string body, unsigned version = 3) {
    return "<audioFormatExtended version=\"ITU-R_BS.2076-" + std::to_string(version) + "\">" + body +
           "</audioFormatExtended>";
}
std::string object(std::string body, std::string id = "AO_1001", std::string attrs = {}) {
    return "<audioObject audioObjectName='Object' audioObjectID='" + id + "' " + attrs + ">" + body +
           "</audioObject>";
}
std::string channel(std::string blocks) {
    return "<audioChannelFormat audioChannelFormatID='AC_00031001' audioChannelFormatName='Moving'>" +
           blocks + "</audioChannelFormat>";
}
constexpr auto pos =
    "<position coordinate='azimuth'>0</position><position coordinate='elevation'>0</position>";
auto block(std::string body, std::string attr = {}) {
    return "<audioBlockFormat " + attr + ">" + pos + body + "</audioBlockFormat>";
}
XmlError rejects(std::string input, XmlErrorKind kind = XmlErrorKind::invalid,
                 std::span<const ChnaEntry> rows = {}, XmlLimits budget = limits) {
    try {
        parse(input, rows, budget);
    } catch (const XmlError& e) {
        if (e.kind != kind)
            throw std::runtime_error(std::string("unexpected error kind: ") + e.what());
        return e;
    }
    throw std::runtime_error("expected XML error for " + input);
}

void namespaces() {
    for (auto uri : {"urn:ebu:metadata-schema:ebuCore_2014", "urn:ebu:metadata-schema:ebuCore_2015",
                     "urn:ebu:metadata-schema:ebuCore_2016", "urn:ebu:metadata-schema:ebuCore_2017",
                     "urn:ebu:metadata-schema:ebuCore", "urn:metadata-schema:adm", ""}) {
        const std::string wrapper = std::string(uri) == "urn:metadata-schema:adm" ? "ituADM" : "ebuCoreMain";
        auto body = object("<gain>0.5</gain>");
        auto xml = "<" + wrapper + " xmlns='" + uri + "'><coreMetadata><format>" + afe(body) +
                   "</format></coreMetadata></" + wrapper + ">";
        auto d = parse(xml);
        require(d.axml == xml && d.elements.contains("AO_1001"), "default namespace");
        if (*uri) {
            auto named = "<p:" + wrapper + " xmlns:p='" + uri +
                         "'><p:coreMetadata><p:format><p:audioFormatExtended version='ITU-R_BS.2076-2'>"
                         "<p:audioObject audioObjectID='AO_1001' "
                         "audioObjectName='Object'><p:gain>0.5</p:gain></p:audioObject>"
                         "</p:audioFormatExtended></p:format></p:coreMetadata></p:" +
                         wrapper + ">";
            auto p = parse(named);
            require(p.definitions->lookup(adm::parseAudioObjectId("AO_1001"))->get<adm::Gain>().asLinear() ==
                        0.5,
                    "named namespace typed gain");
        }
    }
    auto d = parse("<ituADM xmlns='urn:metadata-schema:adm'><audioFormatExtended version='ITU-R_BS.2076-2'><audioObject "
                   "audioObjectID='AO_1001' audioObjectName='n'>"
                   "<gain xmlns=''>42</gain><x:ignored xmlns:x='urn:other'><gain>9</gain></x:ignored>"
                   "<x:gain "
                   "xmlns:x='urn:other'>7</x:gain><gain>0.2<!--split--><![CDATA[5]]>&#48;</gain></"
                   "audioObject></audioFormatExtended></ituADM>");
    require(d.definitions->lookup(adm::parseAudioObjectId("AO_1001"))->get<adm::Gain>().asLinear() == 0.25,
            "segmented scalar and foreign isolation");
    require(d.properties.size() == 3 && d.properties[0].uri.empty() && d.properties[1].uri == "urn:other" &&
                d.properties[1].kind == PropertyKind::foreign_extension && d.explicit_version == 2,
            "foreign QName retention");
    rejects("<ituADM><audioFormatExtended/><audioFormatExtended/></ituADM>");
    rejects("<audioFormatExtended><audioFormatExtended/></audioFormatExtended>");
    rejects("<ituADM><audioFormatExtended/></ituAD>");
    rejects("<ituADM><audioFormatExtended/>");
    rejects("<audioFormatExtended/>junk");
    rejects("<!DOCTYPE audioFormatExtended SYSTEM 'file:///unused'><audioFormatExtended/>",
            XmlErrorKind::unsupported);
    rejects("<audioFormatExtended version='ITU-R_BS.2076-99'/>", XmlErrorKind::unsupported);
    rejects("<x xmlns='urn:other'><audioFormatExtended xmlns=''/></x>", XmlErrorKind::unsupported);
}
void versioned_controls() {
    const auto xml = [](unsigned v, std::string body) {
        return "<audioFormatExtended version='ITU-R_BS.2076-" + std::to_string(v) + "'>\n" + body +
               "</audioFormatExtended>";
    };
    const auto bed = [](std::string fields) {
        return "<audioChannelFormat audioChannelFormatID='AC_00011001' audioChannelFormatName='Bed'>" +
               block(std::move(fields)) + "</audioChannelFormat>";
    };
    auto boundary = [&](unsigned v, std::string body, std::string owner) {
        const auto bad = rejects(xml(v - 1, body));
        require(bad.where.line == 3 && std::string(bad.what()).find(owner) != std::string::npos,
                "version diagnostic retains field origin and owner");
        const auto good = xml(v, body);
        require(parse(good).axml == good, "first legal version retains authored metadata");
    };
    for (const auto* field : {"<gain>1</gain>", "<mute>0</mute>", "<positionOffset coordinate='azimuth'>0</positionOffset>",
                              "<headLocked>0</headLocked>", "<alternativeValueSet alternativeValueSetID='AVS_1001_0001'/>"})
        boundary(2, object(std::string("\n") + field), "AO_1001");
    for (const auto* field : {"<gain>1</gain>", "<importance>10</importance>", "<headLocked>0</headLocked>",
                              "<headphoneVirtualise bypass='0'/>"})
        boundary(2, bed(std::string("\n") + field), "AC_00011001");
    boundary(2, channel(block("\n<gain gainUnit='linear'>1</gain>")), "AC_00031001");
    boundary(2, object("<audioObjectInteraction onOffInteract='0'>\n"
                       "<gainInteractionRange bound='min' gainUnit='linear'>1</gainInteractionRange>"
                       "</audioObjectInteraction>", "AO_1001", "interact='1'"), "AO_1001");
    boundary(3, channel(block("\n<jumpPosition interpolationLength='1S48000'>1</jumpPosition>")), "AC_00031001");
    boundary(3, bed("\n<cartesian>0</cartesian>"), "AC_00011001");
    boundary(3, bed("\n<jumpPosition>0</jumpPosition>"), "AC_00011001");
    const auto legacy = parse(xml(0, channel(block("<gain>0.5</gain><importance>10</importance>"))));
    require(legacy.definitions->lookup(adm::parseAudioChannelFormatId("AC_00031001"))
                ->getElements<adm::AudioBlockFormatObjects>().front().get<adm::Gain>().asLinear() == .5,
            "original Objects linear gain");
}
void versioned_times() {
    const auto xml = afe(object({}, "AO_1001", "start='00:00:00.0' duration='00:00:00.1'") +
                         channel(block("", "rtime='00:00:00.0S48000' duration='00:00:00.4800S48000'") +
                                 block("", "rtime='00:00:00.1' duration='01:02:03.1S44100'")), 2);
    const auto d = parse(xml);
    const auto& o = d.elements.at("AO_1001");
    const auto& b = d.elements.at("AC_00031001").blocks;
    require(o.start->seconds == ExactSeconds{} && b[0].rtime->seconds == o.start->seconds &&
                o.duration->seconds == ExactSeconds(1, 10) && b[0].duration->seconds == o.duration->seconds &&
                b[1].rtime->seconds == b[0].duration->seconds &&
                b[1].duration->seconds == ExactSeconds(3723) + ExactSeconds(1, 44100),
            "BS.2076-2 decimal and sample times retain exact seconds");
    require(d.axml == xml && o.duration->text == "00:00:00.1" && b[0].duration->text == "00:00:00.4800S48000",
            "BS.2076-2 preserves authored time spellings");

    const auto start = [](std::string time) { return object({}, "AO_1001", "start='" + time + "'"); };
    for (unsigned v : {0, 1, 3}) {
        rejects(afe(start("00:00:00.1"), v));
        rejects(afe(start("00:00:00.4800S48000"), v));
    }
    for (auto bad : {"00:00:00.", "00:00:00.S48000", "00:00:00.1S", "00:00:00.0S00000",
                     "00:00:00.10S010", "00:00:00.2S1", "00:00:00.-1", "00:00:00.1x", "00:00:60.1", "0.1"})
        rejects(afe(start(bad), 2));
    rejects(afe(channel(block("<jumpPosition interpolationLength='0.1'>1</jumpPosition>")), 2));
    auto small = limits;
    small.max_time_digits = 5;
    rejects(afe(start("00:00:00.1S192000"), 2), XmlErrorKind::resource_limit, {}, small);
    rejects(afe(start("00:00:00.000001S48000"), 2), XmlErrorKind::resource_limit, {}, small);
}
void serial_times() {
    const ExactSeconds tenth(1, 10);
    require(parse_frame_time("00:00:00.04800S48000", false, limits, {}) == tenth &&
                parse_frame_time("0S48000", false, limits, {}) == 0 &&
                parse_frame_time("4800S48000", false, limits, {}) == tenth &&
                parse_frame_time("500000S48000", true, limits, {}) == ExactSeconds(125, 12) &&
                parse_frame_time("00.10000", true, limits, {}) == tenth,
            "BS.2125 frame and local time forms");
    const auto invalid = [](std::string text, bool allow_short) {
        try {
            parse_frame_time(text, allow_short, limits, {});
        } catch (const XmlError& e) {
            require(e.kind == XmlErrorKind::invalid, "invalid BS.2125 time");
            return;
        }
        throw std::runtime_error("accepted invalid BS.2125 time " + text);
    };
    invalid("00:00:00.1", false);
    invalid("00:00:00.4800S48000", true);
    invalid("00.1", true);
    invalid("00.10000", false);
}
void timing_and_fields() {
    auto d = parse(afe(
        object("<gain gainUnit='dB'>-INF</gain>", "AO_1001", "start='00:00:00.50000'") +
        channel(block("<jumpPosition interpolationLength='500000S48000'>1</jumpPosition>"
                      "<zoneExclusion><zone minAzimuth='-60'/></zoneExclusion>",
                      "audioBlockFormatID='AB_00031001_00000001' rtime='00:00:00.24000S48000'") +
                block("<jumpPosition interpolationLength='0.00001'>1</jumpPosition>",
                      "duration='99:59:59.100000000000000000000000000000S200000000000000000000000000000'")) +
        object("<alternativeValueSet "
               "alternativeValueSetID='AVS_1002_000A'><gain>0.5</gain></alternativeValueSet>",
               "AO_1002")));
    const auto& o = d.elements.at("AO_1001");
    const auto& b = d.elements.at("AC_00031001").blocks;
    require(!o.duration && o.start->seconds == b[0].rtime->seconds &&
                b[0].rtime->seconds == ExactSeconds(1, 2),
            "exact equivalent time");
    require(b[0].id == "AB_00031001_00000001" && !b[0].duration &&
                b[1].duration->seconds == ExactSeconds(719999, 2),
            "big intermediate");
    require(b[0].interpolation_length->seconds == ExactSeconds(125, 12) &&
                b[1].interpolation_length->seconds == ExactSeconds(1, 100000),
            "short times");
    require(d.definitions->lookup(adm::parseAudioObjectId("AO_1001"))->get<adm::Gain>().asLinear() == 0,
            "dB mute");
    bool zone = false, avs = false;
    for (const auto& p : d.properties) {
        if (p.owner_id == "AC_00031001" && p.block_index == 0 && p.local_name == "minAzimuth" &&
            p.value == "-60")
            zone = true;
        if (p.owner_id == "AO_1002" && p.alternative_id == "AVS_1002_000a" && p.local_name == "gain" &&
            p.value == "0.5")
            avs = true;
    }
    require(zone && avs, "scoped zone and AVS");
    auto unknown = parse(afe(object("<future><stage><field enabled='0'>7</field></stage></future>")));
    const auto& parameter = unknown.properties.back();
    require(parameter.attribute && parameter.parent_property && parameter.value == "0" &&
                unknown.properties[*parameter.parent_property].local_name == "field",
            "opaque control ancestry");
    rejects(
        afe(channel("<audioBlockFormat><position coordinate='elevation'>0</position></audioBlockFormat>")));
    rejects(afe(object("<positionOffset coordinate='X'>0</positionOffset><positionOffset "
                       "coordinate='X'>1</positionOffset>")));
    auto bed = parse(afe(
        "<audioChannelFormat audioChannelFormatID='AC_00011001' audioChannelFormatName='Bed'>"
        "<frequency typeDefinition='highPass'>85.5</frequency><audioBlockFormat>"
        "<position coordinate='azimuth'>20</position><position coordinate='azimuth' bound='min'>10</position>"
        "<position "
        "coordinate='elevation'>0</position><speakerLabel>One</speakerLabel><speakerLabel>Two</speakerLabel>"
        "</audioBlockFormat></audioChannelFormat>"));
    auto ch = bed.definitions->lookup(adm::parseAudioChannelFormatId("AC_00011001"));
    auto speaker = ch->getElements<adm::AudioBlockFormatDirectSpeakers>().front();
    require(ch->get<adm::Frequency>().get<adm::HighPass>().get() == 85.5 &&
                speaker.get<adm::SpeakerLabels>().size() == 2 &&
                speaker.get<adm::SphericalSpeakerPosition>().get<adm::AzimuthMin>().get() == 10,
            "highPass, labels and bounded coordinate");
    auto source =
        parse(afe("<audioProgramme audioProgrammeName='p' audioProgrammeID='APR_1001' start='00:00:00.00000' "
                  "end='00:00:00.50000'>"
                  "<audioContentIDRef>ACO_1001</audioContentIDRef></audioProgramme>"
                  "<audioContent audioContentName='c' "
                  "audioContentID='ACO_1001'><audioObjectIDRef>AO_1001</audioObjectIDRef>"
                  "<alternativeValueSetIDRef>AVS_1002_000A</alternativeValueSetIDRef></audioContent>" +
                  object("<audioComplementaryObjectIDRef>AO_1002</audioComplementaryObjectIDRef>") +
                  object("<alternativeValueSet alternativeValueSetID='AVS_1002_000a'/>", "AO_1002")));
    require(source.elements.at("APR_1001").end->seconds == ExactSeconds(1, 2) &&
                source.elements.at("ACO_1001").references[1].id == "AVS_1002_000a" &&
                source.elements.at("AO_1001").references.front().id == "AO_1002",
            "programme, complementary and AVS references");
    for (auto bad : {"00:00:00.1S48000", "1S48000", "00:00:00.48000S48000", "00:00:00.00000S00000",
                     "00:60:00.00000", "00:00:00.001", "00:00:00.00000x"})
        rejects(afe(object({}, "AO_1001", std::string("start='") + bad + "'")));
    for (auto bad : {"1.5tail", "NaN", "+INF", "-INF", "0x1p3"})
        rejects(afe(object(std::string("<gain>") + bad + "</gain>")));
    rejects(afe(object("<gain>1</gain><gain>0</gain>")));
    rejects(afe(object("<mute>2</mute>")));
    rejects(afe(object("<gain>0.1<hidden/>2</gain>")));
    rejects(afe(channel(block("<position coordinate='azimuth'>30</position>"))));
    rejects(afe(channel(block("<cartesian>1</cartesian>"))));
    rejects(afe(object("<audioPackFormatIDRef>AP_0001000z</audioPackFormatIDRef>")));
    rejects(afe("<audioTrackUID UID='ATU_00000001' sampleRate='48000x'/>"));
    auto small = limits;
    small.max_time_digits = 7;
    rejects(afe(object({}, "AO_1001", "start='00:00:00.12345678'")), XmlErrorKind::resource_limit, {}, small);
}

void block_projection() {
    auto direct = [](std::string body) {
        return afe("<audioChannelFormat audioChannelFormatID='AC_00011001' audioChannelFormatName='Bed'>" +
                   block(body) + "</audioChannelFormat>");
    };
    for (auto id : {"AB_00000000_00000000", "AB_00031001_00000002", "AB_00031002_00000001"}) {
        auto error = rejects(afe(channel("\n" + block("", std::string("audioBlockFormatID='") + id + "'"))));
        require(error.where.line == 2, "invalid explicit block ID location");
    }
    auto mixed_ids = parse(afe(channel(block("") + block("", "audioBlockFormatID='AB_00031001_00000002'"))));
    const auto& blocks = mixed_ids.elements.at("AC_00031001").blocks;
    auto typed = mixed_ids.definitions->lookup(adm::parseAudioChannelFormatId("AC_00031001"))
                     ->getElements<adm::AudioBlockFormatObjects>();
    require(blocks[0].id.empty() &&
                blocks[1].id == adm::formatId(typed.back().get<adm::AudioBlockFormatId>()),
            "omitted first ID and explicit second ID");

    require(rejects(direct("<jumpPosition interpolationLength='00010S48000'>1</jumpPosition>\n"
                           "<jumpPosition>0</jumpPosition>"))
                    .where.line == 2,
            "duplicate jump location");
    rejects(direct("<jumpPosition>1tail</jumpPosition>"));
    auto authored = parse(direct("<jumpPosition interpolationLength='00010S48000'>1</jumpPosition>"
                                 "<speakerLabel>A</speakerLabel><speakerLabel>B</speakerLabel>"
                                 "<speakerLabel>A</speakerLabel>"));
    const auto& block = authored.elements.at("AC_00011001").blocks.front();
    require(block.interpolation_length->seconds == ExactSeconds(1, 4800) && authored.properties.size() == 1 &&
                authored.properties.front().local_name == "jumpPosition" &&
                authored.properties.front().block_index == 0 && authored.properties.front().value == "1",
            "explicit DirectSpeakers jump");
    require(block.speaker_labels == std::vector<std::string>{"A", "B", "A"},
            "authored speaker label occurrences");

    auto matrix =
        parse(afe("<audioChannelFormat audioChannelFormatID='AC_00021001' audioChannelFormatName='Matrix'>"
                  "<audioBlockFormat audioBlockFormatID='AB_00021001_00000001'><gain gainUnit='dB'>-3</gain>"
                  "</audioBlockFormat></audioChannelFormat>"));
    const auto& gain = matrix.properties.at(0);
    const auto& unit = matrix.properties.at(1);
    require(gain.owner_id == "AC_00021001" && gain.block_index == 0 && gain.local_name == "gain" &&
                gain.value == "-3" && unit.parent_property == 0 && unit.attribute &&
                unit.local_name == "gainUnit" && unit.value == "dB" &&
                matrix.definitions->lookup(adm::parseAudioChannelFormatId(gain.owner_id))
                    ->getElements<adm::AudioBlockFormatMatrix>()
                    .empty(),
            "unconsumed Matrix gain and unit");

    auto tags = parse(
        afe(object("") +
            "<tagList><tagGroup><tag "
            "class='genre'>Music</tag><audioObjectIDRef>AO_1001</audioObjectIDRef></tagGroup></tagList>"));
    require(tags.properties.size() == 5 &&
                std::all_of(tags.properties.begin(), tags.properties.end(),
                            [](const auto& p) { return p.kind == PropertyKind::descriptive; }) &&
                tags.properties[2].value == "Music" && tags.properties[3].parent_property == 2 &&
                tags.properties[3].value == "genre" && tags.properties[4].value == "AO_1001",
            "descriptive tag group retains values, references and attribution");
}

void unreferenced_channel_scalars() {
    auto unreferenced = [](std::string id, std::string fields) {
        return "<audioChannelFormat audioChannelFormatID='" + id +
               "' audioChannelFormatName='Unused'>"
               "<audioBlockFormat>" +
               fields + "</audioBlockFormat></audioChannelFormat>";
    };
    const auto d = parse(
        afe(object("") + unreferenced("AC_00051001", "<importance> 5 </importance>") +
            unreferenced("AC_00041001", "<importance> 6 </importance><order> 2 </order><degree> -1 </degree>"
                                        "<screenRef> 1 </screenRef><nfcRefDist> 2.5 "
                                        "</nfcRefDist><normalization> SN3D </normalization>")));
    auto binaural = d.definitions->lookup(adm::parseAudioChannelFormatId("AC_00051001"))
                        ->getElements<adm::AudioBlockFormatBinaural>();
    auto hoa = d.definitions->lookup(adm::parseAudioChannelFormatId("AC_00041001"))
                   ->getElements<adm::AudioBlockFormatHoa>();
    const auto& b = hoa.front();
    require(binaural.front().get<adm::Importance>().get() == 5 && b.get<adm::Importance>().get() == 6 &&
                b.get<adm::Order>().get() == 2 && b.get<adm::Degree>().get() == -1 &&
                b.get<adm::ScreenRef>().get() && b.get<adm::NfcRefDist>().get() == 2.5 &&
                b.get<adm::Normalization>().get() == "SN3D",
            "unreferenced Binaural and HOA typed scalars");
    for (const auto id : {"AC_00041001", "AC_00051001"}) {
        rejects(afe(object("") + unreferenced(id, "<importance> 5suffix </importance>")));
        rejects(
            afe(object("") + unreferenced(id, "<importance> 5 </importance><importance> 4 </importance>")));
        rejects(afe(object("") + unreferenced(id, "<importance> 5 <nested/></importance>")));
    }
    rejects(afe(object("") + unreferenced("AC_00041001", "<order>2tail</order>")));
}

void occurrences_and_chna() {
    std::vector<ChnaEntry> rows{{2, "ATU_0000000A", "AT_00010003_01", "AP_00010001", 4},
                                {1, "ATU_0000000b", "AC_00010003_00", "AP_00010001", 8}};
    std::string refs = "<audioPackFormatIDRef>AP_00010001</"
                       "audioPackFormatIDRef><audioTrackUIDRef>ATU_00000000</audioTrackUIDRef>";
    auto xml = afe(
        object(refs + refs + "<audioTrackUIDRef>ATU_0000000a</audioTrackUIDRef>") +
        "<audioTrackUID "
        "UID='ATU_0000000B'><audioChannelFormatIDRef>AC_00010003</audioChannelFormatIDRef></audioTrackUID>");
    auto d = parse(xml, rows);
    const auto& r = d.elements.at("AO_1001").references;
    require(r.size() == 5 && r[0].id == r[2].id && r[1].id == r[3].id && r[4].id == "ATU_0000000a",
            "ordered repeats and silence");
    auto ao = d.definitions->lookup(adm::parseAudioObjectId("AO_1001"));
    require(ao->getReferences<adm::AudioTrackUid>().size() == 1 &&
                ao->getReferences<adm::AudioPackFormat>().size() == 1,
            "typed lookup");
    const auto* trackA = d.definitions->lookup(adm::parseAudioTrackUidId("ATU_0000000a")).get();
    const auto* trackB = d.definitions->lookup(adm::parseAudioTrackUidId("ATU_0000000b")).get();
    require(trackA->getReference<adm::AudioTrackFormat>() && trackB->getReference<adm::AudioChannelFormat>(),
            "both CHNA chains");
    require(d.axml == xml && d.chna[0].track_index == 2 &&
                d.elements.at("ATU_0000000a").where.chna_row == 4 &&
                !d.definitions->lookup(adm::parseAudioTrackUidId("ATU_00000000")),
            "owned origin and silent definition");
    auto c = parse("", rows);
    require(c.axml.empty() && c.elements.size() == 2, "CHNA-only");
    const std::vector<ChnaEntry> unused{{3, "ATU_00000040", "AT_00000000_00", "", 4}};
    for (bool authored : {false, true}) {
        const std::string uid = "<audioTrackUID UID='ATU_00000040'>\n";
        const auto input = authored ? afe(uid + "<audioTrackFormatIDRef>AT_00000000_00</audioTrackFormatIDRef>"
                                                "</audioTrackUID>") : "";
        const auto doc = parse(input, unused);
        const auto& marker = doc.elements.at("ATU_00000040").unassigned_track;
        require(marker && (authored ? marker->line == 2 : marker->chna_row == 4) && doc.axml == input &&
                    doc.chna.at(0).row == 4 && doc.chna.at(0).track_index == 3 &&
                    doc.chna.at(0).track_ref == "AT_00000000_00" &&
                    !doc.definitions->lookup(adm::parseAudioTrackUidId("ATU_00000040"))->getReference<adm::AudioTrackFormat>(),
                "unassigned UID retains its source, original row and physical index");
        if (authored) {
            auto assigned = unused;
            assigned.front().track_ref = "AT_00010001_01";
            require(rejects(input, XmlErrorKind::invalid, assigned).where.chna_row == 4,
                    "active CHNA conflicts with authored unassigned marker");
        }
    }
    std::reverse(rows.begin(), rows.end());
    auto reordered = parse(xml, rows);
    require(reordered.elements.at("AO_1001").references.back().id == r.back().id &&
                reordered.chna[1].track_index == 2,
            "CHNA reordering preserves target identity");
    std::reverse(rows.begin(), rows.end());
    auto e = rejects(afe("<audioTrackUID "
                         "UID='ATU_0000000a'><audioChannelFormatIDRef>AC_00010003</audioChannelFormatIDRef></"
                         "audioTrackUID>"),
                     XmlErrorKind::invalid, rows);
    require(e.where.chna_row == 4, "AC/AT conflict origin");
    rows[0].track_ref = "AT_0001ffff_01";
    e = rejects("", XmlErrorKind::invalid, rows);
    require(e.where.chna_row == 4 && !e.where.line, "unresolved synthetic origin");
}

void graph_limits() {
    auto edges = [](std::string id) { return "<audioObjectIDRef>" + id + "</audioObjectIDRef>"; };
    auto nodes = object(edges("AO_1002") + edges("AO_1003")) + object(edges("AO_1004"), "AO_1002") +
                 object(edges("AO_1004"), "AO_1003") + object({}, "AO_1004");
    auto d = parse(afe(nodes));
    require(d.elements.at("AO_1003").references.front().id == "AO_1004", "shared DAG");
    auto budget = limits;
    budget.max_graph_depth = 2;
    rejects(afe(nodes), XmlErrorKind::resource_limit, {}, budget);
    budget = limits;
    budget.max_expanded_paths = 9;
    rejects(afe(nodes), XmlErrorKind::resource_limit, {}, budget);
    rejects(afe(object(edges("AO_1002")) + object(edges("AO_1001"), "AO_1002")));
    auto pack = [](std::string id, std::string child) {
        return "<audioPackFormat audioPackFormatID='" + id +
               "' audioPackFormatName='p'><audioPackFormatIDRef>" + child +
               "</audioPackFormatIDRef></audioPackFormat>";
    };
    rejects(afe(pack("AP_00031001", "AP_00031002") + pack("AP_00031002", "AP_00031001")));
    budget = limits;
    budget.max_graph_depth = 2;
    rejects(afe(pack("AP_00041001", "AP_00040004")), XmlErrorKind::resource_limit, {}, budget);
    budget = limits;
    budget.max_depth = 2;
    rejects(afe(object("<gain>1</gain>")), XmlErrorKind::resource_limit, {}, budget);
    std::string layered;
    auto layer_id = [](unsigned index) {
        std::ostringstream out;
        out << "AO_" << std::hex << 0x1100 + index;
        return out.str();
    };
    for (unsigned layer = 0; layer < 18; ++layer) {
        const auto links =
            layer == 17 ? std::string{} : edges(layer_id(2 * layer + 2)) + edges(layer_id(2 * layer + 3));
        layered += object(links, layer_id(2 * layer)) + object(links, layer_id(2 * layer + 1));
    }
    rejects(afe(layered), XmlErrorKind::resource_limit);
    budget = limits;
    budget.max_nodes = 2;
    rejects(afe(object({}) + object({}, "AO_1002")), XmlErrorKind::resource_limit, {}, budget);
    budget = limits;
    budget.max_expanded_name_bytes = 50;
    rejects(afe(object({})), XmlErrorKind::resource_limit, {}, budget);
    budget = limits;
    budget.max_input_bytes = 40;
    rejects(afe(object({})), XmlErrorKind::resource_limit, {}, budget);
}
void origins() {
    auto run = [](int lines) {
        auto e = rejects(afe(std::string(lines, '\n') + "<audioObject audioObjectID='AO_1001'/>"));
        // The required name check is libadm's typed error, using the SAX arena.
        require(e.where.line == lines + 1 && e.where.column == 0, "typed source line");
    };
    auto a = std::async(std::launch::async, run, 17);
    run(38);
    a.get();
    XmlArena arena;
    auto* afe = arena.add(arena.dom, "audioFormatExtended", {});
    auto* ao = arena.add(*afe, "audioObject", {});
    arena.attribute(*ao, "audioObjectID", "AO_1001", {});
    arena.attribute(*ao, "audioObjectName", "test", {});
    auto* gain = arena.add(*ao, "gain", {});
    gain->value("1");
    auto* attr = arena.dom.allocate_attribute("gainUnit", "unknown");
    gain->append_attribute(attr);
    try {
        adm::xml::XmlParser::buildGraphFromRoot(afe, adm::getCommonDefinitions());
    } catch (const adm::xml::DomError& e) {
        require(e.item == gain && std::string(e.what()).find(":-1") != std::string::npos,
                "unmapped synthetic attribute");
        return;
    }
    throw std::runtime_error("expected synthetic diagnostic");
}
void capacity() {
    std::string xml;
    for (int i = 0; i < 16000; ++i) {
        std::ostringstream attrs;
        attrs << "audioBlockFormatID='AB_00031001_" << std::setfill('0') << std::setw(8) << std::hex << i + 1
              << "' rtime='00:00:00." << std::setw(5) << std::dec << i
              << "S48000' duration='00:00:00.00001S48000'";
        xml += block("", attrs.str());
    }
    auto d = parse(afe(channel(xml)));
    const auto& blocks = d.elements.at("AC_00031001").blocks;
    require(blocks.size() == 16000 && blocks.back().rtime->seconds == ExactSeconds(15999, 48000) &&
                d.definitions->lookup(adm::parseAudioChannelFormatId("AC_00031001"))
                        ->getElements<adm::AudioBlockFormatObjects>()
                        .size() == 16000,
            "dense channel");
    std::cout << "16000 blocks, " << d.axml.size() << " source bytes\n";
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--capacity") {
            capacity();
            return 0;
        }
        namespaces();
        versioned_controls();
        versioned_times();
        serial_times();
        timing_and_fields();
        block_projection();
        unreferenced_channel_scalars();
        occurrences_and_chna();
        graph_limits();
        origins();
        capacity();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
