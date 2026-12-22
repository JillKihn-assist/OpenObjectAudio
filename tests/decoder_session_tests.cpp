// SPDX-License-Identifier: Apache-2.0
#include <ooa/decoder_session.hpp>
#include "fixtures/ffmpeg/dependent_frame.hpp"
#ifdef OOA_TEST_ETSI_HEADER
#include OOA_TEST_ETSI_HEADER
#endif

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace ooa;
using Bytes = std::vector<std::uint8_t>;
using Status = DecoderStatus;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + " " #expr); } while (false)

Bytes chain(Bytes a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
Bytes repeat(const Bytes& a, int count) {
    Bytes out;
    for (int i = 0; i < count; ++i) out.insert(out.end(), a.begin(), a.end());
    return out;
}
Bytes independent_id(Bytes frame, unsigned id) {
    eac3_fixture::write(frame, 18, 3, id);
    eac3_fixture::update_crc(frame);
    return frame;
}
std::unique_ptr<DecoderSession> create(DecoderInputMode mode = DecoderInputMode::access_unit, unsigned source = 0) {
    auto [status, decoder] = DecoderSession::create({mode, DecoderIntent::base_audio, 2, source});
    CHECK(status == Status::ok && decoder);
    return std::move(decoder);
}
const DecoderStreamConfig& config(DecoderSession& decoder) {
    const auto r = decoder.receive();
    CHECK(r.status == Status::config_changed && !r.frame);
    CHECK(decoder.pending_config());
    return *decoder.pending_config();
}
void expect_pcm(const DecodedBaseFrame& expected, const DecoderSessionFrame& got) {
    const auto& a = expected.scene->data();
    const auto& b = got.base->scene->data();
    CHECK(a.info.sample_rate == b.info.sample_rate && a.info.start_sample == b.info.start_sample);
    CHECK(a.planes.size() == b.planes.size() && a.blobs.size() == b.blobs.size());
    for (std::size_t i = 0; i < a.planes.size(); ++i)
        CHECK(a.planes[i].id == b.planes[i].id && a.planes[i].samples == b.planes[i].samples);
    for (std::size_t i = 0; i < a.blobs.size(); ++i)
        CHECK(a.blobs[i].source_bit_offset == b.blobs[i].source_bit_offset && a.blobs[i].bytes == b.blobs[i].bytes);
}
void short_groups() {
    const auto group = eac3_fixture::mono_frame(2, true, false).bytes;
    auto au = repeat(group, 3);
    FfmpegEac3Decoder direct({}, 2, 0);
    auto expected = direct.decode(au, 0, 300);
    CHECK(expected && expected.frames.size() == 3);
    auto d = create();
    CHECK(d->receive().status == Status::need_input);
    CHECK(d->push({au, 2, 300, DecoderTime{-7, 3, 2000}, DecoderTime{-10, 1, 1000}}).consumed_bytes == au.size());
    std::ranges::fill(au, 0x23);
    CHECK(d->push({au, 2}).status == Status::need_output);
    const auto& f = config(*d);
    CHECK(f.start_sample == 0 && f.base_layout.front().role == SpeakerRole::centre && f.byte_offset == 300);
    CHECK(d->accept_config(f.config_id + 1, 2) == Status::invalid_argument);
    CHECK(d->accept_config(f.config_id, 4) == Status::invalid_argument);
    CHECK(d->finish() == Status::ok && d->finish() == Status::ok);
    CHECK(d->push({au, 2}).status == Status::invalid_state);
    const auto first_id = f.config_id;
    CHECK(&config(*d) == &f && d->accept_config(first_id, 2) == Status::ok);
    std::shared_ptr<const DecoderSessionFrame> held;
    for (int i = 0; i < 3; ++i) {
        auto r = d->receive();
        CHECK(r.status == Status::ok && r.frame && r.frame->info.start_sample == i * 512);
        auto& out = *r.frame;
        expect_pcm(expected.frames[i], out);
        CHECK(out.sequence == static_cast<unsigned>(i) && out.config_id == first_id && !out.bound);
        CHECK(out.base->source_byte_offset == 300 + i * group.size());
        CHECK(!out.info.codec_valid.begin && !out.info.codec_valid.end);
        CHECK(out.source_pts->ticks == -7 && out.source_dts->ticks == -10);
        const auto t = *out.media_time;
        CHECK(t.ticks * t.num * 48000 == (-504 + i * 512) * t.den);
        if (!held) held = r.frame;
    }
    CHECK(d->receive().status == Status::end && d->receive().status == Status::end);
    CHECK(d->reset(2) == Status::invalid_argument && d->reset(3) == Status::ok);
    au = repeat(group, 3);
    CHECK(d->push({au, 2}).status == Status::invalid_argument);
    CHECK(d->push({au, 3, {}, DecoderTime{1, -1, 1000}}).status == Status::invalid_argument);
    CHECK(d->push({au, 3}).status == Status::ok);
    const auto& fresh = config(*d);
    CHECK(fresh.config_id != first_id && d->accept_config(first_id, 3) == Status::invalid_argument);
    d.reset();
    expect_pcm(expected.frames[0], *held);
}

void short_group_timestamps() {
    const std::array<std::optional<std::uint8_t>, 1> later_gain{};
    const auto primary = eac3_fixture::channel_frame(2, false, 6000, false, {}, {}, {.later_dynrng = later_gain});
    const auto secondary = independent_id(eac3_fixture::mono_frame(2, true, true).bytes, 1);
    constexpr std::uint64_t start_byte = 100;
    for (bool swapped : {false, true}) {
        auto bytes = chain(primary, secondary);
        if (swapped)
            for (std::size_t i = 0; i < bytes.size(); i += 2) std::swap(bytes[i], bytes[i + 1]);
        const auto group = std::span(bytes);
        auto d = create(DecoderInputMode::byte_stream, 1);
        CHECK(d->push({group.first(primary.size()), 2, start_byte, DecoderTime{-800, 1, 48000},
                       DecoderTime{-810, 1, 48000}}).consumed_bytes == primary.size());
        const auto selected = group.subspan(primary.size());
        CHECK(d->push({selected, 2, {}, DecoderTime{88, 1, 48000}}).status == Status::invalid_argument);
        CHECK(d->push({selected, 2}).consumed_bytes == selected.size());
        // A fragmented ID 0 header carries the new clock anchor inside this AU.
        CHECK(d->push({group.first(1), 2, {}, DecoderTime{-23, 1, 48000},
                       DecoderTime{-28, 1, 48000}}).consumed_bytes == 1);
        for (std::size_t pos = 1; pos < group.size();) {
            const auto piece = group.subspan(pos, std::min<std::size_t>(17, group.size() - pos));
            const auto pushed = d->push({piece, 2});
            CHECK(pushed.status == Status::ok && pushed.consumed_bytes == piece.size());
            pos += pushed.consumed_bytes;
        }
        CHECK(d->push({group, 2}).consumed_bytes == group.size());
        CHECK(d->receive().status == Status::need_input);
        CHECK(d->finish() == Status::ok);
        const auto& pending = config(*d);
        CHECK(pending.source_id == 1 && pending.presentation_id == 2 && pending.signal_count == 1);
        CHECK(pending.byte_offset == start_byte + primary.size() && pending.media_time &&
              pending.media_time->ticks == -800);
        CHECK(d->accept_config(pending.config_id, 2) == Status::ok);
        constexpr std::array media_ticks{-800, -23, 489};
        for (unsigned i = 0; i < media_ticks.size(); ++i) {
            const auto out = d->receive().frame;
            const auto selected_offset = start_byte + i * group.size() + primary.size();
            CHECK(out && out->source_id == 1 && out->presentation_id == 2 && out->base->access_unit == 0);
            CHECK(out->base->source_byte_offset == selected_offset && out->base->metadata_owner_byte_offset == selected_offset);
            CHECK(out->info.start_sample == i * 512 && out->info.sample_count == 512 && out->media_time &&
                  out->media_time->ticks == media_ticks[i] && out->media_time->den == 48000);
            CHECK(out->source_pts && out->source_pts->ticks == (i == 0 ? -800 : -23));
            CHECK(out->source_dts && out->source_dts->ticks == (i == 0 ? -810 : -28));
            for (const auto& blob : out->base->scene->data().blobs)
                CHECK(blob.source_byte_offset == selected_offset && blob.word_swapped == swapped);
            CHECK(!out->base->scene->data().blobs.empty());
        }
        CHECK(d->receive().status == Status::end);
    }
}

void programme_lifecycle() {
    const auto mono = eac3_fixture::channel_frame(1, false, 6000);
    const auto stereo = eac3_fixture::channel_frame(2, false, 14000);
    std::array sessions{create(), create(DecoderInputMode::access_unit, 1)};
    FfmpegEac3Decoder first_reference({}, 2), second_reference({}, 2);
    const std::array reference{&first_reference, &second_reference};
    std::array<std::uint64_t, 2> epoch{2, 2}, config_id{};
    std::uint64_t origin = 640;
    for (unsigned au = 0; au < 3; ++au) {
        const auto& primary = au == 0 ? mono : stereo;
        const auto& secondary = au == 2 ? mono : stereo;
        const auto group = chain(primary, independent_id(secondary, 1));
        const auto bytes = repeat(group, 6);
        for (unsigned source = 0; source < sessions.size(); ++source) {
            CHECK(sessions[source]->push({bytes, epoch[source], origin}).consumed_bytes == bytes.size());
            if (au == 2) CHECK(sessions[source]->finish() == Status::ok);
        }
        for (unsigned source = 0; source < sessions.size(); ++source) {
            auto& session = *sessions[source];
            const auto& original = source ? secondary : primary;
            const auto selected_offset = origin + (source ? primary.size() : 0);
            if (au == 0 || au == source + 1) {
                const auto& pending = config(session);
                CHECK(pending.source_id == source && pending.presentation_id == source + 1);
                CHECK(pending.byte_offset == selected_offset && pending.start_sample == 1536 * au);
                CHECK(pending.config_id > config_id[source]);
                config_id[source] = pending.config_id;
                if (au > 0) {
                    CHECK(session.accept_config(config_id[source], epoch[source]) == Status::invalid_argument);
                    ++epoch[source];
                    reference[source]->reset(epoch[source], 1536 * au);
                }
                CHECK(session.accept_config(config_id[source], epoch[source]) == Status::ok);
            }
            const auto expected = reference[source]->decode(repeat(original, 6), au, selected_offset);
            CHECK(expected && expected.frames.size() == 6);
            for (unsigned i = 0; i < expected.frames.size(); ++i) {
                const auto out = session.receive().frame;
                CHECK(out && out->source_id == source && out->presentation_id == source + 1);
                CHECK(out->base->source_byte_offset == selected_offset + i * group.size() && out->base->access_unit == au);
                CHECK(out->config_id == config_id[source] && out->info.epoch == epoch[source]);
                expect_pcm(expected.frames[i], *out);
            }
            CHECK(session.receive().status == (au == 2 ? Status::end : Status::need_input));
        }
        origin += bytes.size();
    }
}

void multi_dependent_lifecycle() {
    using eac3_fixture::channel_frame;
    const std::array<std::optional<std::uint8_t>, 2> extra{};
    const auto primary = channel_frame(1, false, 3000, false, {}, {}, {.later_dynrng = extra});
    const auto selected = channel_frame(2, false, 6000, false, {}, {}, {.later_dynrng = extra, .substream_id = 1});
    auto last = channel_frame(1, false, 14000, true, 0x1000, {}, {.later_dynrng = extra, .substream_id = 1});
    eac3_fixture::put_auxiliary_data(last, eac3_fixture::two_slot_emdf);
    const auto make_au = [&](std::uint16_t replace) {
        auto intermediate = channel_frame(1, false, 10000, true, replace, {},
                                          {.later_dynrng = extra, .last_dependent = false});
        eac3_fixture::put_auxiliary_data(intermediate, eac3_fixture::two_slot_emdf);
        return repeat(chain(chain(chain(primary, selected), intermediate), last), 2);
    };
    const auto left = make_au(0x8000), right = make_au(0x2000);
    constexpr std::uint64_t origin = 730;
    constexpr std::array roles{SpeakerRole::front_left, SpeakerRole::front_right, SpeakerRole::surround_left};
    const DecoderTime first_pts{-97, 1, 48000}, changed_pts{4093, 1, 48000};
    auto [status, session] = DecoderSession::create({.intent = DecoderIntent::inspect, .initial_epoch = 2, .source_id = 1});
    CHECK(status == Status::ok);

    const auto push = [&](const Bytes& bytes, std::uint64_t epoch, std::uint64_t offset, DecoderTime pts) {
        const auto r = session->push({bytes, epoch, offset, pts});
        CHECK(r.status == Status::ok && r.consumed_bytes == bytes.size());
    };
    const auto check_config = [&](unsigned au, std::uint64_t offset, DecoderTime pts) {
        const auto& pending = config(*session);
        CHECK(pending.source_id == 1 && pending.presentation_id == 2 && pending.access_unit == au);
        CHECK(pending.start_sample == 1536 * au && pending.byte_offset == offset + primary.size());
        CHECK(pending.media_time && pending.media_time->ticks == pts.ticks && pending.media_time->den == pts.den);
        CHECK(pending.signal_count == roles.size() && std::ranges::equal(pending.base_layout, roles, {}, &Speaker::role));
        return pending.config_id;
    };
    const auto receive_au = [&](std::uint64_t id, std::uint64_t epoch, unsigned au, std::uint64_t offset, DecoderTime pts) {
        std::array<std::shared_ptr<const DecoderSessionFrame>, 2> frames;
        const auto group_bytes = left.size() / frames.size();
        for (unsigned i = 0; i < frames.size(); ++i) {
            const auto r = session->receive();
            CHECK(r.status == Status::ok && r.frame && r.frame->base);
            const auto& frame = *r.frame;
            const auto group_offset = offset + group_bytes * i;
            const auto owner = group_offset + group_bytes - last.size();
            CHECK(frame.config_id == id && frame.source_id == 1 && frame.presentation_id == 2);
            CHECK(frame.sequence == 2 * au + i && frame.info.epoch == epoch && frame.base->access_unit == au);
            CHECK(frame.info.start_sample == 1536 * au + 768 * i && frame.info.sample_count == 768);
            CHECK(frame.source_pts && frame.source_pts->ticks == pts.ticks && frame.media_time);
            const auto media = *frame.media_time;
            CHECK(media.ticks * media.num * pts.den == (pts.ticks + 768 * i) * media.den);
            CHECK(frame.base->time_group_byte_offset == group_offset &&
                  frame.base->source_byte_offset == group_offset + primary.size());
            CHECK(frame.base->metadata_owner_byte_offset == owner && frame.carrier == JocCarrierStatus::ok);
            CHECK(frame.inspect_joc_source && frame.inspect_oamd_source && frame.inspect_native && !frame.bound);
            CHECK(frame.inspect_joc_source->blob().source_byte_offset == owner &&
                  frame.inspect_oamd_source->blob().source_byte_offset == owner);
            const auto& region = frame.base->regions.at(frame.inspect_oamd_source->region_index);
            CHECK(region.stream_type == Eac3StreamType::dependent && region.substream_id == 1);
            CHECK(std::ranges::equal(frame.inspect_oamd_source->blob().bytes, eac3_fixture::two_slot_emdf));
            const auto& bed = std::get<DirectSpeakers>(frame.base->scene->data().elements.at(0).content);
            CHECK(std::ranges::equal(bed.layout, roles, {}, &Speaker::role));
            frames[i] = r.frame;
        }
        return frames;
    };

    push(left, 2, origin, first_pts);
    const auto first = check_config(0, origin, first_pts);
    CHECK(session->accept_config(first, 2) == Status::ok);
    const auto original = receive_au(first, 2, 0, origin, first_pts);
    CHECK(session->receive().status == Status::need_input);

    const auto next_origin = origin + left.size();
    push(right, 2, next_origin, changed_pts);
    const auto changed = check_config(1, next_origin, changed_pts);
    CHECK(changed != first && session->accept_config(changed, 2) == Status::invalid_argument);
    CHECK(session->finish() == Status::ok && check_config(1, next_origin, changed_pts) == changed);
    CHECK(session->accept_config(changed, 3) == Status::ok);
    const auto switched = receive_au(changed, 3, 1, next_origin, changed_pts);
    const auto& left_pcm = original[0]->base->scene->data().planes;
    const auto& right_pcm = switched[0]->base->scene->data().planes;
    CHECK(left_pcm[0].samples == right_pcm[1].samples && left_pcm[0].samples != right_pcm[0].samples);
    CHECK(session->receive().status == Status::end);

    CHECK(session->reset(4) == Status::ok);
    push(left, 4, origin, first_pts);
    const auto replay = check_config(0, origin, first_pts);
    CHECK(replay != first && session->accept_config(replay, 4) == Status::ok);
    const auto repeated = receive_au(replay, 4, 0, origin, first_pts);
    for (std::size_t i = 0; i < repeated.size(); ++i) expect_pcm(*original[i]->base, *repeated[i]);

    auto corrupt = left;
    corrupt.back() ^= 1; // CRC of D1 in the second group of the AU.
    push(corrupt, 4, next_origin, changed_pts);
    const auto failure = session->receive();
    CHECK(failure.status == Status::corrupt && !failure.frame && !session->pending_config());
    const auto& diagnostic = session->diagnostic();
    CHECK(diagnostic.stage == DecoderStage::base && diagnostic.access_unit == 1 && diagnostic.sample == 1536);
    const auto failed_group_source = next_origin + corrupt.size() / 2 + primary.size();
    CHECK(diagnostic.byte_offset == failed_group_source && diagnostic.backend &&
          diagnostic.backend->status == Eac3DecodeStatus::corrupt_audio);
    CHECK(session->receive().status == Status::invalid_state && session->finish() == Status::invalid_state);
    CHECK(session->reset(5) == Status::ok);
    push(left, 5, origin, first_pts);
    const auto recovered = check_config(0, origin, first_pts);
    CHECK(session->accept_config(recovered, 5) == Status::ok);
    const auto final = receive_au(recovered, 5, 0, origin, first_pts);
    for (std::size_t i = 0; i < final.size(); ++i) expect_pcm(*original[i]->base, *final[i]);
}

void byte_boundaries() {
    auto mono = eac3_fixture::mono_frame(6, true, true).bytes;
    const auto stereo = eac3_fixture::channel_frame(2, false, 1234);
    const auto stereo_au = repeat(stereo, 6);
    auto d = create(DecoderInputMode::byte_stream);
    auto buf = chain(mono, stereo);
    auto result = d->push({buf, 2, 100, DecoderTime{-1, 1, 48000}});
    CHECK(result.status == Status::ok && result.consumed_bytes == buf.size());
    const auto& first = config(*d);
    CHECK(first.signal_count == 1 && d->accept_config(first.config_id, 2) == Status::ok);
    CHECK(d->receive().frame->info.sample_count == 1536);
    auto suffix = std::span(stereo_au).subspan(stereo.size());
    CHECK(d->push({suffix, 2, 100 + buf.size()}).consumed_bytes == suffix.size());
    CHECK(d->finish() == Status::ok);
    const auto& changed = config(*d);
    CHECK(changed.signal_count == 2 && changed.start_sample == 1536 && changed.byte_offset == 100 + mono.size());
    CHECK(changed.media_time && changed.media_time->ticks == 1535 && changed.media_time->den == 48000);
    CHECK(d->accept_config(changed.config_id, 2) == Status::invalid_argument);
    CHECK(d->accept_config(changed.config_id, 7) == Status::ok);
    FfmpegEac3Decoder direct({}, 7, 1536);
    auto expected = direct.decode(stereo_au, 1, 100 + mono.size());
    for (const auto& frame : expected.frames) {
        auto r = d->receive();
        CHECK(r.frame && r.frame->info.epoch == 7 && r.frame->base->scene->data().info.epoch == 7);
        expect_pcm(frame, *r.frame);
    }
    CHECK(d->receive().status == Status::end);
    // Two complete format boundaries are accepted before the first acknowledgement and EOF.
    auto other = eac3_fixture::mono_frame(6, false, false, true).bytes;
    auto mixed = chain(chain(mono, other), mono);
    d = create(DecoderInputMode::byte_stream);
    CHECK(d->push({mixed, 2}).consumed_bytes == mixed.size());
    CHECK(d->finish() == Status::ok);
    auto id = config(*d).config_id;
    CHECK(d->accept_config(id, 2) == Status::ok);
    CHECK(d->receive().frame->base->metadata_owner_byte_offset == mono.size());
    auto id2 = config(*d).config_id;
    CHECK(id != id2 && d->accept_config(id2, 5) == Status::ok);
    auto out = d->receive();
    CHECK(out.frame && out.frame->base->metadata_owner_byte_offset == mono.size() + other.size());
    CHECK(d->receive().status == Status::end);
}

void ac3_with_extension() {
    const auto ac3 = eac3_fixture::ac3_mono();
    const auto dep = eac3_fixture::mono_frame(6, false, false, true);
    const auto au = chain(ac3, dep.bytes);
    const auto data = repeat(au, 3);
    auto d = create(DecoderInputMode::byte_stream);
    FfmpegEac3Decoder direct({}, 2);
    std::size_t consumed = 0, frames = 0;
    bool closed = false;
    while (true) {
        auto r = d->receive();
        if (r.status == Status::end) break;
        if (r.status == Status::need_input) {
            CHECK(!closed);
            if (consumed == data.size()) { CHECK(d->finish() == Status::ok); closed = true; }
            else {
                auto packet = std::span(data).subspan(consumed);
                auto prefix = packet.first(std::min<std::size_t>(17, packet.size()));
                auto pushed = d->push({prefix, 2, consumed});
                CHECK(pushed.status == Status::ok && pushed.consumed_bytes > 0);
                consumed += pushed.consumed_bytes;
            }
        } else if (r.status == Status::config_changed) {
            CHECK(d->accept_config(d->pending_config()->config_id, 2) == Status::ok);
        } else {
            CHECK(r.frame && r.frame->base->metadata_owner_byte_offset == frames * au.size() + ac3.size());
            auto expected = direct.decode(au, frames, frames * au.size());
            CHECK(expected);
            expect_pcm(expected.frames.front(), *r.frame);
            ++frames;
        }
    }
    CHECK(frames == 3 && consumed == data.size());
}

void errors_and_epochs() {
    const auto a = eac3_fixture::mono_frame(6, false, false).bytes;
    const auto two_programmes = chain(a, independent_id(a, 1));
    auto d = create(DecoderInputMode::access_unit, 1);
    CHECK(d->push({a, 2, 90}).consumed_bytes == a.size());
    CHECK(d->receive().status == Status::unsupported && !d->pending_config());
    CHECK(d->diagnostic().stage == DecoderStage::base && d->diagnostic().backend &&
          d->diagnostic().access_unit == 0 && d->diagnostic().sample == 0);
    CHECK(d->diagnostic().backend->detail == static_cast<int>(Eac3SubstreamIssue::presentation_not_found));
    CHECK(d->receive().status == Status::invalid_state && d->finish() == Status::invalid_state);
    CHECK(d->reset(3) == Status::ok);
    CHECK(d->push({a, 3, std::numeric_limits<std::uint64_t>::max()}).status == Status::invalid_argument);
    CHECK(d->push({two_programmes, 3, {}, DecoderTime{std::numeric_limits<std::int64_t>::max(), 1, 48000}}).status == Status::ok);
    const auto& recovered = config(*d);
    CHECK(recovered.source_id == 1 && recovered.presentation_id == 2 && recovered.start_sample == 0);
    CHECK(d->accept_config(recovered.config_id, 3) == Status::ok);
    const auto first = d->receive().frame;
    CHECK(first && first->source_id == 1 && first->info.epoch == 3 && first->info.start_sample == 0);
    CHECK(first->media_time && first->media_time->ticks == std::numeric_limits<std::int64_t>::max());
    CHECK(d->push({two_programmes, 3}).status == Status::ok && d->receive().status == Status::limit_exceeded);
    CHECK(d->diagnostic().stage == DecoderStage::timeline);
    d = create(DecoderInputMode::byte_stream);
    const auto bytes = std::span(a);
    CHECK(d->push({bytes.first(5), 2, 700, DecoderTime{5, 1, 6}}).consumed_bytes == 5);
    CHECK(d->push({bytes.subspan(5), 2, 705, DecoderTime{6, 1, 6}}).status == Status::invalid_argument);
    CHECK(d->push({bytes.subspan(5, 30), 2, 706}).status == Status::invalid_argument);
    CHECK(d->push({bytes.subspan(5, 30), 2, 705}).consumed_bytes == 30);
    CHECK(d->finish() == Status::ok && d->receive().status == Status::truncated);
    CHECK(d->diagnostic().byte_offset == 700 && d->diagnostic().detail == static_cast<int>(Eac3Error::truncated_frame));
    CHECK(d->reset(4) == Status::ok);
    const auto half = eac3_fixture::mono_frame(3, true, true).bytes;
    CHECK(d->push({half, 4, 800}).consumed_bytes == half.size());
    CHECK(d->finish() == Status::ok && d->receive().status == Status::truncated);
    CHECK(d->diagnostic().byte_offset == 800 + half.size());
    CHECK(d->reset(5) == Status::ok);
    Bytes bad(250);
    auto failure = d->push({bad, 5, 122});
    CHECK(failure.status == Status::corrupt && failure.consumed_bytes == 6);
    CHECK(d->diagnostic().byte_offset == 122);
    CHECK(DecoderSession::create({.source_id = 7}).first == Status::ok);
    CHECK(DecoderSession::create({.source_id = 8}).first == Status::unsupported);
}

void backend_continuity() {
    const auto seed = eac3_fixture::channel_frame(2, false, 10000, false, {}, {}, {.dither_only = true});
    const auto au = repeat(seed, 6);
    FfmpegEac3Decoder reference({}, 8), relabel({}, 8), restarted({}, 9, 1536);
    CHECK(reference.decode(au, 0, 0) && relabel.decode(au, 0, 0));
    relabel.set_epoch(9);
    auto a = reference.decode(au, 1, au.size());
    auto b = relabel.decode(au, 1, au.size());
    auto c = restarted.decode(au, 1, au.size());
    CHECK(a && b && c && a.frames.size() == b.frames.size());
    bool history_observable = false;
    for (std::size_t i = 0; i < a.frames.size(); ++i) {
        const auto& before = a.frames[i].scene->data();
        const auto& after = b.frames[i].scene->data();
        CHECK(before.info.epoch == 8 && after.info.epoch == 9 && after.info.start_sample == before.info.start_sample);
        for (std::size_t j = 0; j < before.planes.size(); ++j) {
            CHECK(before.planes[j].samples == after.planes[j].samples);
            history_observable |= before.planes[j].samples != c.frames[i].scene->data().planes[j].samples;
        }
    }
    CHECK(history_observable);
}
#ifdef OOA_TEST_ETSI_HEADER
DecoderTables tables() {
    namespace t = etsi_ts103420;
    return {{t::joc_huff_code_coarse_generic, t::joc_huff_code_fine_generic,
             t::joc_huff_code_coarse_coeff_sparse, t::joc_huff_code_fine_coeff_sparse,
             t::joc_huff_code_5ch_pos_index_sparse, t::joc_huff_code_7ch_pos_index_sparse}, t::prot64};
}
Bytes hex_bytes(std::string_view text) {
    Bytes bytes;
    for (std::size_t i = 0; i < text.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(text.substr(i, 2)), nullptr, 16)));
    return bytes;
}

