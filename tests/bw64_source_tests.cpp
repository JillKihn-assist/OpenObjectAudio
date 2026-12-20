// SPDX-License-Identifier: Apache-2.0
#include "bw64_source.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <new>
#include <random>
#include <sstream>
#include <utility>

namespace {

thread_local bool fail_next_array_allocation{};

} // namespace

void* operator new[](std::size_t size) {
    if (std::exchange(fail_next_array_allocation, false)) throw std::bad_alloc{};
    return ::operator new(size);
}

void operator delete[](void* allocation) noexcept {
    ::operator delete(allocation);
}

void operator delete[](void* allocation, std::size_t) noexcept {
    ::operator delete(allocation);
}

namespace {

using namespace ooa::adm_detail;
using namespace std::string_view_literals;

void check(bool condition, const char* expression, int line) {
    if (!condition) throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
}
#define CHECK(...) check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__, __LINE__)

constexpr auto sentinel = std::numeric_limits<std::uint32_t>::max();

void put(std::string& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i != width; ++i) {
        bytes.push_back(static_cast<char>(value >> (8 * i)));
    }
}

void patch(std::string& bytes, std::size_t offset, std::uint64_t value, unsigned width) {
    std::string field;
    put(field, value, width);
    bytes.replace(offset, width, field);
}

std::string chunk(std::string_view id, std::string_view payload,
                  std::optional<std::uint32_t> size = std::nullopt) {
    std::string bytes(id);
    put(bytes, size.value_or(static_cast<std::uint32_t>(payload.size())), 4);
    bytes.append(payload);
    if (payload.size() % 2 != 0) bytes.push_back('\0');
    return bytes;
}

std::string riff(std::string_view form, std::string_view body,
                 std::optional<std::uint32_t> size = std::nullopt) {
    std::string bytes(form);
    put(bytes, size.value_or(static_cast<std::uint32_t>(4 + body.size())), 4);
    bytes.append("WAVE").append(body);
    return bytes;
}

std::string format(unsigned bits, unsigned channels = 2, unsigned tag = 1) {
    const unsigned block_alignment = channels * bits / 8;
    std::string bytes;
    put(bytes, tag, 2);
    put(bytes, channels, 2);
    put(bytes, 48000, 4);
    put(bytes, 48000 * block_alignment, 4);
    put(bytes, block_alignment, 2);
    put(bytes, bits, 2);
    return bytes;
}

std::string extensible(unsigned bits, unsigned valid_bits, std::string_view tail = {}) {
    auto bytes = format(bits, 2, 0xfffe);
    put(bytes, 22 + tail.size(), 2);
    put(bytes, valid_bits, 2);
    put(bytes, 3, 4);
    bytes.append("\x01\x00\x00\x00\x00\x00\x10\x00\x80"
                 "\x00\x00\xaa\x00\x38\x9b\x71"sv);
    return bytes.append(tail);
}

std::string chna_row(unsigned index, std::string_view uid, std::string_view track,
                     std::string_view pack) {
    std::string bytes;
    put(bytes, index, 2);
    bytes.append(uid).append(track).append(pack);
    bytes.push_back('\0');
    CHECK(bytes.size() == 40);
    return bytes;
}

std::string chna(unsigned tracks, unsigned active, std::string_view rows) {
    std::string bytes;
    put(bytes, tracks, 2);
    put(bytes, active, 2);
    return bytes.append(rows);
}

std::string ds64(std::uint64_t riff_size, std::uint64_t data_size, std::string_view table = {},
                 std::string_view trailing = {}) {
    std::string bytes;
    put(bytes, riff_size, 8);
    put(bytes, data_size, 8);
    put(bytes, 0, 8);
    put(bytes, table.size() / 12, 4);
    return bytes.append(table).append(trailing);
}

std::string ds64_entry(std::string_view id, std::uint64_t size) {
    std::string bytes(id);
    put(bytes, size, 8);
    return bytes;
}

std::string sxml(std::initializer_list<std::pair<std::string_view, std::uint32_t>> chunks,
                 std::uint16_t compression = 0) {
    std::string table;
    put(table, chunks.size(), 4);
    for (const auto& [xml, frames] : chunks) {
        put(table, xml.size(), 4);
        put(table, frames, 4);
        table.append(xml);
    }
    std::string bytes;
    put(bytes, compression, 2);
    put(bytes, table.size(), 8);
    return bytes.append(table);
}

Bw64Source open(std::string bytes, const Bw64Limits& limits = {}) {
    return Bw64Source(std::make_unique<std::istringstream>(std::move(bytes)), limits);
}

template <class Operation>
void expect_error(Bw64ErrorKind kind, Operation operation,
                  std::optional<std::uint64_t> offset = std::nullopt) {
    try {
        operation();
    } catch (const Bw64Error& error) {
        if (error.kind != kind || (offset && error.offset != offset)) {
            throw std::runtime_error(std::string("unexpected BW64 diagnostic: ") + error.what());
        }
        return;
    }
    throw std::runtime_error("operation accepted an invalid BW64 input or request");
}

std::string basic(std::string_view extra = {}) {
    return riff("RIFF", chunk("fmt ", format(16)) + chunk("data", "\x00\x40\x00\xc0"sv)
                        + std::string(extra));
}

