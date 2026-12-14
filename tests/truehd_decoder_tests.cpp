// SPDX-License-Identifier: Apache-2.0
// TrueHD adapter over the truehd crate's own encoder fixtures (see
// tests/corpus/truehd-fixtures.json). Expected access unit and sample counts,
// presentations, the all-bed and LFE-bed shapes and the source-derived PCM
// digests are the facts the truehd crate's tests state for these files. The
// PCM digests of the object streams' 2, 6 and 8 channel presentations come from
// another decoder (FFmpeg 6.1.1). Everything else is checked against an
// independent computation: the stream's own lossless_check (strict decoding),
// OOA's own OAMD parser against the crate's, chunked against whole-input
// decoding, and random access against continuous decoding.
#include <ooa/truehd_decoder.hpp>

#include "ooa_truehd_shim.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const std::string& what) {
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

using Bytes = std::vector<std::uint8_t>;

Bytes read_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

// FNV-1a 64 over every valid sample, sample-major, each 24-bit value as a
// little-endian i32: the digest the truehd crate's tests compute from the
// encoder's source WAV files.
struct Fnv {
    std::uint64_t value{0xcbf29ce484222325ULL};
    void add(std::int32_t sample) {
        const auto bits = static_cast<std::uint32_t>(sample);
        for (int i = 0; i < 4; ++i) {
            value ^= (bits >> (8 * i)) & 0xFFU;
            value *= 0x00000100000001b3ULL;
        }
    }
};

std::int32_t native(float sample) { return static_cast<std::int32_t>(std::lrint(sample * 8388608.0)); }

struct Decoded {
    ooa::TrueHdStatus push{}, finish{}, last{};
    std::vector<std::shared_ptr<const ooa::TrueHdFrame>> frames;
};

Decoded decode(const Bytes& bytes, ooa::TrueHdConfig config, std::size_t chunk = 0) {
    Decoded out;
    auto decoder = ooa::TrueHdDecoder::create(config);
    auto drain = [&] {
        for (;;) {
            auto result = decoder->receive();
            if (result.status != ooa::TrueHdStatus::ok) {
                out.last = result.status;
                return;
            }
            out.frames.push_back(result.frame);
        }
    };
    if (chunk == 0) chunk = bytes.size();
    for (std::size_t at = 0; at < bytes.size(); at += chunk) {
        const auto size = std::min(chunk, bytes.size() - at);
        out.push = decoder->push({bytes.data() + at, size});
        drain();
        if (out.push != ooa::TrueHdStatus::ok) return out;
    }
    out.finish = decoder->finish();
    drain();
    return out;
}

std::uint64_t pcm_digest(const Decoded& decoded) {
    Fnv fnv;
    for (const auto& frame : decoded.frames) {
        if (!frame->scene) continue;
        const auto& data = frame->scene->data();
        for (std::uint32_t s = 0; s < data.info.sample_count; ++s)
            for (const auto& plane : data.planes) fnv.add(native(plane.samples[s]));
    }
    return fnv.value;
}

std::uint64_t total_samples(const Decoded& decoded) {
    std::uint64_t total = 0;
    for (const auto& frame : decoded.frames)
        if (frame->scene) total += frame->scene->data().info.sample_count;
    return total;
}

// The crate's own parse of each OAMD payload, read through the shim directly.
struct CratePayload {
    OoaTrueHdOamd fields{};
    std::vector<double> positions;
    std::vector<std::int8_t> gains;
    std::vector<std::uint8_t> inactive, bed_or_isf;
    std::vector<std::uint32_t> offsets, ramps;
};

