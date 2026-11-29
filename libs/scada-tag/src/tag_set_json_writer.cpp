// The writer of the tag-set file (`tag_set_json.h`): the format the parser
// reads, every field written, each list sorted by name (configuration
// schemas contract 13.2; decision D-164).

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tag/types.h"
#include "tag_set_json_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scada::tag {

namespace {

[[nodiscard]] std::string_view type_name(TagType type) noexcept {
    switch (type) {
        case TagType::BOOL:
            return "bool";
        case TagType::INT64:
            return "int64";
        case TagType::UINT64:
            return "uint64";
        case TagType::FLOAT64:
            return "float64";
        case TagType::STRING:
            return "string";
    }
    return "";
}

// The pieces of the text. Names and keys need no escaping: `validate`
// checked them against the name grammar before anything is written.
constexpr std::string_view LIST_START = "\n  ";
constexpr std::string_view LIST_NEXT = ",\n  ";
constexpr std::string_view LIST_END = "]";

// Where the text goes: a string, or only its length.
class Counter {
public:
    void append(std::string_view text) noexcept { bytes_ += text.size(); }
    [[nodiscard]] std::uint64_t bytes() const noexcept { return bytes_; }

private:
    std::uint64_t bytes_ = 0;
};

class Appender {
public:
    explicit Appender(std::string& text) : text_(&text) {}
    void append(std::string_view text) { text_->append(text); }

private:
    std::string* text_;
};

// Writes one JSON object, key by key.
template <typename Out>
class Object {
public:
    Object(Out& out, std::string_view separator)
        : out_(&out), separator_(separator) {}

    void text(std::string_view key, std::string_view value) {
        start(key);
        out_->append("\"");
        out_->append(value);
        out_->append("\"");
    }

    void number(std::string_view key, std::uint32_t value) {
        start(key);
        out_->append(std::to_string(value));
    }

    void flag(std::string_view key, bool value) {
        start(key);
        out_->append(value ? "true" : "false");
    }

    // The key of a list; the list itself is written by the caller.
    void list(std::string_view key) { start(key); }

    void end() { out_->append(first_ ? "{}" : "}"); }

private:
    void start(std::string_view key) {
        out_->append(first_ ? std::string_view("{") : separator_);
        first_ = false;
        out_->append("\"");
        out_->append(key);
        out_->append("\": ");
    }

    Out* out_;
    std::string_view separator_;
    bool first_ = true;
};

// The entries of `entries`, sorted by name as bytes.
template <typename Entry>
[[nodiscard]] std::vector<const Entry*> by_name(
    const std::vector<Entry>& entries) {
    std::vector<const Entry*> sorted;
    sorted.reserve(entries.size());
    for (const Entry& entry : entries) {
        sorted.push_back(&entry);
    }
    std::ranges::sort(sorted, [](const Entry* left, const Entry* right) {
        return left->name < right->name;
    });
    return sorted;
}

// Writes `items` as a list, each by `write(entry, object)`.
template <typename Out, typename Entry, typename Write>
void write_list(Out& out, const std::vector<const Entry*>& items, Write write) {
    out.append("[");
    std::string_view separator = LIST_START;
    for (const Entry* item : items) {
        out.append(separator);
        Object<Out> entry(out, ", ");
        write(*item, entry);
        entry.end();
        separator = LIST_NEXT;
    }
    out.append(LIST_END);
}

template <typename Out>
void write_document(const TagSet& tag_set, Out& out) {
    Object<Out> document(out, ",\n ");
    document.number("format", TAG_SET_JSON_FORMAT);
    document.number("heartbeat_check_ms", tag_set.heartbeat_check_ms);
    document.list("processes");
    write_list(out, by_name(tag_set.processes),
               [](const ProcessDefinition& process, Object<Out>& entry) {
                   entry.text("name", process.name);
                   entry.number("uid", process.uid);
                   entry.number("heartbeat_timeout_ms",
                                process.heartbeat_timeout_ms);
                   entry.flag("realtime", process.realtime);
               });
    document.list("owners");
    write_list(out, by_name(tag_set.owners),
               [](const OwnerDefinition& owner, Object<Out>& entry) {
                   entry.text("name", owner.name);
                   entry.text("process", owner.process);
                   entry.number("change_ring_capacity",
                                owner.change_ring_capacity);
               });
    document.list("queues");
    write_list(out, by_name(tag_set.queues),
               [](const QueueDefinition& queue, Object<Out>& entry) {
                   entry.text("name", queue.name);
                   entry.text("producer", queue.producer);
                   entry.text("consumer", queue.consumer);
                   entry.number("capacity", queue.capacity);
               });
    document.list("tags");
    write_list(out, by_name(tag_set.tags),
               [](const TagDefinition& tag, Object<Out>& entry) {
                   entry.text("name", tag.name);
                   entry.text("owner", tag.owner);
                   entry.text("type", type_name(tag.type));
                   entry.flag("retain", tag.retain);
                   entry.flag("writable_by_command", tag.writable_by_command);
                   entry.flag("retain_now", tag.retain_now);
               });
    document.end();
    out.append("\n");
}

}  // namespace

std::uint64_t tag_set_json_size(const TagSet& tag_set) {
    Counter counter;
    write_document(tag_set, counter);
    return counter.bytes();
}

Result<std::string> write_tag_set_json_limited(const TagSet& tag_set,
                                               std::uint64_t limit,
                                               std::string& detail) {
    if (const Status valid = validate(tag_set, detail); !valid.ok()) {
        return valid;
    }
    const std::uint64_t size = tag_set_json_size(tag_set);
    if (size > limit) {
        detail = "the document would be " + std::to_string(size) +
                 " bytes, the limit is " + std::to_string(limit);
        return Status{StatusCode::OUT_OF_RANGE, "tag-set document too large"};
    }
    std::string text;
    text.reserve(static_cast<std::size_t>(size));
    Appender appender(text);
    write_document(tag_set, appender);
    return text;
}

Result<std::string> write_tag_set_json(const TagSet& tag_set,
                                       std::string& detail) {
    return write_tag_set_json_limited(tag_set, MAX_TAG_SET_JSON_BYTES, detail);
}

}  // namespace scada::tag
