#include "fixtures/ffmpeg/dependent_frame.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/ooa_eac3.h>
}

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {

void require(bool ok, const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}

struct Event {
    int packet_offset, stream_type, substream, kind, block, offset, count, order;
    std::vector<uint8_t> syncframe;
};

struct Events {
    std::vector<Event> items;
    int fail_at = -1;
};

int observe(void* opaque, const OOAEC3RegionV1* r) noexcept {
    auto& events = *static_cast<Events*>(opaque);
    try {
        events.items.push_back({r->packet_byte_offset, r->stream_type, r->substream_id,
                                r->kind, r->block_index, r->bit_offset, r->bit_count, r->byte_order,
                                {r->syncframe, r->syncframe + r->syncframe_size}});
    } catch (...) {
        return 1;
    }
    return static_cast<int>(events.items.size()) == events.fail_at;
}

struct Decoder {
    AVCodecContext* ctx = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_EAC3));
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    std::vector<std::vector<float>> frames;

    Decoder() {
        require(ctx && frame && pkt, "allocate FFmpeg context");
        ctx->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
        require(avcodec_open2(ctx, ctx->codec, nullptr) == 0, "open E-AC-3 decoder");
    }
    Decoder(const Decoder&) = delete;
    ~Decoder() { av_frame_free(&frame); av_packet_free(&pkt); avcodec_free_context(&ctx); }

    void set(Events* events) {
        require(ooa_eac3_set_observer_v1(ctx, events ? observe : nullptr, events) == 0,
                "install observer on open decoder");
    }

    int decode(const std::vector<uint8_t>& bytes) {
        // AVPacket.data may point into its backing allocation.
        constexpr int prefix = 5;
        require(av_new_packet(pkt, static_cast<int>(bytes.size()) + prefix) == 0, "allocate packet");
        pkt->data += prefix;
        pkt->size -= prefix;
        std::memcpy(pkt->data, bytes.data(), bytes.size());
        int ret = avcodec_send_packet(ctx, pkt);
        av_packet_unref(pkt);
        if (ret < 0) return ret;
        while ((ret = avcodec_receive_frame(ctx, frame)) == 0) {
            require(frame->decode_error_flags == 0 && frame->format == AV_SAMPLE_FMT_FLTP, "clean float PCM");
            auto& pcm = frames.emplace_back();
            for (int ch = 0; ch < frame->ch_layout.nb_channels; ++ch) {
                const auto* plane = reinterpret_cast<const float*>(frame->extended_data[ch]);
                pcm.insert(pcm.end(), plane, plane + frame->nb_samples);
            }
            av_frame_unref(frame);
        }
        return ret == AVERROR(EAGAIN) ? 0 : ret;
    }
};

void check_events(const Events& events, size_t start, const eac3_fixture::Frame& frame,
                  int packet_offset = 0, int order = OOA_EAC3_BIG_ENDIAN, int type = 0, int substream = 0) {
    auto check_field = [&](const eac3_fixture::Field& field, int kind, int block) {
        const auto& event = events.items.at(start++);
        require(event.syncframe == frame.bytes, "borrowed bytes normalized and copied");
        require(event.packet_offset == packet_offset && event.stream_type == type && event.substream == substream &&
                event.order == order && event.block == block && event.kind == kind, "region origin");
        require(event.offset == field.offset && event.count == field.count, "field bit range");
        unsigned value = 0;
        for (int bit = field.offset; bit < field.offset + field.count; ++bit)
            value = (value << 1) | ((event.syncframe[bit / 8] >> (7 - bit % 8)) & 1);
        require(value == field.value, "encoded payload bits");
    };
    for (size_t i = 0; i < frame.skips.size(); ++i)
        check_field(frame.skips[i], OOA_EAC3_SKIP, static_cast<int>(i));
    if (frame.aux.count) check_field(frame.aux, OOA_EAC3_AUX, -1);
}

void regions_and_pcm() {
    Events events;
    Decoder observed, original;
    observed.set(&events);
    const auto first = eac3_fixture::mono_frame(2, true, true);
    const auto next = eac3_fixture::mono_frame(3, true, false);
    std::vector<uint8_t> packet = first.bytes;
    packet.insert(packet.end(), next.bytes.begin(), next.bytes.end());
    require(observed.decode(packet) == 0 && original.decode(packet) == 0, "two independent frames");
    require(observed.frames == original.frames && observed.frames.size() == 2 &&
            observed.frames[0].size() == 512 && observed.frames[1].size() == 768, "identical PCM across hooks");
    require(events.items.size() == 6, "two sets of three fields");
    check_events(events, 0, first);
    check_events(events, 3, next, static_cast<int>(first.bytes.size()));

    const auto plain = eac3_fixture::mono_frame(1, false, false);
    require(observed.decode(plain.bytes) == 0 && observed.frames.back().size() == 256 &&
            events.items.size() == 6, "one-block frame without user data");
    avcodec_flush_buffers(observed.ctx);
    auto swapped = first.bytes;
    for (size_t i = 0; i < swapped.size(); i += 2) std::swap(swapped[i], swapped[i + 1]);
    require(observed.decode(swapped) == 0 && events.items.size() == 9, "registration survives flush");
    check_events(events, 6, first, 0, OOA_EAC3_WORD_SWAPPED);
    observed.set(nullptr);
    require(observed.decode(next.bytes) == 0 && events.items.size() == 9, "detach observer");
    check_events(events, 0, first);
}