Bytes mono_with_payloads(const Bytes& oamd, const Bytes& joc = {}, unsigned joc_group = 2) {
    // TS 102 366 H.2.1: group the payloads only when both are present.
    Bytes container(oamd.size() + joc.size() + 16);
    int bit = 0;
    const auto put = [&](int width, unsigned v) {
        eac3_fixture::write(container, bit, width, v);
        bit += width;
    };
    put(16, 0x5838); put(16, 0); put(5, 0);
    const bool grouped = !oamd.empty() && !joc.empty();
    const auto emit = [&](unsigned id, const Bytes& payload, unsigned group) {
        if (payload.empty()) return;
        put(5, id); put(2, 0); put(1, grouped);
        if (grouped) put(3, group << 1);
        put(2, 1); put(9, 2 * payload.size());
        for (auto byte : payload) put(8, byte);
    };
    emit(11, oamd, 2);
    emit(14, joc, joc_group);
    put(5, 0); put(4, 4); put(8, 0);
    container.resize((bit + 7) / 8);
    eac3_fixture::write(container, 16, 16, container.size() - 4);
    auto bytes = eac3_fixture::mono_frame(6, false, false).bytes;
    eac3_fixture::put_auxiliary_data(bytes, container);
    return bytes;
}

Bytes topology_mismatch() {
    // First syncframe from encoding 1536 silent 5.1 samples at 48 kHz with
    // FFmpeg's eac3 encoder at 32 kbit/s. Extend the auxiliary region for EMDF.
    auto au = hex_bytes(
        "0b77003f3f87c000200000000200000002581f00040404010101004040401010"
        "1004040418f9f3e7cf9f3e7cf9f3e7dff3abe7cf9f3e7cf9f3e7c7fceaf9f3e7"
        "cf9f3e7cf9f1ff3abe7cf9f3e7cf9f3e7c7fceaf9f3e7cf9f3e7cf9f1ff3abe7"
        "cf9f3e7cf9f3e7c7fcea01ad0035a006b400d6801ad0035a0000000000002ec6"
    );
    au.resize(au.size() + eac3_fixture::two_slot_emdf.size() + 4);
    eac3_fixture::write(au, 21, 11, au.size() / 2 - 1);
    eac3_fixture::put_auxiliary_data(au, eac3_fixture::two_slot_emdf);
    return au;
}