void sample_and_metadata_reads() {
    const auto xml = "\xff\xfe<\x00x\x00/\x00>\x00"sv;
    const auto row_a = chna_row(2, "ATU_0000000a", "AC_00010001_00", "AP_00010001");
    const auto row_b = chna_row(2, "ATU_0000000b", "AT_00030001_01", std::string(11, '\0'));
    auto ids = chna(1, 2, row_a + std::string(40, '\0') + row_b + std::string(29 * 40, '\0'));
    for (unsigned bits : {16u, 24u, 32u}) {
        const auto peak = std::int64_t{1} << (bits - 1);
        const std::array values{-peak, peak - 1, -peak / 2, peak / 4,
                                std::int64_t{-1}, std::int64_t{1}};
        std::string pcm;
        for (auto value : values) put(pcm, static_cast<std::uint64_t>(value), bits / 8);

        auto fmt = bits == 24 ? extensible(bits, bits) : format(bits);
        auto rest = chunk("fmt ", fmt) + chunk("JUNK", "xy!") + chunk("data", pcm, sentinel) +
                    chunk("axml", xml) + chunk("chna", ids) + chunk("bxml", "opaque") +
                    chunk("sxml", "");
        auto sizes = ds64(4 + 8 + 30 + rest.size(), pcm.size(), {}, "x");
        const auto form = bits == 24 ? "RF64" : "BW64";
        auto source = open(riff(form, chunk("ds64", sizes) + rest, sentinel));
        const auto& parsed = source.format();
        CHECK(parsed.channels == 2 && parsed.sample_rate == 48000);
        CHECK(parsed.bits_per_sample == bits && parsed.frame_count == 3);
        CHECK(source.axml() == xml);
        CHECK(source.has_bxml() && source.has_sxml());
        CHECK(source.has_chna() && source.chna().size() == 2);
        CHECK(source.chna()[0].row == 0 && source.chna()[0].track_index == 2);
        CHECK(source.chna()[0].uid == "ATU_0000000a");
        CHECK(source.chna()[0].track_ref == "AC_00010001_00");
        CHECK(source.chna()[0].pack_ref == "AP_00010001");
        CHECK(source.chna()[1].row == 2 && source.chna()[1].track_index == 2);
        CHECK(source.chna()[1].track_ref == "AT_00030001_01" && source.chna()[1].pack_ref.empty());

        std::array<float, 5> buffer{9, 9, 9, 9, 9};
        const auto normalized = [peak](std::int64_t sample) {
            return static_cast<float>(static_cast<double>(sample) / static_cast<double>(peak));
        };
        CHECK(source.position() == 0 && source.read(buffer) == 2 && source.position() == 2);
        CHECK(std::equal(buffer.begin(), buffer.begin() + 4, values.begin(),
                         [&](float found, auto expected) { return found == normalized(expected); }));
        CHECK(buffer[4] == 9);
        CHECK(source.read(buffer) == 1);
        CHECK(buffer[0] == normalized(values[4]) && buffer[1] == normalized(values[5]));
        CHECK(source.position() == 3 && source.read(buffer) == 0);
        source.seek(1);
        CHECK(source.read(std::span(buffer).first<2>()) == 1);
        CHECK(buffer[0] == -.5f && buffer[1] == .25f);
        source.seek(3);
        CHECK(source.read(buffer) == 0);
        expect_error(Bw64ErrorKind::invalid_argument, [&] { source.seek(4); });
        expect_error(Bw64ErrorKind::invalid_argument, [&] { source.read(std::span(buffer).first<1>()); });
        CHECK(source.position() == 3);
        auto owned = source.take_axml();
        CHECK(owned && *owned == xml);
        CHECK(!source.axml() && !source.take_axml());
    }

    Bw64Limits limits;
    limits.max_pcm_bytes = 4;
    auto bounded = open(riff("RIFF", chunk("fmt ", format(16)) +
                                   chunk("data", "\x01\x00\x02\x00\x03\x00\x04\x00"sv)), limits);
    std::array<float, 4> buffer{};
    CHECK(!bounded.axml() && !bounded.has_bxml() && !bounded.has_sxml() && !bounded.has_chna());
    CHECK(bounded.read(buffer) == 1 && buffer[0] == 1.0f / 32768 && buffer[1] == 2.0f / 32768);
    CHECK(bounded.read(buffer) == 1 && buffer[0] == 3.0f / 32768 && buffer[1] == 4.0f / 32768);
    CHECK(bounded.read(buffer) == 0);

    auto empty_metadata = open(basic(chunk("axml", "") + chunk("chna", chna(0, 0, ""))));
    CHECK(empty_metadata.axml() && empty_metadata.axml()->empty());
    CHECK(empty_metadata.has_chna() && empty_metadata.chna().empty());
    std::optional<std::string> owned;
    {
        auto source = open(basic(chunk("axml", xml)));
        owned = source.take_axml();
    }
    CHECK(owned && *owned == xml);
}

