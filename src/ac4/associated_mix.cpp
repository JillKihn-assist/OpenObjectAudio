// SPDX-License-Identifier: Apache-2.0
#include "associated_mix.hpp"
#include "pcm.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace ooa::ac4 {
namespace {
enum class Label : unsigned char { L, R, C, Ls, Rs, LFE, Lb, Rb, Lw, Rw, Tfl, Tfr };

// Output order of AsfDecoder for Part 2 table 56 ch_mode 0–10.
std::vector<Label> labels(unsigned mode) {
    using enum Label;
    switch (mode) {
    case 0: return {C};
    case 1: return {L, R};
    case 2: return {L, R, C};
    case 3: return {L, R, C, Ls, Rs};
    case 4: return {L, R, C, Ls, Rs, LFE};
    case 5: return {L, R, C, Ls, Rs, Lb, Rb};
    case 6: return {L, R, C, Ls, Rs, Lb, Rb, LFE};
    case 7: return {L, R, C, Ls, Rs, Lw, Rw};
    case 8: return {L, R, C, Ls, Rs, Lw, Rw, LFE};
    case 9: return {L, R, C, Ls, Rs, Tfl, Tfr};
    case 10: return {L, R, C, Ls, Rs, Tfl, Tfr, LFE};
    default: return {};
    }
}

double linear(double db) { return std::pow(10.0, db / 20.0); }

struct Roles {
    unsigned main{}, associated{};
    std::string_view error{};
};

// Part 2 tables 53 and 54.
Roles roles(const AsfDecoder::Input& input) {
    const auto& program = input.program();
    if (program.version != 1 || !program.config || program.groups.size() != 2)
        return {.error = "unsupported AC-4 presentation (requires main and associated substream groups)"};
    if (*program.config == 2) return {0, 1};
    if (*program.config != 5)
        return {.error = "unsupported AC-4 presentation configuration for main and associated mixing"};
    int kinds[2];
    for (unsigned k = 0; k < 2; ++k) {
        const auto classifier = input.info.groups[program.groups[k]].content_classifier;
        if (!classifier) return {.error = "unsupported AC-4 substream group without content classifier"};
        kinds[k] = *classifier == 4 ? 2 : (*classifier == 2 || *classifier == 3 || *classifier == 5) ? 1 : 0;
    }
    if (kinds[0] == 0 && kinds[1] == 1) return {0, 1};
    if (kinds[0] == 1 && kinds[1] == 0) return {1, 0};
    return {.error = "unsupported AC-4 substream group roles for main and associated mixing"};
}
} // namespace

std::vector<AssociatedMix::Speaker> AssociatedMix::horizontal(unsigned channel_mode) {
    // Clockwise from the front as pan_associated (Part 1 §4.3.12.4.9),
    // with L and R at 330° and 30° as in the stereo mapping of §5.10.2.3.
    // The other angles follow the informative table A.30: side surrounds
    // at 90° beside a back pair, otherwise 110°.
    const auto order = labels(channel_mode);
    const bool back = std::find(order.begin(), order.end(), Label::Lb) != order.end();
    std::vector<Speaker> out;
    for (unsigned ch = 0; ch < order.size(); ++ch) {
        using enum Label;
        double degrees;
        switch (order[ch]) {
        case C: degrees = 0; break;
        case R: degrees = 30; break;
        case L: degrees = 330; break;
        case Rw: degrees = 60; break;
        case Lw: degrees = 300; break;
        case Rs: degrees = back ? 90 : 110; break;
        case Ls: degrees = back ? 270 : 250; break;
        case Rb: degrees = 135; break;
        case Lb: degrees = 225; break;
        default: continue;
        }
        out.push_back({ch, degrees});
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.degrees < b.degrees; });
    return out;
}