void strict_scene() {
    auto [s, d] = DecoderSession::create({.intent = DecoderIntent::complete_scene}, tables());
    CHECK(s == Status::ok);
    const auto a = eac3_fixture::mono_frame(6, false, false).bytes;
    CHECK(d->push({a, 0}).status == Status::ok);
    CHECK(d->receive().status == Status::binding_unresolved);
    CHECK(d->diagnostic().stage == DecoderStage::carrier);
    auto mono = eac3_fixture::mono_with_joc_oamd();
    CHECK(d->reset(2) == Status::ok && d->push({mono, 2}).status == Status::ok);
    CHECK(d->receive().status == Status::unsupported && !d->pending_config());
    CHECK(d->diagnostic().stage == DecoderStage::reconstruction &&
          d->diagnostic().detail == static_cast<int>(JocSignalStatus::incompatible_base_layout));
    auto [status, inspect] = DecoderSession::create({.intent = DecoderIntent::inspect}, tables());
    CHECK(status == Status::ok && inspect->push({mono, 0}).status == Status::ok);
    CHECK(inspect->accept_config(config(*inspect).config_id, 0) == Status::ok);
    auto out = inspect->receive();
    CHECK(out.frame && out.frame->inspect_native && out.frame->inspect_native->program.slots.size() == 2);
    CHECK(out.frame->inspect_parameters && out.frame->inspect_parameters->objects.size() == 2 && !out.frame->bound);

    const auto mismatch = topology_mismatch();
    CHECK(d->reset(3) == Status::ok && d->push({mismatch, 3, 500}).status == Status::ok);
    CHECK(d->receive().status == Status::binding_unresolved && !d->pending_config());
    CHECK(d->diagnostic().stage == DecoderStage::binding && d->diagnostic().byte_offset == 500);
    CHECK(d->diagnostic().detail == static_cast<int>(JocBindingStatus::unexpected_lfe));

    // The paired JOC begins at normalized syncframe bit 6013, inside a nonaligned auxiliary field.
    eac3_fixture::write(mono, 6013, 3, 7);
    eac3_fixture::update_crc(mono);
    CHECK(d->reset(4) == Status::ok && d->push({mono, 4, 125}).status == Status::ok);
    CHECK(d->receive().status == Status::unsupported);
    CHECK(d->diagnostic().stage == DecoderStage::joc && d->diagnostic().byte_offset == 125);
    CHECK(d->diagnostic().bit_offset == 6013);
    CHECK(inspect->push({mono, 0, 125}).status == Status::ok);
    auto damaged = inspect->receive();
    CHECK(damaged.frame && damaged.frame->inspect_native && !damaged.frame->inspect_parameters);
    CHECK(damaged.frame->inspect_joc_error == JocDecodeError::reserved_downmix);
    CHECK(damaged.frame->inspect_joc_error_bit == 6013 && !damaged.frame->inspect_oamd_error_bit);

}

