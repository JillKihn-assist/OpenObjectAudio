// SPDX-License-Identifier: Apache-2.0
#include "bw64_source.hpp"

#include <bw64/reader.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <fstream>
#include <set>
#include <utility>

namespace ooa::adm_detail {
namespace {

// Container scalars in the pinned libbw64 parser use native-endian loads.
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(std::streamoff) >= sizeof(std::int64_t));

Bw64ErrorKind source_error_kind(bw64::ReadErrorKind kind) {
    switch (kind) {
    case bw64::ReadErrorKind::corrupt: return Bw64ErrorKind::corrupt;
    case bw64::ReadErrorKind::unsupported: return Bw64ErrorKind::unsupported;
    case bw64::ReadErrorKind::resource: return Bw64ErrorKind::resource_limit;
    case bw64::ReadErrorKind::io: return Bw64ErrorKind::io;
    }
    std::terminate();
}

template <class Operation>
decltype(auto) with_bw64(Operation&& operation) {
    try {
        return std::forward<Operation>(operation)();
    } catch (const bw64::ReadError& error) {
        const auto offset = error.position != bw64::ReadError::unknownPosition
            ? std::optional(error.position) : std::nullopt;
        throw Bw64Error(source_error_kind(error.kind), offset, error.what());
    } catch (const std::length_error&) {
        throw Bw64Error(Bw64ErrorKind::resource_limit, std::nullopt, "BW64 storage is not addressable");
    }
}

std::unique_ptr<std::istream> open_file(const std::filesystem::path& path) {
    auto file = std::make_unique<std::ifstream>(path, std::ios::binary);
    if (!file->is_open()) {
        throw Bw64Error(Bw64ErrorKind::io, std::nullopt, "could not open BW64 input file");
    }
    return file;
}

bool parse_hex(std::string_view value, std::uint32_t& number) {
    const char* end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, number, 16);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

std::vector<ChnaEntry> collect_chna(bw64::Bw64Reader& reader, bw64::ChnaChunk& chunk) {
    const auto chunk_offset = reader.chunkPosition(bw64::utils::fourCC("chna"));
    const auto audio_ids = chunk.takeAudioIds();
    std::set<std::uint32_t> uids;
    std::vector<ChnaEntry> entries;
    entries.reserve(audio_ids.size());
    for (const auto& id : audio_ids) {
        const auto row = id.sourceRow();
        const auto offset = chunk_offset + 12 + std::uint64_t{row} * 40;
        auto uid = id.uid();
        auto track_ref = id.trackRef();
        auto pack_ref = id.packRef();
        if (id.trackIndex() > reader.channels()) {
            throw Bw64Error(Bw64ErrorKind::corrupt, offset, "CHNA track index exceeds PCM channel count");
        }

        std::uint32_t uid_number{};
        if (!uid.starts_with("ATU_") || !parse_hex(std::string_view(uid).substr(4), uid_number) ||
            uid_number == 0) {
            throw Bw64Error(Bw64ErrorKind::corrupt, offset, "invalid CHNA track UID");
        }
        if (!uids.insert(uid_number).second) {
            throw Bw64Error(Bw64ErrorKind::corrupt, offset, "duplicate CHNA track UID");
        }

        const std::string_view track(track_ref);
        std::uint32_t track_component{};
        const auto suffix = track.substr(12);
        if (track[11] != '_' || !parse_hex(track.substr(3, 8), track_component) ||
            !((track.starts_with("AT_") && parse_hex(suffix, track_component)) ||
              (track.starts_with("AC_") && suffix == "00"))) {
            throw Bw64Error(Bw64ErrorKind::corrupt, offset, "invalid CHNA track or channel reference");
        }

        if (std::ranges::all_of(pack_ref, [](char byte) { return byte == '\0'; })) {
            pack_ref.clear();
        } else if (!pack_ref.starts_with("AP_") ||
                   !parse_hex(std::string_view(pack_ref).substr(3), track_component)) {
            throw Bw64Error(Bw64ErrorKind::corrupt, offset, "invalid CHNA pack reference");
        }
        entries.push_back({id.trackIndex(), std::move(uid), std::move(track_ref),
                           std::move(pack_ref), row});
    }
    return entries;
}

} // namespace

