// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "media.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <set>

namespace cli {

// FFmpeg returns one packet per lace, with the Block's TrackNumber byte
// position. Its SKIP_SAMPLES has already rounded both timing fields to the
// declared track rate. Read the native ns fields from that same open file.
// Walk element boundaries so a demuxer resync cannot hide a missing Block.
class MatroskaTiming {
    static constexpr uint32_t segment = 0x18538067, tracks = 0x1654ae6b, cluster = 0x1f43b675;
    struct Element {
        uint32_t id;
        int64_t begin, end;
        bool unknown;

        int64_t integer_width() const {
            if (end - begin > 8) fail(begin, "oversized integer");
            return end - begin;
        }
        void check_float() const {
            const auto width = end - begin;
            if (width && width != 4 && width != 8) fail(begin, "invalid float width");
        }
    };
    struct Track {
        uint64_t number{};
        int64_t delay{};
    };
    AVIOContext *io_;
    int64_t size_, segment_end_, next_{}, cluster_end_{}, tracks_begin_{};
    std::array<uint8_t, 32768> previous_;
    int64_t previous_begin_{}, previous_end_{}, offset_{};
    bool open_cluster_{};
    std::vector<Track> audio_;
    std::set<uint64_t> numbers_;
    uint64_t selected_{};
    int64_t block_position_{};
    unsigned remaining_{};

    [[noreturn]] static void fail(int64_t pos, const char *reason, ooa_status status = OOA_CORRUPT) {
        throw InputError(status, "demux", pos, std::string("Matroska ") + reason + " at byte " + std::to_string(pos));
    }
    void seek(int64_t pos) {
        if (pos > size_) fail(size_, "short file", OOA_TRUNCATED);
        if (avio_seek(io_, pos, SEEK_SET) != pos)
            fail(pos, "seek failed", OOA_IO_ERROR);
    }
    uint8_t byte(int64_t end) {
        if (offset_ >= end) fail(offset_, "short element");
        const auto pos = offset_++;
        if (pos >= previous_begin_ && pos < previous_end_) return previous_[pos - previous_begin_];
        if (pos != avio_tell(io_)) seek(pos);
        uint8_t value;
        if (avio_read(io_, &value, 1) != 1)
            fail(pos, "short read", io_->error ? OOA_IO_ERROR : OOA_TRUNCATED);
        return value;
    }

    // Element IDs retain their width marker. Sizes and TrackNumbers do not.
    uint64_t vint(int64_t end, bool id = false, bool *unknown = nullptr) {
        const auto first = byte(end);
        const auto extra = std::countl_zero(first);
        if (!first || (id && extra >= 4)) fail(offset_ - 1, "invalid VINT");
        uint64_t value = id ? first : first ^ (0x80 >> extra);
        for (int i = 0; i < extra; ++i) value = (value << 8) | byte(end);
        if (unknown) *unknown = value == (uint64_t{1} << (7 * (extra + 1))) - 1;
        return value;
    }
    Element take(int64_t &cursor, int64_t end) {
        offset_ = cursor;
        const auto id = static_cast<uint32_t>(vint(end, true));
        bool unknown;
        const auto length = vint(end, false, &unknown);
        const auto begin = offset_;
        if (!unknown && length > static_cast<uint64_t>(end - begin)) fail(cursor, "element exceeds parent");
        cursor = unknown ? end : begin + static_cast<int64_t>(length);
        // A Segment or Cluster may contain complete Blocks before a missing tail.
        if (id != segment && id != cluster) {
            if (unknown) fail(begin, "unknown element size");
            if (cursor > size_) fail(begin, "truncated element", OOA_TRUNCATED);
        }
        return {id, begin, cursor, unknown};
    }
    uint64_t integer(Element field, bool sign = false) {
        const auto width = field.integer_width();
        uint64_t value{};
        for (int i = 0; i < width; ++i) value = (value << 8) | byte(field.end);
        if (sign && width && width < 8 && (value >> (width * 8 - 1)))
            value |= UINT64_MAX << (width * 8);
        return value;
    }