std::vector<CratePayload> crate_payloads(const Bytes& bytes) {
    std::vector<CratePayload> out;
    auto* decoder = ooa_truehd_create(3, 1);
    ooa_truehd_push(decoder, bytes.data(), bytes.size());
    OoaTrueHdFrameInfo info{};
    while (ooa_truehd_next(decoder, &info) == OOA_TRUEHD_OK) {
        for (std::uint32_t i = 0; i < info.oamd_count; ++i) {
            CratePayload p;
            ooa_truehd_oamd(decoder, i, &p.fields);
            const auto cells = std::size_t{p.fields.object_count} * p.fields.block_count;
            if (p.fields.crate_parsed) {
                p.positions.assign(p.fields.positions, p.fields.positions + 3 * cells);
                p.gains.assign(p.fields.gains, p.fields.gains + cells);
                p.inactive.assign(p.fields.inactive, p.fields.inactive + cells);
                p.bed_or_isf.assign(p.fields.bed_or_isf, p.fields.bed_or_isf + cells);
                p.offsets.assign(p.fields.block_offset_factors, p.fields.block_offset_factors + p.fields.block_count);
                p.ramps.assign(p.fields.ramp_durations, p.fields.ramp_durations + p.fields.block_count);
            }
            p.fields.bytes = nullptr; // Borrowed; not kept.
            out.push_back(std::move(p));
        }
    }
    ooa_truehd_destroy(decoder);
    return out;
}

const ooa::OamdObjects* object_element(const ooa::OamdFrame& frame) {
    for (const auto& element : frame.elements)
        if (const auto* objects = std::get_if<ooa::OamdObjects>(&element.data))
            if (element.alternate_id == 0) return objects;
    return nullptr;
}

std::vector<std::shared_ptr<const ooa::TrueHdMetadata>> payloads(const Decoded& decoded) {
    std::vector<std::shared_ptr<const ooa::TrueHdMetadata>> out;
    for (const auto& frame : decoded.frames)
        out.insert(out.end(), frame->payloads.begin(), frame->payloads.end());
    return out;
}

// Presentation selection and bit-exact base decoding: each presentation of the
// channel-based Atmos fixture against the digest of its source WAV.
void presentations(const Bytes& cbi) {
    using C = ooa::TrueHdChannel;
    struct Expected {
        unsigned channels;
        std::uint64_t digest;
    };
    const Expected expected[4]{{2, 0x6F59AF856227A146ULL},
                               {6, 0xEECE07DAF0F4FE05ULL},
                               {8, 0xF3D3B4D5489AF57AULL},
                               {16, 0x879B1139FAF14378ULL}};
    for (unsigned p = 0; p < 4; ++p) {
        const auto tag = "cbi presentation " + std::to_string(p) + ": ";
        const auto decoded = decode(cbi, {p, true});
        check(decoded.push == ooa::TrueHdStatus::ok && decoded.finish == ooa::TrueHdStatus::ok, tag + "decodes");
        check(decoded.last == ooa::TrueHdStatus::end_of_stream, tag + "ends");
        check(decoded.frames.size() == 136, tag + "136 access units");
        check(total_samples(decoded) == 5440, tag + "5440 samples");
        check(pcm_digest(decoded) == expected[p].digest, tag + "PCM equals the source WAV digest");
        bool consistent = true;
        std::int64_t next = 0;
        for (const auto& frame : decoded.frames) {
            const auto& data = frame->scene->data();
            consistent = consistent && frame->access_unit.presentation == p &&
                         data.planes.size() == expected[p].channels && data.info.start_sample == next &&
                         data.info.sample_rate == 48000 && frame->payloads.empty() &&
                         frame->binding == (p == 3 ? ooa::TrueHdBindingStatus::channel_based
                                                   : ooa::TrueHdBindingStatus::not_object_presentation);
            next += data.info.sample_count;
        }
        check(consistent, tag + "effective presentation, channels, contiguous timeline, no metadata");
        const auto& first = *decoded.frames.front();
        if (p == 1) check(first.labels == std::vector<C>{C::L, C::R, C::C, C::LFE, C::Ls, C::Rs}, tag + "5.1 labels");
        if (p == 3)
            check(first.labels == std::vector<C>{C::L, C::R, C::C, C::LFE, C::Ls, C::Rs, C::Lb, C::Rb, C::Tfl, C::Tfr,
                                                 C::Tsl, C::Tsr, C::Tbl, C::Tbr, C::Lw, C::Rw},
                  tag + "9.1.6 labels");
        const auto& elements = first.scene->data().elements;
        const bool has_bed = elements.size() == 1 && std::holds_alternative<ooa::DirectSpeakers>(elements[0].content);
        if (p != 0) {
            check(has_bed && std::get<ooa::DirectSpeakers>(elements[0].content).signals.size() == expected[p].channels,
                  tag + "labelled DirectSpeakers bed");
        } else {
            // Two channels carry a bed only when the major sync says stereo.
            check(first.two_channel_mode.has_value(), tag + "two-channel mode reported");
            check(has_bed == (first.two_channel_mode == ooa::TrueHdTwoChannelMode::stereo), tag + "bed follows mode");
        }
    }
    check(ooa::TrueHdDecoder::create({4, true}) == nullptr, "presentation 4 is refused");
}

