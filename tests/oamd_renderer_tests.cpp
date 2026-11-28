// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd_renderer.hpp>
#include OOA_TEST_ETSI_HEADER

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>
#include <random>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Error = OamdRenderError;
using Role = SpeakerRole;
using Layout = OamdLayout;
constexpr OamdTargetScreen screen{{.20, 0, -.45}, .50, 1.10};
constexpr std::array presets{Layout::stereo,         Layout::surround_5_1,
                             Layout::surround_7_1,   Layout::surround_5_1_2_top_side,
                             Layout::surround_5_1_4, Layout::surround_7_1_2_top_side};
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x);                               \
    } while (false)

OamdFrame decode(std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    OamdDecoder decoder;
    auto result = decoder.decode({bytes, 0, bytes.size() * 8});
    CHECK(result.error == OamdError::none);
    return std::move(result.frame);
}

constexpr auto point = "010c5c001803c164a740804002500000";
constexpr auto centre_bed = "0011008628000c01e0b020b010708c0e1181c23038460708c0e1181c23038460708c014000";

struct Stream {
    JocSignalDecoder signal{ooa::etsi_ts103420::prot64};
    JocSceneBinding binding;
    void submit(const OamdFrame& native, std::int64_t start = 0, unsigned seq = 0, unsigned offset = 0,
                std::optional<unsigned> duration = {}) {
        JocBindingOrigin owner;
        owner.owner = {7, 48000, start, 1536, {}};
        owner.oamd_config.sample_offset = offset;
        owner.oamd_config.duration = duration;
        CHECK(binding.submit(owner, native) == JocBindingStatus::ok);
        SceneFrameData base;
        base.info = owner.owner;
        JocDecodedFrame joc;
        joc.channels = 5;
        joc.sequence_count = seq;
        joc.clip_gain = 1;
        unsigned rows{};
        bool lfe{};
        for (const auto& slot : native.program.slots) {
            const auto* bed = std::get_if<OamdBedSlot>(&slot);
            if (bed && bed->speaker == OamdSpeaker::lfe)
                lfe = true;
            else
                ++rows;
        }
        std::vector<Role> roles{Role::front_left, Role::front_right, Role::centre, Role::surround_left,
                                Role::surround_right};
        if (lfe) roles.push_back(Role::lfe);
        DirectSpeakers bed;
        for (std::size_t ch = 0; ch < roles.size(); ++ch) {
            const SignalId id{100 - ch};
            bed.signals.push_back(id);
            bed.layout.push_back({roles[ch], {}, 0});
            std::vector<float> data(1536);
            for (unsigned i = 0; i < data.size(); ++i)
                data[i] = static_cast<float>(.23 * std::sin((i + 17) * (ch + 1) * .053));
            base.planes.push_back({id, std::move(data)});
        }
        base.elements.push_back({ElementId{19}, std::move(bed)});
        std::ranges::reverse(base.planes);
        for (unsigned i = 0; i < rows; ++i) {
            auto& row = joc.objects.emplace_back();
            row.side_info_present = true;
            row.band_count = row.data_points = 1;
            row.quantization_steps = 96;
            row.coefficients.assign(5, 48);
            row.coefficients[i % 5] = 53;
        }
        const auto frame = SceneFrame::create(base);
        CHECK(frame);
        CHECK(signal.submit(joc, *frame.frame) == JocSignalStatus::ok);
    }
    std::shared_ptr<const JocBoundFrame> take(unsigned count) {
        const auto raw = signal.receive(count);
        CHECK(raw.status == JocSignalStatus::ok);
        auto r = binding.bind(raw.block);
        CHECK(r.status == JocBindingStatus::ok);
        return r.frame;
    }
};

std::unique_ptr<OamdRenderer> renderer(SpeakerLayout layout,
                                       OamdColdStart cold = OamdColdStart::silence_until_first_update) {
    auto setup = OamdRenderer::create({std::move(layout), 48000, 7, screen, cold});
    CHECK(setup.error == Error::none && setup.renderer);
    return std::move(setup.renderer);
}

