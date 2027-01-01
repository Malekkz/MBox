// The one source file of `libscada-io` with raw access to mapped memory
// (section 9 of the coding standard; D-307, D-309): the simulator's shared
// state.

#include "scada/io/sim_state.h"

#include "scada/common/fd.h"
#include "scada/common/mapped_region.h"
#include "scada/common/realtime.h"
#include "scada/common/result.h"
#include "scada/common/shared_memory.h"
#include "scada/common/status.h"
#include "scada/io/sim_command.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io::sim {

static_assert(IS_SHARED_STRUCT<SimHeader>);
static_assert(IS_SHARED_STRUCT<SimChannel>);
static_assert(IS_SHARED_STRUCT<SimLine>);
static_assert(IS_SHARED_STRUCT<SimReport>);
static_assert(IS_SHARED_ATOMIC<std::uint16_t>);
static_assert(IS_SHARED_ATOMIC<std::uint32_t>);
static_assert(IS_SHARED_ATOMIC<std::uint64_t>);
static_assert(IS_SHARED_ATOMIC<std::int64_t>);

// A size, alignment or offset and the value the layout fixes for it.
struct LayoutCheck {
    std::size_t actual;
    std::size_t expected;
};

constexpr bool all_hold(std::span<const LayoutCheck> checks) noexcept {
    return std::ranges::all_of(checks, [](const LayoutCheck& check) {
        return check.actual == check.expected;
    });
}

constexpr std::array HEADER_CHECKS{
    LayoutCheck{sizeof(SimHeader), 40},
    LayoutCheck{alignof(SimHeader), 8},
    LayoutCheck{offsetof(SimHeader, magic), 0},
    LayoutCheck{offsetof(SimHeader, size), 8},
    LayoutCheck{offsetof(SimHeader, layout_version), 16},
    LayoutCheck{offsetof(SimHeader, owner_uid), 20},
    LayoutCheck{offsetof(SimHeader, channel_count), 24},
    LayoutCheck{offsetof(SimHeader, line_count), 28},
    LayoutCheck{offsetof(SimHeader, ring_slots), 32},
    LayoutCheck{offsetof(SimHeader, reserved), 36},
};
static_assert(all_hold(HEADER_CHECKS));

constexpr std::array CHANNEL_CHECKS{
    LayoutCheck{sizeof(SimChannel), 80},
    LayoutCheck{alignof(SimChannel), 8},
    LayoutCheck{offsetof(SimChannel, name), 0},
    LayoutCheck{offsetof(SimChannel, first_line), 32},
    LayoutCheck{offsetof(SimChannel, line_count), 36},
    LayoutCheck{offsetof(SimChannel, open_fault), 40},
    LayoutCheck{offsetof(SimChannel, calls_failed), 44},
    LayoutCheck{offsetof(SimChannel, delay_ms), 48},
    LayoutCheck{offsetof(SimChannel, reserved), 60},
    LayoutCheck{offsetof(SimChannel, written), 64},
    LayoutCheck{offsetof(SimChannel, dropped), 72},
};
static_assert(all_hold(CHANNEL_CHECKS));

constexpr std::array LINE_CHECKS{
    LayoutCheck{sizeof(SimLine), 56},
    LayoutCheck{alignof(SimLine), 8},
    LayoutCheck{offsetof(SimLine, key), 0},
    LayoutCheck{offsetof(SimLine, input_bits), 32},
    LayoutCheck{offsetof(SimLine, input_set), 40},
    LayoutCheck{offsetof(SimLine, write_mode), 44},
    LayoutCheck{offsetof(SimLine, level), 48},
    LayoutCheck{offsetof(SimLine, level_set), 52},
};
static_assert(all_hold(LINE_CHECKS));

constexpr std::array REPORT_CHECKS{
    LayoutCheck{sizeof(SimReport), 32},
    LayoutCheck{alignof(SimReport), 8},
    LayoutCheck{offsetof(SimReport, time_ns), 0},
    LayoutCheck{offsetof(SimReport, line), 8},
    LayoutCheck{offsetof(SimReport, call), 12},
    LayoutCheck{offsetof(SimReport, value), 16},
    LayoutCheck{offsetof(SimReport, result), 20},
    LayoutCheck{offsetof(SimReport, writer), 22},
    LayoutCheck{offsetof(SimReport, seq), 24},
};
static_assert(all_hold(REPORT_CHECKS));

