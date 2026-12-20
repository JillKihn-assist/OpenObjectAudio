// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/mpegh_stream.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

struct InteractionControl {
    unsigned id{};
    bool switch_group{};
    std::optional<bool> on{};
    std::optional<unsigned> member{}; // Group ID within the switch.
    std::optional<float> gain_db{}; // Absolute adjustment to the decoded signal.
};

struct InteractionState {
    bool on{}, selected{}; // A switch retains its selection while off.
    bool allow_on_off{}, allow_member{}, allow_gain{};
    float gain_db{}, min_gain_db{}, max_gain_db{};
    std::optional<unsigned> switch_id{};
};

// Worker-thread selection on the logical signals restored by FdChannels.
// configure consumes a parsed scene and starts with the lowest preset ID.
// select replaces all overrides. A missing preset restores directory defaults.
class Interaction {
public:
    [[nodiscard]] std::string_view configure(unsigned profile_level, unsigned signals, const MpeghScene&);
    [[nodiscard]] std::string_view select(std::optional<unsigned> preset_id,
                                          std::span<const InteractionControl> overrides);
    [[nodiscard]] const MpeghScene& scene() const noexcept { return scene_; }
    [[nodiscard]] std::optional<unsigned> preset_id() const noexcept { return preset_id_; }
    [[nodiscard]] std::span<const InteractionState> states() const noexcept { return states_; }
    void apply(std::span<float> interleaved) const noexcept;

private:
    MpeghScene scene_;
    std::optional<unsigned> preset_id_;
    std::vector<InteractionState> states_; // Directory group order.
    std::vector<float> gains_; // Logical PCM channel order.
};

} // namespace ooa::mpegh
