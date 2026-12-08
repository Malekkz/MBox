#include "scada/driver/reload.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/point_rules.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scada::driver {
namespace {

using Names = std::unordered_map<std::string_view, std::uint32_t>;

// The index of each name of `items`; nothing when two share a name, which
// the compile step refuses already (a second line).
template <class Items>
std::optional<Names> names_of(const Items& items) {
    Names out;
    out.reserve(items.size());
    for (std::size_t index = 0; index < items.size(); ++index) {
        if (!out.emplace(items[index].name, static_cast<std::uint32_t>(index))
                 .second) {
            return std::nullopt;
        }
    }
    return out;
}

// The index in `old` of each item of `now` by name; nothing, with `why`
// naming the first name that is in one and not in the other.
template <class Items>
std::optional<std::vector<std::uint32_t>> match(const Items& old,
                                                const Items& now,
                                                std::string_view what,
                                                std::string& why) {
    const std::optional<Names> old_names = names_of(old);
    const std::optional<Names> now_names = names_of(now);
    if (!old_names || !now_names) {
        why = "two " + std::string(what) + "s share a name";
        return std::nullopt;
    }
    std::vector<std::uint32_t> from;
    from.reserve(now.size());
    for (const auto& item : now) {
        const auto found = old_names->find(item.name);
        if (found == old_names->end()) {
            why = std::string(what) + " " + item.name + " is added";
            return std::nullopt;
        }
        from.push_back(found->second);
    }
    // Every new name is old and names are unique, so a longer old list has
    // one that is gone.
    for (const auto& item : old) {
        if (!now_names->contains(item.name)) {
            why = std::string(what) + " " + item.name + " is removed";
            return std::nullopt;
        }
    }
    return from;
}

EnableChange enable_change(bool old, bool now) noexcept {
    if (old == now) {
        return EnableChange::NONE;
    }
    return now ? EnableChange::ENABLED : EnableChange::DISABLED;
}

// The tags a point writes (TD; CS 5.4): a change of any of them changes
// the tag set, so it is no reload.
std::optional<std::string> tags_differ(const CompiledPoint& old,
                                       const CompiledPoint& now) {
    if (old.rules.tag_type != now.rules.tag_type ||
        old.rules.has_tag != now.rules.has_tag) {
        return "the tag of point " + now.name + " changes";
    }
    // The bits' tags by name, in any order.
    if (old.rules.bits.size() != now.rules.bits.size()) {
        return "the bits of point " + now.name + " change";
    }
    for (const BitRule& bit : now.rules.bits) {
        if (std::none_of(old.rules.bits.begin(), old.rules.bits.end(),
                         [&bit](const BitRule& each) {
                             return each.name == bit.name;
                         })) {
            return "the bits of point " + now.name + " change";
        }
    }
    return std::nullopt;
}

// The same bits in another order: the point's state keeps its bits by
// position, so its device starts again (D-214).
bool bits_reordered(const CompiledPoint& old,
                    const CompiledPoint& now) noexcept {
    for (std::size_t index = 0; index < now.rules.bits.size(); ++index) {
        if (old.rules.bits[index].name != now.rules.bits[index].name) {
            return true;
        }
    }
    return false;
}

class Planner {
public:
    Planner(const CompiledConfig& old, const CompiledConfig& now)
        : old_(&old), now_(&now) {}

    ReloadPlan run() {
        ReloadPlan plan;
        if (old_->sources != now_->sources) {
            return refused("the sources of commands change");
        }
        const std::optional<std::vector<std::uint32_t>> channels =
            match(old_->channels, now_->channels, "channel", refusal_);
        if (!channels) {
            return refused(std::move(refusal_));
        }
        for (std::uint32_t index = 0; index < now_->channels.size(); ++index) {
            std::optional<ChannelPlan> channel =
                plan_channel((*channels)[index], index);
            if (!channel) {
                return refused(std::move(refusal_));
            }
            plan.channels.push_back(std::move(*channel));
        }
        if (!plan_outputs(plan)) {
            return refused(std::move(refusal_));
        }
        plan.live = old_->live_digest != now_->live_digest ||
                    old_->generation_change_limit_ns !=
                        now_->generation_change_limit_ns;
        return plan;
    }

private:
    static ReloadPlan refused(std::string why) {
        ReloadPlan plan;
        plan.refusal = std::move(why);
        return plan;
    }

    std::optional<ChannelPlan> plan_channel(std::uint32_t old_index,
                                            std::uint32_t new_index) {
        const CompiledChannel& old = old_->channels[old_index];
        const CompiledChannel& now = now_->channels[new_index];
        ChannelPlan plan{.old_index = old_index,
                         .new_index = new_index,
                         .enable = enable_change(old.enabled, now.enabled)};
        // A channel enabled or disabled takes its new settings with that
        // row; only one that stays enabled reconnects for a changed one.
        plan.reconnect = plan.enable == EnableChange::NONE && now.enabled &&
                         old.digests.reset != now.digests.reset;
        plan.live = old.digests.live != now.digests.live;
        const std::optional<std::vector<std::uint32_t>> devices =
            match(old.devices, now.devices, "device", refusal_);
        if (!devices) {
            return std::nullopt;
        }
        for (std::uint32_t index = 0; index < now.devices.size(); ++index) {
            std::optional<DevicePlan> device =
                plan_device(old.devices[(*devices)[index]], now.devices[index],
                            (*devices)[index], index);
            if (!device) {
                return std::nullopt;
            }
            plan.devices.push_back(std::move(*device));
        }
        return plan;
    }