namespace {

bool counts_in_bounds(const SimCounts& counts) noexcept {
    return counts.channels >= 1 && counts.channels <= SIM_MAX_CHANNELS &&
           counts.lines >= 1 && counts.lines <= SIM_MAX_LINES &&
           counts.ring_slots >= 1 && counts.ring_slots <= SIM_MAX_RING_SLOTS;
}

}  // namespace

// With the bounds above the largest file is under 600 MiB, so none of the
// sums below can wrap.
std::uint64_t sim_channels_offset() noexcept {
    return sizeof(SimHeader);
}

std::uint64_t sim_lines_offset(const SimCounts& counts) noexcept {
    return sim_channels_offset() +
           (std::uint64_t{counts.channels} * sizeof(SimChannel));
}

std::uint64_t sim_rings_offset(const SimCounts& counts) noexcept {
    return sim_lines_offset(counts) +
           (std::uint64_t{counts.lines} * sizeof(SimLine));
}

std::uint64_t sim_size(const SimCounts& counts) noexcept {
    if (!counts_in_bounds(counts)) {
        return 0;
    }
    const std::uint64_t slots =
        std::uint64_t{counts.channels} * counts.ring_slots;
    return sim_rings_offset(counts) + (slots * sizeof(SimReport));
}

Status check_sim_header(const SimHeader& header,
                        std::uint64_t file_size) noexcept {
    if (header.magic != SIM_MAGIC) {
        return {StatusCode::INVALID_ARGUMENT, "magic"};
    }
    if (header.layout_version != SIM_LAYOUT_VERSION) {
        return {StatusCode::INVALID_ARGUMENT, "layout version"};
    }
    const SimCounts counts{.channels = header.channel_count,
                           .lines = header.line_count,
                           .ring_slots = header.ring_slots};
    if (!counts_in_bounds(counts)) {
        return {StatusCode::INVALID_ARGUMENT, "counts"};
    }
    if (header.size != sim_size(counts)) {
        return {StatusCode::INVALID_ARGUMENT, "size"};
    }
    if (header.size != file_size) {
        return {StatusCode::INVALID_ARGUMENT, "file size"};
    }
    if (header.reserved != 0) {
        return {StatusCode::INVALID_ARGUMENT, "reserved"};
    }
    return {};
}

bool valid_sim_text(const SimText& text) noexcept {
    const auto* const end = std::ranges::find(text, '\0');
    const std::span<const char> used(text.begin(), end);
    const std::span<const char> rest(end, text.end());
    const auto printable = [](char each) { return each >= '!' && each <= '~'; };
    // 1 to 31 bytes: a NUL must end them within the field
    return !used.empty() && !rest.empty() &&
           std::ranges::all_of(used, printable) &&
           std::ranges::all_of(rest, [](char each) { return each == '\0'; });
}