Bw64Error::Bw64Error(Bw64ErrorKind kind, std::optional<std::uint64_t> offset,
                     const std::string& message)
    : std::runtime_error(message), kind(kind), offset(offset) {}

Bw64Source::Bw64Source(std::unique_ptr<std::istream> stream, const Bw64Limits& limits)
    : stream_(std::move(stream)) {
    if (!stream_) {
        throw Bw64Error(Bw64ErrorKind::invalid_argument, std::nullopt, "missing BW64 input stream");
    }

    if (!stream_->rdbuf()) {
        throw Bw64Error(Bw64ErrorKind::io, std::nullopt, "missing BW64 input stream buffer");
    }

    // Reset incoming state before enabling rethrow of exceptions from the input buffer.
    stream_->clear();
    stream_->exceptions(std::ios::badbit);
    with_bw64([&] {
        const bw64::ReaderLimits bounds{limits.max_axml_bytes, limits.max_chna_slots,
            limits.max_ds64_entries, limits.max_chunks, limits.max_pcm_bytes};
        reader_ = std::make_unique<bw64::Bw64Reader>(*stream_, bounds);
        format_ = {reader_->sampleRate(), reader_->channels(), reader_->bitDepth(),
                   reader_->numberOfFrames(), reader_->floatSamples(), reader_->validBits()};
        if (const auto axml = reader_->axmlChunk()) axml_.emplace(axml->takeData());
        has_bxml_ = reader_->hasChunk(bw64::utils::fourCC("bxml"));
        has_sxml_ = reader_->hasChunk(bw64::utils::fourCC("sxml"));
        if (const auto chna = reader_->chnaChunk()) {
            has_chna_ = true;
            chna_ = collect_chna(*reader_, *chna);
        }
    });
}

Bw64Source::Bw64Source(const std::filesystem::path& path, const Bw64Limits& limits)
    : Bw64Source(open_file(path), limits) {}

Bw64Source::~Bw64Source() noexcept = default;

std::optional<std::string_view> Bw64Source::axml() const noexcept {
    if (!axml_) return std::nullopt;
    return std::string_view(*axml_);
}

std::optional<std::string> Bw64Source::take_axml() noexcept {
    return std::exchange(axml_, std::nullopt);
}

std::uint64_t Bw64Source::position() const noexcept {
    return reader_->tell();
}

void Bw64Source::seek(std::uint64_t frame) {
    if (frame > format_.frame_count) {
        throw Bw64Error(Bw64ErrorKind::invalid_argument, std::nullopt, "PCM seek is past EOF");
    }
    with_bw64([&] { reader_->seekFrame(frame); });
}

std::size_t Bw64Source::read(std::span<float> interleaved) {
    const auto frame_capacity = interleaved.size() / format_.channels;
    if (frame_capacity == 0) {
        throw Bw64Error(Bw64ErrorKind::invalid_argument, std::nullopt,
                        "PCM destination cannot hold one frame");
    }
    const auto before = reader_->tell();
    const auto frames = with_bw64([&] {
        return static_cast<std::size_t>(reader_->read(interleaved.data(), frame_capacity));
    });
    // Integer PCM is always finite; IEEE float words may hold infinities or NaN.
    if (format_.floating_point) {
        const auto samples = interleaved.first(frames * format_.channels);
        const auto bad = std::find_if(samples.begin(), samples.end(), [](float v) { return !std::isfinite(v); });
        if (bad != samples.end()) {
            const auto index = static_cast<std::uint64_t>(bad - samples.begin());
            with_bw64([&] { reader_->seekFrame(before); }); // A failed read keeps the position.
            throw Bw64Error(Bw64ErrorKind::corrupt, std::nullopt,
                            "non-finite IEEE float sample in frame " +
                                std::to_string(before + index / format_.channels) + ", channel " +
                                std::to_string(index % format_.channels));
        }
    }
    return frames;
}

} // namespace ooa::adm_detail