void compare_planes(const JocBoundFrame& frame, SpeakerLayout canonical,
                    const std::vector<double>& expected) {
    auto target = canonical;
    std::ranges::reverse(target);
    const auto processor = renderer(target);
    const auto result = processor->process(frame);
    CHECK(result.error == Error::none && result.audio);
    const auto& audio = *result.audio;
    CHECK(audio.info.start_sample == -577 && audio.info.sample_count == 1536 && audio.info.epoch == 7);
    CHECK(audio.planes.size() == expected.size());
    const auto pcm = frame.audio.row(0);
    CHECK(*std::ranges::max_element(pcm) > .01 && *std::ranges::min_element(pcm) < -.01);
    for (std::size_t c = 0; c < expected.size(); ++c) {
        const auto ch = expected.size() - 1 - c;
        CHECK(audio.layout[c].role == canonical[ch].role && audio.planes[c].size() == pcm.size());
        for (unsigned i = 0; i < pcm.size(); ++i) {
            const double ramp = std::clamp((static_cast<int>(i) - 576) / 8., 0., 1.);
            CHECK(std::abs(audio.planes[c][i] - pcm[i] * ramp * expected[ch]) < 2e-7);
        }
    }
}

struct SpatialCase {
    const char* name;
    const char* hex;
    std::array<double, 8> gains;
};
// Self-authored OAMD payloads. Expected endpoints use EBU Python EAR's
// AllocentricPanner with S448 speaker targets and independent NumPy extent integration.
constexpr SpatialCase cases[] = {
    {"base",
     "010c5c001803c164a740804002500000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"center", "010c5c001803c16fbf00804002500000", {0, 0, 0, 0, 0.707106781, 0.707106781, 0, 0}},
    {"front", "010c5c001803c1680100804002500000", {0.688966919, 0, 0.724792787, 0, 0, 0, 0, 0}},
    {"width",
     "010c64001803c164a740d700004002500000",
     {0.419866103, 0.278923903, 0.284530121, 0, 0.590438718, 0.351992796, 0.345488023, 0.270328948}},
    {"height",
     "010c64001803c164a740c005c04002500000",
     {0.4140644, 0, 0.285886059, 0, 0.609999294, 0.262800745, 0.552862066, 0}},
    {"depth",
     "010c64001803c164a740c0b8004002500000",
     {0.617390735, 0, 0.349118136, 0, 0.530468121, 0.278083077, 0.371777599, 0}},
    {"extent",
     "010c64001803c164a740c79e404002500000",
     {0.473995893, 0.00256904289, 0.282185603, 0, 0.558195258, 0.17549537, 0.586542589, 0.0963317137}},
    {"div",
     "010c5c001803c164a740804002503300",
     {0.43909951, 0, 0.215388593, 0, 0.742674969, 0.172341095, 0.42286231, 0.0268193645}},
    {"div_extent",
     "010c64001803c164a740c79e404002503300",
     {0.43909951, 0, 0.215388593, 0, 0.742674969, 0.172341095, 0.42286231, 0.0268193645}},
    {"screen",
     "010c60001803c164a7409b004002500000",
     {0.380663136, 0, 0.364954248, 0, 0.703003122, 0.282555946, 0.384516216, 0}},
    {"screen_snap", "010c60001803c164a7409b404002500000", {0, 0, 0, 0, 1, 0, 0, 0}},
    {"snap_virtual", "010c5c001803c16ff700884002500000", {0, 0, 0, 0, 1, 0, 0, 0}},
    {"snap_extent_div", "010c64001803c164a740c79e504002503300", {0, 0, 0, 0, 1, 0, 0, 0}},
    {"noelev",
     "010c5c001803c164a740004002500000",
     {0.512887197, 0, 0.251583181, 0, 0.799518922, 0.185531992, 0, 0}},
    {"zone1", "010c5c001803c164a741804002500000", {0.820185259, 0, 0.402320077, 0, 0, 0, 0.406736643, 0}},
    {"zone2",
     "010c5c001803c164a742804002500000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"zone3",
     "010c5c001803c164a743804002500000",
     {0, 0, 0.521879483, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"zone4", "010c5c001803c164a744804002500000", {0.820185259, 0, 0.402320077, 0, 0, 0, 0.406736643, 0}},
    {"zone5", "010c5c001803c164a745804002500000", {0, 0, 0, 0, 0.889899382, 0.206505188, 0.406736643, 0}},
    {"gain",
     "010c60001803d285929d02004002500000",
     {0.234829158, 0, 0.115189201, 0, 0.366065591, 0.0849471809, 0.203851213, 0}},
    {"warp", "010c5c001803c164a740804022500000", {0, 0, 0, 0, 0.889899382, 0.206505188, 0.406736643, 0}},
    {"custom_trim",
     "010c5c001803c164a74080416020e1181c23038460708c0e1181c23038460708c0e118028000",
     {0.212266301, 0, 0.104121592, 0, 0.330893275, 0.0767852854, 0.18426478, 0}},
    {"no_trim",
     "010c5c001803c164a74080416020e1181c23038460708c0e1181c23038460708c0e119828000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"default_trim",
     "010c5c001803c164a740804000500000",
     {0.401714347, 0, 0.197050295, 0, 0.626216103, 0.145316287, 0.348721418, 0}},
    {"distance",
     "010c60001803c164a748c4004002500000",
     {0.627882714, 0, 0, 0, 0.544063469, 0, 0.556559286, 0}},
    {"priority",
     "010c5c001803c3e4a740804002500000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"inactive", "010c4c001803e04002500000", {0, 0, 0, 0, 0, 0, 0, 0}},
};
const std::vector<double> point_gains[] = {
    {0.974116148, 0.226048071},
    {0.512887197, 0, 0.251583181, 0, 0.799518922, 0.185531992},
    {0.512887197, 0, 0.251583181, 0, 0.799518922, 0.185531992, 0, 0},
    {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0},
    {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.400356989, 0, 0.0717563835, 0},
    {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0, 0, 0.406736643, 0},
};

void spatial() {
    for (const auto& entry : cases) {
        Stream stream;
        stream.submit(decode(entry.hex));
        auto frame = stream.take(1536);
        try {
            compare_planes(*frame, make_oamd_layout(Layout::surround_5_1_2_top_side),
                           {entry.gains.begin(), entry.gains.end()});
        } catch (const std::exception& ex) {
            throw std::runtime_error(std::string(entry.name) + " " + ex.what());
        }
    }
    Stream stream;
    stream.submit(decode(point));
    auto frame = stream.take(1536);
    for (std::size_t i = 0; i < presets.size(); ++i)
        compare_planes(*frame, make_oamd_layout(presets[i]), point_gains[i]);
    CHECK(OamdRenderer::create({make_layout(LayoutPreset::itu_2_5_0), 48000, 7}).error ==
          Error::invalid_layout);
    auto geometry = make_oamd_layout(Layout::surround_5_1_4);
    geometry.back().position->azimuth = -110;
    CHECK(OamdRenderer::create({geometry, 48000, 7}).error == Error::invalid_layout);
    CHECK(OamdRenderer::create({make_oamd_layout(Layout::stereo), 0, 7}).error == Error::invalid_sample_rate);
}

struct TimedGain {
    unsigned offset, duration;
    double db;
    bool active;
};
using Events = std::vector<TimedGain>;

OamdFrame events(const Events& values) {
    auto native = decode(centre_bed);
    auto& updates = std::get<OamdObjects>(native.elements[0].data).updates;
    const auto model = updates.front();
    updates.clear();
    for (const auto& e : values) {
        auto u = model;
        u.start_sample = e.offset;
        u.ramp_samples = e.duration;
        u.objects[0].active = e.active;
        u.objects[0].gain_db.value = e.db;
        updates.push_back(std::move(u));
    }
    return native;
}

// Scalar recurrence reads the bound row directly and runs once per media sample.
// It is independent of the renderer's packet splitting and libear's interpolation.
void timeline(std::int64_t origin, unsigned seed, OamdColdStart cold) {
    const Events sequence{{0, 127, 0, true},     {33, 63, -12, true},  {81, 7, 0, false},
                          {89, 0, -6, true},     {321, 1536, 0, true}, {1536, 2048, -3, true},
                          {2601, 512, 0, false}, {3500, 37, 0, true}};
    Stream stream;
    const auto target = make_oamd_layout(Layout::surround_5_1);
    const auto processor = renderer(target, cold);
    std::mt19937 random(seed);
    double applied{}, step{}, target_gain{};
    unsigned remaining{};
    std::size_t event{};
    std::int64_t next = origin - 577;
    std::optional<RenderedAudio> held;
    bool tested_retry{};
    auto consume = [&](unsigned count) {
        while (count) {
            unsigned chunk = seed ? 1 + random() % 149 : count;
            if (seed == 2 && event < sequence.size() && origin + sequence[event].offset > next)
                chunk = static_cast<unsigned>(
                    std::min<std::int64_t>(chunk, origin + sequence[event].offset - next));
            auto frame = stream.take(std::min(count, chunk));
            if (!tested_retry && frame->updates.size() && event > 0) {
                auto malformed = *frame;
                auto src = std::make_shared<JocBindingMetadata>(*malformed.updates.back().source);
                auto& u = malformed.updates.back();
                std::get<OamdObjects>(src->native.elements[u.element_index].data)
                    .updates[u.update_index]
                    .objects[0]
                    .gain_db.value = 9000;
                std::get<OamdObjects>(src->native.elements[u.element_index].data)
                    .updates[u.update_index]
                    .objects[0]
                    .active = true;
                u.source = std::move(src);
                const auto bad = processor->process(malformed);
                CHECK(bad.error == Error::numeric_overflow && !bad.audio && bad.diagnostic->slot_index == 0);
                tested_retry = true;
            }
            auto r = processor->process(*frame);
            CHECK(r.error == Error::none && r.audio);
            const auto& audio = *r.audio;
            CHECK(audio.info.start_sample == next &&
                  audio.info.sample_count == frame->audio.info().sample_count);
            const auto pcm = frame->audio.row(0);
            for (std::size_t n = 0; n < pcm.size(); ++n, ++next) {
                if (event < sequence.size() && next - origin == sequence[event].offset) {
                    const auto& e = sequence[event];
                    target_gain = e.active ? std::pow(10., e.db / 20) : 0;
                    remaining = e.duration + 1;
                    if (event == 0 && cold == OamdColdStart::first_target) remaining = 1;
                    step = (target_gain - applied) / remaining;
                    ++event;
                }
                if (remaining) {
                    applied += step;
                    if (!--remaining) applied = target_gain;
                }
                for (std::size_t ch = 0; ch < target.size(); ++ch) {
                    const double expected = target[ch].role == Role::centre ? pcm[n] * applied : 0;
                    CHECK(std::abs(audio.planes[ch][n] - expected) < 2e-7);
                }
            }
            count -= audio.info.sample_count;
            if (!held && next > origin + 600) held = std::move(r.audio);
        }
    };
    for (unsigned i = 0; i < 2; ++i) {
        Events part;
        for (auto e : sequence)
            if (e.offset >= i * 1536 && (i || e.offset < 1536)) {
                e.offset -= i * 1536;
                part.push_back(e);
            }
        stream.submit(events(part), origin + i * 1536, i);
        consume(1536);
    }
    stream.binding.finish();
    stream.signal.finish();
    consume(1152);
    CHECK(event == sequence.size() && tested_retry && held && next == origin + 3647);
    const auto saved = held->planes;
    stream.signal.reset();
    stream.binding.reset();
    processor->drain();
    CHECK(processor->process({}).error == Error::drained);
    processor->reset(8);
    CHECK(processor->process({}).error == Error::epoch_mismatch);
    CHECK(saved == held->planes);
}

void cold_slice_and_continuity() {
    Stream stream;
    stream.submit(events({{0, 256, 0, true}, {32, 255, -6, true}}));
    auto prefix = stream.take(577 + 65);
    auto later = stream.take(128);
    CHECK(later->previous && later->current && later->updates.empty());
    const double last_target = std::pow(10., -.3);
    for (auto policy : {OamdColdStart::silence_until_first_update, OamdColdStart::first_target}) {
        auto target = make_oamd_layout(Layout::surround_5_1);
        auto r = renderer(target, policy);
        auto result = r->process(*later);
        CHECK(result.audio);
        for (unsigned n = 0; n < 128; ++n) {
            double gain = policy == OamdColdStart::first_target ? last_target : last_target * (34 + n) / 256;
            CHECK(std::abs(result.audio->planes[2][n] - gain * later->audio.row(0)[n]) < 1e-7);
        }
        CHECK(r->process(*prefix).error == Error::discontinuity);
        r->reset(7);
        CHECK(r->process(*prefix).audio);
        auto invalid = *later;
        auto owner = std::make_shared<JocBindingMetadata>(*invalid.audio_owner);
        owner->native.program.slots[0] = OamdDynamicSlot{0};
        invalid.audio_owner = std::move(owner);
        CHECK(r->process(invalid).error == Error::topology_change);
        CHECK(r->process(*later).audio);
        r->reset(6);
        CHECK(r->process(*later).error == Error::epoch_mismatch);
        CHECK(OamdRenderer::create({target, 44100, 7}).renderer->process(*later).error ==
              Error::sample_rate_mismatch);
    }
}

void tool_diagnostics() {
    const auto check = [](const OamdFrame& native, Error expected,
                          std::optional<OamdTargetScreen> calibration = screen) {
        Stream stream;
        stream.submit(native);
        auto frame = stream.take(1536);
        auto setup = OamdRenderer::create({make_oamd_layout(Layout::stereo), 48000, 7, calibration});
        auto r = setup.renderer->process(*frame);
        CHECK(r.error == expected && !r.audio && r.diagnostic->source == frame->audio_owner);
        CHECK(r.diagnostic->source->native.payload == native.payload);
        return *r.diagnostic;
    };
    auto native = decode(point);
    auto& obj = std::get<OamdObjects>(native.elements[0].data).updates[0].objects[0];
    obj.zones = {OamdOrigin::reserved, {}};
    auto diagnostic = check(native, Error::reserved_metadata);
    CHECK(diagnostic.slot_index == 0 && diagnostic.property_origin == OamdOrigin::reserved);
    obj.zones.origin = OamdOrigin::missing_predecessor;
    CHECK(check(native, Error::missing_metadata).property_origin == OamdOrigin::missing_predecessor);
    check(decode("010c60001803c164a7409b004002500000"), Error::missing_screen, {});
    check(decode("010c5c001803c164a745804002500000"), Error::empty_zone);
    check(decode("010c5c001803c164a74080431023e1187d9f08c3ecf8461f67c230fb3e1187d9f08c3ecf8461f67c230fb3e1187"
                 "d828000"),
          Error::unsupported_balance);
    native = decode(centre_bed);
    native.program.distribute_bed_channels = true;
    check(native, Error::unsupported_bed_distribution);
    native = decode(point);
    native.elements.emplace_back().id = 13;
    CHECK(check(native, Error::unsupported_element).element_index == 3);
    native = decode(point);
    auto& trim = std::get<OamdTrim>(native.elements[1].data);
    trim.warp_mode = 2;
    check(native, Error::reserved_metadata);
    native = decode(point);
    native.program.slots[0] = OamdIsfSlot{0, OamdRing::middle, 1};
    check(native, Error::unsupported_isf);
    native = decode(point);
    std::erase_if(native.elements, [](const auto& el) { return el.id == 1; });
    check(native, Error::ambiguous_frame_controls);
    native.elements.clear();
    check(native, Error::missing_metadata);
}

void overlapping_controls() {
    Stream stream;
    stream.submit(decode(point));
    const auto frame = stream.take(1536);
    const auto& event = frame->updates.front();
    auto other = std::make_shared<JocBindingMetadata>(*frame->audio_owner);
    other->applies_at = event.start_sample - 1;
    other->coverage_end = event.start_sample + 1;
    auto competing = *frame;
    competing.payloads.push_back(other);
    auto r = renderer(make_oamd_layout(Layout::surround_5_1));
    CHECK(r->process(competing).audio); // Identical effective controls agree.
    r->reset(7);
    std::get<OamdTrim>(other->native.elements[1].data).mode = OamdTrimMode::defaults;
    const auto rejected = r->process(competing);
    CHECK(rejected.error == Error::ambiguous_frame_controls && rejected.diagnostic->source == other);
    other->coverage_end = event.start_sample; // Half-open carrier interval.
    CHECK(r->process(competing).audio);
    r->reset(7);
    competing.payloads.pop_back();
    other->coverage_end.reset();
    competing.prior_unknown_coverage = other;
    CHECK(r->process(competing).error == Error::ambiguous_frame_controls);
    CHECK(r->process(*frame).audio);
}

// Three delayed carriers have unknown duration. Source B begins at 3072,
// then activates its default-trim update at 3104. A disables trim at 1536.
void unknown_coverage_splits() {
    const auto delayed = decode("010c5c003803c164a740804000500000");
    CHECK(std::get<OamdObjects>(delayed.elements[0].data).updates[0].start_sample == 32);
    const auto render = [&](const std::vector<unsigned>& cuts, std::optional<unsigned> first_duration) {
        Stream stream;
        auto r = renderer(make_oamd_layout(Layout::surround_5_1));
        std::vector<std::vector<float>> planes(6);
        for (unsigned owner = 0; owner < 3; ++owner) {
            stream.submit(owner == 1 ? delayed : decode(point), owner * 1536, owner, 1536,
                          owner == 0 ? first_duration : std::nullopt);
            for (const unsigned chunk : owner == 2 ? cuts : std::vector<unsigned>{1536}) {
                const auto frame = stream.take(chunk);
                const auto out = r->process(*frame);
                if (first_duration && owner == 2 && !frame->updates.empty()) {
                    CHECK(out.error == Error::ambiguous_frame_controls &&
                          out.diagnostic->source->applies_at == 1536);
                    return planes;
                }
                CHECK(out.error == Error::none && out.audio);
                for (unsigned ch = 0; ch < planes.size(); ++ch)
                    planes[ch].insert(planes[ch].end(), out.audio->planes[ch].begin(),
                                      out.audio->planes[ch].end());
            }
        }
        CHECK(!first_duration && planes[0].size() == 4608);
        return planes;
    };
    auto entire = render({1536}, {});
    CHECK(*std::ranges::max_element(entire[0]) > .001);
    for (const std::vector<unsigned>& cuts :
         std::vector<std::vector<unsigned>>{{600, 600, 336}, {577, 959}, {609, 927}, {577, 32, 927}}) {
        CHECK(render(cuts, {}) == entire);
        // A separately transmitted end still covers B's update.
        render(cuts, 3072);
    }
}

void anchor_control_overlaps() {
    constexpr auto bed_default = "0011008628000c01e0b02000280000";
    constexpr auto bed_disabled = "0011008628000c01e0b02001280000";
    // Centre bed + one dynamic at (9/62,19/62,4/15). The per-slot override
    // disables trim for the dynamic only, leaving the centre on global default.
    constexpr auto mixed_default = "02510080319000600f058164a740800100014000";
    constexpr auto mixed_disabled = "02510080319000600f058164a740800100094000";
    constexpr auto mixed_override = "02510080319000600f058164a74080010805014000";
    constexpr auto mixed_warp = "02510080319000600f058164a740800100894000";
    const auto render = [](const char* a, const char* b, Error expected, bool compare_bed = false) {
        Stream stream;
        auto r = renderer(make_oamd_layout(Layout::surround_5_1));
        for (unsigned i = 0; i < 2; ++i) {
            stream.submit(decode(i ? b : a), i * 1536, i, 0,
                          i ? std::nullopt : std::optional<unsigned>{3072});
            const auto frame = stream.take(1536);
            const auto out = r->process(*frame);
            CHECK(out.error == (i ? expected : Error::none));
            if (i && out.audio) {
                if (compare_bed) {
                    for (unsigned ch = 0; ch < 6; ++ch)
                        for (unsigned n = 0; n < 1536; ++n)
                            CHECK(out.audio->planes[ch][n] == (ch == 2 ? frame->audio.row(0)[n] : 0));
                }
                return out.audio->planes;
            }
            if (i) CHECK(out.diagnostic && out.diagnostic->source && !out.audio);
        }
        return std::vector<std::vector<float>>{};
    };
    render(bed_default, bed_disabled, Error::none, true);
    auto baseline = render(mixed_disabled, mixed_disabled, Error::none);
    CHECK(render(mixed_override, mixed_disabled, Error::none) == baseline);
    render(mixed_default, mixed_disabled, Error::ambiguous_frame_controls);
    render(mixed_disabled, mixed_warp, Error::unsupported_warp);
}

void routing() {
    // One actual LFE followed by two independent JOC rows. Turn the rows into
    // a centre and top-side bed pair; each retains its own signed excitation.
    auto native = decode("05847000051d25290b00810b70580400");
    native.program.slots[1] = OamdBedSlot{0, OamdSpeaker::centre};
    native.program.slots[2] = OamdBedSlot{0, OamdSpeaker::top_side_left};
    auto& update = std::get<OamdObjects>(native.elements[0].data).updates[0];
    update.start_sample = update.ramp_samples = 0;
    for (auto& state : update.objects) state.gain_db.value = 0;
    Stream stream;
    stream.submit(native);
    auto frame = stream.take(1536);
    for (auto preset : presets) {
        auto layout = make_oamd_layout(preset);
        std::ranges::rotate(layout, layout.begin() + 1);
        auto r = renderer(layout)->process(*frame);
        CHECK(r.audio);
        for (unsigned n = 577; n < 1536; ++n) {
            const auto centre = frame->audio.row(0)[n], top = frame->audio.row(1)[n];
            for (std::size_t ch = 0; ch < layout.size(); ++ch) {
                const auto role = layout[ch].role;
                double expected{};
                constexpr double m = std::numbers::sqrt2 / 2;
                if (role == Role::lfe) expected = frame->audio.lfe()[n];
                if (role == Role::centre) expected = centre;
                if (preset == Layout::stereo)
                    expected = centre * m + (role == Role::front_left ? top * .5 : 0);
                if (role == Role::top_side_left) expected = top;
                if (preset == Layout::surround_5_1 && role == Role::surround_left) expected = top * m;
                if (preset == Layout::surround_7_1 && role == Role::side_left) expected = top * m;
                if (preset == Layout::surround_5_1_4 &&
                    (role == Role::top_front_left || role == Role::top_rear_left))
                    expected = top * m;
                CHECK(std::abs(r.audio->planes[ch][n] - expected) < 1e-7);
            }
        }
    }
}
} // namespace

int main() {
    try {
        spatial();
        routing();
        overlapping_controls();
        unknown_coverage_splits();
        anchor_control_overlaps();
        tool_diagnostics();
        cold_slice_and_continuity();
        for (auto start : {std::int64_t{-3031}, std::numeric_limits<std::int64_t>::max() - 7000})
            for (unsigned seed : {0, 1, 2})
                for (auto cold : {OamdColdStart::silence_until_first_update, OamdColdStart::first_target})
                    timeline(start, seed, cold);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