namespace {

constexpr mode_t STATE_MODE = 0660;  // shared through the file's group

std::size_t channel_offset(std::uint32_t channel) noexcept {
    return sim_channels_offset() + (std::size_t{channel} * sizeof(SimChannel));
}

std::size_t line_offset(const SimCounts& counts, std::uint32_t line) noexcept {
    return sim_lines_offset(counts) + (std::size_t{line} * sizeof(SimLine));
}

std::size_t report_offset(const SimCounts& counts, std::uint32_t channel,
                          std::uint32_t slot) noexcept {
    const std::uint64_t index =
        (std::uint64_t{channel} * counts.ring_slots) + slot;
    return sim_rings_offset(counts) + (index * sizeof(SimReport));
}

// A text field, loaded one byte at a time: another process could write it.
SimText load_text(SimText& field) noexcept {
    SimText out{};
    for (std::size_t each = 0; each < out.size(); ++each) {
        out.at(each) = load_shared(field.at(each), std::memory_order_relaxed);
    }
    return out;
}

void store_text(SimText& field, std::string_view value) noexcept {
    for (std::size_t each = 0; each < field.size(); ++each) {
        store_shared(field.at(each), each < value.size() ? value[each] : '\0',
                     std::memory_order_relaxed);
    }
}

std::string_view text_view(const SimText& text) noexcept {
    const auto* const end = std::ranges::find(text, '\0');
    return {text.begin(), end};
}

bool valid_name(std::string_view value) noexcept {
    SimText text{};
    if (value.size() >= text.size()) {
        return false;
    }
    std::ranges::copy(value, text.begin());
    return valid_sim_text(text);
}

// A spec that `create` can lay out: names and keys valid and distinct,
// counts in bounds; the counts it gives in `counts`.
Status check_specs(std::span<const SimChannelSpec> channels,
                   std::uint32_t ring_slots, SimCounts& counts) {
    std::set<std::string_view> names;
    std::uint64_t lines = 0;
    for (const SimChannelSpec& channel : channels) {
        if (!valid_name(channel.name) || !names.insert(channel.name).second) {
            return {StatusCode::INVALID_ARGUMENT,
                    "a channel name is not valid or is repeated"};
        }
        std::set<std::string_view> keys;
        for (const std::string& key : channel.lines) {
            if (!valid_name(key) || !keys.insert(key).second) {
                return {StatusCode::INVALID_ARGUMENT,
                        "a line key is not valid or is repeated"};
            }
        }
        lines += channel.lines.size();
    }
    if (channels.size() > SIM_MAX_CHANNELS || lines > SIM_MAX_LINES) {
        return {StatusCode::INVALID_ARGUMENT, "too many channels or lines"};
    }
    counts = SimCounts{.channels = static_cast<std::uint32_t>(channels.size()),
                       .lines = static_cast<std::uint32_t>(lines),
                       .ring_slots = ring_slots};
    if (sim_size(counts) == 0) {
        return {StatusCode::INVALID_ARGUMENT, "counts out of bounds"};
    }
    return {};
}

// The header's fields, each loaded atomically; `magic` with acquire, so
// that the rest written at create is seen.
SimHeader load_header(std::span<std::byte> region) noexcept {
    auto& shared = shared_at<SimHeader>(region, 0);
    SimHeader out{};
    out.magic = load_shared(shared.magic, std::memory_order_acquire);
    out.size = load_shared(shared.size, std::memory_order_relaxed);
    out.layout_version =
        load_shared(shared.layout_version, std::memory_order_relaxed);
    out.owner_uid = load_shared(shared.owner_uid, std::memory_order_relaxed);
    out.channel_count =
        load_shared(shared.channel_count, std::memory_order_relaxed);
    out.line_count = load_shared(shared.line_count, std::memory_order_relaxed);
    out.ring_slots = load_shared(shared.ring_slots, std::memory_order_relaxed);
    out.reserved = load_shared(shared.reserved, std::memory_order_relaxed);
    return out;
}

// Every channel's name and line range, and every line's key, as `open`
// checks them.
Status check_slots(std::span<std::byte> region, const SimCounts& counts) {
    std::set<std::string> names;
    for (std::uint32_t channel = 0; channel < counts.channels; ++channel) {
        auto& slot = shared_at<SimChannel>(region, channel_offset(channel));
        const SimText name = load_text(slot.name);
        const std::uint32_t first =
            load_shared(slot.first_line, std::memory_order_relaxed);
        const std::uint32_t count =
            load_shared(slot.line_count, std::memory_order_relaxed);
        if (!valid_sim_text(name) || !names.emplace(text_view(name)).second) {
            return {StatusCode::DATA_CORRUPT, "a channel name"};
        }
        if (first > counts.lines || count > counts.lines - first) {
            return {StatusCode::DATA_CORRUPT, "a channel's line range"};
        }
    }
    for (std::uint32_t line = 0; line < counts.lines; ++line) {
        auto& slot = shared_at<SimLine>(region, line_offset(counts, line));
        if (!valid_sim_text(load_text(slot.key))) {
            return {StatusCode::DATA_CORRUPT, "a line key"};
        }
    }
    return {};
}

std::uint32_t call_index(Call call) noexcept {
    switch (call) {
        case Call::READ:
            return SIM_CALL_READ;
        case Call::WRITE:
            return SIM_CALL_WRITE;
        case Call::SAFE:
            return SIM_CALL_SAFE;
    }
    return SIM_CALL_READ;
}

}  // namespace