void sentinel_and_riff_bounds() {
    const auto audio = chunk("fmt ", format(16, 1)) + chunk("data", "\x00\x80"sv);
    const auto table = ds64_entry("JUNK", 9001);
    const auto prefix = chunk("ds64", ds64(std::numeric_limits<std::uint64_t>::max(), 9002, table));
    auto explicit_sizes = open(riff("BW64", prefix + chunk("JUNK", "v") + audio));
    std::array<float, 1> sample{};
    CHECK(explicit_sizes.read(sample) == 1 && sample[0] == -1.0f);

    auto sentinel_junk = chunk("JUNK", "xyz", sentinel);
    const auto ds_body = chunk("ds64", ds64(0, 1234, ds64_entry("JUNK", 3)));
    auto replaced = open(riff("RF64", ds_body + sentinel_junk + audio));
    CHECK(replaced.read(sample) == 1 && sample[0] == -1.0f);

    auto appended = basic() + chunk("data", "");
    auto within_riff = open(appended);
    CHECK(within_riff.format().frame_count == 1);

    const auto corrupt = [](std::string bytes) {
        expect_error(Bw64ErrorKind::corrupt, [&] { open(std::move(bytes)); });
    };
    corrupt(std::string("RIFF\x00"sv));
    corrupt(riff("BW64", audio));
    corrupt(riff("BW64", chunk("ds64", ds64(400, 2)), sentinel));
    corrupt(riff("BW64", chunk("ds64", ds64(4, 2)) + audio, sentinel));
    corrupt(riff("BW64", chunk("ds64", ds64(0, 2), 1000u) + audio));
    corrupt(riff("BW64", chunk("ds64", ds64(0, 2), sentinel) + audio));
    corrupt(riff("BW64", chunk("ds64", ds64(0, 2, table + table)) + audio));
    corrupt(riff("BW64", ds_body + sentinel_junk + sentinel_junk + audio));
    corrupt(riff("BW64", ds_body + chunk("aBIG", "xy", sentinel) + audio));
    corrupt(riff("BW64", chunk("ds64", ds64(0, 2, ds64_entry("data", 2))) + audio));
    corrupt(riff("BW64", chunk("ds64", ds64(0, 2, table), 28u) + audio));
    corrupt(riff("BW64", prefix + prefix + audio));
    corrupt(riff("RIFF", audio, sentinel));
    corrupt(riff("RIFF", audio, 200u));
    corrupt(riff("RIFF", audio, static_cast<std::uint32_t>(audio.size() + 3)));
    corrupt(riff("RIFF", audio + "a"));
    corrupt(riff("RIFF", audio + chunk("JUNK", "v").substr(0, 9)));
    corrupt(riff("RIFF", audio + chunk("bxml", "") + chunk("bxml", "")));
    corrupt(riff("RIFF", audio + chunk("axml", "") + chunk("axml", "")));
    corrupt(riff("RIFF", audio + chunk("data", "")));
    corrupt(riff("RIFF", audio + chunk("fmt ", format(16, 1))));
    corrupt(riff("RIFF", chunk("fmt ", format(16, 1))));
    corrupt(riff("RIFF", chunk("data", "\0\0"sv)));
    corrupt(riff("RIFF", chunk("fmt ", format(16, 1)) + chunk("data", "\0\0"sv, 10u)));
    corrupt(riff("RIFF", chunk("fmt ", format(24, 1)) + chunk("data", "ab")));
    auto odd_data = open(riff("RIFF", chunk("fmt ", format(24, 1)) +
                                    chunk("data", "\x00\x00\x80"sv)));
    CHECK(odd_data.read(sample) == 1 && sample[0] == -1.0f);

    auto empty = open(riff("RIFF", chunk("fmt ", format(16, 1)) + chunk("data", "")));
    CHECK(empty.format().frame_count == 0 && empty.read(sample) == 0);
}

void extensible_pcm_extensions() {
    const auto data = chunk("data", "\x00\x40\x00\xc0"sv);
    for (const auto tail : {""sv, "\xa1"sv, "\x92\x00" "extra"sv}) {
        auto source = open(riff("RIFF", chunk("fmt ", extensible(16, 16, tail)) + data));
        std::array<float, 2> samples{};
        CHECK(source.format().frame_count == 1);
        CHECK(source.read(samples) == 1 && samples == std::array{.5f, -.5f});
        CHECK(source.read(samples) == 0);
    }

    const auto reject = [&](std::string fmt, Bw64ErrorKind kind = Bw64ErrorKind::corrupt) {
        expect_error(kind, [&] { open(riff("RIFF", chunk("fmt ", fmt) + data)); }, 12);
    };
    auto short_common = extensible(16, 16);
    short_common.pop_back();
    patch(short_common, 16, 21, 2);
    reject(short_common);

    auto long_fmt = extensible(16, 16, "\xa1\xb2\xc3"sv);
    auto missing_tail = long_fmt;
    missing_tail.pop_back();
    reject(missing_tail);

    auto oversized_fmt = long_fmt;
    patch(oversized_fmt, 16, 22, 2);
    reject(oversized_fmt);

    auto physically_truncated = riff("RIFF", chunk("fmt ", long_fmt));
    physically_truncated.resize(physically_truncated.size() - 2);
    patch(physically_truncated, 4, physically_truncated.size() - 8, 4);
    expect_error(Bw64ErrorKind::corrupt, [&] { open(physically_truncated); }, 12);

    long_fmt[39] = 'x';
    reject(long_fmt, Bw64ErrorKind::unsupported);
}

