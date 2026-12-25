// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "clock_resampler.hpp"
#include "exss_mix.hpp"
#include "pcm_stream.hpp"

namespace ooa::dts {

// A second, independent DTS programme added to the main ExSS mix. Both
// programmes start at their first delivered sample. Each external speaker
// adds at unity gain to the main channel with the same identity. External
// audio after the end of the main programme is dropped, a shorter external
// programme leaves the rest of the main mix unchanged. Equal rates add
// directly, 44.1 and 48 kHz convert on the exact common clock.
class ExternalMix {
    CodedInput input_;
    ExssMixDecoder decoder_;
    PcmStream<ExssMixDecoder> stream_{input_, decoder_};
    unsigned out_rate_{};
    std::vector<unsigned> map_; // External channel to main channel.
    std::optional<ClockResampler> resampler_;
    // Unconverted external frames beginning at next_.
    std::vector<float> pending_;
    std::uint64_t start_{}, next_{}, mixed_{};

    // Queue external frames, dropping those before the first needed index.
    void feed(const DtsPcmResult& block) {
        const auto channels = stream_.roles.size();
        const auto first = stream_.frames - block.frames;
        const auto from = resampler_ ? resampler_->first_input() : start_;
        const auto skip = from > first ? std::min<std::uint64_t>(from - first, block.frames) : 0;
        const auto data = std::span(block.pcm).subspan(skip * channels);
        if (resampler_) {
            if (!data.empty()) resampler_->push(data);
        } else {
            pending_.insert(pending_.end(), data.begin(), data.end());
        }
    }

    // External output frames that are ready from next_ on.
    std::uint64_t ready() const {
        if (resampler_) return resampler_->available();
        return pending_.size() / stream_.roles.size();
    }

    void begin(const std::vector<SpeakerRole>& main, unsigned rate) {
        auto first = stream_.pull();
        out_rate_ = rate;
        for (const auto role : stream_.roles) {
            const auto it = std::ranges::find(main, role);
            if (it == main.end())
                throw FileError({}, "unsupported_dts_external_mix_speakers", FileError::Kind::unsupported);
            map_.push_back(static_cast<unsigned>(it - main.begin()));
        }
        if (stream_.rate != rate) {
            resampler_.emplace(stream_.rate, rate, static_cast<unsigned>(stream_.roles.size()), start_);
        }
        feed(first);
    }

public:
    ExternalMix(const std::filesystem::path& path, unsigned presentation, unsigned drc) try
        : input_(path), decoder_(presentation, drc, true) {}
    catch (const FileError& error) {
        throw FileError(error, "external ");
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string("external ") + error.what());
    }

    // Add the external frames for main output [next_, next_ + block.frames).
    void mix(DtsPcmResult& block, std::uint64_t start) try {
        if (!out_rate_) {
            start_ = next_ = start;
            begin(block.speakers, block.sample_rate);
        }
        const auto channels = stream_.roles.size(), out = block.speakers.size();
        while (!stream_.ended() && ready() < block.frames)
            if (const auto more = stream_.pull()) feed(more);
        if (stream_.ended() && resampler_ && !resampler_->ended()) resampler_->end();
        const auto count = static_cast<unsigned>(std::min<std::uint64_t>(ready(), block.frames));
        std::vector<float> taken;
        std::span<const float> source;
        if (resampler_) {
            taken = resampler_->read(count);
            source = taken;
        } else source = pending_;
        for (unsigned i = 0; i < count; ++i)
            for (std::size_t c = 0; c < channels; ++c)
                block.pcm[std::size_t{i} * out + map_[c]] += source[i * channels + c];
        if (!resampler_ && count)
            pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(count * channels));
        mixed_ += count;
        next_ += block.frames;
    } catch (const std::string_view error) {
        throw FileError({}, "external " + std::string(error), FileError::Kind::unsupported);
    } catch (const FileError& error) {
        throw FileError(error, "external ");
    }

    // Validate the unused suffix too, including split Cores and any held XLL group.
    void drain() try {
        while (stream_.pull()) {}
    } catch (const FileError& error) {
        throw FileError(error, "external ");
    }

    const auto& stream() const { return stream_; }
    const auto& decoder() const { return decoder_; }
    std::uint64_t mixed_frames() const { return mixed_; }
    std::uint64_t trailing_frames() const {
        const auto total = resampler_ ? ClockResampler::output_length(stream_.frames, stream_.rate, out_rate_)
                                      : stream_.frames;
        return total > next_ ? total - next_ : 0;
    }
    unsigned lookahead() const { return resampler_ ? resampler_->output_lookahead() : 0; }
};

} // namespace ooa::dts