Result<SimState> SimState::create(const std::string& path,
                                  std::span<const SimChannelSpec> channels,
                                  std::uint32_t ring_slots) {
    SimCounts counts;
    if (const Status checked = check_specs(channels, ring_slots, counts);
        !checked.ok()) {
        return checked;
    }
    const std::uint64_t size = sim_size(counts);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    Fd file(::open(path.c_str(),
                   O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                   STATE_MODE));
    if (!file.valid()) {
        return Status{
            errno == EEXIST ? StatusCode::ALREADY_EXISTS : StatusCode::IO_ERROR,
            "cannot create the state file"};
    }
    // The umask may have taken the group's write; the group shares it.
    if (::fchmod(file.get(), STATE_MODE) != 0 ||
        ::ftruncate(file.get(), static_cast<off_t>(size)) != 0) {
        return Status{StatusCode::IO_ERROR, "cannot size the state file"};
    }
    Result<MappedRegion> mapped =
        MappedRegion::map(file.get(), size, MapAccess::READ_WRITE);
    if (!mapped.ok()) {
        return mapped.status();
    }
    const std::span<std::byte> region = mapped.value().bytes();
    // The file is new and zero-filled: every line unset, every ring empty.
    std::uint32_t first = 0;
    for (std::uint32_t channel = 0; channel < counts.channels; ++channel) {
        const SimChannelSpec& spec = channels[channel];
        auto& slot = shared_at<SimChannel>(region, channel_offset(channel));
        store_text(slot.name, spec.name);
        const auto count = static_cast<std::uint32_t>(spec.lines.size());
        store_shared(slot.first_line, first, std::memory_order_relaxed);
        store_shared(slot.line_count, count, std::memory_order_relaxed);
        for (std::uint32_t line = 0; line < count; ++line) {
            auto& line_slot =
                shared_at<SimLine>(region, line_offset(counts, first + line));
            store_text(line_slot.key, spec.lines[line]);
        }
        first += count;
    }
    auto& header = shared_at<SimHeader>(region, 0);
    store_shared(header.size, size, std::memory_order_relaxed);
    store_shared(header.layout_version, SIM_LAYOUT_VERSION,
                 std::memory_order_relaxed);
    store_shared(header.owner_uid, ::geteuid(), std::memory_order_relaxed);
    store_shared(header.channel_count, counts.channels,
                 std::memory_order_relaxed);
    store_shared(header.line_count, counts.lines, std::memory_order_relaxed);
    store_shared(header.ring_slots, counts.ring_slots,
                 std::memory_order_relaxed);
    store_shared(header.magic, SIM_MAGIC, std::memory_order_release);
    return SimState(std::move(file), std::move(mapped).value(), counts);
}