void malformed_format_chna_and_budgets() {
    const auto with_format = [](std::string payload) {
        return riff("RIFF", chunk("fmt ", payload) + chunk("data", "\0\0\0\0"sv));
    };
    const auto check_format = [&](std::string payload, Bw64ErrorKind kind) {
        expect_error(kind, [&] { open(with_format(payload)); }, 12);
    };
    check_format(format(16, 2, 3), Bw64ErrorKind::unsupported); // IEEE float words are 32 or 64 bits.
    check_format(format(20), Bw64ErrorKind::unsupported);
    check_format(format(64), Bw64ErrorKind::unsupported); // Integer words end at 32 bits.
    auto narrow_float = extensible(32, 24);
    narrow_float[24] = 3; // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
    check_format(narrow_float, Bw64ErrorKind::unsupported);
    check_format(extensible(24, 0), Bw64ErrorKind::corrupt);
    check_format(extensible(24, 25), Bw64ErrorKind::corrupt);
    auto bad_guid = extensible(24, 24);
    bad_guid.back() = 'x';
    check_format(bad_guid, Bw64ErrorKind::unsupported);
    check_format(format(16, 0), Bw64ErrorKind::corrupt);
    auto bad_alignment = format(16);
    patch(bad_alignment, 12, 2, 2);
    check_format(bad_alignment, Bw64ErrorKind::corrupt);
    auto bad_rate = format(16);
    patch(bad_rate, 8, 12, 4);
    check_format(bad_rate, Bw64ErrorKind::corrupt);
    check_format(format(16).substr(0, 15), Bw64ErrorKind::corrupt);
    check_format(extensible(24, 24).substr(0, 38), Bw64ErrorKind::corrupt);

    const auto a = chna_row(1, "ATU_0000000a", "AC_00010001_00", "AP_00010001");
    const auto duplicate = chna_row(2, "ATU_0000000A", "AC_00010002_00", "AP_00010002");
    const auto invalid_track = chna_row(3, "ATU_0000000b", "AC_00010002_00", "AP_00010002");
    const auto invalid_suffix = chna_row(1, "ATU_0000000b", "AC_00010002_01", "AP_00010002");
    const auto silent_uid = chna_row(1, "ATU_00000000", "AC_00010002_00", "AP_00010002");
    const auto dirty_slot = chna_row(0, "ATU_0000000a", "AT_00010001_01", "AP_00010001");
    const auto reserved = std::string(40, '\0');
    const auto reject_chna = [](std::string rows, std::optional<std::uint64_t> offset = std::nullopt) {
        expect_error(Bw64ErrorKind::corrupt, [&] { open(basic(chunk("chna", rows))); }, offset);
    };
    reject_chna(chna(2, 2, a));
    reject_chna(chna(2, 2, a + reserved));
    reject_chna(chna(2, 1, a));
    reject_chna(chna(1, 1, a + a));
    reject_chna(chna(1, 1, a + dirty_slot));
    reject_chna(chna(1, 1, a + "extra"));
    reject_chna(chna(2, 2, a + duplicate), 100);
    reject_chna(chna(1, 1, invalid_track), 60);
    reject_chna(chna(1, 1, invalid_suffix), 60);
    reject_chna(chna(1, 1, silent_uid), 60);

    const auto with_rows = basic(chunk("chna", chna(1, 1, a + reserved)));
    Bw64Limits limits;
    limits.max_chna_slots = 1;
    expect_error(Bw64ErrorKind::resource_limit, [&] { open(with_rows, limits); }, 48);
    limits.max_chna_slots = 2;
    CHECK(open(with_rows, limits).chna().size() == 1);
    limits.max_axml_bytes = 2;
    CHECK(open(basic(chunk("axml", "ab")), limits).axml() == "ab");
    expect_error(Bw64ErrorKind::resource_limit, [&] { open(basic(chunk("axml", "abc")), limits); }, 48);
    limits.max_ds64_entries = 0;
    const auto table = chunk("ds64", ds64(0, 4, ds64_entry("JUNK", 3)));
    const auto body = chunk("fmt ", format(16)) + chunk("data", "\0\0\0\0"sv);
    expect_error(Bw64ErrorKind::resource_limit, [&] { open(riff("BW64", table + body), limits); }, 12);
    const auto invalid_form = chunk("ds64", ds64(4, 4, ds64_entry("JUNK", 3)));
    expect_error(Bw64ErrorKind::corrupt,
                 [&] { open(riff("BW64", invalid_form + body, sentinel), limits); }, 12);
    limits.max_chunks = 1;
    expect_error(Bw64ErrorKind::resource_limit, [&] { open(basic(), limits); }, 36);
    limits.max_chunks = 2;
    limits.max_pcm_bytes = 3;
    expect_error(Bw64ErrorKind::resource_limit, [&] { open(basic(), limits); }, 36);
    expect_error(Bw64ErrorKind::invalid_argument, [] { Bw64Source source(std::unique_ptr<std::istream>{}); });
}

enum class StreamException { none, allocation, io };

void throw_stream_exception(StreamException failure) {
    if (failure == StreamException::allocation) throw std::bad_alloc{};
    if (failure == StreamException::io) throw std::ios_base::failure("injected stream failure");
}

