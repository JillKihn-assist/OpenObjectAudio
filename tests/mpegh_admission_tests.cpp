// SPDX-License-Identifier: Apache-2.0
// Admission evidence for the mpegh_mhm1_rendered_v1 profile (docs/formats/mpegh.md):
// what the unmodified mpeghdec r4.0.1 delivers through the private adapter.
//
//   ooa_mpegh_admission_tests interface
//       Without any material: the layout table against mpeghdec's own refusals,
//       the adapter's MHAS configuration reader on self-written packets, and
//       the decoder, UI manager and MP4 reader on malformed input.
//   ooa_mpegh_admission_tests material <dir>
//       With the pinned Fraunhofer test content of
//       tests/corpus/mpegh-test-content.json: target layouts, timing, channel
//       identity, interactivity, loudness, random access and damaged input.
//       Exits 77 (skipped) when <dir> is unset or lacks a file. Decoded audio
//       stays in memory: the material's licence permits no derivatives.
#include "rendered_decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ooa::mpegh;

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

using Bytes = std::vector<std::uint8_t>;

// ---------------------------------------------------------------------------
// Without material.

class BitWriter {
public:
    void put(std::uint64_t value, unsigned bits) {
        for (unsigned i = bits; i-- > 0;) {
            if (count_ % 8 == 0) bytes_.push_back(0);
            if ((value >> i) & 1u) bytes_.back() |= static_cast<std::uint8_t>(0x80u >> (count_ % 8));
            ++count_;
        }
    }
    // escapedValue() of ISO/IEC 23008-3, written in its shortest form.
    void escaped(std::uint64_t value, unsigned first, unsigned second, unsigned third) {
        const std::uint64_t max1 = (1ull << first) - 1, max2 = (1ull << second) - 1;
        if (value < max1) return put(value, first);
        put(max1, first);
        if (value - max1 < max2) return put(value - max1, second);
        put(max2, second);
        put(value - max1 - max2, third);
    }
    Bytes take() { return std::move(bytes_); }

private:
    Bytes bytes_;
    std::size_t count_{};
};

