// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "playback.hpp"
#include "truehd_cache.hpp"
#include <ooa/truehd_seek.hpp>

namespace ooa::io {

class TruehdPlayback {
    using Cursor = TruehdSeekIndex::Cursor;
    ooa_io_info info_ = sized<ooa_io_info>();
    ooa_io_stats stats_ = sized<ooa_io_stats>();
    TruehdSeekIndex index_;
    TruehdMap map_;
    TruehdSource source_;
    Cursor cursor_;
    uint64_t position_{};
    std::exception_ptr failure_;
    static constexpr uint32_t capacity = 2048;
    std::vector<float> samples_;
    std::vector<cli::Plane> planes_;

    static ooa_truehd_config settings(const ooa_io_config& options) {
        if (options.programme && options.programme != OOA_TRUEHD_FOURTH)
            fail(OOA_UNSUPPORTED, "select_programme", "file rendering requires the fourth TrueHD presentation");
        if (!options.layout) fail(OOA_INVALID_ARGUMENT, "layout", "expected a render target");
        auto config = sized<ooa_truehd_config>();
        config.presentation = OOA_TRUEHD_FOURTH;
        config.layout = options.layout;
        config.epoch = 1;
        return config;
    }

    template<class Visit>
    void decode(Cursor& cursor, uint64_t start, uint64_t count, Visit visit,
                ooa_io_cancel cancel = nullptr, void* user = nullptr) {
        uint64_t n;
        try {
            n = index_.read_next(cursor, start, count, 1, map_.bytes,
                [&](uint64_t offset, std::span<uint8_t> bytes) {
                    source_.read_at(offset, bytes);
                    stats_.read_bytes += bytes.size();
                }, visit, [&] { check_cancel(cancel, user); });
        } catch (...) {
            stats_.preroll_frames += cursor.last_preroll();
            throw;
        }
        stats_.preroll_frames += cursor.last_preroll();
        if (n != count) fail(OOA_TRUNCATED, "truehd_read", "short TrueHD media interval");
    }

    // Upper bound on audible positions distinguishes repeated edits that
    // reference the same coded frames. Silence consumes no decoder samples.
    std::pair<uint64_t, uint64_t> interval(uint64_t position) const {
        if (position == map_.frames) return {map_.coded_frames, 0};
        const auto end = std::ranges::upper_bound(map_.runs, position, {}, &TruehdMap::Run::first);
        const auto& run = *std::prev(end);
        const auto last = end == map_.runs.end() ? map_.frames : end->first;
        return {run.coded == TruehdMap::silence ? run.coded : run.coded + (position - run.first), last - position};
    }

    void prepare(Cursor& cursor, uint64_t start, ooa_io_cancel cancel = nullptr, void* user = nullptr) {
        decode(cursor, start, 0, [](const ooa_truehd_block&, unsigned, unsigned) {}, cancel, user);
        if (start == map_.coded_frames && index_.decoded_frames() != start)
            fail(OOA_CORRUPT, "truehd_read", "indexed TrueHD length differs from decoder output");
    }

public:
    TruehdPlayback(const ooa_api_v1& api, const std::filesystem::path& path, const FileIdentity& id,
                   const ooa_io_config& options, const std::filesystem::path& cache_path, bool movie,
                   cli::Outputs* batch)
        : index_(api, settings(options)), map_(cache::get(path, id, options.stream, cache_path, movie, api, stats_, batch)),
          source_(path, map_) {
        prepare(cursor_, 0);
        const auto& first = cursor_.block();
        if (!first.channels || first.channels > std::size(info_.speakers) || first.sample_rate != map_.rate)
            fail(OOA_CORRUPT, "truehd_open", "inconsistent TrueHD render format");
        info_.written_size = info_.required_size = sizeof(info_);
        info_.stream = map_.stream;
        info_.programme = OOA_TRUEHD_FOURTH;
        info_.layout = options.layout;
        info_.sample_rate = first.sample_rate;
        info_.frame_count_known = 1;
        info_.frame_count = map_.frames;
        info_.channels = first.channels;
        samples_.resize(first.channels * capacity);
        for (uint32_t i = 0; i < first.channels; ++i) {
            auto& speaker = info_.speakers[i];
            speaker.struct_size = sizeof(speaker);
            speaker.role = options.layout == OOA_BINAURAL ? static_cast<uint32_t>(i ? OOA_FRONT_RIGHT : OOA_FRONT_LEFT)
                                                         : first.speaker_roles[i];
            planes_.push_back({samples_.data() + i * capacity, 1});
        }
    }

    const ooa_io_info& info() const { return info_; }
    uint64_t position() const { return position_; }
    ooa_io_stats stats() const {
        auto out = stats_;
        out.written_size = out.required_size = sizeof(out);
        out.checkpoints = index_.checkpoints();
        return out;
    }

    void finish() { prepare(cursor_, map_.coded_frames); }

    template<class Verify>
    void seek(uint64_t target, ooa_io_cancel cancel, void* user, Verify verify) {
        if (target > map_.frames) fail(OOA_INVALID_ARGUMENT, "seek", "sample beyond end of file");
        const auto start = interval(target).first;
        Cursor candidate;
        if (start != TruehdMap::silence) prepare(candidate, start, cancel, user);
        check_cancel(cancel, user);
        verify();
        cursor_ = std::move(candidate);
        position_ = target;
        failure_ = {};
    }

    template<class Accept>
    uint32_t take(uint64_t limit, Accept accept) {
        if (failure_) std::rethrow_exception(failure_);
        try {
            const auto [start, length] = interval(position_);
            const auto n = static_cast<uint32_t>(std::min<uint64_t>({limit, length, capacity}));
            if (!n) {
                // Edits can hide the last coded AU or replay an earlier range.
                // A clean EOF includes validation of the original media tail.
                finish();
                return 0;
            }
            if (start == TruehdMap::silence) {
                std::fill(samples_.begin(), samples_.end(), 0.f);
            } else {
                uint32_t offset{};
                decode(cursor_, start, n, [&](const ooa_truehd_block& block, uint32_t first, uint32_t frames) {
                    for (uint32_t i = 0; i < info_.channels; ++i)
                        std::copy_n(block.planes[i] + first, frames, samples_.data() + i * capacity + offset);
                    offset += frames;
                });
            }
            accept(std::span<const cli::Plane>(planes_), 0, n);
            position_ += n;
            return n;
        } catch (...) {
            failure_ = std::current_exception();
            throw;
        }
    }
};

} // namespace ooa::io
