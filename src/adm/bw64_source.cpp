// SPDX-License-Identifier: Apache-2.0
#include "bw64_source.hpp"
#include "xml_payload.hpp"

#include <bw64/reader.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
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

// libbw64 has already resolved ds64 sizes and checked every chunk against
// the RIFF and physical extents. Only copy its header list on carrier selection.
bw64::ChunkHeader xml_chunk(const bw64::Bw64Reader& reader, std::uint32_t id) {
    for (const auto& header : reader.chunks()) {
        if (header.id == id) return header;
    }
    throw Bw64Error(Bw64ErrorKind::invalid_argument, std::nullopt, "missing BW64 XML chunk");
}

struct XmlInput {
    std::istream& stream;
    std::uint64_t offset{};

    void seek(std::uint64_t position) {
        offset = position;
        stream.clear();
        stream.seekg(static_cast<std::streamoff>(position), std::ios::beg);
        if (!stream) throw Bw64Error(Bw64ErrorKind::io, position, "could not seek to BW64 XML");
    }

    template <class T>
    T field() {
        T value;
        bw64::utils::readValue(stream, value);
        offset += sizeof(T);
        return value;
    }

    std::uint16_t format() {
        const auto type = field<std::uint16_t>();
        if (type > 1) {
            throw Bw64Error(Bw64ErrorKind::unsupported, offset - 2, "unknown BW64 XML compression method");
        }
        return type;
    }

    void check_size(std::uint64_t bytes, std::size_t limit) const {
        if (bytes > limit || bytes > std::numeric_limits<std::streamsize>::max()) {
            throw Bw64Error(Bw64ErrorKind::resource_limit, offset, "encoded BW64 XML exceeds byte limit");
        }
    }

    std::string document(std::size_t bytes, std::uint16_t type, std::size_t limit) {
        std::string encoded(bytes, '\0');
        bw64::utils::readChunk(stream, encoded.data(), encoded.size());
        return decode_xml_payload(std::move(encoded), type, limit, offset);
    }
};

// Metadata seeks move the shared stream but leave libbw64's logical cursor
// intact. Reposition even after a failed read or a rejected document.
template <class Operation>
auto with_xml(bw64::Bw64Reader& reader, std::istream& stream, Operation operation) {
    return with_bw64([&] {
        XmlInput input{stream};
        decltype(operation(input)) result;
        try {
            result = operation(input);
        } catch (const std::runtime_error& error) {
            const bool io = !stream;
            reader.seekFrame(reader.tell());
            if (io) throw Bw64Error(Bw64ErrorKind::io, input.offset, error.what());
            throw;
        } catch (...) {
            reader.seekFrame(reader.tell());
            throw;
        }
        reader.seekFrame(reader.tell());
        return result;
    });
}