Bytes mhas_packet(std::uint64_t type, std::uint64_t label, const Bytes& payload) {
    BitWriter w;
    w.escaped(type, 3, 8, 8);
    w.escaped(label, 2, 8, 32);
    w.escaped(payload.size(), 11, 24, 24);
    Bytes out = w.take();
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// The leading mpegh3daConfig fields the adapter reads, then filler bytes.
Bytes config_payload(std::uint8_t profile, unsigned rate_index, std::optional<std::uint32_t> rate,
                     unsigned layout_type, unsigned layout) {
    BitWriter w;
    w.put(profile, 8);
    w.put(rate_index, 5);
    if (rate_index == 0x1f) w.put(*rate, 24);
    w.put(0, 5); // coreSbrFrameLengthIndex, cfg_reserved, receiverDelayCompensation
    w.put(layout_type, 2);
    if (layout_type == 0) w.put(layout, 6);
    w.put(0, 32);
    return w.take();
}

void interface_layouts() {
    std::map<std::int32_t, std::size_t> expected{{2, 2}, {6, 6}, {190, 8}, {16, 10}, {144, 10}, {19, 12}, {300, 16}};
    CHECK(profile_layouts().size() == expected.size());
    for (const auto index : profile_layouts()) {
        const auto layout = target_layout(index);
        CHECK(layout && expected.at(index) == layout->channels.size());
        const auto speakers_out = speakers(*layout);
        CHECK(speakers_out.size() == layout->channels.size());
        CHECK(ooa::validate_layout(speakers_out));
        CHECK(RenderedDecoder::create(index) != nullptr);
    }
    // Indices mpeghdec refuses when the decoder opens; the adapter has no row for them either.
    for (const std::int32_t index : {-1, 0, 8, 21, 99, 352, 423, 1000}) {
        CHECK(RenderedDecoder::create(index) == nullptr);
        CHECK(!target_layout(index));
    }
    // Accepted by mpeghdec, but outside the profile: no OOA mapping.
    for (const std::int32_t index : {1, 13, 14, 12, 20}) {
        CHECK(RenderedDecoder::create(index) != nullptr);
        CHECK(!target_layout(index));
    }
    std::cout << "layouts: 7 profile indices open, 8 invalid refused, 5 decodable indices without OOA mapping\n";
}

void interface_stream_config() {
    const Bytes sync = mhas_packet(6, 0, {0xa5});
    const Bytes frame = mhas_packet(2, 1, Bytes(40, 0x5a));
    Bytes unit = sync;
    const Bytes config = mhas_packet(1, 7, config_payload(0x11, 3, std::nullopt, 0, 6));
    unit.insert(unit.end(), config.begin(), config.end());
    unit.insert(unit.end(), frame.begin(), frame.end());
    const auto parsed = read_stream_config(unit);
    CHECK(parsed && parsed->profile_level == 0x11 && parsed->sample_rate == 48000 && parsed->label == 7);
    CHECK(parsed->reference_layout == std::optional<std::uint8_t>{6});

    // Explicit 24-bit sampling rate, a label in the escaped range, a non-CICP layout type.
    const Bytes explicit_rate = mhas_packet(1, 300, config_payload(0x13, 0x1f, 37800, 1, 0));
    const auto rate = read_stream_config(explicit_rate);
    CHECK(rate && rate->sample_rate == 37800 && rate->label == 300 && !rate->reference_layout);

    // Every truncation of the unit inside or before the configuration packet fails cleanly.
    const std::size_t config_end = sync.size() + config.size();
    for (std::size_t length = 0; length < config_end; ++length)
        CHECK(!read_stream_config(std::span(unit).first(length)));
    CHECK(!read_stream_config(frame));
    // A packet length beyond the unit.
    Bytes overlong = mhas_packet(2, 1, Bytes(10, 0));
    overlong.resize(overlong.size() - 1);
    CHECK(!read_stream_config(overlong));
    std::cout << "MHAS configuration reader: 2 packets read, " << config_end << " truncations refused\n";
}

void interface_damaged_input() {
    auto decoder = RenderedDecoder::create(6);
    CHECK(decoder->push({}, 0, 48000) == Status::invalid_argument);
    const Bytes one{0x00};
    CHECK(decoder->push(one, 0, 0) == Status::invalid_argument);
    CHECK(decoder->set_mha_config({}) == Status::invalid_argument);
    // MHAS frames before any configuration, all-zero units and pseudo-random
    // bytes: mpeghdec never delivers a frame and the adapter never reads
    // beyond its buffers.
    std::uint32_t state = 12345;
    std::map<std::string, int> statuses;
    for (int unit = 0; unit < 64; ++unit) {
        Bytes bytes(1 + unit * 37 % 900);
        if (unit % 3 == 0) {
            bytes = mhas_packet(2, 1, Bytes(200, static_cast<std::uint8_t>(unit)));
        } else if (unit % 3 == 1) {
            std::ranges::fill(bytes, 0);
        } else {
            for (auto& b : bytes) b = static_cast<std::uint8_t>((state = state * 1664525u + 1013904223u) >> 24);
        }
        ++statuses[std::string(to_string(decoder->push(bytes, static_cast<std::uint64_t>(unit) * 1024, 48000)))];
        RenderedFrame frame;
        CHECK(decoder->receive(frame) != Status::ok);
    }
    CHECK(decoder->finish() != Status::invalid_argument);
    RenderedFrame frame;
    CHECK(decoder->receive(frame) != Status::ok);
    CHECK(decoder->reset() == Status::ok);

    auto ui = UiManager::create();
    CHECK(ui->feed({}) == UiStatus::invalid);
    Bytes unit(300, 0xff);
    const auto fed = ui->feed(unit);
    CHECK(fed != UiStatus::ok);
    CHECK(ui->apply("<ActionEvent") != UiStatus::ok);
    Bytes other(10, 0);
    CHECK(ui->update(other) == UiStatus::invalid);

    for (const Bytes& file : {Bytes{}, Bytes(8, 0), Bytes{0, 0, 0, 8, 'f', 't', 'y', 'p'}, Bytes(4096, 0xab)})
        CHECK(read_mpegh_mp4(file).status != Mp4Status::ok);
    std::cout << "damaged input: decoder statuses";
    for (const auto& [name, count] : statuses) std::cout << ' ' << name << '=' << count;
    std::cout << ", no frame delivered\n";
}

// ---------------------------------------------------------------------------
// With material.

constexpr std::string_view tri_name = "TRI_Fileset_17_514H_D1_D2_D3_O1_24bit2160p50.audio.mp4";
constexpr std::string_view config_change_name = "mpegh_config_change_cicp_2_14_6_baseline_32kbps";
const std::string tri_uuid = "uuid=\"CA790000-0000-0000-0000-0000B0690264\" version=\"11.1\"";

std::string cicp_name(int index, bool fragmented = false) {
    char name[64];
    std::snprintf(name, sizeof name, "mpegh_cicp_%02d_baseline_32kbps%s.mp4", index, fragmented ? "_fragmented" : "");
    return name;
}

std::vector<std::string> material_files() {
    std::vector<std::string> files{std::string(tri_name), std::string(config_change_name) + ".mp4",
                                   std::string(config_change_name) + "_fragmented.mp4", cicp_name(6, true)};
    for (const int index : {2, 6, 16, 19}) files.push_back(cicp_name(index));
    return files;
}

Bytes load(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

Mp4Track track_of(const std::filesystem::path& path) {
    const auto file = load(path);
    auto result = read_mpegh_mp4(file);
    if (result.status != Mp4Status::ok) throw std::runtime_error(path.string() + ": " + result.detail);
    return std::move(result.track);
}

std::string action(const std::string& attributes) { return "<ActionEvent " + tri_uuid + " " + attributes + " />"; }

struct Options {
    std::size_t from = 0, to = SIZE_MAX;
    bool finish = true;
    bool ui = false;
    std::map<std::size_t, std::vector<std::string>> actions; // applied before the given unit
    std::function<void(std::size_t, Bytes&)> damage;
    bool recover = false; // on an error: reset() and resume at the next sync sample
    std::optional<int> target_loudness;
};

struct Decoded {
    std::uint32_t channels{};
    std::vector<std::int32_t> pcm;
    std::vector<std::uint64_t> ticks;
    std::vector<std::uint32_t> sizes;
    int concealed{}, loudness{-2};
    std::map<std::string, int> statuses;
    std::vector<UiStatus> applied;
    std::optional<std::string> last_scene;
    std::vector<std::size_t> resets;
    std::size_t samples() const { return channels ? pcm.size() / channels : 0; }
};

Decoded decode(const Mp4Track& track, std::int32_t layout, const Options& o = {}) {
    Decoded out;
    auto decoder = RenderedDecoder::create(layout);
    CHECK(decoder);
    CHECK(decoder->configure(track) == Status::ok);
    if (o.target_loudness) CHECK(decoder->set_parameter(Parameter::target_loudness, *o.target_loudness) == Status::ok);
    auto ui = o.ui ? UiManager::create() : nullptr;
    const std::size_t end = std::min(o.to, track.samples.size());
    bool skipping = false;
    for (std::size_t i = o.from; i < end; ++i) {
        const auto& sample = track.samples[i];
        if (skipping && !sample.sync) continue;
        skipping = false;
        Bytes unit = sample.bytes;
        if (o.damage) o.damage(i, unit);
        if (ui) {
            CHECK(ui->feed(unit) == UiStatus::ok);
            if (auto scene = ui->scene(false)) out.last_scene = std::move(scene);
            if (const auto it = o.actions.find(i); it != o.actions.end())
                for (const auto& text : it->second) out.applied.push_back(ui->apply(text));
            CHECK(ui->update(unit) == UiStatus::ok);
        }
        const auto status = decoder->push(unit, sample.pts, track.timescale);
        ++out.statuses[std::string(to_string(status))];
        if (status != Status::ok && o.recover) {
            CHECK(decoder->reset() == Status::ok);
            out.resets.push_back(i);
            skipping = true;
            continue;
        }
        if (o.finish && i + 1 == end) CHECK(decoder->finish() == Status::ok);
        RenderedFrame frame;
        while (decoder->receive(frame) == Status::ok) {
            CHECK(out.channels == 0 || out.channels == frame.channels);
            CHECK(frame.sample_rate == 48000);
            CHECK(frame.pcm.size() == std::size_t{frame.channels} * frame.samples);
            out.channels = frame.channels;
            out.pcm.insert(out.pcm.end(), frame.pcm.begin(), frame.pcm.end());
            out.ticks.push_back(frame.ticks);
            out.sizes.push_back(frame.samples);
            out.concealed += frame.concealed;
            out.loudness = frame.loudness;
        }
    }
    if (ui) {
        if (auto scene = ui->scene(true)) out.last_scene = std::move(scene);
    }
    return out;
}

double rms(const Decoded& d, std::uint32_t channel) {
    double energy = 0;
    for (std::size_t i = channel; i < d.pcm.size(); i += d.channels) {
        const double v = d.pcm[i] / 2147483648.0;
        energy += v * v;
    }
    return std::sqrt(energy / std::max<std::size_t>(1, d.samples()));
}

std::uint64_t fnv1a(const std::vector<std::int32_t>& pcm) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto value : pcm) {
        const auto u = static_cast<std::uint32_t>(value);
        for (int shift = 0; shift < 32; shift += 8) hash = (hash ^ ((u >> shift) & 0xffu)) * 0x100000001b3ull;
    }
    return hash;
}