Result<SimState> SimState::open(const std::string& path,
                                MapAccess access) noexcept {
    const int flags = (access == MapAccess::READ_WRITE ? O_RDWR : O_RDONLY) |
                      O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    Fd file(::open(path.c_str(), flags));
    if (!file.valid()) {
        return Status{
            errno == ENOENT ? StatusCode::NOT_FOUND : StatusCode::IO_ERROR,
            "cannot open the state file"};
    }
    struct stat info {};
    if (::fstat(file.get(), &info) != 0) {
        return Status{StatusCode::IO_ERROR, "cannot stat the state file"};
    }
    if (!S_ISREG(info.st_mode)) {
        return Status{StatusCode::DATA_CORRUPT, "not a regular file"};
    }
    if ((info.st_mode & S_IWOTH) != 0) {
        return Status{StatusCode::DATA_CORRUPT, "writable by others"};
    }
    const auto file_size = static_cast<std::uint64_t>(info.st_size);
    if (file_size < sizeof(SimHeader)) {
        return Status{StatusCode::DATA_CORRUPT, "file size"};
    }
    // The header first, then the whole file once its size is known good.
    Result<MappedRegion> head =
        MappedRegion::map(file.get(), sizeof(SimHeader), MapAccess::READ_ONLY);
    if (!head.ok()) {
        return head.status();
    }
    const SimHeader header = load_header(head.value().bytes());
    head.value().reset();
    if (const Status checked = check_sim_header(header, file_size);
        !checked.ok()) {
        return checked;
    }
    if (info.st_uid != header.owner_uid) {
        return Status{StatusCode::DATA_CORRUPT, "owner"};
    }
    const SimCounts counts{.channels = header.channel_count,
                           .lines = header.line_count,
                           .ring_slots = header.ring_slots};
    Result<MappedRegion> mapped =
        MappedRegion::map(file.get(), header.size, access);
    if (!mapped.ok()) {
        return mapped.status();
    }
    if (access == MapAccess::READ_WRITE) {
        // The scan thread writes the report ring: its pages are there before
        // the first cycle, so that no write faults one in (DI 2.5, D-355).
        if (const Status ready = mapped.value().prefault(); !ready.ok()) {
            return ready;
        }
    }
    try {
        if (const Status checked = check_slots(mapped.value().bytes(), counts);
            !checked.ok()) {
            return checked;
        }
    } catch (const std::bad_alloc&) {
        return Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    return SimState(std::move(file), std::move(mapped).value(), counts);
}

SimChannel* SimState::channel_slot(std::uint32_t channel) const noexcept {
    if (!valid() || channel >= counts_.channels) {
        return nullptr;
    }
    return &shared_at<SimChannel>(region_.bytes(), channel_offset(channel));
}

SimLine* SimState::line_slot(std::uint32_t channel,
                             std::uint32_t line) const noexcept {
    SimChannel* slot = channel_slot(channel);
    if (slot == nullptr) {
        return nullptr;
    }
    const std::uint32_t first =
        load_shared(slot->first_line, std::memory_order_relaxed);
    const std::uint32_t count =
        load_shared(slot->line_count, std::memory_order_relaxed);
    if (first > counts_.lines || count > counts_.lines - first ||
        line >= count) {
        return nullptr;
    }
    return &shared_at<SimLine>(region_.bytes(),
                               line_offset(counts_, first + line));
}

std::optional<std::uint32_t> SimState::find_channel(
    std::string_view name) const noexcept {
    for (std::uint32_t channel = 0; channel < counts_.channels; ++channel) {
        SimChannel* slot = channel_slot(channel);
        if (slot != nullptr && text_view(load_text(slot->name)) == name) {
            return channel;
        }
    }
    return std::nullopt;
}

std::uint32_t SimState::line_count(std::uint32_t channel) const noexcept {
    SimChannel* slot = channel_slot(channel);
    if (slot == nullptr) {
        return 0;
    }
    const std::uint32_t first =
        load_shared(slot->first_line, std::memory_order_relaxed);
    const std::uint32_t count =
        load_shared(slot->line_count, std::memory_order_relaxed);
    return first <= counts_.lines && count <= counts_.lines - first ? count : 0;
}

std::optional<std::uint32_t> SimState::find_line(
    std::uint32_t channel, std::string_view key) const noexcept {
    const std::uint32_t count = line_count(channel);
    for (std::uint32_t line = 0; line < count; ++line) {
        SimLine* slot = line_slot(channel, line);
        if (slot != nullptr && text_view(load_text(slot->key)) == key) {
            return line;
        }
    }
    return std::nullopt;
}

void SimState::set_input(std::uint32_t channel, std::uint32_t line,
                         std::optional<double> value) noexcept {
    SimLine* slot = line_slot(channel, line);
    if (slot == nullptr || !region_.writable()) {
        return;
    }
    if (value) {
        store_shared(slot->input_bits, std::bit_cast<std::uint64_t>(*value),
                     std::memory_order_relaxed);
    }
    // The value before the flag that makes it count.
    store_shared(slot->input_set, value ? 1U : 0U, std::memory_order_release);
}

void SimState::set_open_fault(std::uint32_t channel, OpenFault fault) noexcept {
    SimChannel* slot = channel_slot(channel);
    if (slot == nullptr || !region_.writable()) {
        return;
    }
    std::uint32_t value = SIM_OPEN_OK;
    if (fault == OpenFault::FAILED) {
        value = SIM_OPEN_FAILED;
    } else if (fault == OpenFault::ABSENT) {
        value = SIM_OPEN_ABSENT;
    } else if (fault == OpenFault::REFUSED) {
        value = SIM_OPEN_REFUSED;
    }
    store_shared(slot->open_fault, value, std::memory_order_relaxed);
}

void SimState::set_calls_failed(std::uint32_t channel, bool failed) noexcept {
    SimChannel* slot = channel_slot(channel);
    if (slot != nullptr && region_.writable()) {
        store_shared(slot->calls_failed, failed ? 1U : 0U,
                     std::memory_order_relaxed);
    }
}

void SimState::set_delay(std::uint32_t channel, Call call,
                         std::uint32_t millis) noexcept {
    SimChannel* slot = channel_slot(channel);
    if (slot != nullptr && region_.writable()) {
        store_shared(slot->delay_ms.at(call_index(call)),
                     std::min(millis, MAX_DELAY_MS), std::memory_order_relaxed);
    }
}

void SimState::set_write_mode(std::uint32_t channel, std::uint32_t line,
                              WriteMode mode) noexcept {
    SimLine* slot = line_slot(channel, line);
    if (slot != nullptr && region_.writable()) {
        store_shared(
            slot->write_mode,
            mode == WriteMode::REFUSE ? SIM_WRITE_REFUSE : SIM_WRITE_APPLY,
            std::memory_order_relaxed);
    }
}

SCADA_RT OpenFault SimState::open_fault(std::uint32_t channel) const noexcept {
    SimChannel* slot = channel_slot(channel);
    if (slot == nullptr) {
        return OpenFault::NONE;
    }
    const std::uint32_t value =
        load_shared(slot->open_fault, std::memory_order_relaxed);
    if (value == SIM_OPEN_OK) {
        return OpenFault::NONE;
    }
    if (value == SIM_OPEN_ABSENT) {
        return OpenFault::ABSENT;
    }
    return value == SIM_OPEN_REFUSED ? OpenFault::REFUSED : OpenFault::FAILED;
}

SCADA_RT bool SimState::calls_failed(std::uint32_t channel) const noexcept {
    SimChannel* slot = channel_slot(channel);
    return slot != nullptr &&
           load_shared(slot->calls_failed, std::memory_order_relaxed) != 0;
}

SCADA_RT std::uint32_t SimState::delay_ms(std::uint32_t channel,
                                          Call call) const noexcept {
    SimChannel* slot = channel_slot(channel);
    if (slot == nullptr) {
        return 0;
    }
    return std::min(load_shared(slot->delay_ms.at(call_index(call)),
                                std::memory_order_relaxed),
                    MAX_DELAY_MS);
}

SCADA_RT std::optional<double> SimState::input(
    std::uint32_t channel, std::uint32_t line) const noexcept {
    SimLine* slot = line_slot(channel, line);
    if (slot == nullptr ||
        load_shared(slot->input_set, std::memory_order_acquire) == 0) {
        return std::nullopt;
    }
    return std::bit_cast<double>(
        load_shared(slot->input_bits, std::memory_order_relaxed));
}

SCADA_RT bool SimState::refuses(std::uint32_t channel,
                                std::uint32_t line) const noexcept {
    SimLine* slot = line_slot(channel, line);
    return slot != nullptr &&
           load_shared(slot->write_mode, std::memory_order_relaxed) !=
               SIM_WRITE_APPLY;
}

SCADA_RT bool SimState::write(std::uint32_t channel, std::uint32_t line,
                              Call call, bool value, std::int64_t time_ns,
                              SimWriter writer, bool& refused) const noexcept {
    refused = false;
    SimChannel* ring = channel_slot(channel);
    SimLine* slot = line_slot(channel, line);
    if (ring == nullptr || slot == nullptr || !region_.writable()) {
        return false;
    }
    refused = load_shared(slot->write_mode, std::memory_order_relaxed) !=
              SIM_WRITE_APPLY;
    if (!refused) {
        store_shared(slot->level, value ? 1U : 0U, std::memory_order_relaxed);
        store_shared(slot->level_set, 1U, std::memory_order_release);
    }
    // One writer per ring (DI 14): the count is this thread's own, read
    // with acquire in case the ring moved here from another thread.
    const std::uint64_t written =
        load_shared(ring->written, std::memory_order_acquire);
    if (written >= counts_.ring_slots) {
        (void)fetch_add_shared(ring->dropped, 1U, std::memory_order_release);
        return true;
    }
    auto& report = shared_at<SimReport>(
        region_.bytes(),
        report_offset(counts_, channel, static_cast<std::uint32_t>(written)));
    store_shared(report.time_ns, time_ns, std::memory_order_relaxed);
    store_shared(report.line, line, std::memory_order_relaxed);
    store_shared(report.call,
                 call == Call::SAFE ? SIM_CALL_SAFE : SIM_CALL_WRITE,
                 std::memory_order_relaxed);
    store_shared(report.value, value ? 1U : 0U, std::memory_order_relaxed);
    store_shared(report.result,
                 refused ? SIM_RESULT_REFUSED : SIM_RESULT_APPLIED,
                 std::memory_order_relaxed);
    store_shared(report.writer,
                 writer == SimWriter::SAFE ? SIM_WRITER_SAFE : SIM_WRITER_IO,
                 std::memory_order_relaxed);
    store_shared(report.seq, written + 1, std::memory_order_release);
    store_shared(ring->written, written + 1, std::memory_order_release);
    return true;
}

std::vector<SimLevel> SimState::levels(std::uint32_t channel) const {
    std::vector<SimLevel> out;
    const std::uint32_t count = line_count(channel);
    for (std::uint32_t line = 0; line < count; ++line) {
        SimLine* slot = line_slot(channel, line);
        if (slot == nullptr) {
            break;
        }
        SimLevel level{.key = std::string(text_view(load_text(slot->key))),
                       .level = std::nullopt};
        if (load_shared(slot->level_set, std::memory_order_acquire) != 0) {
            level.level =
                load_shared(slot->level, std::memory_order_relaxed) != 0;
        }
        out.push_back(std::move(level));
    }
    return out;
}

// The second sequence read of section 9 (D-307, D-309): a slot is taken
// only if its number, read with acquire before its fields and again after
// them, is the one its place in the ring gives.
SimReportCopy SimState::report(std::uint32_t channel) const {
    SimReportCopy out;
    SimChannel* ring = channel_slot(channel);
    if (ring == nullptr) {
        return out;
    }
    const std::uint64_t written = std::min<std::uint64_t>(
        load_shared(ring->written, std::memory_order_acquire),
        counts_.ring_slots);
    out.dropped = load_shared(ring->dropped, std::memory_order_acquire);
    for (std::uint64_t index = 0; index < written; ++index) {
        auto& slot = shared_at<SimReport>(
            region_.bytes(),
            report_offset(counts_, channel, static_cast<std::uint32_t>(index)));
        const std::uint64_t expected = index + 1;
        SimWrite copy;
        const std::uint64_t before =
            load_shared(slot.seq, std::memory_order_acquire);
        copy.time_ns = load_shared(slot.time_ns, std::memory_order_relaxed);
        copy.line = load_shared(slot.line, std::memory_order_relaxed);
        const std::uint32_t call =
            load_shared(slot.call, std::memory_order_relaxed);
        copy.value = load_shared(slot.value, std::memory_order_relaxed) != 0;
        const std::uint16_t result =
            load_shared(slot.result, std::memory_order_relaxed);
        const std::uint16_t writer =
            load_shared(slot.writer, std::memory_order_relaxed);
        fence_acquire();
        const std::uint64_t after =
            load_shared(slot.seq, std::memory_order_relaxed);
        copy.call = call == SIM_CALL_SAFE ? Call::SAFE : Call::WRITE;
        copy.applied = result == SIM_RESULT_APPLIED;
        copy.writer =
            writer == SIM_WRITER_SAFE ? SimWriter::SAFE : SimWriter::IO;
        copy.complete =
            before == expected && after == expected &&
            (call == SIM_CALL_WRITE || call == SIM_CALL_SAFE) &&
            (result == SIM_RESULT_APPLIED || result == SIM_RESULT_REFUSED) &&
            (writer == SIM_WRITER_IO || writer == SIM_WRITER_SAFE);
        out.writes.push_back(copy);
    }
    return out;
}

Status SimState::lock() const noexcept {
    struct flock request {};
    request.l_type = F_WRLCK;
    request.l_whence = SEEK_SET;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    if (::fcntl(file_.get(), F_OFD_SETLK, &request) == 0) {
        return {};
    }
    if (errno == EAGAIN || errno == EACCES) {
        return {StatusCode::UNAVAILABLE, "another process holds the lock"};
    }
    return {StatusCode::IO_ERROR, "cannot lock the state file"};
}

}  // namespace scada::io::sim