    void read_tracks(Element table, const AVFormatContext &input) {
        // libavformat emits audio streams in TrackEntry order. Other entries
        // can be skipped, and TrackNumber is independent of AVStream::index.
        unsigned stream = 0;
        for (auto pos = table.begin; pos < table.end;) {
            const auto entry = take(pos, table.end);
            if (entry.id != 0xae) continue;
            Track track;
            uint64_t type{};
            bool delay_seen = false;
            for (auto p = entry.begin; p < entry.end;) {
                const auto field = take(p, entry.end);
                switch (field.id) {
                case 0xd7:
                    if (track.number) fail(field.begin, "duplicate TrackNumber");
                    track.number = integer(field);
                    if (!track.number) fail(field.begin, "invalid TrackNumber");
                    break;
                case 0x83:
                    if (type) fail(field.begin, "duplicate TrackType");
                    type = integer(field);
                    if (!type) fail(field.begin, "invalid TrackType");
                    break;
                case 0x23314f: // TrackTimestampScale
                    field.check_float();
                    break;
                case 0x56aa:
                    if (delay_seen) fail(field.begin, "duplicate CodecDelay");
                    delay_seen = true;
                    track.delay = static_cast<int64_t>(integer(field));
                    if (track.delay < 0) fail(field.begin, "CodecDelay out of range");
                    break;
                }
            }
            if (!track.number || numbers_.size() >= static_cast<size_t>(input.max_streams) ||
                !numbers_.insert(track.number).second)
                fail(entry.begin, "invalid TrackEntry directory");
            if (type != 2) continue;
            while (stream < input.nb_streams && input.streams[stream]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                ++stream;
            if (stream == input.nb_streams) fail(entry.begin, "unmatched audio track");
            audio_[stream++] = track;
        }
        for (; stream < input.nb_streams; ++stream)
            if (input.streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
                fail(table.begin, "missing audio TrackEntry");
    }

    static bool segment_child(uint32_t id) {
        // Siblings terminate an unknown-sized Cluster. Global Void and CRC-32
        // elements may appear within it.
        return id == cluster || id == tracks || id == 0x1549a966 || id == 0x1c53bb6b ||
               id == 0x1254c367 || id == 0x114d9b74 || id == 0x1941a469 || id == 0x1043a770;
    }

    bool read_block(Element element) {
        auto block = element;
        padding_ns = 0;
        if (element.id == 0xa0) {
            // DiscardPadding can precede or follow the Block in a BlockGroup.
            bool found = false, padded = false;
            for (auto p = element.begin; p < element.end;) {
                const auto field = take(p, element.end);
                if (field.id == 0xa1) {
                    if (found) fail(field.begin, "duplicate Block");
                    found = true;
                    block = field;
                } else if (field.id == 0x9b || field.id == 0xfb) { // BlockDuration, ReferenceBlock
                    field.integer_width();
                } else if (field.id == 0x75a2) {
                    if (padded) fail(field.begin, "duplicate DiscardPadding");
                    padded = true;
                    padding_ns = static_cast<int64_t>(integer(field, true));
                }
            }
            if (!found) fail(element.begin, "missing Block");
        }
        offset_ = block.begin;
        const auto number = vint(block.end);
        if (!numbers_.contains(number)) fail(block.begin, "unknown TrackNumber");
        if (block.end - offset_ < 3) fail(block.begin, "short Block");
        if (number != selected_) return false;
        block_position_ = block.begin;
        offset_ += 2;
        const auto lacing = byte(block.end) & 6;
        laces = lacing ? byte(block.end) + 1u : 1u;
        if (lacing && laces == 1) fail(block.begin, "single-frame lace");
        remaining_ = laces;
        return true;
    }

    // Scan top-level elements and Cluster children in file order. The same
    // boundaries locate late Tracks and verify packet delivery. libavformat
    // can resync past malformed timing fields even if no packets are lost.
    Element next_element() {
        bool inside = next_ < cluster_end_;
        const auto item = take(next_, inside ? cluster_end_ : segment_end_);
        if (inside && segment_child(item.id)) {
            if (!open_cluster_) fail(item.begin, "nested Segment child");
            inside = false;
            cluster_end_ = 0;
        }
        if (item.id == segment) fail(item.begin, "nested Segment");
        if (item.id == cluster) {
            cluster_end_ = item.end;
            open_cluster_ = item.unknown;
            next_ = item.begin;
        } else if (item.id == tracks && tracks_begin_ && item.begin != tracks_begin_) {
            fail(item.begin, "duplicate Tracks");
        } else if (item.id == 0x1549a966) { // Info
            for (auto pos = item.begin; pos < item.end;) {
                const auto field = take(pos, item.end);
                if (field.id == 0x2ad7b1) field.integer_width(); // TimestampScale
                if (field.id == 0x4489) field.check_float(); // Duration
            }
        } else if (item.id == 0xe7) { // Timestamp
            item.integer_width();
        } else if (!inside && (item.id == 0xa3 || item.id == 0xa0)) {
            fail(item.begin, "Block outside Cluster");
        }
        return item;
    }
    void next_block() {
        while (next_ < segment_end_) {
            const auto item = next_element();
            if ((item.id == 0xa3 || item.id == 0xa0) && read_block(item)) return;
        }
        if (segment_end_ > size_) fail(size_, "short Segment", OOA_TRUNCATED);
        if (segment_end_ < size_) fail(segment_end_, "bytes beyond Segment");
    }

  public:
    unsigned laces{};
    int64_t padding_ns{};

    explicit MatroskaTiming(AVFormatContext &input)
        : io_(input.pb), size_(avio_size(io_)), audio_(input.nb_streams) {
        if (size_ < 0) fail(0, "file size unavailable", OOA_IO_ERROR);
        const auto saved = avio_tell(io_);
        int64_t pos = 0;
        if (take(pos, size_).id != 0x1a45dfa3) fail(0, "missing EBML header");
        // Report a short tail when the cursor reaches it, after preceding
        // complete Blocks have been available to incremental readers.
        auto body = take(pos, INT64_MAX);
        while (body.id == 0xec || body.id == 0xbf) body = take(pos, INT64_MAX);
        if (body.id != segment) fail(body.begin, "missing Segment");
        segment_end_ = body.unknown ? size_ : body.end;
        next_ = body.begin;
        int64_t first_cluster = 0;
        while (next_ < segment_end_) {
            const auto start = next_;
            const auto item = next_element();
            if (item.id == tracks) {
                tracks_begin_ = item.begin;
                read_tracks(item, input);
                if (first_cluster) break;
            } else if (item.id == cluster) {
                if (!first_cluster) first_cluster = start;
                if (tracks_begin_) break;
                if (!item.unknown) next_ = item.end;
            }
        }
        if (!tracks_begin_) fail(body.begin, "missing Tracks");
        if (first_cluster) next_ = first_cluster;
        cluster_end_ = 0;
        seek(saved);
    }

    int64_t select(unsigned stream) {
        selected_ = audio_[stream].number;
        return audio_[stream].delay;
    }
    void prepare() {
        // Let the demuxer advance first. Cache the current AVIO window once,
        // so interleaved media crossing a buffer boundary does not require a
        // seek back through the preceding packets to read their Block headers.
        if (remaining_ || previous_end_ == io_->pos) return;
        const auto count = std::min(previous_.size(), static_cast<size_t>(io_->buf_end - io_->buffer));
        std::copy_n(io_->buf_end - count, count, previous_.begin());
        previous_end_ = io_->pos;
        previous_begin_ = previous_end_ - static_cast<int64_t>(count);
    }
    void check(const AVPacket *packet) {
        if (!remaining_) {
            const auto saved = avio_tell(io_);
            next_block();
            if (saved != avio_tell(io_)) seek(saved);
        }
        if (remaining_ && (!packet || packet->pos != block_position_ || packet->size <= 0))
            fail(block_position_, "missing or damaged audio Block");
        if (!packet) return;
        if (!remaining_) fail(packet->pos, "unexpected audio packet");
        --remaining_;
    }
};
} // namespace cli