// Index of the first differing interleaved sample frame, or SIZE_MAX.
std::size_t first_difference(const Decoded& a, const Decoded& b) {
    const std::size_t n = std::min(a.pcm.size(), b.pcm.size());
    for (std::size_t i = 0; i < n; ++i)
        if (a.pcm[i] != b.pcm[i]) return i / a.channels;
    return a.pcm.size() == b.pcm.size() ? SIZE_MAX : n / a.channels;
}

// Share of the energy of b - a in each channel.
std::vector<double> difference_shares(const Decoded& a, const Decoded& b) {
    CHECK(a.channels == b.channels && a.pcm.size() == b.pcm.size());
    std::vector<double> energy(a.channels);
    double total = 0;
    for (std::size_t i = 0; i < a.pcm.size(); ++i) {
        const double d = (double(b.pcm[i]) - a.pcm[i]) / 2147483648.0;
        energy[i % a.channels] += d * d;
        total += d * d;
    }
    for (auto& e : energy) e = total > 0 ? e / total : 0;
    return energy;
}

double great_circle(double az1, double el1, double az2, double el2) {
    const double r = std::numbers::pi / 180;
    const double c = std::sin(el1 * r) * std::sin(el2 * r) + std::cos(el1 * r) * std::cos(el2 * r) * std::cos((az1 - az2) * r);
    return std::acos(std::clamp(c, -1.0, 1.0)) / r;
}