    std::optional<DevicePlan> plan_device(const CompiledDevice& old,
                                          const CompiledDevice& now,
                                          std::uint32_t old_index,
                                          std::uint32_t new_index) {
        DevicePlan plan{.old_index = old_index,
                        .new_index = new_index,
                        .reset = old.digests.reset != now.digests.reset,
                        .live = old.digests.live != now.digests.live,
                        .enable = enable_change(old.enabled, now.enabled)};
        std::optional<std::vector<std::uint32_t>> points =
            match(old.points, now.points, "point", refusal_);
        if (!points) {
            return std::nullopt;
        }
        for (std::size_t index = 0; index < now.points.size(); ++index) {
            const CompiledPoint& before = old.points[(*points)[index]];
            if (std::optional<std::string> differ =
                    tags_differ(before, now.points[index])) {
                refusal_ = std::move(*differ);
                return std::nullopt;
            }
            plan.reset =
                plan.reset || bits_reordered(before, now.points[index]);
        }
        plan.point_from = std::move(*points);
        return plan;
    }

    // Whether the device or channel the output is on in `config` at
    // `place` takes a row that ends every selection of its outputs.
    static bool ends_all(const ReloadPlan& plan, const OutputAt& place,
                         bool in_new) {
        for (const ChannelPlan& channel : plan.channels) {
            if ((in_new ? channel.new_index : channel.old_index) !=
                place.channel) {
                continue;
            }
            if (channel.reconnect || channel.enable != EnableChange::NONE) {
                return true;
            }
            for (const DevicePlan& device : channel.devices) {
                if ((in_new ? device.new_index : device.old_index) ==
                    place.device) {
                    return device.reset || device.enable != EnableChange::NONE;
                }
            }
        }
        return false;
    }

    bool plan_outputs(ReloadPlan& plan) {
        struct Old {
            OutputAt place;
            const CompiledOutput* output;
        };
        std::unordered_map<std::string_view, Old> old_outputs;
        bool good = true;
        // Two outputs of one name are refused, never one of them dropped
        // (the compile refuses them already: a second line).
        for_each_output(*old_, [&](const OutputAt& place,
                                   const CompiledOutput& output) {
            if (!old_outputs.emplace(output.name, Old{place, &output}).second) {
                good = false;
            }
        });
        if (!good) {
            refusal_ = "two outputs share a name";
            return false;
        }
        std::unordered_map<std::string_view, bool> seen;
        std::size_t matched = 0;
        for_each_output(
            *now_, [&](const OutputAt& place, const CompiledOutput& output) {
                if (!good) {
                    return;
                }
                if (!seen.emplace(output.name, true).second) {
                    refusal_ = "two outputs share a name";
                    good = false;
                    return;
                }
                const auto found = old_outputs.find(output.name);
                if (found == old_outputs.end()) {
                    refusal_ = "output " + output.name + " is added";
                    good = false;
                    return;
                }
                ++matched;
                const Old& old = found->second;
                plan.outputs.push_back(
                    OutputPlan{.old_place = old.place,
                               .new_place = place,
                               // `held` besides the digest: a protocol that
                               // broke D-214 still cannot carry a stale
                               // hold (the C++ review of PR 333).
                               .ends = old.output->digest != output.digest ||
                                       old.output->held != output.held ||
                                       ends_all(plan, old.place, false) ||
                                       ends_all(plan, place, true),
                               .authority = old.output->authority_digest !=
                                            output.authority_digest});
            });
        if (good && matched != old_outputs.size()) {
            refusal_ = "an output is removed";
            good = false;
        }
        return good;
    }

    template <class F>
    static void for_each_output(const CompiledConfig& config, const F& each) {
        for (std::uint32_t ci = 0; ci < config.channels.size(); ++ci) {
            const CompiledChannel& channel = config.channels[ci];
            for (std::uint32_t di = 0; di < channel.devices.size(); ++di) {
                const CompiledDevice& device = channel.devices[di];
                for (std::uint32_t oi = 0; oi < device.outputs.size(); ++oi) {
                    each(OutputAt{.channel = ci, .device = di, .output = oi},
                         device.outputs[oi]);
                }
            }
        }
    }

    const CompiledConfig* old_;
    const CompiledConfig* now_;
    std::string refusal_;
};

bool identity(const std::vector<std::uint32_t>& from) noexcept {
    std::uint32_t next = 0;
    return std::ranges::all_of(
        from, [&next](std::uint32_t each) { return each == next++; });
}

}  // namespace

bool unchanged(const ReloadPlan& plan) noexcept {
    if (plan.refusal || plan.live) {
        return false;
    }
    for (const ChannelPlan& channel : plan.channels) {
        if (channel.old_index != channel.new_index || channel.reconnect ||
            channel.live || channel.enable != EnableChange::NONE) {
            return false;
        }
        for (const DevicePlan& device : channel.devices) {
            if (device.old_index != device.new_index || device.reset ||
                device.live || device.enable != EnableChange::NONE ||
                !identity(device.point_from)) {
                return false;
            }
        }
    }
    return std::ranges::all_of(plan.outputs, [](const OutputPlan& output) {
        return output.old_place == output.new_place && !output.ends &&
               !output.authority;
    });
}

Result<ReloadPlan> reload_plan(const CompiledConfig& old,
                               const CompiledConfig& now) noexcept {
    try {
        return Planner(old, now).run();
    } catch (const std::bad_alloc&) {
        return Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
}

}  // namespace scada::driver