struct SeekException {
    std::ios::seekdir direction;
    std::streamoff offset;
    StreamException failure;
};

class ControlledBuffer : public std::stringbuf {
public:
    explicit ControlledBuffer(std::string bytes) : std::stringbuf(std::move(bytes), std::ios::in) {}

    bool short_read{};
    bool unseekable{};
    std::streamsize bytes_read{};
    std::optional<std::streamoff> rejected_seek;
    StreamException read_exception{};
    std::optional<SeekException> seek_exception;

private:
    std::streamsize xsgetn(char* out, std::streamsize requested) override {
        throw_stream_exception(read_exception);
        const auto bytes = std::stringbuf::xsgetn(out, requested - (short_read && requested > 0 ? 1 : 0));
        bytes_read += bytes;
        return bytes;
    }

    pos_type seekoff(off_type offset, std::ios::seekdir direction, std::ios::openmode mode) override {
        if (seek_exception && seek_exception->direction == direction && seek_exception->offset == offset) {
            throw_stream_exception(seek_exception->failure);
        }
        if (unseekable || (direction == std::ios::beg && rejected_seek == offset)) {
            return pos_type(off_type(-1));
        }
        return std::stringbuf::seekoff(offset, direction, mode);
    }
};

class ControlledStream : public std::istream {
public:
    explicit ControlledStream(std::string bytes)
        : std::istream(nullptr), buffer(std::move(bytes)) {
        rdbuf(&buffer);
    }

    ControlledBuffer buffer;
};

void xml_carriers_and_pcm_position() {
    const auto first = "<aa/>"sv; // The next header follows the odd-length payload immediately.
    const auto second = "<b>" + std::string(4096, 'x') + "</b>";
    auto serial = sxml({{first, 1}, {second, 2}});
    put(serial, 2, 4);
    put(serial, 27, 8);
    put(serial, 1, 8);
    put(serial, 14, 8);
    put(serial, 0, 8);
    const auto binary = std::string("\0\0<c/>"sv);
    const auto sizes = ds64_entry("sxml", serial.size()) + ds64_entry("bxml", binary.size());
    const auto pcm = "\x00\x40\x00\xc0\x00\x20\x00\xe0\x00\x80\x00\x00"sv;
    const auto body = chunk("ds64", ds64(0, pcm.size(), sizes)) + chunk("fmt ", format(16)) +
        chunk("sxml", serial, sentinel) + chunk("data", pcm, sentinel) + chunk("bxml", binary, sentinel);
    const auto file = riff("BW64", body);
    auto stream = std::make_unique<ControlledStream>(file);
    auto& control = stream->buffer;
    Bw64Source source(std::move(stream));
    std::array<float, 2> samples{};
    CHECK(source.read(samples) == 1 && samples == std::array{.5f, -.5f});
    const auto before = control.bytes_read;
    const auto entries = source.index_sxml();
    CHECK(!source.sxml_compressed() && entries.size() == 2);
    CHECK(entries[0].offset == file.find(first) && entries[0].bytes == first.size() && entries[0].samples == 1);
    CHECK(entries[1].offset == file.find(second) && entries[1].bytes == second.size() && entries[1].samples == 2);
    CHECK(before < 4096);
    CHECK(control.bytes_read - before == 14 + 2 * 8 + 4 + 2 * 16); // Headers and alignment points only.
    CHECK(source.read_xml(entries[1]) == second && source.read_xml(entries[0]) == first);
    CHECK(source.read_bxml() == "<c/>" && !source.bxml_compressed());
    CHECK(source.position() == 1 && source.read(samples) == 1 && samples == std::array{.25f, -.25f});

    control.short_read = true;
    expect_error(Bw64ErrorKind::io, [&] { source.read_xml(entries[0]); }, entries[0].offset);
    control.short_read = false;
    CHECK(source.position() == 2 && source.read(samples) == 1 && samples == std::array{-1.f, 0.f});
    CHECK(source.read_bxml() == "<c/>" && source.read(samples) == 0);
    source.seek(0);
    control.rejected_seek = static_cast<std::streamoff>(entries[1].offset);
    expect_error(Bw64ErrorKind::io, [&] { source.read_xml(entries[1]); }, entries[1].offset);
    control.rejected_seek.reset();
    CHECK(source.read(samples) == 1 && samples == std::array{.5f, -.5f});
}