std::size_t channel_index(const TargetLayout& layout, std::string_view label) {
    const auto it = std::ranges::find(layout.channels, label, &LayoutChannel::label);
    CHECK(it != layout.channels.end());
    return static_cast<std::size_t>(it - layout.channels.begin());
}

void material_tri_layouts(const Mp4Track& tri) {
    CHECK(tri.coding_name == "mhm1" && tri.timescale == 48000 && tri.duration == 2880000);
    CHECK(tri.samples.size() == 2813 && tri.mha_config.empty());
    CHECK(tri.edits.size() == 1 && tri.edits[0].media_time == 0);
    // The sample table already shortens the last unit to 512 samples, as its
    // in-band audio truncation packet does.
    std::size_t sync = 0;
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < tri.samples.size(); ++i) {
        CHECK(tri.samples[i].pts == i * 1024 && tri.samples[i].duration == (i + 1 < tri.samples.size() ? 1024 : 512));
        total += tri.samples[i].duration;
        if (tri.samples[i].sync) {
            CHECK(i % 48 == 0);
            const auto config = read_stream_config(tri.samples[i].bytes);
            CHECK(config && config->profile_level == 0x0d && config->sample_rate == 48000 &&
                  config->reference_layout == std::optional<std::uint8_t>{16});
            ++sync;
        }
    }
    CHECK(sync == 59 && total == tri.duration);
    std::cout << "\nTRI_Fileset_17: mhm1, 2813 units, 59 sync units every 48, in-band profile 0x0d, "
                 "reference layout CICP 16, track duration 2880000 at 48 kHz\n"
              << "target | channels | output samples | first tick | frames | last frame | loudness | silent outputs | FNV-1a 64 of PCM\n";
    for (const auto index : profile_layouts()) {
        const auto layout = *target_layout(index);
        const auto d = decode(tri, index);
        CHECK(d.channels == layout.channels.size());
        CHECK(d.samples() == tri.duration);
        CHECK(d.ticks.size() == tri.samples.size());
        for (std::size_t i = 0; i < d.ticks.size(); ++i) CHECK(d.ticks[i] == tri.samples[i].pts);
        CHECK(std::all_of(d.sizes.begin(), d.sizes.end() - 1, [](auto s) { return s == 1024; }) && d.sizes.back() == 512);
        CHECK(d.concealed == 0 && d.loudness == 96);
        // The bed and objects of the default preset leave some outputs of the
        // larger layouts silent (mpeghdec moves the bed's M+-110 to M+-135);
        // the object probe below reaches each of them.
        std::string silent;
        for (std::uint32_t c = 0; c < d.channels; ++c)
            if (rms(d, c) == 0) silent += (silent.empty() ? "" : " ") + std::string(layout.channels[c].label);
        std::printf("%d (%.*s) | %u | %zu | %llu | %zu | %u | %d | %s | %016llx\n", index, int(layout.name.size()),
                    layout.name.data(), d.channels, d.samples(), static_cast<unsigned long long>(d.ticks.front()),
                    d.ticks.size(), d.sizes.back(), d.loudness, silent.empty() ? "-" : silent.c_str(),
                    static_cast<unsigned long long>(fnv1a(d.pcm)));
    }
    // A second decoder instance over the same units produces the same samples.
    const Options part{.to = 300, .finish = false};
    CHECK(decode(tri, 16, part).pcm == decode(tri, 16, part).pcm);
}