struct ObjectFixture {
    const char* name;
    std::size_t access_units;
    // The truehd crate's tests describe fba_atmos_obj as an LFE bed with objects.
    bool lfe_bed;
    // FNV-1a 64 of presentations 0 to 2 as FFmpeg 6.1.1 decodes them (truehd
    // demuxer, -downmix stereo, 5.1(side) and 7.1, 24-bit values from s32le),
    // with FFmpeg's 7.1 order FL FR FC LFE BL BR SL SR taken as L R C LFE Lb Rb
    // Ls Rs. FFmpeg 6.1.1 does not decode the 16-channel presentation.
    std::uint64_t lower[3];
};

// Object signals, their metadata, the binding and its timing.
void objects(const ObjectFixture& fixture, const Bytes& bytes) {
    const std::string tag = std::string(fixture.name) + ": ";
    const auto decoded = decode(bytes, {3, true});
    check(decoded.push == ooa::TrueHdStatus::ok && decoded.finish == ooa::TrueHdStatus::ok, tag + "decodes strictly");
    check(decoded.frames.size() == fixture.access_units, tag + "access unit count");
    const auto all = payloads(decoded);
    check(!all.empty(), tag + "carries OAMD");

    // Timeline: contiguous accepted samples, one epoch.
    std::int64_t next = 0;
    bool contiguous = true;
    for (const auto& frame : decoded.frames) {
        const auto& info = frame->scene->data().info;
        contiguous = contiguous && info.start_sample == next && info.epoch == 0 && !frame->access_unit.duplicate &&
                     frame->access_unit.presentation == 3;
        next += info.sample_count;
    }
    check(contiguous, tag + "contiguous timeline");

    // Binding: every payload parses (OOA) and binds slot i to PCM channel i, the
    // bed slots matching the labels and the major sync's declaration.
    const auto channels = decoded.frames.front()->scene->data().planes.size();
    const auto& declared = decoded.frames.front()->object_presentation;
    check(declared && (declared->dynamic_only || (declared->content_description & 4U)), tag + "objects declared");
    if (fixture.lfe_bed)
        check(decoded.frames.front()->labels == std::vector<ooa::TrueHdChannel>{ooa::TrueHdChannel::LFE},
              tag + "the bed is LFE alone");
    std::size_t beds = 0, dynamics = 0;
    for (const auto& m : all) {
        check(m->parse_error == ooa::OamdError::none, tag + "OOA parses payload at AU " + std::to_string(m->access_unit));
        check(m->binding == ooa::TrueHdBindingStatus::bound, tag + "binds payload at AU " + std::to_string(m->access_unit));
        check(m->slots.size() == channels, tag + "one slot per channel");
        beds = dynamics = 0;
        for (const auto& s : m->slots) {
            beds += std::holds_alternative<ooa::OamdBedSlot>(s.slot);
            dynamics += std::holds_alternative<ooa::OamdDynamicSlot>(s.slot);
        }
    }
    check(dynamics > 0 && beds + dynamics == channels, tag + "bed and dynamic slots cover the channels");
    // Frames before the first payload wait for it; all later ones are bound.
    bool seen = false, states = true;
    for (const auto& frame : decoded.frames) {
        seen = seen || !frame->payloads.empty();
        states = states && frame->binding == (seen ? ooa::TrueHdBindingStatus::bound
                                                   : ooa::TrueHdBindingStatus::awaiting_metadata);
    }
    check(states, tag + "binding state per frame");

    // OOA's OAMD parser against the crate's: program, timing, activity, gain, position.
    const auto crate = crate_payloads(bytes);
    check(crate.size() == all.size(), tag + "same payloads through the shim");
    std::size_t compared = 0;
    for (std::size_t i = 0; i < std::min(crate.size(), all.size()); ++i) {
        const auto& c = crate[i];
        const auto& native = all[i]->native;
        const auto* objects = object_element(native);
        const auto ptag = tag + "payload " + std::to_string(i) + ": ";
        check(c.fields.crate_parsed && objects, ptag + "both parsers read an object element");
        if (!c.fields.crate_parsed || !objects) continue;
        check(c.fields.object_count == native.program.object_count && c.fields.object_count == native.program.slots.size(),
              ptag + "object count");
        check(c.fields.dynamic_objects == native.program.dynamic_count, ptag + "dynamic count");
        check(c.fields.bed_objects + c.fields.dynamic_objects == native.program.slots.size(), ptag + "bed count");
        check(c.fields.block_count == objects->updates.size() && c.fields.md_sample_offset == objects->sample_offset,
              ptag + "update blocks");
        for (std::size_t b = 0; b < objects->updates.size() && b < c.fields.block_count; ++b) {
            const auto& u = objects->updates[b];
            check(u.start_sample == objects->sample_offset + 32 * c.offsets[b] && u.ramp_samples == c.ramps[b],
                  ptag + "update timing");
            for (std::size_t o = 0; o < u.objects.size() && o < c.fields.object_count; ++o) {
                const auto cell = o * c.fields.block_count + b;
                const auto& state = u.objects[o];
                check(state.active == !c.inactive[cell], ptag + "activity of object " + std::to_string(o));
                const double gain = c.gains[cell] == -128 ? -INFINITY : c.gains[cell];
                check(state.gain_db.value && *state.gain_db.value == gain, ptag + "gain of object " + std::to_string(o));
                if (!state.active || c.bed_or_isf[cell]) continue;
                check(state.position.value.has_value(), ptag + "position of object " + std::to_string(o));
                if (!state.position.value) continue;
                const auto& coarse = state.position.value->coarse;
                const double* xyz = &c.positions[3 * cell];
                check(coarse[0] == std::lrint(xyz[0] * 62) && coarse[1] == std::lrint(xyz[1] * 62) &&
                          coarse[2] == std::lrint(xyz[2] * 15),
                      ptag + "coarse position of object " + std::to_string(o));
                const auto& at = state.position.value->coordinates;
                check(at[0] >= 0 && at[0] <= 1 && at[1] >= 0 && at[1] <= 1 && at[2] >= -1 && at[2] <= 1,
                      ptag + "room coordinates in range");
                ++compared;
            }
        }
    }
    check(compared > 0, tag + "positions compared");

    // Timing: each update starts at its carrier plus the coded offsets, never
    // before the carrier nor beyond the 2047-sample reach of those offsets, and
    // each ramp ends where the next update starts.
    std::vector<std::pair<std::int64_t, std::int64_t>> events; // start, ramp end
    for (const auto& m : all) {
        const auto* objects = object_element(m->native);
        const auto carrier = m->applies_at - m->evolution_sample_offset.value_or(0);
        for (const auto& u : objects->updates) {
            const auto start = m->applies_at + u.start_sample;
            check(start >= carrier && start - carrier <= 2047 + m->evolution_sample_offset.value_or(0),
                  tag + "update within its carrier's reach");
            events.emplace_back(start, start + u.ramp_samples);
        }
    }
    check(!events.empty() && events.front().first == 0, tag + "first update at the stream start");
    bool chained = true;
    for (std::size_t i = 1; i < events.size(); ++i) chained = chained && events[i].first == events[i - 1].second;
    check(chained, tag + "each update starts where the previous ramp ends");

    // Object signals, for the record: per channel, the RMS and peak of its PCM
    // over the stream. Their values are those of the encoder's input (strict
    // decoding enforces each restart's lossless_check); neither fixture states
    // what that input was, so no level is asserted.
    std::vector<double> energy(channels);
    std::vector<std::int32_t> peak(channels);
    for (const auto& frame : decoded.frames)
        for (std::size_t c = 0; c < channels; ++c)
            for (float v : frame->scene->data().planes[c].samples) {
                energy[c] += double{v} * v;
                peak[c] = std::max(peak[c], std::abs(native(v)));
            }
    const auto& last = all.back();
    std::printf("%s object signals (OAMD of the last payload, AU %llu)\n", fixture.name,
                static_cast<unsigned long long>(last->access_unit));
    std::printf("  plane  slot      active  gain_dB   x      y      z     RMS_dBFS  peak_LSB\n");
    const auto& u = object_element(last->native)->updates.front();
    for (std::size_t c = 0; c < channels; ++c) {
        const double rms = std::sqrt(energy[c] / static_cast<double>(next));
        const auto& slot = last->slots[c].slot;
        const auto& state = u.objects[c];
        const bool dynamic = std::holds_alternative<ooa::OamdDynamicSlot>(slot);
        const auto* p = state.position.value ? &*state.position.value : nullptr;
        std::printf("  %5zu  %-8s  %6d  %7.1f  %5.3f  %5.3f  %6.3f  %8.2f  %8d\n", c, dynamic ? "dynamic" : "bed",
                    state.active ? 1 : 0, state.gain_db.value.value_or(NAN), p ? p->coordinates[0] : NAN,
                    p ? p->coordinates[1] : NAN, p ? p->coordinates[2] : NAN,
                    rms > 0 ? 20 * std::log10(rms) : -INFINITY, peak[c]);
    }

    // The lower presentations of the same stream: no metadata, and the PCM of
    // an independent decoder.
    for (unsigned p = 0; p < 3; ++p) {
        const auto lower = decode(bytes, {p, true});
        const auto ptag = tag + "presentation " + std::to_string(p) + ": ";
        check(lower.finish == ooa::TrueHdStatus::ok && lower.frames.size() == fixture.access_units &&
                  lower.frames.front()->access_unit.presentation == p &&
                  lower.frames.front()->binding == ooa::TrueHdBindingStatus::not_object_presentation &&
                  payloads(lower).empty(),
              ptag + "decodes without metadata");
        check(pcm_digest(lower) == fixture.lower[p], ptag + "PCM equals FFmpeg's");
    }
}