std::vector<double> AssociatedMix::pan(unsigned channel_mode, double degrees) {
    std::vector<double> gains(labels(channel_mode).size());
    if (channel_mode == 0) { // A mono output ignores the pan value.
        gains[0] = 1;
        return gains;
    }
    auto alpha = degrees;
    if (channel_mode == 1) {
        if (alpha <= 30 || alpha >= 330) {
        } else if (alpha <= 150) alpha = 30;
        else if (alpha <= 180) alpha = 180 - alpha;
        else if (alpha < 210) alpha = 540 - alpha;
        else alpha = 330;
    }
    const auto speakers = horizontal(channel_mode);
    // Adjacent speakers A and B with alpha_A <= alpha < alpha_B, wrapping
    // through 360° (step 2). Then r = (alpha - alpha_A) / (alpha_B - alpha_A).
    std::size_t a = speakers.size() - 1;
    for (std::size_t i = 0; i < speakers.size(); ++i)
        if (speakers[i].degrees <= alpha) a = i;
    const std::size_t b = (a + 1) % speakers.size();
    double from = speakers[a].degrees, to = speakers[b].degrees;
    if (alpha < from) from -= 360;
    if (to <= from) to += 360;
    const double r = (alpha - from) / (to - from);
    gains[speakers[a].channel] += std::cos(r * std::numbers::pi / 2);
    gains[speakers[b].channel] += std::sin(r * std::numbers::pi / 2);
    return gains;
}

void AssociatedMix::set_associated_gain_db(double db) noexcept {
    associated_gain_ = std::isnan(db) || db >= 0 ? 1.0 : linear(db);
}

AssociatedMix::Result AssociatedMix::decode(const AsfDecoder::Input& input, bool multichannel, bool seven_channel) {
    const auto role = roles(input);
    if (!role.error.empty()) return {role.error};
    const auto& program = input.program();
    if (program.rate_fraction != 1) return {"unsupported fragmented AC-4 main and associated mix"};
    const auto& main = input.info.groups[program.groups[role.main]];
    const auto& associated = input.info.groups[program.groups[role.associated]];
    for (const auto* group : {&main, &associated}) {
        if (group->audio.size() != 1 || !group->audio.front().substream_index ||
            group->audio.front().hsf_substream)
            return {"unsupported AC-4 group (requires one local audio substream)"};
        if (!group->audio.front().channel_mode) return {"unsupported AC-4 object substream for channel output"};
    }
    const auto& m = main.audio.front();
    const auto& a = associated.audio.front();
    if (m.sample_rate != a.sample_rate)
        return {"unsupported AC-4 sampling frequency difference between main and associated audio"};
    const auto main_mode = *m.channel_mode, associated_mode = *a.channel_mode;
    // §§5.10.2.1–3: a mono associated signal is panned. Otherwise every
    // associated channel embeds into the main layout, which therefore
    // equals pres_ch_mode.
    const auto out = labels(main_mode), in = labels(associated_mode);
    // Table 55 counts every contributing track except mono_data(1) LFE.
    constexpr int track_limits[]{2, 6, 9, 11};
    const auto fullband = [](const auto& order) {
        return std::ranges::count_if(order, [](Label label) { return label != Label::LFE; });
    };
    if (const auto level = *program.md_compat; level < std::size(track_limits) &&
        fullband(out) + fullband(in) > track_limits[level])
        return {"AC-4 main and associated tracks exceed md_compat level"};
    std::vector<unsigned> map;
    if (associated_mode != 0) {
        for (const auto label : in) {
            const auto it = std::find(out.begin(), out.end(), label);
            if (it == out.end()) return {"unsupported AC-4 associated channels outside the main layout"};
            map.push_back(static_cast<unsigned>(it - out.begin()));
        }
    }
    main_.select_group(role.main, role.main);
    associated_.select_group(role.associated, role.main);
    auto first = main_.decode(input, multichannel, seven_channel);
    if (!first.error.empty()) return {first.error};
    auto second = associated_.decode(input, multichannel, seven_channel);
    if (!second.error.empty()) return {second.error};
    // Both decoders fixed their layouts on the first frame and refuse changes.
    main_mode_ = main_mode;
    map_ = std::move(map);
    classifier_ = associated.content_classifier;
    // b_associate_is_mono describes the associated substream.
    if (first.input.associated && first.input.associated->pan_degrees.has_value() != (associated_mode == 0))
        return {"conflicting AC-4 associated mono flag"};

    Result result{.input = first.input, .main_group = role.main, .associated_group = role.associated};
    result.input.dialogue = first.input.dialogue || second.input.dialogue;
    result.input.emdf_payloads += second.input.emdf_payloads;
    pending_.push_back(gains(first.input, role.main, role.associated));
    const auto frames = main_.channels() ? first.pcm.size() / main_.channels() : 0;
    const auto other = associated_.channels() ? second.pcm.size() / associated_.channels() : 0;
    if (frames != other) return {"AC-4 main and associated outputs out of step"};
    if (frames) {
        result.pcm = mix(pending_.front(), first.pcm, second.pcm);
        pending_.pop_front();
    }
    return result;
}