// Channels with the same label in source and target layouts: when every source
// label exists in the target, mpeghdec copies each source channel to its label
// bit for bit and leaves the other outputs silent.
void material_passthrough(const std::filesystem::path& dir) {
    std::cout << "\nsource CICP -> target: channels equal to the source channel of the same label, silent others\n";
    for (const int source_index : {2, 6, 16, 19}) {
        const auto track = track_of(dir / cicp_name(source_index));
        CHECK(track.coding_name == "mhm1" && track.duration == 28800 && track.samples.size() == 29);
        const auto config = read_stream_config(track.samples[0].bytes);
        CHECK(config && config->reference_layout == std::optional<std::uint8_t>(source_index));
        CHECK(track.reference_layout == std::optional<std::uint8_t>(source_index));
        const auto source = *target_layout(source_index);
        const auto reference = decode(track, source_index);
        CHECK(reference.samples() == track.duration);
        std::cout << "CICP " << source_index << ':';
        for (const auto target_index : profile_layouts()) {
            const auto target = *target_layout(target_index);
            const bool subset = std::ranges::all_of(source.channels, [&](const auto& c) {
                return std::ranges::find(target.channels, c.label, &LayoutChannel::label) != target.channels.end();
            });
            if (!subset) continue;
            const auto d = decode(track, target_index);
            CHECK(d.samples() == reference.samples());
            std::size_t copied = 0, silent = 0;
            for (std::size_t t = 0; t < target.channels.size(); ++t) {
                const auto it = std::ranges::find(source.channels, target.channels[t].label, &LayoutChannel::label);
                for (std::size_t n = 0; n < d.samples(); ++n) {
                    const auto value = d.pcm[n * d.channels + t];
                    CHECK(it == source.channels.end() ? value == 0
                          : value == reference.pcm[n * reference.channels + (it - source.channels.begin())]);
                }
                (it == source.channels.end() ? silent : copied) += 1;
            }
            std::cout << " ->" << target_index << " (" << copied << " copied, " << silent << " silent)";
        }
        std::cout << '\n';
        if (source_index == 6) {
            // The LFE carries its own signal: a swapped LFE index would fail the copy above.
            const auto lfe = channel_index(source, "LFE1");
            CHECK(rms(reference, lfe) > 1e-5 && rms(reference, lfe) < rms(reference, 0) / 10);
        }
    }
}

// The decoder's own object renderer as a probe for each output index: O1 of
// TRI (default position azimuth 0, elevation 0) moved by UI actions. The
// energy of the change leaves M_000 and arrives at the loudspeakers nearest
// the new position; each directional output is reached by some position.
void material_identity(const Mp4Track& tri) {
    struct Position { double azimuth, elevation; };
    const std::vector<Position> horizontal{{30, 0}, {-30, 0}, {60, 0}, {-60, 0}, {90, 0}, {-90, 0}, {109.5, 0}, {-109.5, 0}};
    const std::vector<Position> upper{{0, 33}, {60, 33}, {-60, 33}, {109.5, 33}, {-109.5, 33}};
    const Options window{.from = 96, .to = 196, .finish = false, .ui = true};
    std::cout << "\nO1 moved at unit 96 (azimuth, elevation): largest share of the change besides M_000\n";
    for (const auto index : profile_layouts()) {
        const auto layout = *target_layout(index);
        const bool has_upper = std::ranges::any_of(layout.channels, [](const auto& c) { return c.label[0] == 'U'; });
        if (index == 2) {
            // No M_000: O1 starts as a phantom centre. Moving it left raises
            // the energy of M_L030 and lowers that of M_R030, and the reverse.
            const auto base = decode(tri, index, window);
            std::cout << "2:";
            for (const double azimuth : {90.0, -90.0}) {
                auto o = window;
                char az[96];
                std::snprintf(az, sizeof az, "actionType=\"42\" paramInt=\"4\" paramFloat=\"%g\"", azimuth);
                o.actions[96] = {action(az)};
                const auto moved = decode(tri, index, o);
                const double left = rms(moved, 0) / rms(base, 0), right = rms(moved, 1) / rms(base, 1);
                CHECK(azimuth > 0 ? left > 1.05 && right < 0.95 : left < 0.95 && right > 1.05);
                std::printf(" (%g,0) M_L030 x%.2f M_R030 x%.2f", azimuth, left, right);
            }
            std::cout << '\n';
            continue;
        }
        const auto centre = channel_index(layout, "M_000"), lfe = channel_index(layout, "LFE1");
        const auto base = decode(tri, index, window);
        std::vector<bool> reached(layout.channels.size());
        reached[centre] = reached[lfe] = true;
        auto positions = horizontal;
        if (has_upper) positions.insert(positions.end(), upper.begin(), upper.end());
        std::cout << index << ':';
        for (const auto p : positions) {
            auto o = window;
            char az[96], el[96];
            std::snprintf(az, sizeof az, "actionType=\"42\" paramInt=\"4\" paramFloat=\"%g\"", p.azimuth);
            std::snprintf(el, sizeof el, "actionType=\"43\" paramInt=\"4\" paramFloat=\"%g\"", p.elevation);
            o.actions[96] = {action(az), action(el)};
            const auto moved = decode(tri, index, o);
            CHECK(std::ranges::all_of(moved.applied, [](auto s) { return s == UiStatus::ok; }));
            const auto shares = difference_shares(base, moved);
            CHECK(shares[centre] >= 0.3 && shares[lfe] < 0.02);
            double nearest = 360;
            for (std::size_t c = 0; c < layout.channels.size(); ++c) {
                const auto& position = layout.channels[c].speaker.position;
                if (c == centre || !position) continue;
                nearest = std::min(nearest, great_circle(p.azimuth, p.elevation, position->azimuth, position->elevation));
            }
            std::size_t best = SIZE_MAX;
            for (std::size_t c = 0; c < layout.channels.size(); ++c) {
                if (c == centre || c == lfe) continue;
                if (best == SIZE_MAX || shares[c] > shares[best]) best = c;
                const auto& position = *layout.channels[c].speaker.position;
                if (shares[c] >= 0.15 && great_circle(p.azimuth, p.elevation, position.azimuth, position.elevation) <= 45)
                    reached[c] = true;
            }
            const auto& position = *layout.channels[best].speaker.position;
            CHECK(great_circle(p.azimuth, p.elevation, position.azimuth, position.elevation) <= nearest + 5);
            if (p.azimuth != 0) CHECK((p.azimuth > 0) == (position.azimuth > 0));
            reached[best] = true;
            std::printf(" (%g,%g)%.*s=%.2f", p.azimuth, p.elevation, int(layout.channels[best].label.size()),
                        layout.channels[best].label.data(), shares[best]);
        }
        std::cout << '\n';
        for (std::size_t c = 0; c < reached.size(); ++c) {
            if (!reached[c]) std::cerr << "unreached output " << layout.channels[c].label << " of " << index << '\n';
            CHECK(reached[c]);
        }
    }
}