void auxiliary_boundaries() {
    const auto frame = eac3_fixture::mono_frame(1, false, false);
    auto bytes = frame.bytes;
    const int footer = static_cast<int>(bytes.size()) * 8 - 32;
    eac3_fixture::write(bytes, footer + 14, 1, 1); // auxdatae present, auxdatal zero
    eac3_fixture::update_crc(bytes);
    Events events;
    Decoder decoder;
    decoder.set(&events);
    require(decoder.decode(bytes) == 0 && events.items.empty(), "empty declared user data");

    const int available = footer - frame.audio_end;
    eac3_fixture::write(bytes, footer, 14, available);
    eac3_fixture::update_crc(bytes);
    require(decoder.decode(bytes) == 0 && events.items.size() == 1, "full available aux field");
    const auto& aux = events.items.front();
    require(aux.kind == OOA_EAC3_AUX && aux.block == -1 && aux.count == available &&
            aux.offset == frame.audio_end && aux.syncframe == bytes, "aux meets final audio boundary");
}

void paired_substreams() {
    const auto first = eac3_fixture::mono_frame(2, true, false);
    const auto dep = eac3_fixture::mono_frame(2, true, true, true);
    auto packet = first.bytes;
    packet.insert(packet.end(), dep.bytes.begin(), dep.bytes.end());
    Events events;
    Decoder decoder;
    decoder.set(&events);
    require(decoder.decode(packet) == 0 && decoder.frames.size() == 1, "paired synthetic substreams");
    require(events.items.size() == 5, "all fields across both substreams");
    check_events(events, 0, first);
    check_events(events, 2, dep, static_cast<int>(first.bytes.size()), OOA_EAC3_BIG_ENDIAN, 1);
}

void selected_independent() {
    for (int id = 1; id <= 7; ++id) {
        const auto control = eac3_fixture::mono_frame(2, true, true);
        auto selected = control;
        eac3_fixture::write(selected.bytes, 18, 3, id);
        eac3_fixture::update_crc(selected.bytes);
        OOAEC3HeaderV1 hdr{};
        require(ooa_eac3_parse_header_v1(selected.bytes.data(), static_cast<int>(selected.bytes.size()), &hdr) == 0 &&
                hdr.stream_type == 0 && hdr.substream_id == id, "private BSI preserves independent ID");

        Decoder observed, reference, compatible;
        Events events;
        observed.set(&events);
        require(compatible.decode(selected.bytes) == AVERROR_INVALIDDATA && compatible.frames.empty(),
                "ordinary decoder rejects standalone additional independent");
        // The stereo dependent adds back channels and supplies dynamic gains.
        const std::array<std::optional<uint8_t>, 1> updates{0x2d};
        const std::array<eac3_fixture::ProgrammeGain, 2> gains{{{31, 0, 0xe0}, {}}};
        eac3_fixture::Frame extension;
        extension.bytes = eac3_fixture::channel_frame(2, false, 8192, true, 0x0200, gains,
                                    {.later_dynrng = updates, .short_transform_mask = 2});
        constexpr std::array<uint8_t, 1> payload{0x94};
        eac3_fixture::put_auxiliary_data(extension.bytes, payload);
        extension.aux = {static_cast<int>(extension.bytes.size()) * 8 - 32 - 8, 8, payload.front()};
        auto packet = selected.bytes;
        packet.insert(packet.end(), extension.bytes.begin(), extension.bytes.end());
        auto control_packet = control.bytes;
        control_packet.insert(control_packet.end(), extension.bytes.begin(), extension.bytes.end());
        for (size_t group = 0; group < 3; ++group) {
            require(observed.decode(packet) == 0 && reference.decode(control_packet) == 0,
                    "decode fixed independent with dependent zero");
            const auto& pcm = observed.frames.back();
            require(pcm.size() == 3 * 512 && pcm == reference.frames.back() &&
                    std::any_of(pcm.begin(), pcm.begin() + 512, [](float x) { return x != 0; }) &&
                    std::any_of(pcm.begin() + 512, pcm.end(), [](float x) { return x != 0; }),
                    "retained and added PCM match ID0 across dither, gains and overlap");
            require(events.items.size() == 4 * (group + 1), "selected independent and dependent fields");
            check_events(events, group * 4, selected, 0, OOA_EAC3_BIG_ENDIAN, 0, id);
            check_events(events, group * 4 + 3, extension, static_cast<int>(selected.bytes.size()),
                         OOA_EAC3_BIG_ENDIAN, 1);
        }
    }
}

