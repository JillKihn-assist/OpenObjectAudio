// SPDX-License-Identifier: Apache-2.0
#include "pack_allocation.hpp"

#include <algorithm>
#include <numeric>
#include <set>

namespace ooa::adm_detail::allocation {

void Budget::charge(const std::string& path, XmlLocation where, std::size_t amount) {
    if (amount > limit - used)
        throw BindingError(BindingErrorKind::resource_limit, path, where, "presentation binding work limit");
    used += amount;
}

std::vector<Instance> solve(const std::vector<Root>& roots, const std::vector<Input>& inputs,
                            std::size_t silence, Budget& budget, const std::string& path, XmlLocation where) {
    const auto charge = [&](std::size_t amount = 1) { budget.charge(path, where, amount); };
    const auto contradiction = [&]() {
        return BindingError(BindingErrorKind::contradictory, path, where,
                            "no complete pack and track allocation");
    };
    const auto total = inputs.size() + silence;
    using SlotId = std::pair<std::size_t, std::size_t>;
    using MatchKey = std::pair<std::string, std::string>;
    std::map<MatchKey, std::vector<SlotId>> index;
    std::size_t fixed_slots = 0;
    for (std::size_t r = 0; r < roots.size(); ++r) {
        const auto& root = roots[r];
        const auto& slots = *root.slots;
        if (root.count) {
            if (slots.empty() || *root.count > (total - fixed_slots) / slots.size())
                throw contradiction();
            fixed_slots += *root.count * slots.size();
        }
        for (std::size_t s = 0; s < slots.size(); ++s) {
            for (const auto& pack : slots[s].packs) {
                charge();
                index[{slots[s].channel, pack}].emplace_back(r, s);
            }
        }
    }
    if (!roots.empty() && roots.front().count && fixed_slots != total)
        throw contradiction();

    struct Track {
        std::size_t label;
        const std::vector<SlotId>* candidates;
    };
    std::vector<Track> order;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto match = index.find({inputs[i].channel, inputs[i].pack});
        if (match == index.end())
            throw contradiction();
        // Repeated references to the same UID denote the same label.
        const auto label = i && inputs[i - 1].uid == inputs[i].uid ? order.back().label : i + 1;
        order.push_back({label, &match->second});
    }
    std::stable_sort(order.begin(), order.end(), [](const Track& a, const Track& b) {
        return a.candidates->size() < b.candidates->size();
    });

    std::vector<Instance> instances;
    std::vector<std::size_t> counts(roots.size());
    std::map<SlotId, std::set<std::size_t>> vacant;
    std::size_t reserved = 0;
    constexpr auto fresh = std::numeric_limits<std::size_t>::max();
    struct Choice {
        std::size_t root, slot, instance;
    };
    struct Level {
        std::vector<Choice> choices;
        std::size_t next{};
    };
    std::vector<Level> stack;
    std::optional<std::vector<Instance>> answer;

    auto choices = [&](const Track& track) {
        Level level;
        for (auto [r, s] : *track.candidates) {
            charge();
            // Identical partially assigned instances are interchangeable as a whole.
            std::set<std::vector<std::size_t>> seen;
            for (auto i : vacant[{r, s}]) {
                charge(instances[i].labels.size());
                if (seen.insert(instances[i].labels).second)
                    level.choices.push_back({r, s, i});
            }
            if ((!roots[r].count || counts[r] < *roots[r].count) &&
                roots[r].slots->size() <= total - reserved)
                level.choices.push_back({r, s, fresh});
        }
        return level;
    };
    auto assign = [&](Choice c, std::size_t label) {
        const auto size = roots[c.root].slots->size();
        if (c.instance == fresh) {
            charge(size);
            c.instance = instances.size();
            instances.push_back({c.root, std::vector<std::size_t>(size)});
            ++counts[c.root];
            reserved += size;
            for (std::size_t s = 0; s < size; ++s)
                if (s != c.slot)
                    vacant[{c.root, s}].insert(c.instance);
        } else
            vacant[{c.root, c.slot}].erase(c.instance);
        instances[c.instance].labels[c.slot] = label;
    };
    auto undo = [&](Choice c) {
        if (c.instance == fresh) {
            auto i = instances.size() - 1;
            for (std::size_t s = 0; s < instances[i].labels.size(); ++s)
                if (s != c.slot)
                    vacant[{c.root, s}].erase(i);
            reserved -= instances[i].labels.size();
            --counts[c.root];
            instances.pop_back();
        } else {
            instances[c.instance].labels[c.slot] = 0;
            vacant[{c.root, c.slot}].insert(c.instance);
        }
    };
    auto finish = [&] {
        if (reserved != total && (!roots.empty() && !roots.front().count))
            return;
        if (roots.empty() && total)
            return;
        charge(total);
        auto canonical = instances;
        for (std::size_t r = 0; r < roots.size(); ++r) {
            if (roots[r].count)
                for (auto n = counts[r]; n < *roots[r].count; ++n)
                    canonical.push_back({r, std::vector<std::size_t>(roots[r].slots->size())});
        }
        std::sort(canonical.begin(), canonical.end());
        if (!answer)
            answer = std::move(canonical);
        else if (*answer != canonical)
            throw BindingError(BindingErrorKind::ambiguous, path, where,
                               "multiple inequivalent pack and track allocations");
    };

    // Explicit stack keeps assignment depth independent of the worker's native stack.
    if (order.empty())
        finish();
    else
        stack.push_back(choices(order.front()));
    while (!stack.empty()) {
        auto& level = stack.back();
        if (level.next)
            undo(level.choices[level.next - 1]);
        if (level.next == level.choices.size()) {
            stack.pop_back();
            continue;
        }
        const auto depth = stack.size() - 1;
        assign(level.choices[level.next++], order[depth].label);
        if (depth + 1 == order.size())
            finish();
        else
            stack.push_back(choices(order[depth + 1]));
    }
    if (!answer)
        throw contradiction();
    return std::move(*answer);
}
} // namespace ooa::adm_detail::allocation
