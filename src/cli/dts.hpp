// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "metadata.hpp"
#include "mp4_edits.hpp"
#include "../dts/uhd_mp4.hpp"
#include <functional>

namespace cli {
bool is_dts_uhd(const std::filesystem::path &path);

using DtsMovie = ooa::dts::Mp4File;
using DtsTrack = ooa::dts::Mp4Track;
DtsMovie dts_movie(const std::filesystem::path &path);
void dts_tracks(const ooa_api_v1 &api, const std::filesystem::path &path, const DtsMovie &movie,
                const std::vector<json::object> &other_tracks);
const DtsTrack &dts_track(const DtsMovie &movie, std::optional<unsigned> stream);
std::vector<Window> dts_windows(const DtsTrack &track, uint32_t movie_clock);

// The reader owns each frame for the duration of the callback.
// An empty callback probes just the first sample for the MP4 catalogue.
void read_dts_uhd(const ooa_api_v1 &api, const std::filesystem::path &path, uint64_t epoch, const DtsTrack *track,
                  const std::function<void(const ooa_frame *, const ooa_frame_info &, json::object)> &consume);
} // namespace cli
