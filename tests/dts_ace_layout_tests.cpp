// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace_layout.hpp"
#include "../src/dts/ace.hpp"
#include "../src/dts/uhd_layout.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <iostream>
#include <set>
#include <string>
#include <string_view>

namespace {
using namespace ooa;
using namespace std::string_view_literals;
using dts_fixture::Bytes;

SpeakerLayout read_layout(const Bytes& bytes, unsigned mono, unsigned stereo, unsigned low,
                          dts::ace::LayoutHint hint = {}) {
    dts::ace::Format fmt;
    fmt.mono = mono;
    fmt.stereo = stereo;
    fmt.lfe = low;
    return dts::ace::read_layout(bytes, fmt, hint);
}

void check(bool result, int line) {
    if (!result) throw std::runtime_error("ACE layout test at line " + std::to_string(line));
}
#define CHECK(c) check((c), __LINE__)

Bytes metadata(unsigned index, unsigned mask = 0, bool scale_flags = true, int gain = -1) {
    dts_fixture::Bits b;
    b.put(8, 1);
    b.put(1, 0); // Presentation zero.
    if (scale_flags) b.put(4, 0);
    b.put(4, 0); // No static loudness, channel-based object.
    b.put(4, index);
    if (index >= 14) b.put(index == 14 ? 16 : 32, mask);
    if (index >= 2) b.put(1, 0);
    b.put(1, gain != -1);
    if (gain != -1) {
        b.put(1, gain >= 0);
        if (gain >= 0) b.put(6, static_cast<unsigned>(gain));
    }
    return b.data;
}

std::string_view failure(const Bytes& bytes, unsigned mono, unsigned stereo, unsigned low,
                         dts::ace::LayoutHint hint = {}) {
    try {
        (void)read_layout(bytes, mono, stereo, low, hint);
    } catch (std::string_view reason) {
        return reason;
    }
    return {};
}

void rem_headers() {
    using enum SpeakerRole;
    constexpr std::array front{centre, front_left, front_right};
    constexpr std::array height{top_front_centre, top_rear_left, top_rear_right};
    // Table 7-36. Explicit mask 0x3, shared REM to TC with code 54
    // on the centre row. The long form describes a height bed.
    const Bytes explicit_mask{1, 7, 0, 1, 0xd0, 0x10, 0x0f, 0x60};
    CHECK(failure(explicit_mask, 1, 1, 0) == "unsupported_ace_metadata_prefix");
    CHECK(failure(explicit_mask, 1, 1, 0, {.source = front}) == "unsupported_ace_rendering_exception");
    dts::ace::Format fmt;
    fmt.mono = fmt.stereo = 1;
    const auto layout = dts::ace::read_layout(explicit_mask, fmt, {.source = height});
    CHECK(layout[0].role == top_front_centre && fmt.object_gain == 23170. / 32768);

    // Preset 11 with a signed REM and a negative centre coefficient.
    // The long form names exactly the same speakers but has gain code 48.
    const Bytes preset{1, 5, 0xc2, 0, 0x16, 0xf0};
    CHECK(failure(preset, 1, 1, 0, {.source = front}) == "unsupported_ace_metadata_prefix");
    // Wider destination masks run out of coefficient rows in the
    // short interpretation. The complete longer headers remain valid.
    const auto mixed = dts::ace::read_layout(Bytes{1, 7, 0, 1, 0xd0, 0, 0x2f, 0x60}, fmt);
    CHECK(mixed[0].role == centre && mixed[1].role == top_rear_left && fmt.object_gain == 23170. / 32768);
    const auto ordinary = dts::ace::read_layout(Bytes{1, 5, 0xc2, 0x80, 0x16, 0xf0}, fmt);
    CHECK(ordinary[0].role == centre && ordinary[1].role == front_left && fmt.object_gain == 16423. / 32768);
}

void rem_coefficients() {
    using enum SpeakerRole;
    // Tables 7-33 and 7-36. A 5.1 bed supplies five full-band rows.
    // Its first row goes to both stereo outputs with opposite signs.
    dts_fixture::Bits bits;
    bits.put(8, 1); bits.put(5, 0); bits.put(4, 3);
    bits.put(2, 2); // REM, default object gain.
    bits.put(3, 5); // Shared, two matrices.
    bits.put(2, 2); bits.put(12, 2); bits.put(1, 0); // Signed, 12-bit LR mask, exact.
    bits.put(2, 3); bits.put(7, 54); bits.put(7, 64 + 30);
    bits.put(8, 0); // No other sends.
    bits.put(4, 6); bits.put(20, 0x20000); bits.put(1, 1); // Unsigned, lower front pair, extend.
    bits.put(8, 0); bits.put(2, 2); bits.put(6, 60); // Final row to lower front right.
    auto missing = bits;
    missing.put(2, 2); // Parameter present, predefined lambda.
    CHECK(failure(missing.data, 1, 2, 1) == "unsupported_ace_rendering_exception");
    bits.put(2, 3); bits.put(5, 22);
    dts::ace::Format fmt;
    fmt.mono = fmt.lfe = 1;
    fmt.stereo = 2;
    const auto layout = dts::ace::read_layout(bits.data, fmt);
    CHECK(layout[5].role == lfe && fmt.smoothing_code == 22);
    CHECK(fmt.rem && fmt.rem->share && fmt.rem->matrices.size() == 2);
    const auto& lr = fmt.rem->matrices[0];
    CHECK(!lr.extend && lr.layout[0].role == front_left && lr.layout[1].role == front_right);
    CHECK(lr.terms.size() == 2 && lr.terms[0].input == 0 && lr.terms[1].input == 0);
    CHECK(lr.terms[0].output == 0 && lr.terms[0].coefficient == 23170. / 32768);
    CHECK(lr.terms[1].output == 1 && lr.terms[1].coefficient == -5827. / 32768);
    const auto& lower = fmt.rem->matrices[1];
    CHECK(lower.extend && lower.layout[1].role == bottom_front_right && lower.terms.size() == 1);
    CHECK(lower.terms[0].input == 4 && lower.terms[0].output == 1 && lower.terms[0].coefficient == 1);
    for (auto end = bits.data.begin(); end != bits.data.end(); ++end)
        CHECK(!failure(Bytes(bits.data.begin(), end), 1, 2, 1).empty());
    CHECK(dts::ace::read_layout(metadata(3), fmt).size() == 6 && !fmt.rem && !fmt.smoothing_code);

    // The input bed is supported. The destination combines 45 and 60
    // degree height tiers with the same front-left and front-right roles.
    dts_fixture::Bits alias;
    alias.put(8, 1); alias.put(5, 0); alias.put(4, 3);
    alias.put(2, 2); alias.put(4, 0); // REM, default gain, one unsigned matrix.
    alias.put(3, 6); alias.put(20, 0x40020); alias.put(1, 1);
    alias.put(20, 0); alias.put(7, 127); // Five rows of four bits and lambda 31.
    CHECK(failure(alias.data, 1, 2, 1) == "unsupported_ace_speaker");
}

void beds() {
    using enum SpeakerRole;
    constexpr SpeakerRole expected[]{centre, front_left, front_right, surround_left, surround_right,
                                     lfe, top_front_left, top_front_right, top_rear_left, top_rear_right};
    constexpr int azimuth[]{0, 30, -30, 110, -110, 0, 45, -45, 135, -135};
    for (const auto& data : {Bytes{1, 0, 0x38}, metadata(7, 0, false), metadata(14, 0x802f),
                             metadata(15, 0x802f, false), metadata(15, 0x802f)}) {
        const auto channels = read_layout(data, 1, 4, 1);
        CHECK(channels.size() == std::size(expected));
        for (unsigned i = 0; i < channels.size(); ++i) {
            CHECK(channels[i].role == expected[i]);
            const auto position = channels[i].position;
            CHECK(position.has_value() == (i != 5));
            if (!position) continue;
            CHECK(position->azimuth == azimuth[i]);
            CHECK(position->elevation == (i < 6 ? 0 : 45));
        }
    }
    const auto seven = read_layout(metadata(5), 1, 3, 1);
    CHECK(seven.size() == 8 && seven[4].role == rear_left && seven[6].role == side_left);
    CHECK(seven[4].position->azimuth == 150 && seven[7].position->azimuth == -90);
    const auto upper = read_layout(metadata(15, 0xc000f), 1, 4, 1);
    CHECK(upper.size() == 10 && upper[6].position->elevation == 60 && upper[9].position->azimuth == -135);
    const auto dual = dts::uhd_layout(0x100b);
    CHECK(dual.size() == 5 && dual[3].role == lfe && dual[4].role == lfe2);
    CHECK(!dual[3].position && !dual[4].position);
    CHECK(dts::uhd_layout(dts::uhd_presets[9]).size() == 12);
}

void object_gain() {
    using enum SpeakerRole;
    // §5.2.2.1, including the boundaries of the three dB grids,
    // equal power and the two ways to select the predefined value.
    constexpr struct { int code, q15; } levels[]{
        {-1, 32768}, {-2, 32768}, {0, 0}, {1, 41}, {15, 1036}, {16, 1163},
        {30, 5827}, {31, 6172}, {54, 23170}, {59, 30935}, {60, 32768}};
    for (const bool flags : {false, true}) {
        dts::ace::Format mono, stereo;
        mono.mono = stereo.stereo = 1;
        for (const auto [code, expected] : levels) {
            const auto single = dts::ace::read_layout(metadata(0, 0, flags, code), mono);
            const auto lr = dts::ace::read_layout(metadata(1, 0, flags, code), stereo);
            CHECK(single.size() == 1 && single[0].role == centre);
            CHECK(lr.size() == 2 && lr[0].role == front_left && lr[1].role == front_right);
            CHECK(mono.object_gain == expected / 32768.0 && stereo.object_gain == mono.object_gain);
            auto extended = metadata(0, 0, flags, code);
            extended.push_back(0xab);
            CHECK(dts::ace::read_layout(extended, mono)[0].role == centre);
            CHECK(mono.object_gain == expected / 32768.0);
        }
        for (const int gain : {61, 62, 63})
            CHECK(failure(metadata(0, 0, flags, gain), 1, 0, 0) == "invalid_ace_object_gain");
        auto truncated = metadata(0, 0, flags, 54);
        truncated.pop_back();
        CHECK(failure(truncated, 1, 0, 0) == "short_ace_payload");
    }
}

void routing() {
    using enum SpeakerRole;
    using Roles = std::vector<std::optional<SpeakerRole>>;
    dts::ace::Packet p;
    p.format.lfe = p.format.mono = p.format.stereo = 1;
    p.layout = read_layout(metadata(14, 0xb), 1, 1, 1);
    const auto single = channel_order(p);
    CHECK(single.coded_roles == Roles({lfe, centre, front_left, front_right}));
    CHECK(single.source_for_output.empty());
    const auto inferred = channel_order(p, std::array{custom, custom, custom, custom});
    CHECK(inferred.coded_roles == single.coded_roles);
    CHECK(inferred.source_for_output == std::vector<std::size_t>({1, 2, 3, 0}));

    // Two singletons have no automatic order. The sole pair stays bound.
    p.format.mono = 2;
    p.layout = read_layout(metadata(14, 0x1013), 2, 1, 1);
    const auto multi = channel_order(p);
    CHECK(multi.coded_roles == Roles({lfe2, std::nullopt, std::nullopt, front_left, front_right}));
    const auto mapped = channel_order(p, std::array{lfe2, back_centre, centre, front_left, front_right});
    CHECK(mapped.source_for_output == std::vector<std::size_t>({2, 3, 4, 1, 0}));

    // Three mono streams carry C and two members of one of four pairs.
    // Only the LFE has a unique position in the coded stream.
    p.format.mono = p.format.stereo = 3;
    p.layout = read_layout(metadata(7), 3, 3, 1);
    Roles partial(10);
    partial[0] = lfe;
    CHECK(channel_order(p).coded_roles == partial);
    const auto split = channel_order(p, std::array{lfe, top_rear_right, centre, top_rear_left,
        surround_left, surround_right, top_front_left, top_front_right, front_left, front_right});
    CHECK(split.source_for_output == std::vector<std::size_t>({2, 8, 9, 4, 5, 0, 6, 7, 3, 1}));
}

using Order = std::vector<SpeakerRole>;

// Enumerate the full-band permutations independently of ACE's group table.
// Mono slots are unconstrained. Each stereo stream carries an ordered pair.
std::vector<Order> legal_orders(const dts::ace::Packet& packet) {
    using enum SpeakerRole;
    const auto pair = [](SpeakerRole a, SpeakerRole b) {
        return (a == front_left && b == front_right) || (a == surround_left && b == surround_right) ||
               (a == top_front_left && b == top_front_right) || (a == top_rear_left && b == top_rear_right);
    };
    Order roles{lfe};
    for (const auto& channel : packet.layout)
        if (channel.role != lfe) roles.push_back(channel.role);
    std::sort(roles.begin() + 1, roles.end());
    std::vector<Order> valid;
    do {
        std::size_t i = 1 + packet.format.mono;
        while (i < roles.size() && pair(roles[i], roles[i + 1])) i += 2;
        if (i == roles.size()) valid.push_back(roles);
    } while (std::next_permutation(roles.begin() + 1, roles.end()));
    CHECK(!valid.empty());
    return valid;
}

void compare_hints(const dts::ace::Packet& packet, const std::vector<Order>& valid, const Order& hints) {
    std::vector<std::optional<SpeakerRole>> common(hints.size());
    unsigned count = 0;
    for (const auto& roles : valid) {
        if (!std::ranges::equal(hints, roles, [](SpeakerRole hint, SpeakerRole role) {
                return hint == SpeakerRole::custom || hint == role;
            })) continue;
        for (std::size_t i = 0; i < roles.size(); ++i) {
            if (!count) common[i] = roles[i];
            else if (common[i] != roles[i]) common[i].reset();
        }
        ++count;
    }
    std::vector<std::size_t> mapping;
    if (count == 1) {
        for (const auto& channel : packet.layout)
            mapping.push_back(std::find(common.begin(), common.end(), channel.role) - common.begin());
    }
    try {
        const auto result = dts::ace::channel_order(packet, hints);
        if (count && result.coded_roles == common && result.source_for_output == mapping) return;
    } catch (std::string_view) {
        if (!count) return;
    }
    auto message = "ACE routing mismatch with " + std::to_string(count) + " legal orders for " +
                   std::to_string(packet.format.mono) + " mono streams and hints";
    for (auto role : hints) message += " " + std::to_string(static_cast<unsigned>(role));
    throw std::runtime_error(message);
}

void partial_routing() {
    using enum SpeakerRole;
    dts::ace::Packet packet;
    packet.format.lfe = 1;
    // Every subset of every legal 5.1 assignment, including either or
    // both speaker pairs split across independent mono streams.
    for (unsigned stereo : {0u, 1u, 2u}) {
        packet.format.stereo = stereo;
        packet.format.mono = 5 - 2 * stereo;
        packet.layout = read_layout(metadata(3), packet.format.mono, stereo, 1);
        const auto valid = legal_orders(packet);
        std::set<Order> cases;
        for (const auto& roles : valid) {
            for (unsigned mask = 0; mask < (1u << roles.size()); ++mask) {
                auto hints = roles;
                for (unsigned i = 0; i < hints.size(); ++i)
                    if (!(mask & (1u << i))) hints[i] = custom;
                cases.insert(hints);
            }
        }
        for (const auto& hints : cases) compare_hints(packet, valid, hints);
        compare_hints(packet, valid, {centre, custom, custom, custom, custom, custom});
        compare_hints(packet, valid, {custom, custom, front_left, custom, front_left, custom});
        compare_hints(packet, valid, {custom, top_rear_left, custom, custom, custom, custom});
    }

    // Three anchored stereo streams fix the remaining pair. Two leave
    // a choice between the two unassigned pairs.
    packet.format.mono = 1;
    packet.format.stereo = 4;
    packet.layout = read_layout(metadata(7), 1, 4, 1);
    auto valid = legal_orders(packet);
    compare_hints(packet, valid, {custom, custom, custom, top_rear_right, front_left, custom,
                                  custom, surround_right, custom, custom});
    compare_hints(packet, valid, {custom, custom, custom, top_rear_right, front_left, custom,
                                  custom, custom, custom, custom});

    // With three mono streams, one pair is split. A single member in a
    // mono slot excludes its partner from all three stereo streams.
    packet.format.mono = packet.format.stereo = 3;
    packet.layout = read_layout(metadata(7), 3, 3, 1);
    valid = legal_orders(packet);
    compare_hints(packet, valid, {custom, top_rear_right, centre, custom, custom, surround_right,
                                  top_front_left, custom, custom, custom});
    compare_hints(packet, valid, {custom, top_rear_right, custom, custom, custom, surround_right,
                                  top_front_left, custom, custom, custom});
    compare_hints(packet, valid, {custom, custom, centre, custom, custom, surround_right,
                                  top_front_left, custom, custom, custom});
    // Two different split pairs, a role forced twice by its partner,
    // and a right channel on the left of a stereo stream all conflict.
    compare_hints(packet, valid, {custom, top_rear_right, front_left, custom, custom, custom,
                                  custom, custom, custom, custom});
    compare_hints(packet, valid, {custom, top_rear_right, custom, custom, top_rear_left, custom,
                                  custom, custom, custom, custom});
    compare_hints(packet, valid, {custom, custom, custom, custom, front_right, custom,
                                  custom, custom, custom, custom});
}

void inline_loudness() {
    for (bool prefix : {false, true}) {
        dts_fixture::Bits b;
        b.put(8, 1); b.put(1, 0);
        if (prefix) b.put(4, 0);
        b.put(1, 1); b.put(6, 28); b.put(2, 3); b.put(6, 0);
        b.put(3, 0); b.put(4, 3); b.put(2, 0); // 5.1, no matrix, unity.
        dts::ace::Format fmt;
        fmt.mono = 1;
        fmt.stereo = 2;
        fmt.lfe = 1;
        const auto layout = dts::ace::read_layout(b.data, fmt);
        CHECK(layout.size() == 6 && fmt.static_metadata);
        CHECK(fmt.static_metadata->complete && fmt.static_metadata->packet_bytes == 0);
        CHECK(fmt.static_metadata->measurements[0].integrated_loudness == -24);
        CHECK(fmt.static_metadata->measurements[0].measurement_type == 3);
    }
    // 16-bit mask naming just top rear centre. The same bits carry
    // a valid longer L&D header and a front centre, both mono.
    const auto dual = metadata(14, 0x4000, false);
    CHECK(failure(dual, 1, 0, 0) == "unsupported_ace_metadata_prefix");
    // A 32-bit mask with five singles and two pairs also reads as
    // inline loudness plus four pairs, two of them split into mono.
    const auto split = metadata(15, 0x38191, false, -2);
    CHECK(failure(split, 5, 2, 0) == "unsupported_ace_metadata_prefix");
    // Binaural implies two signals. The next bits cannot be read as a
    // 6.1 preset to manufacture a second interpretation.
    CHECK(read_layout(metadata(14, 0x480d, false), 2, 2, 1).size() == 7);
    // The complete explicit mask identifies the speaker, even though
    // its prefix can also encode a short centre gain.
    dts::ace::Format single;
    single.mono = 1;
    for (unsigned index : {14u, 15u}) {
        const auto rear = dts::ace::read_layout(metadata(index, 0x4000), single);
        CHECK(rear[0].role == SpeakerRole::top_rear_centre && single.object_gain == 1);
        CHECK(failure(metadata(index, 0), 1, 0, 0) == "invalid_ace_channel_mask");
    }
    // A 16-bit mask can also be the only valid interpretation.
    CHECK(read_layout(metadata(14, 0x000b, false), 1, 1, 1).size() == 4);
}

void invalid() {
    const auto data = metadata(15, 0x802f);
    for (auto end = data.begin(); end != data.end(); ++end)
        CHECK(failure(Bytes(data.begin(), end), 1, 4, 1) == "short_ace_payload");
    CHECK(failure({1, 0, 0x38}, 1, 0, 0) == "invalid_ace_stream_layout");
    CHECK(failure(metadata(7), 2, 3, 1) == "invalid_ace_stream_layout");
    CHECK(failure(metadata(14, 0x11), 0, 1, 0) == "invalid_ace_stream_layout"); // Two centres, no pair.
    CHECK(failure(metadata(3), 4, 1, 0) == "invalid_ace_stream_layout"); // Missing LFE.
    CHECK(failure(metadata(9), 1, 5, 1) == "invalid_ace_profile2_layout");
    CHECK(failure(metadata(8), 2, 4, 1) == "invalid_ace_profile2_layout");
    CHECK(failure(metadata(10), 4, 9, 2) == "invalid_ace_profile2_layout");
    CHECK(failure(metadata(14, 0x100b), 1, 1, 2) == "invalid_ace_profile2_layout");
    CHECK(failure(metadata(14, 0), 0, 0, 0) == "invalid_ace_channel_mask");
    CHECK(failure(metadata(15, 0x80000003), 1, 1, 0) == "invalid_ace_channel_mask");
    CHECK(failure(metadata(15, 0x40020), 0, 2, 0) == "unsupported_ace_speaker");
    CHECK(failure({1, 0, 0x3c}, 1, 4, 1) == "short_dts_uhd_object_metadata");
    // Four zero scale flags, representation type 1, layout 1. Treating it
    // as an ordinary short stereo record would lose the matrix semantics.
    CHECK(failure({1, 0, 0x88}, 0, 1, 0) == "unsupported_ace_metadata_prefix");
    CHECK(failure({1, 0, 0x88, 0xcd}, 0, 1, 0) == "unsupported_ace_metadata_prefix");
    // The long form of 0x81 would name a mono layout. Only the short
    // stereo form fits, regardless of the nonzero reserved suffix.
    CHECK(read_layout({1, 0, 0x81, 0xcd}, 0, 1, 0).size() == 2);
    CHECK(failure({1, 0x80, 0}, 1, 0, 0) == "invalid_ace_presentation_index");
    CHECK(failure({2, 0, 0}, 1, 0, 0) == "unsupported_ace_metadata_chunk");
    CHECK(failure({1, 0x40, 0}, 1, 0, 0) == "short_ace_payload");
    CHECK(failure({1, 0x20, 0}, 1, 0, 0) == "unsupported_ace_presentation");
}
} // namespace

int main() try {
    beds();
    object_gain();
    inline_loudness();
    rem_headers();
    rem_coefficients();
    routing();
    partial_routing();
    invalid();
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