// Fragmenting the input changes neither PCM nor metadata.
void chunking(const Bytes& bytes) {
    const auto whole = decode(bytes, {3, true});
    const auto reference = pcm_digest(whole);
    const auto metadata = payloads(whole);
    for (std::size_t chunk : {std::size_t{1}, std::size_t{7}, std::size_t{4096}}) {
        const auto split = decode(bytes, {3, true}, chunk);
        const auto tag = "chunk " + std::to_string(chunk) + ": ";
        check(split.frames.size() == whole.frames.size() && pcm_digest(split) == reference, tag + "same PCM");
        const auto again = payloads(split);
        bool same = again.size() == metadata.size();
        for (std::size_t i = 0; same && i < again.size(); ++i)
            same = again[i]->native.payload == metadata[i]->native.payload && again[i]->applies_at == metadata[i]->applies_at;
        check(same, tag + "same metadata");
    }
}

// Random access from each major sync: the tail decodes bit-exactly as in
// continuous decoding, metadata waits for the next payload and then equals the
// continuous parse. Input that starts inside an access unit resumes at the next
// major sync.
void random_access(const char* name, const Bytes& bytes) {
    const std::string tag = std::string(name) + " random access: ";
    const auto whole = decode(bytes, {3, true});
    std::vector<std::size_t> syncs;
    for (std::size_t i = 1; i < whole.frames.size(); ++i)
        if (whole.frames[i]->access_unit.major_sync) syncs.push_back(i);
    check(!syncs.empty(), tag + "the slice holds a later major sync");
    for (std::size_t k : syncs) {
        const auto offset = whole.frames[k]->access_unit.byte_offset;
        const auto start = whole.frames[k]->scene->data().info.start_sample;
        const Bytes tail(bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
        const auto resumed = decode(tail, {3, true});
        const auto ktag = tag + "from AU " + std::to_string(k) + ": ";
        check(resumed.finish == ooa::TrueHdStatus::ok && resumed.frames.size() == whole.frames.size() - k,
              ktag + "decodes the rest");
        bool exact = true, waits = true, metadata = true;
        bool seen = false;
        for (std::size_t i = 0; i < resumed.frames.size() && exact; ++i) {
            const auto& a = whole.frames[k + i]->scene->data();
            const auto& b = resumed.frames[i]->scene->data();
            exact = b.info.start_sample == a.info.start_sample - start && b.planes.size() == a.planes.size();
            for (std::size_t c = 0; exact && c < a.planes.size(); ++c) exact = a.planes[c].samples == b.planes[c].samples;
            seen = seen || !resumed.frames[i]->payloads.empty();
            waits = waits && (seen || resumed.frames[i]->binding == ooa::TrueHdBindingStatus::awaiting_metadata);
            const auto& pa = whole.frames[k + i]->payloads;
            const auto& pb = resumed.frames[i]->payloads;
            metadata = metadata && pa.size() == pb.size();
            for (std::size_t j = 0; metadata && j < pa.size(); ++j) {
                const auto* oa = object_element(pa[j]->native);
                const auto* ob = object_element(pb[j]->native);
                metadata = pb[j]->binding == ooa::TrueHdBindingStatus::bound && oa && ob &&
                           pb[j]->applies_at == pa[j]->applies_at - start && oa->updates.size() == ob->updates.size();
                for (std::size_t u = 0; metadata && u < oa->updates.size(); ++u) {
                    metadata = oa->updates[u].start_sample == ob->updates[u].start_sample;
                    for (std::size_t o = 0; metadata && o < oa->updates[u].objects.size(); ++o) {
                        const auto& x = oa->updates[u].objects[o];
                        const auto& y = ob->updates[u].objects[o];
                        metadata = x.active == y.active && x.gain_db == y.gain_db && x.position == y.position;
                    }
                }
            }
        }
        check(exact, ktag + "bit-exact PCM");
        check(waits, ktag + "awaits the next payload");
        check(metadata, ktag + "metadata equals continuous decoding");

        // Starting one byte into this access unit resumes at the following major sync.
        const Bytes inside(bytes.begin() + static_cast<std::ptrdiff_t>(offset) + 1, bytes.end());
        const auto skipped = decode(inside, {3, true});
        const auto next = std::find_if(syncs.begin(), syncs.end(), [&](std::size_t s) { return s > k; });
        if (next == syncs.end()) {
            check(skipped.frames.empty(), ktag + "no later major sync, no output");
        } else {
            check(!skipped.frames.empty() && skipped.frames.front()->access_unit.major_sync &&
                      skipped.frames.front()->access_unit.byte_offset + offset + 1 ==
                          whole.frames[*next]->access_unit.byte_offset &&
                      skipped.frames.size() == whole.frames.size() - *next,
                  ktag + "inside an access unit resumes at the next major sync");
        }
    }
}

// Damaged input ends in a stable error class, the decoder stays failed until
// reset, and reset recovers.
void damage(const Bytes& bytes) {
    const auto whole = decode(bytes, {3, true});
    Bytes cut(bytes.begin(), bytes.end() - 1);
    const auto truncated = decode(cut, {3, true});
    check(truncated.push == ooa::TrueHdStatus::ok && truncated.finish == ooa::TrueHdStatus::truncated,
          "missing last byte is truncation");
    check(truncated.frames.size() == whole.frames.size() - 1, "complete access units before the cut are delivered");

    // One flipped bit in each of many positions: either an error class or a
    // stream that still decodes, never a crash.
    std::map<ooa::TrueHdStatus, int> outcomes;
    for (std::size_t at = 3; at < bytes.size(); at += 97) {
        Bytes bad = bytes;
        bad[at] ^= 0x10;
        const auto result = decode(bad, {3, true});
        const auto status = result.push != ooa::TrueHdStatus::ok ? result.push : result.finish;
        ++outcomes[status];
        check(status == ooa::TrueHdStatus::ok || status == ooa::TrueHdStatus::corrupt ||
                  status == ooa::TrueHdStatus::truncated,
              "bit flip at byte " + std::to_string(at) + " ends in ok, corrupt or truncated");
    }
    std::printf("bit flips: ok %d, corrupt %d, truncated %d\n", outcomes[ooa::TrueHdStatus::ok],
                outcomes[ooa::TrueHdStatus::corrupt], outcomes[ooa::TrueHdStatus::truncated]);
    check(outcomes[ooa::TrueHdStatus::corrupt] > 0, "bit flips are detected as corruption");

    // A flip in the first access unit's header area fails; the error stays until reset.
    auto decoder = ooa::TrueHdDecoder::create({3, true});
    Bytes bad = bytes;
    bad[4] ^= 0x01; // Inside the major sync word.
    bad[30] ^= 0x01;
    const auto first = decoder->push(bad);
    std::size_t delivered = 0;
    while (decoder->receive().status == ooa::TrueHdStatus::ok) ++delivered;
    if (first == ooa::TrueHdStatus::corrupt) {
        check(!decoder->last_error().empty(), "corruption has a diagnostic");
        check(decoder->push(bytes) == ooa::TrueHdStatus::failed, "failed until reset");
    }
    decoder->reset();
    check(decoder->push(bytes) == ooa::TrueHdStatus::ok && decoder->finish() == ooa::TrueHdStatus::ok, "reset recovers");
    std::size_t after = 0;
    while (decoder->receive().status == ooa::TrueHdStatus::ok) ++after;
    check(after == whole.frames.size(), "full stream after reset");
    check(decoder->push(bytes) == ooa::TrueHdStatus::finished, "push after finish");

    // Bytes without any sync produce nothing.
    Bytes noise(4096);
    std::uint32_t seed = 12345;
    for (auto& b : noise) b = static_cast<std::uint8_t>((seed = seed * 1103515245U + 12345U) >> 24);
    const auto result = decode(noise, {3, true});
    check(result.frames.empty() && result.push == ooa::TrueHdStatus::ok, "noise yields no access unit");
}

} // namespace