void material_interactivity(const Mp4Track& tri) {
    const Options window{.from = 0, .to = 300, .finish = false, .ui = true};
    const auto plain = decode(tri, 6, {.from = 0, .to = 300, .finish = false});
    const auto base = decode(tri, 6, window);
    CHECK(base.pcm == plain.pcm); // the UI manager without actions changes nothing
    const auto& scene = *base.last_scene;
    for (const auto* expected : {"<preset id=\"0\" isActive=\"true\" isDefault=\"true\"", "<preset id=\"1\"",
                                 "<preset id=\"2\"", "<audioElementSwitch id=\"0\"", "<audioElement id=\"3\"",
                                 "<azimuthProp min=\"-109.5\" max=\"109.5\"", "<elevationProp min=\"0.0\" max=\"33.0\"",
                                 "<description langCode=\"eng\" isPreferred=\"true\">Dialog+</description>",
                                 "<description langCode=\"eng\" isPreferred=\"true\">Venue</description>"})
        CHECK(scene.find(expected) != std::string::npos);
    const auto centre = channel_index(*target_layout(6), "M_000");
    struct Case { const char* name; std::string attributes; bool changes; };
    const std::vector<Case> cases{
        {"preset 1 Dialog+", "actionType=\"30\" paramInt=\"1\"", true},
        {"preset 2 Venue", "actionType=\"30\" paramInt=\"2\"", true},
        {"preset 0 (active)", "actionType=\"30\" paramInt=\"0\"", false},
        {"switch group 0 -> D2", "actionType=\"60\" paramInt=\"0\" paramFloat=\"2\"", true},
        {"switch group 0 -> D3", "actionType=\"60\" paramInt=\"0\" paramFloat=\"3\"", true},
        {"switch group 0 -> D1 (active)", "actionType=\"60\" paramInt=\"0\" paramFloat=\"1\"", false},
        {"O1 prominence +6 dB", "actionType=\"41\" paramInt=\"4\" paramFloat=\"6.0\"", true},
    };
    std::cout << "\nUI actions at unit 100 (target 5.1): first changed sample, share of the change in M_000\n";
    std::map<std::string, Decoded> results;
    for (const auto& c : cases) {
        auto o = window;
        o.actions[100] = {action(c.attributes)};
        auto d = decode(tri, 6, o);
        CHECK(d.applied.size() == 1 && d.applied[0] == UiStatus::ok);
        const auto first = first_difference(base, d);
        if (!c.changes) {
            CHECK(first == SIZE_MAX);
            std::printf("%s: unchanged\n", c.name);
            continue;
        }
        CHECK(first != SIZE_MAX && first >= 99 * 1024 && first < 101 * 1024);
        const auto share = difference_shares(base, d)[centre];
        CHECK(share > 0.95);
        std::printf("%s: sample %zu (unit 100 starts at %d), M_000 %.3f\n", c.name, first, 100 * 1024, share);
        results.emplace(c.name, std::move(d));
    }
    CHECK(results.at("switch group 0 -> D2").pcm != results.at("switch group 0 -> D3").pcm);
    CHECK(results.at("preset 1 Dialog+").pcm != results.at("preset 2 Venue").pcm);
    CHECK(results.at("preset 1 Dialog+").last_scene->find("<preset id=\"1\" isActive=\"true\"") != std::string::npos);

    // The scene refuses muting O1; the decoder output stays the same.
    auto mute = window;
    mute.actions[100] = {action("actionType=\"40\" paramInt=\"4\" paramBool=\"true\"")};
    const auto muted = decode(tri, 6, mute);
    CHECK(muted.applied.size() == 1 && muted.applied[0] == UiStatus::not_allowed && muted.pcm == base.pcm);
    // An azimuth beyond the scene's range is limited to it.
    auto beyond = window, limit = window;
    beyond.actions[100] = {action("actionType=\"42\" paramInt=\"4\" paramFloat=\"170\"")};
    limit.actions[100] = {action("actionType=\"42\" paramInt=\"4\" paramFloat=\"109.5\"")};
    CHECK(decode(tri, 6, beyond).pcm == decode(tri, 6, limit).pcm);
    std::cout << "mute O1: refused (not allowed), output unchanged; azimuth 170 = azimuth 109.5\n";
}