void nonzero_dependent() {
    auto dep = eac3_fixture::mono_frame(2, true, false, true);
    eac3_fixture::write(dep.bytes, 18, 3, 1);
    eac3_fixture::update_crc(dep.bytes);
    OOAEC3HeaderV1 hdr{};
    require(ooa_eac3_parse_header_v1(dep.bytes.data(), static_cast<int>(dep.bytes.size()), &hdr) == 0 &&
            hdr.stream_type == 1 && hdr.substream_id == 1, "private BSI preserves dependent ID1");
    auto packet = eac3_fixture::mono_frame(2, true, false).bytes;
    packet.insert(packet.end(), dep.bytes.begin(), dep.bytes.end());
    Events events;
    Decoder observer;
    observer.set(&events);
    require(observer.decode(packet) == AVERROR_INVALIDDATA && observer.frames.empty(),
            "dependent sequence must start at zero");
}


void multiple_region_origins() {
    const auto independent = eac3_fixture::mono_frame(2, true, true);
    // D0 uses mono_frame's centre map, skip fields, and absent compression word.
    const auto middle = eac3_fixture::mono_frame(2, true, true, true);
    const std::array<std::optional<uint8_t>, 1> updates{0x20};
    eac3_fixture::Frame last;
    last.bytes = eac3_fixture::channel_frame(2, false, 8192, true, 0x0200, {},
                                               {.later_dynrng = updates, .substream_id = 1});
    constexpr std::array<uint8_t, 1> payload{0x5e};
    eac3_fixture::put_auxiliary_data(last.bytes, payload);
    last.aux = {static_cast<int>(last.bytes.size()) * 8 - 40, 8, payload.front()};
    auto packet = independent.bytes;
    packet.insert(packet.end(), middle.bytes.begin(), middle.bytes.end());
    packet.insert(packet.end(), last.bytes.begin(), last.bytes.end());
    for (int order : {OOA_EAC3_BIG_ENDIAN, OOA_EAC3_WORD_SWAPPED}) {
        if (order == OOA_EAC3_WORD_SWAPPED)
            for (size_t i = 0; i < packet.size(); i += 2) std::swap(packet[i], packet[i + 1]);
        Events events;
        Decoder decoder;
        decoder.set(&events);
        require(decoder.decode(packet) == 0 && decoder.frames.size() == 1 &&
                events.items.size() == 7, "seven actual fields in one three-source group");
        check_events(events, 0, independent, 0, order);
        check_events(events, 3, middle, independent.bytes.size(), order, 1);
        check_events(events, 6, last, independent.bytes.size() + middle.bytes.size(), order, 1, 1);
        Events rejected;
        Decoder abort;
        rejected.fail_at = 7;
        abort.set(&rejected);
        require(abort.decode(packet) == AVERROR_EXTERNAL && abort.frames.empty() &&
                rejected.items.size() == 7, "last source callback aborts the whole group");
    }
}

void strict_extension_and_aht() {
    const auto frame = eac3_fixture::mono_frame(6, true, true);
    Events accepted;
    Decoder control, plain;
    control.set(&accepted);
    require(control.decode(frame.bytes) == 0 && plain.decode(frame.bytes) == 0 &&
            control.frames == plain.frames && control.frames.size() == 1 &&
            control.frames.front().size() == 1536, "valid six-block type-A and AHT syntax");
    require(accepted.items.size() == 7, "six audio fields and auxiliary user data");
    check_events(accepted, 0, frame);

    const auto check_invalid = [&](int offset, int width, unsigned code, size_t candidate_count) {
        auto bytes = frame.bytes;
        eac3_fixture::write(bytes, offset, width, code);
        eac3_fixture::update_crc(bytes);
        Events candidates;
        Decoder strict, compatible;
        strict.set(&candidates);
        require(strict.decode(bytes) == AVERROR_INVALIDDATA && strict.frames.empty(),
                "strict decoding stops at invalid syntax");
        require(candidates.items.size() == candidate_count, "only fields before failure are provisional");
        if (candidate_count) {
            const auto& skip = candidates.items.front();
            require(skip.kind == OOA_EAC3_SKIP && skip.block == 0 && skip.offset == frame.skips[0].offset,
                    "block-zero skip precedes the invalid gain word");
        }
        require(compatible.decode(bytes) == 0 && compatible.frames == plain.frames,
                "compatibility decoder retains its recovery behavior");
    };
    check_invalid(frame.addbsil_offset, 6, 0, 0);   // type A requires the complexity byte
    check_invalid(frame.gaq_group_offset, 5, 27, 1); // first value beyond the 27 gain triplets
}