void xml_extents_and_limits() {
    auto payload = sxml({{"<a/>", 1}});
    CHECK(open(basic(chunk("sxml", payload))).index_sxml().front().samples == 1);
    put(payload, 0, 4);
    CHECK(open(basic(chunk("sxml", payload))).index_sxml().size() == 1);
    auto divided = open(basic(chunk("sxml", sxml({{"<a/>", 0}, {"<b/>", 1}}))));
    const auto entries = divided.index_sxml();
    CHECK(entries.size() == 2 && entries.front().samples == 0 && entries.back().samples == 1);

    const auto reject = [](std::string bytes, Bw64ErrorKind kind = Bw64ErrorKind::corrupt,
                           const Bw64Limits& limits = {}) {
        auto source = open(basic(chunk("sxml", bytes)), limits);
        expect_error(kind, [&] { source.index_sxml(); });
        std::array<float, 2> samples{};
        CHECK(source.read(samples) == 1 && samples == std::array{.5f, -.5f});
    };
    reject(payload.substr(0, 13));
    reject(sxml({{"<a/>", 1}}, 2), Bw64ErrorKind::unsupported);
    reject(sxml({{"<a/>", 2}}));
    reject(sxml({}));
    const auto changed = [&](std::size_t at, std::uint64_t value, unsigned width = 4) {
        auto bytes = payload;
        patch(bytes, at, value, width);
        reject(bytes);
    };
    changed(6, 1);  // High word of the table size.
    changed(10, 2); // Count exceeds the possible number of sub-chunks.
    changed(14, 5); // XML extends into nAlignmentPoints.
    changed(14, 3); // Unaccounted byte in the sub-chunk table.
    changed(26, 1); // Missing point.
    reject(payload.substr(0, payload.size() - 1));
    patch(payload, 26, 1, 4);
    put(payload, 14, 8);
    put(payload, 0, 8);
    changed(30, 22, 8); // Offset points inside the XML body.
    changed(30, std::numeric_limits<std::uint64_t>::max(), 8);
    changed(38, std::uint64_t{1} << 32, 8);
    reject(payload + "x");

    Bw64Limits limits;
    limits.max_chunks = 3;
    reject(sxml({{"<a/>", 0}, {"<b/>", 0}, {"<c/>", 0}, {"<d/>", 1}}),
           Bw64ErrorKind::resource_limit, limits);
    patch(payload, 26, 4, 4);
    payload.append(48, '\0');
    reject(payload, Bw64ErrorKind::resource_limit, limits);
    limits.max_axml_bytes = 4;
    reject(sxml({{"<ab/>", 1}}), Bw64ErrorKind::resource_limit, limits);
    CHECK(open(basic(chunk("bxml", "\0\0<a/>"sv)), limits).read_bxml() == "<a/>");
    expect_error(Bw64ErrorKind::resource_limit,
                 [&] { open(basic(chunk("bxml", "\0\0<ab/>"sv)), limits).read_bxml(); });
    expect_error(Bw64ErrorKind::corrupt, [] { open(basic(chunk("bxml", "x"))).read_bxml(); });
    expect_error(Bw64ErrorKind::unsupported, [] { open(basic(chunk("bxml", "\2\0<a/>"sv))).read_bxml(); });
}

void gzip_carriers() {
    // RFC 1952 member for <a/>.
    const auto gzip = "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff\xb3\x49\xd4"
                      "\xb7\x03\x00\xd4\x1c\xd1\x01\x04\x00\x00\x00"sv;
    auto source = open(basic(chunk("sxml", sxml({{gzip, 1}}, 1)) +
                             chunk("bxml", std::string("\1\0"sv).append(gzip))));
    const auto entry = source.index_sxml().front();
    CHECK(source.sxml_compressed());
#ifdef OOA_HAVE_ZLIB
    CHECK(source.read_xml(entry) == "<a/>");
    CHECK(source.read_bxml() == "<a/>" && source.bxml_compressed());
#else
    expect_error(Bw64ErrorKind::unsupported, [&] { source.read_xml(entry); });
    expect_error(Bw64ErrorKind::unsupported, [&] { source.read_bxml(); });
#endif
}

void stream_failure_and_recovery() {
    auto installed = std::make_unique<ControlledStream>(basic());
    auto& controls = installed->buffer;
    installed->exceptions(std::ios::failbit | std::ios::badbit);
    Bw64Source source(std::move(installed));
    std::array<float, 2> samples{8, 8};

    controls.short_read = true;
    expect_error(Bw64ErrorKind::io, [&] { source.read(samples); }, 44);
    CHECK(source.position() == 0 && samples == std::array{8.0f, 8.0f});
    controls.short_read = false;
    expect_error(Bw64ErrorKind::io, [&] { source.read(samples); }, 44);
    source.seek(0);
    CHECK(source.read(samples) == 1 && samples == std::array{.5f, -.5f});

    controls.rejected_seek = 44;
    expect_error(Bw64ErrorKind::io, [&] { source.seek(0); }, 44);
    CHECK(source.position() == 1);
    controls.rejected_seek.reset();
    source.seek(0);
    CHECK(source.read(samples) == 1);
    controls.short_read = true;
    source.seek(0);
    expect_error(Bw64ErrorKind::io, [&] { source.read(samples); });
    // Destruction must stay safe with the owned input in its failed read state.

    auto unseekable = std::make_unique<ControlledStream>(basic());
    unseekable->buffer.unseekable = true;
    expect_error(Bw64ErrorKind::io, [&] { Bw64Source invalid(std::move(unseekable)); });
    auto short_header = std::make_unique<ControlledStream>(basic());
    short_header->buffer.short_read = true;
    expect_error(Bw64ErrorKind::io, [&] { Bw64Source invalid(std::move(short_header)); }, 0);
}

template <class Operation>
void expect_bad_alloc(Operation operation) {
    try {
        operation();
    } catch (const std::bad_alloc&) {
        return;
    }
    throw std::runtime_error("stream operation swallowed std::bad_alloc");
}