void independent_inspection() {
    auto [status, inspector] = DecoderSession::create({.intent = DecoderIntent::inspect}, tables());
    CHECK(status == Status::ok);
    std::uint64_t offset{};
    auto inspect = [&](const Bytes& bytes) {
        const auto at = offset;
        offset += bytes.size();
        CHECK(inspector->push({bytes, 0, at}).status == Status::ok);
        auto r = inspector->receive();
        if (r.status == Status::config_changed) {
            CHECK(inspector->accept_config(inspector->pending_config()->config_id, 0) == Status::ok);
            r = inspector->receive();
        }
        CHECK(r.frame && !r.frame->bound && r.frame->base->source_byte_offset == at);
        return r.frame;
    };
    // Change the JOC ID in the paired fixture, retaining the unique OAMD in the selected owner.
    auto single = eac3_fixture::mono_with_joc_oamd();
    FfmpegEac3Decoder backend;
    auto decoded = backend.decode(single, 0, 0);
    CHECK(decoded);
    const auto selected = select_joc_payloads(decoded.frames.front());
    CHECK(selected.pair && selected.oamd && selected.joc);
    const auto& o = *selected.oamd;
    const auto oamd_start = o.blob().source_bit_offset + o.payload.data.start_bit;
    eac3_fixture::write(single, oamd_start + o.payload.data.bit_count, 5, 13);
    eac3_fixture::update_crc(single);
    auto native = inspect(single);
    CHECK(native->carrier == JocCarrierStatus::missing_joc && native->inspect_native && !native->inspect_joc_source);
    CHECK(native->inspect_oamd_source && native->inspect_origin->source_bit_offset == oamd_start);
    CHECK(native->inspect_native->program.slots.size() == 2);

    const auto seed = hex_bytes("01085ca6032889b6cc2000a274a0");
    const auto reuse = hex_bytes("01085ca6032889b6cc2000a068");
    CHECK(inspect(mono_with_payloads(seed))->inspect_native);
    auto inherited = inspect(mono_with_payloads(reuse));
    const auto divergence = [](const OamdFrame& f) {
        return std::get<OamdObjects>(f.elements.front().data).updates.front().objects.front().divergence;
    };
    CHECK(divergence(*inherited->inspect_native).origin == OamdOrigin::previous_update);
    CHECK(divergence(*inherited->inspect_native).value == .825506);

    auto joc = hex_bytes("008800020202b80a80");
    auto next_joc = [&](unsigned sequence) {
        eac3_fixture::write(joc, 20, 10, sequence);
        return inspect(mono_with_payloads({}, joc));
    };
    auto first = next_joc(2);
    CHECK(first->carrier == JocCarrierStatus::missing_oamd && first->inspect_parameters && !first->inspect_origin);
    CHECK(first->inspect_joc_source && !first->inspect_oamd_source);
    CHECK(first->inspect_joc_source->blob().source_byte_offset == first->base->source_byte_offset);
    CHECK(first->inspect_parameters->sequence_count == 2 && first->inspect_parameters->reset_history);
    auto second = next_joc(3);
    CHECK(second->inspect_parameters && second->inspect_parameters->sequence_count == 3 && !second->inspect_parameters->reset_history);
    auto gap = inspect(mono_with_payloads(reuse));
    CHECK(gap->inspect_native && !divergence(*gap->inspect_native).value);
    CHECK(next_joc(4)->inspect_parameters->reset_history);

    auto broken = mono_with_payloads({0xff, 0xff});
    auto partial = inspect(broken);
    CHECK(partial->inspect_oamd_error && partial->inspect_oamd_error_bit && partial->inspect_oamd_source);
    CHECK(partial->inspect_origin && !partial->inspect_native && !partial->inspect_joc_source);
    CHECK(*partial->inspect_oamd_error_bit == partial->inspect_origin->source_bit_offset);

    // One dense row and one dynamic slot. Only the JOC sequence distinguishes
    // a fresh programme from a valid reuse of the preceding divergence.
    auto paired = [&](const Bytes& payload, unsigned sequence, unsigned group = 2) {
        auto row = hex_bytes("000800020300");
        eac3_fixture::write(row, 20, 10, sequence);
        return inspect(mono_with_payloads(payload, row, group));
    };
    const auto transition = [&](unsigned from, unsigned to, bool reset) {
        const auto before = paired(seed, from);
        const auto after = paired(reuse, to);
        CHECK(before->carrier == JocCarrierStatus::ok && before->inspect_native && before->inspect_parameters);
        CHECK(after->carrier == JocCarrierStatus::ok && after->inspect_native && after->inspect_parameters);
        CHECK(before->inspect_native->program.slots == after->inspect_native->program.slots);
        CHECK(after->inspect_parameters->reset_history == reset);
        const auto d = divergence(*after->inspect_native);
        if (reset) CHECK(d.origin == OamdOrigin::missing_predecessor && !d.value);
        else CHECK(d.origin == OamdOrigin::previous_update && d.value == .825506);
    };
    transition(2, 3, false);
    transition(2, 4, true);
    transition(2, 0, true);
    transition(0, 1, false);
    transition(1023, 1, false);

    CHECK(paired(seed, 2)->inspect_native);
    const auto invalid = inspect(mono_with_payloads(reuse, {0xe0}));
    CHECK(invalid->carrier == JocCarrierStatus::ok && invalid->inspect_joc_error == JocDecodeError::reserved_downmix);
    CHECK(invalid->inspect_native && divergence(*invalid->inspect_native).value == .825506);
    const auto resumed = paired(reuse, 3);
    CHECK(resumed->inspect_parameters && resumed->inspect_parameters->reset_history);
    CHECK(resumed->inspect_native && !divergence(*resumed->inspect_native).value);

    // A different group's counter cannot establish continuity for the
    // next pair, even when it happens to precede that pair's sequence.
    for (unsigned other : {0u, 8u}) {
        CHECK(paired(seed, 2)->inspect_native);
        const auto unrelated = paired(reuse, other, 1);
        CHECK(unrelated->carrier == JocCarrierStatus::different_groups && unrelated->inspect_parameters);
        CHECK(unrelated->inspect_parameters->reset_history && unrelated->inspect_native);
        CHECK(divergence(*unrelated->inspect_native).value == .825506);
        const auto restored = paired(reuse, 1);
        CHECK(restored->inspect_native);
        CHECK(divergence(*restored->inspect_native).origin == OamdOrigin::missing_predecessor);
    }
}