void packet_byte_order() {
    const auto frame = eac3_fixture::mono_frame(3, true, false);
    auto swapped = frame.bytes;
    for (size_t i = 0; i < swapped.size(); i += 2) std::swap(swapped[i], swapped[i + 1]);

    Events rejected;
    Decoder mixed;
    mixed.set(&rejected);
    auto packet = frame.bytes;
    packet.insert(packet.end(), swapped.begin(), swapped.end());
    require(mixed.decode(packet) < 0 && mixed.frames.empty() && rejected.items.size() == frame.skips.size(),
            "mixed-order packet fails after provisional first-frame fields");
    check_events(rejected, 0, frame);

    Events accepted;
    Decoder uniform;
    uniform.set(&accepted);
    std::copy(swapped.begin(), swapped.end(), packet.begin());
    require(uniform.decode(packet) == 0 && uniform.frames.size() == 2 &&
            accepted.items.size() == frame.skips.size() * 2, "uniform word-swapped packet");
    check_events(accepted, 0, frame, 0, OOA_EAC3_WORD_SWAPPED);
    check_events(accepted, frame.skips.size(), frame, static_cast<int>(frame.bytes.size()), OOA_EAC3_WORD_SWAPPED);
}

void failures() {
    const auto frame = eac3_fixture::mono_frame(1, true, true);
    const auto expect_failure = [](const std::vector<uint8_t>& bytes, size_t candidate_count) {
        Events events;
        Decoder decoder;
        decoder.set(&events);
        require(decoder.decode(bytes) < 0 && decoder.frames.empty(), "failed input produces no PCM");
        require(events.items.size() == candidate_count, "provisional events before error");
    };
    auto bytes = frame.bytes;
    bytes.pop_back();
    expect_failure(bytes, 0);

    bytes = frame.bytes;
    eac3_fixture::write(bytes, frame.skips[0].offset - 9, 9, 511);
    eac3_fixture::update_crc(bytes);
    expect_failure(bytes, 0);

    bytes = frame.bytes;
    const int footer = static_cast<int>(bytes.size()) * 8 - 32;
    eac3_fixture::write(bytes, footer, 14, footer - frame.audio_end + 1);
    eac3_fixture::update_crc(bytes);
    expect_failure(bytes, 1); // Aux user bits overlap the final audio block.

    bytes = frame.bytes;
    bytes.back() ^= 1;
    expect_failure(bytes, 0);

    Events reject, keep;
    reject.fail_at = 2; // Reject aux after a successful provisional skip.
    Decoder healthy;
    healthy.set(&keep);
    {
        Decoder failed;
        failed.set(&reject);
        require(failed.decode(frame.bytes) == AVERROR_EXTERNAL && failed.frames.empty(), "callback error propagated");
    }
    require(healthy.decode(frame.bytes) == 0 && keep.items.size() == 2 && reject.items.size() == 2,
            "observers isolated across simultaneous contexts");
    check_events(reject, 0, frame); // Copies outlive the destroyed decoder.
    reject = {};
    reject.fail_at = 1;
    Decoder recreated;
    require(recreated.decode(frame.bytes) == 0 && reject.items.empty(), "fresh context starts detached");
    recreated.set(&reject);
    require(recreated.decode(frame.bytes) == AVERROR_EXTERNAL && reject.items.size() == 1, "skip callback abort");
}

void context_identity() {
    require(ooa_eac3_set_observer_v1(nullptr, nullptr, nullptr) == AVERROR(EINVAL), "null context");
    AVCodecContext* ctx = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_EAC3));
    require(ctx && ooa_eac3_set_observer_v1(ctx, observe, nullptr) == AVERROR(EINVAL), "unopened E-AC-3 context");
    avcodec_free_context(&ctx);
    ctx = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_AC3));
    require(ctx && avcodec_open2(ctx, ctx->codec, nullptr) == 0, "open AC-3 decoder");
    require(ooa_eac3_set_observer_v1(ctx, observe, nullptr) == AVERROR(EINVAL), "reject other decoder");
    avcodec_free_context(&ctx);
}

} // namespace

int main() {
    try {
        context_identity();
        regions_and_pcm();
        auxiliary_boundaries();
        paired_substreams();
        selected_independent();
        nonzero_dependent();
        multiple_region_origins();
        strict_extension_and_aht();
        packet_byte_order();
        failures();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