void material_loudness(const Mp4Track& tri) {
    const Options window{.from = 0, .to = 300, .finish = false};
    const auto base = decode(tri, 6, window);
    auto quieter = window;
    quieter.target_loudness = 124; // -31 LKFS against the stream's -24
    const auto q = decode(tri, 6, quieter);
    double eb = 0, eq = 0;
    for (std::size_t i = 0; i < base.pcm.size(); ++i) {
        eb += double(base.pcm[i]) * base.pcm[i];
        eq += double(q.pcm[i]) * q.pcm[i];
    }
    const double ratio = std::sqrt(eq / eb), expected = std::pow(10.0, -7.0 / 20);
    CHECK(base.loudness == 96 && q.loudness == 124 && std::fabs(ratio - expected) < 1e-4);
    std::printf("\nloudness: stream 96 (-24 LKFS); target 124 (-31 LKFS) scales by %.5f (-7 dB = %.5f)\n", ratio, expected);
}

void material_random_access(const Mp4Track& tri) {
    const auto continuous = decode(tri, 6, {.from = 0, .to = 400, .finish = false});
    std::cout << "\nstart unit -> first output tick, max error first 4 frames / after 120 frames\n";
    for (const std::size_t start : {48, 96, 97, 100}) {
        const auto d = decode(tri, 6, {.from = start, .to = 400, .finish = false});
        const std::size_t sync = (start + 47) / 48 * 48;
        CHECK(d.ticks.front() == sync * 1024 && d.statuses.size() == 1 && d.statuses.count("ok"));
        double early = 0, late = 0;
        for (std::size_t f = 0; f < d.ticks.size(); ++f) {
            const std::size_t at = d.ticks[f] / 1024;
            CHECK(at < continuous.ticks.size() && continuous.ticks[at] == d.ticks[f]);
            if (f >= 4 && f < 120) continue;
            double& worst = f < 4 ? early : late;
            for (std::size_t j = 0; j < 1024 * d.channels; ++j) {
                const double e = std::fabs(double(d.pcm[f * 1024 * d.channels + j]) -
                                           continuous.pcm[at * 1024 * continuous.channels + j]) / 2147483648.0;
                worst = std::max(worst, e);
            }
        }
        CHECK(early < 2e-3 && late == 0);
        std::printf("%zu -> %zu (unit %zu): %.2e / %.2e\n", start, static_cast<std::size_t>(d.ticks.front()), sync, early, late);
    }
}