void inspect_source_epoch_and_storage() {
    auto [status, decoder] = DecoderSession::create({.intent = DecoderIntent::inspect, .initial_epoch = 5}, tables());
    CHECK(status == Status::ok);
    const auto mono = eac3_fixture::mono_with_joc_oamd();
    CHECK(decoder->push({mono, 5}).status == Status::ok);
    CHECK(decoder->accept_config(config(*decoder).config_id, 5) == Status::ok);
    CHECK(decoder->receive().frame->info.epoch == 5);
    const auto surround = topology_mismatch();
    CHECK(decoder->push({surround, 5}).status == Status::ok);
    CHECK(decoder->accept_config(config(*decoder).config_id, 9) == Status::ok);
    auto frame = decoder->receive().frame;
    CHECK(frame && frame->info.epoch == 9 && frame->inspect_origin->owner.epoch == 9);
    CHECK(frame->inspect_oamd_source && frame->inspect_joc_source);
    const auto oamd = *frame->inspect_oamd_source, joc = *frame->inspect_joc_source;
    CHECK(oamd.scene == frame->base->scene && joc.scene == frame->base->scene);
    decoder.reset();
    frame.reset();

    const auto check_payload = [](const JocCarrierPayload& source, const Bytes& expected) {
        const auto& bytes = source.blob().bytes;
        CHECK(source.scene->data().info.epoch == 9 && source.blob().access_unit == 1);
        CHECK(source.payload.data.bytes.data() == bytes.data() && source.payload.data.bytes.size() == bytes.size());
        CHECK(source.payload.data.bit_count == expected.size() * 8);
        auto reader = BitReader::from_range(source.payload.data);
        CHECK(reader);
        for (auto byte : expected) {
            std::uint64_t value{};
            CHECK(reader->read(8, value) && value == byte);
        }
    };
    check_payload(oamd, hex_bytes("03046c00051d205804094a42c02000"));
    check_payload(joc, hex_bytes("008800020202b80a80"));
}