std::vector<float> AssociatedMix::finish() {
    const auto first = main_.finish();
    const auto second = associated_.finish();
    if (first.empty() && second.empty()) return {};
    if (pending_.empty() || first.size() / main_.channels() != second.size() / associated_.channels())
        throw std::runtime_error("AC-4 main and associated tails out of step");
    auto pcm = mix(pending_.front(), first, second);
    pending_.pop_front();
    return pcm;
}

AssociatedMix::Gains AssociatedMix::gains(const InputMetadata& input, unsigned main_position,
                                          unsigned associated_position) const {
    const auto out = labels(main_mode_);
    const auto channels = out.size();
    const auto inputs = map_.empty() ? std::size_t{1} : map_.size();
    Gains g{std::vector<double>(channels), std::vector<double>(channels * inputs)};
    // §4.8.4 substream group gains, 0 dB unless signalled.
    double main_group = 1, associated_group = 1;
    if (input.group_gains_db.size() > std::max(main_position, associated_position)) {
        main_group = linear(input.group_gains_db[main_position]);
        associated_group = linear(input.group_gains_db[associated_position]);
    }
    if (mode_ != Mode::associated) {
        const auto scaling = mode_ == Mode::combined ? input.associated : std::nullopt;
        for (std::size_t ch = 0; ch < channels; ++ch) {
            double db = 0;
            if (scaling) {
                db = scaling->scale_main_db;
                if (out[ch] == Label::C) db += scaling->scale_main_centre_db;
                if (out[ch] == Label::L || out[ch] == Label::R) db += scaling->scale_main_front_db;
            }
            g.main[ch] = main_group * linear(db);
        }
    }
    if (mode_ != Mode::main) {
        const auto factor = associated_group * associated_gain_;
        if (map_.empty()) {
            const auto& a = input.associated;
            const auto degrees = a && a->pan_degrees ? *a->pan_degrees : 0.0;
            const auto panning = pan(main_mode_, degrees);
            for (std::size_t ch = 0; ch < channels; ++ch) g.associated[ch] = panning[ch] * factor;
        } else {
            for (std::size_t k = 0; k < map_.size(); ++k) g.associated[map_[k] * inputs + k] = factor;
        }
    }
    return g;
}

std::vector<float> AssociatedMix::mix(const Gains& gains, const std::vector<float>& main,
                                      const std::vector<float>& associated) const {
    const auto channels = gains.main.size();
    const auto inputs = gains.associated.size() / channels;
    const auto frames = main.size() / channels;
    std::vector<float> out(main.size());
    for (std::size_t i = 0; i < frames; ++i) {
        for (std::size_t ch = 0; ch < channels; ++ch) {
            double sum = gains.main[ch] * main[i * channels + ch];
            for (std::size_t k = 0; k < inputs; ++k)
                sum += gains.associated[ch * inputs + k] * associated[i * inputs + k];
            out[i * channels + ch] = pcm_sample(sum, PcmOverflow::filter);
        }
    }
    return out;
}

} // namespace ooa::ac4