int main(int argc, char** argv) {
    const std::filesystem::path root = argc > 1 ? argv[1] : "";
    const char* names[]{"fba_atmos_cbi.mlp", "fba_atmos_obj.mlp", "fba_atmos_dimtrim.mlp"};
    if (root.empty()) {
        std::puts("SKIP: OOA_TRUEHD_CORPUS_DIR is not set");
        return 77;
    }
    for (const char* name : names)
        if (!std::filesystem::is_regular_file(root / name)) {
            std::printf("SKIP: %s is missing from %s\n", name, root.string().c_str());
            return 77;
        }
    const auto cbi = read_file(root / names[0]);
    const auto obj = read_file(root / names[1]);
    const auto dimtrim = read_file(root / names[2]);

    presentations(cbi);
    objects({"fba_atmos_obj", 140, true, {0x628B1D4BB73E4F25ULL, 0x1E54D94B9266A725ULL, 0xEB2D2019BA72D325ULL}}, obj);
    objects({"fba_atmos_dimtrim", 400, false, {0x266ADCDE405F2466ULL, 0x9E300B3E803D7FEEULL, 0x9EFE499C9CE0ADFEULL}},
            dimtrim);
    chunking(dimtrim);
    random_access("fba_atmos_dimtrim", dimtrim);
    random_access("fba_atmos_obj", obj);
    damage(dimtrim);

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("truehd decoder tests passed");
    return 0;
}