void selected_scene_programme() {
    std::ifstream fixture(OOA_TEST_PROGRAMME_SCENE_PATH, std::ios::binary);
    CHECK(fixture);
    const auto room = independent_id(Bytes{std::istreambuf_iterator<char>(fixture), {}}, 1);
    const auto ac3 = eac3_fixture::ac3_mono();
    const auto paired = eac3_fixture::mono_with_joc_oamd();
    const auto ac3_and_room = chain(ac3, room);
    const auto paired_and_room = chain(paired, room);
    constexpr std::uint64_t origin = 513;
    const auto inspect_programme = [&](const Bytes& bytes, unsigned source) {
        auto [status, decoder] = DecoderSession::create({.intent = DecoderIntent::inspect, .source_id = source}, tables());
        CHECK(status == Status::ok && decoder->push({bytes, 0, origin}).consumed_bytes == bytes.size());
        const auto& pending = config(*decoder);
        CHECK(pending.source_id == source && pending.presentation_id == source + 1);
        CHECK(decoder->accept_config(pending.config_id, 0) == Status::ok);
        const auto frame = decoder->receive().frame;
        CHECK(frame && frame->source_id == source && frame->presentation_id == source + 1 && !frame->bound);
        return frame;
    };
    const auto plain = inspect_programme(ac3_and_room, 0);
    CHECK(plain->carrier == JocCarrierStatus::missing_both && !plain->base->eac3_extension_type_a);
    CHECK(!plain->inspect_joc_source && !plain->inspect_oamd_source);
    const auto tagged = inspect_programme(paired_and_room, 0);
    CHECK(tagged->carrier == JocCarrierStatus::ok && tagged->base->eac3_extension_type_a);
    CHECK(tagged->inspect_native && tagged->inspect_parameters);
    const auto selected = inspect_programme(paired_and_room, 1);
    CHECK(selected->carrier == JocCarrierStatus::ok && !selected->base->eac3_extension_type_a);
    CHECK(selected->inspect_native && selected->inspect_parameters && selected->inspect_origin);
    CHECK(selected->inspect_native->program.slots != tagged->inspect_native->program.slots);
    CHECK(selected->base->source_byte_offset == origin + paired.size());
    CHECK(selected->inspect_origin->source_byte_offset == selected->base->source_byte_offset);
    CHECK(selected->inspect_joc_source && selected->inspect_oamd_source);
    CHECK(selected->inspect_joc_source->blob().source_byte_offset == selected->base->source_byte_offset);
    CHECK(selected->inspect_oamd_source->blob().source_byte_offset == selected->base->source_byte_offset);

    const auto independent = independent_id(eac3_fixture::mono_frame(6, false, false).bytes, 1);
    auto dependent = eac3_fixture::mono_frame(6, false, false, true).bytes;
    eac3_fixture::put_auxiliary_data(dependent, eac3_fixture::two_slot_emdf);
    const auto attached = inspect_programme(chain(chain(ac3, independent), dependent), 1);
    const auto owner_offset = origin + ac3.size() + independent.size();
    CHECK(attached->base->source_byte_offset == origin + ac3.size() && attached->base->metadata_owner_byte_offset == owner_offset);
    CHECK(attached->carrier == JocCarrierStatus::ok && attached->inspect_native && attached->inspect_parameters);
    CHECK(attached->inspect_joc_source && attached->inspect_oamd_source && attached->inspect_origin);
    CHECK(attached->inspect_joc_source->blob().source_byte_offset == owner_offset && attached->inspect_origin->source_byte_offset == owner_offset);
    CHECK(attached->inspect_oamd_source->blob().source_byte_offset == owner_offset);

    const std::array packets{std::span(ac3_and_room), std::span(paired_and_room)};
    const std::array selected_offsets{origin + ac3.size(), origin + paired.size()};
    std::array<std::unique_ptr<DecoderSession>, 2> decoders;
    std::uint32_t delay{}, tail{};
    for (std::size_t i = 0; i < decoders.size(); ++i) {
        auto [status, decoder] = DecoderSession::create({.intent = DecoderIntent::complete_scene, .source_id = 1}, tables());
        CHECK(status == Status::ok && decoder->push({packets[i], 0, origin, DecoderTime{-67, 1, 48000}}).status == Status::ok);
        CHECK(decoder->finish() == Status::ok);
        const auto& pending = config(*decoder);
        CHECK(pending.source_id == 1 && pending.presentation_id == 2 && pending.byte_offset == selected_offsets[i]);
        CHECK(pending.media_time && pending.media_time->ticks == -67 && pending.signal_timing);
        delay = pending.signal_timing->delay_samples;
        tail = pending.signal_timing->tail_samples;
        CHECK(decoder->accept_config(pending.config_id, 0) == Status::ok);
        decoders[i] = std::move(decoder);
    }
    std::uint32_t regular_samples = 0, tail_samples = 0;
    bool nonzero = false;
    for (;;) {
        const std::array results{decoders[0]->receive(), decoders[1]->receive()};
        CHECK(results[0].status == results[1].status);
        if (results[0].status == Status::end) break;
        CHECK(results[0].status == Status::ok);
        for (std::size_t i = 0; i < results.size(); ++i) {
            const auto& frame = results[i].frame;
            CHECK(frame && frame->bound && frame->source_id == 1 && frame->presentation_id == 2 && frame->config_id == 1);
            CHECK(frame->base->source_byte_offset == selected_offsets[i] && !frame->base->eac3_extension_type_a);
            CHECK(frame->bound->audio_owner->origin.source_byte_offset == selected_offsets[i]);
            CHECK(frame->media_time && frame->media_time->ticks == -67 + frame->info.start_sample);
        }
        const auto& f = *results[0].frame;
        const auto& first = *f.bound;
        const auto& second = *results[1].frame->bound;
        CHECK(first.audio_owner->native.payload == second.audio_owner->native.payload);
        CHECK(first.audio.info().filter_tail == second.audio.info().filter_tail);
        CHECK(first.updates.size() == second.updates.size());
        for (std::size_t i = 0; i < first.updates.size(); ++i)
            CHECK(first.updates[i].effective().objects == second.updates[i].effective().objects);
        for (const auto& slot : first.audio_owner->slots) {
            const auto signal = first.samples(slot.signal);
            CHECK(signal.size() == f.info.sample_count && std::ranges::equal(signal, second.samples(slot.signal)));
            nonzero |= std::ranges::any_of(signal, [](float sample) { return sample != 0; });
        }
        if (first.audio.info().filter_tail) {
            CHECK(f.info.start_sample == 1536 - std::int64_t(delay) + tail_samples);
            tail_samples += f.info.sample_count;
        } else {
            CHECK(f.info.start_sample == -std::int64_t(delay));
            regular_samples += f.info.sample_count;
        }
    }
    CHECK(regular_samples == 1536 && tail_samples == tail && tail > 0 && nonzero);
}

