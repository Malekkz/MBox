#include "line_order.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test {

namespace {

// One record: what was done to line `offset`, and the words after it.
struct Record {
    std::string what;
    unsigned offset = 0;
    std::vector<std::string> words;
};

bool has(const Record& record, std::string_view word) {
    return std::ranges::find(record.words, word) != record.words.end();
}

// The value after `prefix` in one of the record's words; nothing if none
// gives one.
std::optional<bool> value_of(const Record& record, const std::string& prefix) {
    if (has(record, prefix + "1")) {
        return true;
    }
    if (has(record, prefix + "0")) {
        return false;
    }
    return std::nullopt;
}

std::optional<Record> read_record(const std::string& line) {
    std::istringstream words(line);
    Record record;
    if (!(words >> record.what >> record.offset)) {
        return std::nullopt;
    }
    for (std::string word; words >> word;) {
        record.words.push_back(std::move(word));
    }
    return record;
}

// The line of one rule, followed from record to record.
class Line {
public:
    Line(const LineRule& rule, ProgramEnd end) : rule_(rule), end_(end) {}

    void take(const Record& record) {
        if (record.what == "request") {
            requested(record);
        } else if (record.what == "busy") {
            wrong("requested before its holder gave it up");
        } else if (record.what == "config") {
            configured(record);
        } else if (record.what == "set") {
            written(record);
        } else if (record.what == "close" || record.what == "exit") {
            given_up(record);
        }
    }

    [[nodiscard]] std::vector<std::string> ended() {
        if (held_ && end_ == ProgramEnd::BY_ITSELF) {
            wrong("still held at the program's end");
        }
        return std::move(wrong_);
    }

private:
    void requested(const Record& record) {
        if (held_) {
            wrong("requested again while it was held");
        }
        held_ = true;
        as_is_ = has(record, "as-is");
        active_low_ = has(record, "active-low");
        configurations_ = 0;
        written_ = false;
        value_ = value_of(record, "out=");
    }

    void configured(const Record& record) {
        if (!as_is_) {
            wrong("configured, though it was requested as an output");
        } else if (written_) {
            wrong("configured after a write");
        } else if (configurations_ > 0) {
            wrong("configured again");
        }
        ++configurations_;
        active_low_ = has(record, "active-low");
        value_ = value_of(record, "out=");
        if (!value_.has_value()) {
            wrong("made an output without its level");
        }
    }

    void written(const Record& record) {
        if (as_is_ && configurations_ == 0) {
            wrong("written before it was made an output");
        }
        written_ = true;
        value_ = value_of(record, "");
    }

    void given_up(const Record& record) {
        // What the kernel gives up for a killed program is no order of it.
        if (end_ == ProgramEnd::KILLED && record.what == "exit") {
            held_ = false;
            return;
        }
        if (!held_) {
            wrong("given up though it was not held");
        }
        held_ = false;
        if (rule_.safe.has_value() && (!written_ || value_ != rule_.safe)) {
            wrong("given up without its safe write");
            return;
        }
        // The level is the line's; a value is turned by `active_low`.
        if (!value_.has_value() ||
            value_of(record, "") != std::optional(*value_ != active_low_)) {
            wrong("given up at another level than the last value's");
        }
    }

    void wrong(std::string_view what) {
        std::string line = "line ";
        line.append(std::to_string(rule_.offset)).append(": ").append(what);
        wrong_.push_back(std::move(line));
    }

    LineRule rule_;
    ProgramEnd end_;
    bool held_ = false;
    bool as_is_ = false;
    bool active_low_ = false;
    bool written_ = false;
    std::size_t configurations_ = 0;
    std::optional<bool> value_;  // what it was last set to, as `on`
    std::vector<std::string> wrong_;
};

}  // namespace

std::vector<std::string> order_violations(
    const std::vector<std::string>& records, const LineRule& rule,
    ProgramEnd end) {
    Line line(rule, end);
    for (const std::string& each : records) {
        const std::optional<Record> record = read_record(each);
        if (record.has_value() && record->offset == rule.offset) {
            line.take(*record);
        }
    }
    return line.ended();
}

std::vector<std::string> records_of(const std::string& out) {
    std::vector<std::string> records;
    std::istringstream lines(out);
    for (std::string line; std::getline(lines, line);) {
        records.push_back(line);
    }
    return records;
}

}  // namespace scada::test