void check_alignment_points(XmlInput& input, std::uint64_t start, std::uint64_t remaining,
                            std::span<const SxmlEntry> entries, std::size_t limit) {
    if (remaining == 0) return;
    if (remaining < 4) {
        throw Bw64Error(Bw64ErrorKind::corrupt, input.offset, "truncated SXML alignment count");
    }
    const auto points = input.field<std::uint32_t>();
    if (remaining != 4 + 16ULL * points) {
        throw Bw64Error(Bw64ErrorKind::corrupt, input.offset - 4, "invalid SXML alignment table extent");
    }
    if (points > limit) {
        throw Bw64Error(Bw64ErrorKind::resource_limit, input.offset - 4, "SXML alignment point limit exceeded");
    }
    if (points == 0) return;

    // Offsets start at fmtType and identify sub-chunk headers.
    // Match each alignment point independently of table order.
    const auto header = [start](const SxmlEntry& entry) { return entry.offset - start - 8; };
    std::vector<std::uint64_t> starts(entries.size());
    for (std::size_t i = 1; i < entries.size(); ++i) {
        starts[i] = starts[i - 1] + entries[i - 1].samples;
    }
    for (std::uint32_t i = 0; i < points; ++i) {
        const auto offset = input.field<std::uint64_t>();
        const auto frame = input.field<std::uint64_t>();
        const auto found = std::ranges::lower_bound(entries, offset, {}, header);
        if (found == entries.end() || header(*found) != offset ||
            starts[static_cast<std::size_t>(found - entries.begin())] != frame) {
            throw Bw64Error(Bw64ErrorKind::corrupt, input.offset - 16, "invalid SXML alignment point");
        }
    }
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
    : stream_(std::move(stream)), limits_(limits) {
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

Bw64Limits Bw64Source::remaining_container_limits() const {
    auto remaining = limits_;
    const auto headers = reader_->chunks();
    remaining.max_chunks -= headers.size();
    // Count reserved rows too. The parser checked these table extents
    // against the limits supplied when opening this file.
    for (const auto& header : headers) {
        if (header.id == bw64::utils::fourCC("chna"))
            remaining.max_chna_slots -= static_cast<std::uint32_t>((header.size - 4) / 40);
    }
    if (const auto ds64 = reader_->ds64Chunk()) remaining.max_ds64_entries -= ds64->tableLength();
    return remaining;
}

std::string Bw64Source::read_bxml() {
    const auto chunk = xml_chunk(*reader_, bw64::utils::fourCC("bxml"));
    if (chunk.size < 2) {
        throw Bw64Error(Bw64ErrorKind::corrupt, chunk.position, "missing BXML compression method");
    }
    return with_xml(*reader_, *stream_, [&](XmlInput& input) {
        input.seek(chunk.position + 8);
        const auto type = input.format();
        input.check_size(chunk.size - 2, limits_.max_axml_bytes);
        auto xml = input.document(static_cast<std::size_t>(chunk.size - 2), type, limits_.max_axml_bytes);
        bxml_format_ = type;
        return xml;
    });
}

std::vector<SxmlEntry> Bw64Source::index_sxml() {
    const auto chunk = xml_chunk(*reader_, bw64::utils::fourCC("sxml"));
    const auto start = chunk.position + 8;
    if (chunk.size < 14) {
        throw Bw64Error(Bw64ErrorKind::corrupt, chunk.position, "truncated SXML header");
    }
    return with_xml(*reader_, *stream_, [&](XmlInput& input) {
        input.seek(start);
        const auto type = input.format();
        // BS.2088-2 §7.2 includes nSubXMLChunks in the 64-bit table size.
        const auto size = input.field<std::uint64_t>();
        const auto count = input.field<std::uint32_t>();
        if (size > chunk.size - 10 || count == 0 || size < 4 + 8ULL * count) {
            throw Bw64Error(Bw64ErrorKind::corrupt, start + 2, "invalid SXML sub-chunk table extent");
        }
        if (count > limits_.max_chunks) {
            throw Bw64Error(Bw64ErrorKind::resource_limit, start + 10, "SXML sub-chunk limit exceeded");
        }
        const auto end = start + 10 + size;
        std::vector<SxmlEntry> entries;
        entries.reserve(count);
        std::uint64_t samples{};
        for (std::uint32_t i = 0; i < count; ++i) {
            if (end - input.offset < 8) {
                throw Bw64Error(Bw64ErrorKind::corrupt, input.offset, "truncated SXML sub-chunk header");
            }
            const auto bytes = input.field<std::uint32_t>();
            const auto frames = input.field<std::uint32_t>();
            if (bytes > end - input.offset) {
                throw Bw64Error(Bw64ErrorKind::corrupt, input.offset - 8, "SXML payload exceeds its table");
            }
            input.check_size(bytes, limits_.max_axml_bytes);
            entries.push_back({input.offset, bytes, frames});
            samples += frames;
            input.seek(input.offset + bytes);
        }
        if (input.offset != end) {
            throw Bw64Error(Bw64ErrorKind::corrupt, input.offset, "trailing bytes in SXML sub-chunk table");
        }
        if (samples != format_.frame_count) {
            throw Bw64Error(Bw64ErrorKind::corrupt, start, "SXML sample total differs from PCM frame count");
        }
        check_alignment_points(input, start, chunk.size - 10 - size, entries, limits_.max_chunks);
        sxml_format_ = type;
        return entries;
    });
}

std::string Bw64Source::read_xml(const SxmlEntry& entry) {
    return with_xml(*reader_, *stream_, [&](XmlInput& input) {
        input.seek(entry.offset);
        return input.document(entry.bytes, sxml_format_, limits_.max_axml_bytes);
    });
}

std::uint64_t Bw64Source::position() const noexcept {
    return reader_->tell();
}

bool Bw64Source::needs_seek() const noexcept {
    return !stream_->good();
}

std::size_t Bw64Source::read_capacity() const noexcept {
    return limits_.max_pcm_bytes / reader_->blockAlignment();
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