void expect_unpositioned_open_io(std::unique_ptr<std::istream> input) {
    try {
        Bw64Source source(std::move(input));
    } catch (const Bw64Error& error) {
        CHECK(error.kind == Bw64ErrorKind::io && !error.offset);
        return;
    }
    throw std::runtime_error("stream without a measurable extent was accepted");
}

void stream_exception_types_and_recovery() {
    auto input = std::make_unique<ControlledStream>(basic());
    auto& control = input->buffer;
    input->seekg(7);
    input->setstate(std::ios::badbit | std::ios::eofbit);
    Bw64Source source(std::move(input));
    std::array<float, 2> samples{8.0f, 8.0f};

    control.read_exception = StreamException::allocation;
    expect_bad_alloc([&] { source.read(samples); });
    CHECK(source.position() == 0 && samples == std::array{8.0f, 8.0f});
    control.read_exception = StreamException::none;
    expect_error(Bw64ErrorKind::io, [&] { source.read(samples); }, 44);
    source.seek(0);
    CHECK(source.read(samples) == 1 && samples == std::array{.5f, -.5f});

    control.seek_exception = SeekException{std::ios::beg, 44, StreamException::allocation};
    expect_bad_alloc([&] { source.seek(0); });
    CHECK(source.position() == 1);
    control.seek_exception->failure = StreamException::io;
    expect_error(Bw64ErrorKind::io, [&] { source.seek(0); }, 44);
    CHECK(source.position() == 1);
    control.seek_exception.reset();
    source.seek(0);

    samples.fill(8.0f);
    control.read_exception = StreamException::io;
    expect_error(Bw64ErrorKind::io, [&] { source.read(samples); }, 44);
    CHECK(source.position() == 0 && samples == std::array{8.0f, 8.0f});
    control.read_exception = StreamException::none;
    source.seek(0);
    CHECK(source.read(samples) == 1 && samples == std::array{.5f, -.5f});

    expect_unpositioned_open_io(std::make_unique<std::istream>(nullptr));

    auto cannot_measure = std::make_unique<ControlledStream>(basic());
    cannot_measure->buffer.seek_exception = SeekException{std::ios::end, 0, StreamException::io};
    expect_unpositioned_open_io(std::move(cannot_measure));

    auto cannot_scan = std::make_unique<ControlledStream>(basic());
    cannot_scan->buffer.seek_exception = SeekException{std::ios::beg, 12, StreamException::io};
    expect_error(Bw64ErrorKind::io, [&] { Bw64Source invalid(std::move(cannot_scan)); }, 12);

    auto cannot_read_header = std::make_unique<ControlledStream>(basic());
    cannot_read_header->buffer.read_exception = StreamException::allocation;
    expect_bad_alloc([&] { Bw64Source invalid(std::move(cannot_read_header)); });
}

void allocation_failure_keeps_pcm_position() {
    const auto pcm = "\x00\x40\x00\xc0\x00\x20\x00\xe0\x00\x80\x00\x00"sv;
    auto source = open(riff("RIFF", chunk("fmt ", format(16)) + chunk("data", pcm)));
    std::array<float, 4> samples{};
    CHECK(source.read(std::span(samples).first<2>()) == 1);
    CHECK(source.position() == 1);
    samples.fill(8.0f);

    // The larger read must grow the source's encoded PCM scratch.
    fail_next_array_allocation = true;
    bool allocation_failed = false;
    try {
        source.read(samples);
    } catch (const std::bad_alloc&) {
        allocation_failed = true;
    }
    CHECK(allocation_failed && !fail_next_array_allocation);
    CHECK(source.position() == 1 && samples == std::array{8.0f, 8.0f, 8.0f, 8.0f});
    source.seek(1);
    CHECK(source.read(samples) == 2 && samples == std::array{.25f, -.25f, -1.0f, 0.0f});
    CHECK(source.position() == 3 && source.read(samples) == 0);
}

void many_chna_slots() {
    constexpr unsigned row_count = 16000;
    std::string rows;
    rows.reserve((row_count + 16) * 40);
    const auto pack = "AP_00010001";
    for (unsigned uid = 1; uid <= row_count; ++uid) {
        std::string name = "ATU_00000000";
        for (unsigned digit = 0; digit != 8; ++digit) {
            name[11 - digit] = "0123456789abcdef"[(uid >> (4 * digit)) & 0xf];
        }
        rows += chna_row(2, name, "AC_00010001_00", pack);
    }
    rows.resize(rows.size() + 16 * 40, '\0');
    auto source = open(basic(chunk("chna", chna(1, row_count, rows))));
    CHECK(source.chna().size() == row_count);
    CHECK(source.chna().front().uid == "ATU_00000001");
    CHECK(source.chna().back().uid == "ATU_00003e80");
    CHECK(source.chna().back().row == row_count - 1);
}

class TempDirectory {
public:
    TempDirectory() {
        const auto base = std::filesystem::temp_directory_path();
        std::random_device random;
        do {
            path = base / ("ooa-bw64-source-" + std::to_string(random()));
        } while (!std::filesystem::create_directory(path));
    }

    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::filesystem::path path;
};