void repeated_joc_boundary(std::span<const std::uint8_t> au) {
    auto [status, d] = DecoderSession::create({.intent = DecoderIntent::complete_scene, .initial_epoch = 5}, tables());
    CHECK(status == Status::ok);
    FfmpegEac3Decoder direct({}, 5);
    std::uint32_t delay{}, tail{};
    std::uint64_t config_id{};
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(d->push({au, i ? i + 4U : 5U, 100 + i * au.size(), DecoderTime{3, 1, 1000}}).status == Status::ok);
        if (i == 2) CHECK(d->finish() == Status::ok);
        if (i) {
            std::uint32_t count = 0;
            while (count < tail) {
                auto old = d->receive();
                CHECK(old.frame && old.frame->bound->audio.info().filter_tail);
                const auto& f = *old.frame;
                CHECK(f.config_id == config_id && f.info.epoch == i + 4U);
                CHECK(f.info.start_sample == std::int64_t(i) * 1536 - delay + count);
                CHECK(f.info.codec_valid.begin == 0);
                const auto remaining = delay > count ? delay - count : 0;
                CHECK(f.info.codec_valid.end == std::min(f.info.sample_count, remaining));
                count += f.info.sample_count;
            }
            CHECK(count == tail);
        }
        const auto& pending = config(*d);
        CHECK(pending.config_id > config_id && pending.start_sample == static_cast<std::int64_t>(1536 * i));
        config_id = pending.config_id;
        delay = pending.signal_timing->delay_samples;
        tail = pending.signal_timing->tail_samples;
        CHECK(d->accept_config(config_id, i + 5) == Status::ok);
        auto regular = d->receive();
        CHECK(regular.frame && !regular.frame->bound->audio.info().filter_tail && regular.frame->info.epoch == i + 5);
        CHECK(regular.frame->bound->audio_owner->origin.owner.epoch == i + 5);
        CHECK(regular.frame->info.start_sample == std::int64_t(i) * 1536 - delay);
        CHECK(regular.frame->info.codec_valid.begin == delay && regular.frame->info.codec_valid.end == 1536);
        const auto t = *regular.frame->media_time;
        CHECK(t.ticks * t.num * 48000 == (144 - static_cast<std::int64_t>(delay)) * t.den);
        auto expected = direct.decode(au, i, 100 + i * au.size());
        CHECK(expected);
        expect_pcm(expected.frames.front(), *regular.frame);
    }
    std::size_t count = 0;
    for (;;) {
        const auto r = d->receive();
        if (r.status == Status::end) break;
        CHECK(r.frame && r.frame->bound->audio.info().filter_tail && r.frame->info.epoch == 7);
        count += r.frame->info.sample_count;
    }
    CHECK(count == tail);

    auto [s, inspector] = DecoderSession::create({.intent = DecoderIntent::inspect}, tables());
    CHECK(s == Status::ok && inspector->push({au, 0, 54}).status == Status::ok);
    CHECK(inspector->accept_config(config(*inspector).config_id, 0) == Status::ok);
    const auto inspected = inspector->receive();
    CHECK(inspected.frame && !inspected.frame->bound && inspected.frame->inspect_native && inspected.frame->inspect_parameters);
    const auto& origin = *inspected.frame->inspect_origin;
    CHECK(origin.source_byte_offset >= 54 && origin.source_bit_offset > 0);
    CHECK(inspected.frame->inspect_native->program.slots.size() > 1);
}