void material_damage(const Mp4Track& tri) {
    const Options window{.from = 0, .to = 400, .finish = false};
    const auto clean = decode(tri, 6, window);
    std::cout << "\ndamaged unit 60 (target 5.1, units 0-399)\n";

    // A unit cut to half its length: mpeghdec keeps waiting for the rest and
    // reports a buffer error for every later unit until it is reset.
    auto truncated = window;
    truncated.damage = [](std::size_t i, Bytes& unit) { if (i == 60) unit.resize(unit.size() / 2); };
    const auto stuck = decode(tri, 6, truncated);
    CHECK(stuck.statuses.at("buffer_error") == 339 && stuck.ticks.size() == 60);
    truncated.recover = true;
    const auto recovered = decode(tri, 6, truncated);
    CHECK(recovered.resets == std::vector<std::size_t>{61});
    CHECK(recovered.concealed == 0);
    // Output resumes at the next sync unit; it matches continuous decoding as
    // after a seek to that unit.
    const auto resume = std::ranges::find(recovered.ticks, 96 * 1024);
    CHECK(resume != recovered.ticks.end());
    std::size_t last_difference = 0;
    for (std::size_t f = 0; f < recovered.ticks.size(); ++f) {
        const auto at = recovered.ticks[f] / 1024;
        if (!std::equal(recovered.pcm.begin() + f * 6144, recovered.pcm.begin() + (f + 1) * 6144,
                        clean.pcm.begin() + at * 6144))
            last_difference = at;
    }
    CHECK(last_difference < 300);
    std::printf("cut to half: buffer_error on every later unit (339) without reset; with reset at 61 and "
                "resumption at sync unit 96, equal to continuous decoding after unit %zu\n", last_difference);

    // Bytes flipped inside the unit, and a unit of a single byte: concealed frames.
    for (const auto& [name, damage] : std::vector<std::pair<const char*, std::function<void(std::size_t, Bytes&)>>>{
             {"bytes flipped", [](std::size_t i, Bytes& u) { if (i == 60) for (std::size_t j = u.size() / 3; j < u.size(); j += 7) u[j] ^= 0x5a; }},
             {"one byte", [](std::size_t i, Bytes& u) { if (i == 60) u.resize(1); }}}) {
        auto o = window;
        o.damage = damage;
        const auto d = decode(tri, 6, o);
        CHECK(d.statuses.size() == 1 && d.statuses.count("ok") && d.ticks == clean.ticks);
        CHECK(d.concealed > 0);
        const auto first = first_difference(clean, d);
        std::size_t last = 0;
        for (std::size_t i = 0; i < d.pcm.size(); ++i)
            if (d.pcm[i] != clean.pcm[i]) last = i / 6;
        CHECK(first >= 59 * 1024 && last < 300 * 1024);
        std::printf("%s: %d concealed frames, samples %zu-%zu differ, then equal to clean decoding\n", name, d.concealed,
                    first, last);
    }
}

void material_transport(const std::filesystem::path& dir) {
    // Plain and fragmented MP4 of the same stream decode alike.
    const auto plain = track_of(dir / cicp_name(6)), fragmented = track_of(dir / cicp_name(6, true));
    CHECK(plain.samples.size() == fragmented.samples.size());
    CHECK(decode(plain, 6).pcm == decode(fragmented, 6).pcm);

    // Configuration changes CICP 2 -> 14 -> 6 at sync units 29 and 58; the output keeps the target layout.
    std::cout << "\nconfiguration change (plain, fragmented): units with a new in-band configuration\n";
    std::optional<Decoded> previous;
    for (const bool frag : {false, true}) {
        const auto track = track_of(dir / (std::string(config_change_name) + (frag ? "_fragmented.mp4" : ".mp4")));
        CHECK(track.samples.size() == 87 && track.duration == 86400);
        std::vector<std::pair<std::size_t, int>> changes;
        std::optional<std::uint32_t> label;
        for (std::size_t i = 0; i < track.samples.size(); ++i) {
            const auto config = read_stream_config(track.samples[i].bytes);
            if (!config || config->label == label) continue;
            label = config->label;
            CHECK(track.samples[i].sync);
            changes.emplace_back(i, config->reference_layout.value_or(-1));
        }
        CHECK((changes == std::vector<std::pair<std::size_t, int>>{{0, 2}, {29, 14}, {58, 6}}));
        for (const auto index : {2, 6, 19}) {
            const auto d = decode(track, index);
            CHECK(d.channels == target_layout(index)->channels.size() && d.samples() == track.duration);
            CHECK(d.statuses.size() == 1 && d.statuses.count("ok") && d.concealed == 0);
            for (std::size_t i = 0; i < d.ticks.size(); ++i) CHECK(d.ticks[i] == track.samples[i].pts);
            if (index == 6) {
                if (previous) CHECK(previous->pcm == d.pcm);
                previous = d;
            }
        }
        std::cout << (frag ? "fragmented:" : "plain:");
        for (const auto& [unit, layout] : changes) std::cout << " unit " << unit << " CICP " << layout << ';';
        std::cout << " targets 2/6/19 keep 2/6/12 channels, 86400 samples\n";
    }
}

int material(const std::filesystem::path& dir) {
    if (dir.empty()) {
        std::cout << "skipped: OOA_MPEGH_MATERIALS_DIR is not set\n";
        return 77;
    }
    for (const auto& name : material_files()) {
        if (!std::filesystem::is_regular_file(dir / name)) {
            std::cout << "skipped: " << (dir / name).string() << " is missing\n";
            return 77;
        }
    }
    const auto tri = track_of(dir / tri_name);
    material_tri_layouts(tri);
    material_passthrough(dir);
    material_identity(tri);
    material_interactivity(tri);
    material_loudness(tri);
    material_random_access(tri);
    material_damage(tri);
    material_transport(dir);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode == "interface") {
            interface_layouts();
            interface_stream_config();
            interface_damaged_input();
            return 0;
        }
        if (mode == "material") return material(argc > 2 ? std::filesystem::path(argv[2]) : std::filesystem::path());
        std::cerr << "usage: " << argv[0] << " interface | material <dir>\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "FAILED " << error.what() << '\n';
        return 1;
    }
}