void sparse_64_bit_file() {
    constexpr std::uint64_t junk_size = (std::uint64_t{1} << 32) + 1;
    constexpr std::uint64_t frame_count = std::uint64_t{1} +
        std::numeric_limits<std::int32_t>::max() + 3;
    constexpr std::uint32_t pcm_alignment = 2;
    const auto fmt = chunk("fmt ", format(16, 1));
    const auto tail = chunk("axml", "<a/>");
    const auto table = ds64_entry("JUNK", junk_size);
    const auto fmt_offset = 12 + 8 + ds64(0, 0, table).size() + 8 + junk_size + 1;
    const auto pcm_offset = fmt_offset + fmt.size() + 8;
    const auto tail_offset = pcm_offset + frame_count * pcm_alignment;
    const auto riff_size = tail_offset + tail.size() - 8;
    const auto prefix = riff("BW64", chunk("ds64", ds64(riff_size, frame_count * pcm_alignment, table))
                            + chunk("JUNK", "", sentinel), sentinel);

    TempDirectory directory;
    const auto path = directory.path / std::filesystem::path(u8"稀疏.wav");
    {
        std::ofstream file(path, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        const auto write_at = [&](std::uint64_t offset, std::string_view data) {
            file.seekp(static_cast<std::streamoff>(offset));
            file.write(data.data(), static_cast<std::streamsize>(data.size()));
        };
        write_at(0, prefix);
        write_at(fmt_offset, fmt + chunk("data", "", sentinel));
        write_at(pcm_offset, "\x00\x80"sv);
        write_at(tail_offset - 6, "\x39\x30\x00\x40\xc7\xcf"sv);
        write_at(tail_offset, tail);
        file.close();
    }
    CHECK(std::filesystem::file_size(path) == riff_size + 8);
    Bw64Limits limits;
    limits.max_axml_bytes = 4;
    limits.max_ds64_entries = 1;
    limits.max_chunks = 5;
    limits.max_pcm_bytes = 4;
    Bw64Source source(path, limits);
    CHECK(source.format().frame_count == frame_count && source.axml() == "<a/>");
    std::array<float, 2> samples{};
    CHECK(source.read(std::span(samples).first<1>()) == 1 && samples[0] == -1.0f);
    source.seek(frame_count - 3);
    CHECK(source.position() > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()));
    CHECK(source.read(samples) == 2 && samples == std::array{12345.0f / 32768, .5f});
    CHECK(source.read(samples) == 1 && samples[0] == -12345.0f / 32768);
    CHECK(source.position() == frame_count && source.read(samples) == 0);
    source.seek(frame_count - 1);
    CHECK(source.read(samples) == 1 && samples[0] == -12345.0f / 32768);
    source.seek(frame_count);
    CHECK(source.read(samples) == 0);
    expect_error(Bw64ErrorKind::invalid_argument, [&] { source.seek(frame_count + 1); });
}

void sparse_sxml_table() {
    // The final XML header and its PCM timestamp both need a high word.
    constexpr std::uint64_t rows = 256;
    constexpr std::uint64_t step = 1 << 24;
    constexpr auto last_header = 14 + rows * (8 + step);
    constexpr auto frames = rows * step + 2;
    constexpr auto serial_size = last_header + 8 + 4 + 4 + 16;
    auto prefix = riff("BW64", chunk("ds64", ds64(0, frames, ds64_entry("sxml", serial_size))) +
                       chunk("fmt ", format(8, 1)) + chunk("sxml", "", sentinel), sentinel);
    const auto start = prefix.size();
    patch(prefix, 20, start + serial_size + frames, 8);
    put(prefix, 0, 2);
    put(prefix, serial_size - 10 - 20, 8);
    put(prefix, rows + 1, 4);
    std::string header, tail;
    put(header, step, 4);
    put(header, step, 4);
    put(tail, 4, 4);
    put(tail, 2, 4);
    tail += "<z/>";
    put(tail, 1, 4);
    put(tail, last_header, 8);
    put(tail, rows * step, 8);
    tail += chunk("data", "", sentinel);

    TempDirectory directory;
    const auto path = directory.path / "serial.wav";
    {
        std::ofstream file(path, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file << prefix;
        for (unsigned i = 0; i < rows; ++i) {
            file << header;
            file.seekp(step, std::ios::cur);
        }
        file << tail;
        file.seekp(frames - 2, std::ios::cur);
        file.write("\x40\xc0", 2);
        file.close();
    }
    Bw64Source source(path);
    source.seek(frames - 2);
    const auto entries = source.index_sxml();
    CHECK(entries.size() == rows + 1 && entries.back().offset == start + last_header + 8);
    CHECK(source.read_xml(entries.back()) == "<z/>");
    std::array<float, 2> pcm{};
    CHECK(source.read(pcm) == 2 && pcm == std::array{-.5f, .5f});
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "sparse") {
            sparse_64_bit_file();
            sparse_sxml_table();
        } else {
            sample_and_metadata_reads();
            sentinel_and_riff_bounds();
            extensible_pcm_extensions();
            malformed_format_chna_and_budgets();
            xml_carriers_and_pcm_position();
            xml_extents_and_limits();
            gzip_carriers();
            stream_failure_and_recovery();
            stream_exception_types_and_recovery();
            allocation_failure_keeps_pcm_position();
            many_chna_slots();
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