// External corpus invocation compares each PCM value, source event and tail with
// the standalone worker chain. Normal CTest needs only the authored fixtures.
void corpus(const char* path) {
    std::ifstream file(path, std::ios::binary);
    CHECK(file);
    Bytes bytes{std::istreambuf_iterator<char>(file), {}};
    auto [status, d] = DecoderSession::create({.intent = DecoderIntent::complete_scene}, tables());
    CHECK(status == Status::ok);
    FfmpegEac3Decoder base;
    auto j = JocDecoder::create(tables().codebooks);
    OamdDecoder m;
    JocSignalDecoder signal(tables().window);
    JocSceneBinding binding;
    Eac3SyncframeReader reader(bytes);
    std::size_t aus = 0, events = 0, tails = 0;
    std::uint32_t delay{};
    unsigned downmix{};
    auto compare = [&](const JocSignalBlock& block) {
        auto want = binding.bind(block);
        CHECK(want.frame);
        auto got = d->receive();
        if (got.status == Status::config_changed && aus == 0) {
            delay = d->pending_config()->signal_timing->delay_samples;
            downmix = *d->pending_config()->downmix_config;
            CHECK(d->accept_config(d->pending_config()->config_id, 0) == Status::ok);
            got = d->receive();
        }
        if (!got.frame) std::cerr << "AU " << aus << " status " << int(got.status) << " stage "
                                 << int(d->diagnostic().stage) << " code " << d->diagnostic().detail << '\n';
        CHECK(got.status == Status::ok && got.frame->bound);
        const auto& a = *want.frame;
        const auto& b = *got.frame->bound;
        CHECK(a.audio.info().start_sample == b.audio.info().start_sample);
        CHECK(a.audio_owner->native.payload == b.audio_owner->native.payload && a.updates.size() == b.updates.size());
        for (const auto& slot : a.audio_owner->slots)
            CHECK(std::ranges::equal(a.samples(slot.signal), b.samples(slot.signal)));
        for (std::size_t i = 0; i < a.updates.size(); ++i) {
            CHECK(a.updates[i].start_sample == b.updates[i].start_sample);
            CHECK(a.updates[i].effective().objects == b.updates[i].effective().objects);
        }
        if (block.info().filter_tail) {
            CHECK(!got.frame->applied_clip_gain);
            tails += block.info().sample_count;
        } else CHECK(got.frame->applied_clip_gain == block.info().clip_gain->target);
        events += a.updates.size();
    };
    while (reader.position() < bytes.size()) {
        const auto begin = reader.position();
        auto first = reader.next();
        CHECK(first.error == Eac3Error::none && first.frame.header.audio_blocks == 6);
        auto peek = reader;
        auto dep = peek.next();
        if (dep.error == Eac3Error::none && dep.frame.header.stream_type == Eac3StreamType::dependent) reader = peek;
        auto packet = std::span(bytes).subspan(begin, reader.position() - begin);
        if (!aus) repeated_joc_boundary(packet);
        CHECK(d->push({packet, 0, begin}).consumed_bytes == packet.size());
        auto b = base.decode(packet, aus, begin);
        CHECK(b && b.frames.size() == 1);
        const auto selected = select_joc_payloads(b.frames[0]);
        CHECK(selected.pair);
        const auto& p = *selected.pair;
        auto params = j->decode(p.joc().data);
        auto native = m.decode(p.oamd().data);
        CHECK(params.error == JocDecodeError::none && native.error == OamdError::none);
        const auto& blob = p.scene->data().blobs[p.region_index];
        CHECK(binding.submit({p.scene->data().info, aus, blob.source_byte_offset,
              blob.source_bit_offset + p.oamd().data.start_bit, p.oamd().config, blob.word_swapped}, native.frame) == JocBindingStatus::ok);
        CHECK(signal.submit(params.frame, *p.scene) == JocSignalStatus::ok);
        compare(signal.receive(1536).block);
        ++aus;
    }
    CHECK(d->finish() == Status::ok);
    signal.finish();
    binding.finish();
    for (;;) {
        auto r = signal.receive(1536);
        if (r.status == JocSignalStatus::end_of_stream) break;
        CHECK(r.status == JocSignalStatus::ok);
        compare(r.block);
    }
    CHECK(d->receive().status == Status::end);
    std::cout << path << " aus=" << aus << " updates=" << events << " cfg=" << downmix
              << " delay=" << delay << " tail=" << tails << '\n';
}
#endif
} // namespace
int main(int argc, char** argv) try {
    short_groups();
    short_group_timestamps();
    programme_lifecycle();
    multi_dependent_lifecycle();
    byte_boundaries();
    ac3_with_extension();
    errors_and_epochs();
    backend_continuity();
#ifdef OOA_TEST_ETSI_HEADER
    strict_scene();
    independent_inspection();
    inspect_source_epoch_and_storage();
    selected_scene_programme();
    for (int i = 1; i < argc; ++i) corpus(argv[i]);
#endif
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
