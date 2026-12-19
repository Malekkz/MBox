#include "diff.h"

#include "output.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/conf/config_id.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tree.h"
#include "scada/confctl/commands.h"
#include "scada/confctl/context.h"
#include "scada/confctl/line_diff.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"

#include <fcntl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl::detail {

namespace {

// What stage 1 read of one file: its path, length and SHA-256.
struct FileRecord {
    std::string path;
    std::uint64_t length = 0;
    Sha256Digest sha256{};
};

// Hashes `bytes` into `hash` through a block, as ConfigIdStream does, so
// that no byte is reinterpreted in place.
void hash_bytes(Sha256& hash, std::string_view bytes) noexcept {
    std::array<std::uint8_t, SHA256_BLOCK_BYTES> block{};
    std::size_t used = 0;
    for (const char character : bytes) {
        block.at(used) = static_cast<std::uint8_t>(character);
        if (++used == block.size()) {
            hash.update(block);
            used = 0;
        }
    }
    hash.update(std::span<const std::uint8_t>(block).first(used));
}

// Keeps the length and SHA-256 of each file `digest_tree` reads, never its
// bytes: a tree costs its paths, not its contents.
class RecordingSink final : public conf::TreeSink {
public:
    Status begin_file(std::string_view path, std::uint64_t length) override {
        records_.push_back({std::string(path), length, {}});
        hash_ = Sha256();
        return {};
    }
    Status write(std::string_view bytes) override {
        hash_bytes(hash_, bytes);
        return {};
    }
    Status end_file() override {
        records_.back().sha256 = hash_.finish();
        return {};
    }
    [[nodiscard]] std::vector<FileRecord>& records() noexcept {
        return records_;
    }

private:
    std::vector<FileRecord> records_;
    Sha256 hash_;
};

// One tree, read: its side, the directory it was read from and its files.
struct ReadTree {
    DiffSide side;
    Fd dir;
    std::vector<FileRecord> files;
};

constexpr int DIRECTORY_FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

Fd open_directory_at(int dir, const std::string& name) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    return Fd(::openat(dir, name.c_str(), DIRECTORY_FLAGS));
}

std::string side_name(const DiffSide& side) {
    return side.source == DiffSide::Source::STAGING
               ? std::string(confstore::STAGING_DIR) + "/"
               : "version " + std::to_string(side.version) + "'s tree";
}

// Stage 1 of the tree open as `side.dir`, keeping each file's length and
// hash. A tree stage 1 refuses fails the command: staging/ and a stored
// tree have both passed stage 1, so anything it refuses now is damage.
// Returns why it failed, or nothing.
std::string read_tree(ReadTree& tree, const Context& context) {
    conf::Diagnostics diagnostics;
    RecordingSink sink;
    const Result<conf::TreeDigest> digest = conf::digest_tree(
        tree.dir.get(), diagnostics, context.scan_limits, sink);
    if (!digest.ok()) {
        return std::string(digest.status().message());
    }
    conf::Report report;
    diagnostics.move_into(report);
    if (!conf::passed(report)) {
        std::string message = side_name(tree.side) + " cannot be compared";
        if (!report.errors.empty()) {
            message += ": " + conf::format(report.errors.front());
        }
        return message;
    }
    tree.side.config_id = conf::hex_text(digest.value().config_id);
    tree.side.files = sink.records().size();
    tree.files = std::move(sink.records());
    return {};
}

constexpr Status CHANGED_WHILE_READ{
    StatusCode::IO_ERROR, "the configuration tree changed while it was read"};

// The bytes of `record` in the tree open as `dir`, opened one component at
// a time without following a link, and checked against what stage 1 read.
Result<std::string> read_file(int dir, const FileRecord& record) {
    Fd parent;
    int current = dir;
    std::string_view rest = record.path;
    for (std::size_t slash = rest.find('/'); slash != std::string_view::npos;
         slash = rest.find('/')) {
        parent = open_directory_at(current, std::string(rest.substr(0, slash)));
        if (!parent.valid()) {
            return CHANGED_WHILE_READ;
        }
        current = parent.get();
        rest.remove_prefix(slash + 1);
    }
    Result<std::string> bytes =
        confstore::read_file_at(current, std::string(rest), record.length);
    if (!bytes.ok()) {
        return CHANGED_WHILE_READ;
    }
    Sha256 hash;
    hash_bytes(hash, bytes.value());
    if (bytes.value().size() != record.length ||
        hash.finish() != record.sha256) {
        return CHANGED_WHILE_READ;
    }
    return bytes;
}

std::string hex_of(const Sha256Digest& digest) {
    return conf::hex_text(digest);
}

// The label of a file on `side` in a `---` or `+++` line.
std::string file_label(const DiffSide& side, const std::string& path) {
    return side.source == DiffSide::Source::STAGING
               ? std::string(confstore::STAGING_DIR) + "/" + path
               : "version " + std::to_string(side.version) + "/" + path;
}

// After the hunks of a file whose shown lines hold a character D-110
// escapes, so that `\u202E` is not read as the file's own text.
constexpr std::string_view ESCAPED_NOTE =
    "note: invisible or reordering characters are shown escaped, as "
    "\\uNNNN\n";

std::string range_text(std::size_t start, std::size_t count) {
    return std::to_string(start) + "," + std::to_string(count);
}

// Fills the lines of a text file: its hunks, or why they are not shown.
// What the files compared so far have used of the command's bounds: the
// difference text shown, and the work of the line diffs.
struct Spent {
    std::size_t output = 0;
    // Set once a file's difference text would pass the output limit.
    bool full = false;
    WorkBudget work;
};

// Once the output is full or the work spent, no later file is shown with
// lines and none is diffed.
void fill_lines(FileDiff& file, const Comparison& comparison,
                std::string_view old_bytes, std::string_view new_bytes,
                const DiffLimits& limits, bool json, Spent& spent) {
    if (old_bytes.size() > limits.max_text_bytes ||
        new_bytes.size() > limits.max_text_bytes) {
        file.omitted = LinesOmitted::TOO_LARGE;
        return;
    }
    // Once the output is full no later file is diffed: the work under the
    // lock stops with the output.
    if (spent.full) {
        file.omitted = LinesOmitted::OUTPUT_LIMIT;
        return;
    }
    if (spent.work.spent) {
        file.omitted = LinesOmitted::WORK_LIMIT;
        return;
    }
    const std::vector<std::string_view> old_lines = split_lines(old_bytes);
    const std::vector<std::string_view> new_lines = split_lines(new_bytes);
    // Each line split costs units too, as many as the time of splitting it
    // and showing it is worth against a comparison (measured, D-299): a
    // file of many short lines costs its lines even where it needs few
    // comparisons.
    constexpr std::uint64_t LINE_UNITS = 4;
    const std::uint64_t lines =
        LINE_UNITS * (old_lines.size() + new_lines.size());
    if (spent.work.remaining < lines) {
        spent.work = {.remaining = 0, .spent = true};
        file.omitted = LinesOmitted::WORK_LIMIT;
        return;
    }
    spent.work.remaining -= lines;
    const std::optional<std::vector<Edit>> script =
        diff_lines(old_lines, new_lines, limits.max_changed_lines, spent.work);
    if (!script.has_value()) {
        file.omitted = spent.work.spent ? LinesOmitted::WORK_LIMIT
                                        : LinesOmitted::TOO_MANY_DIFFERENCES;
        return;
    }
    std::string text;
    std::vector<DiffHunk> hunks;
    bool escaped = false;
    for (const Hunk& hunk :
         make_hunks(*script, limits.context, old_lines.size())) {
        text += "@@ -" + range_text(hunk.old_start, hunk.old_count) + " +" +
                range_text(hunk.new_start, hunk.new_count) + " @@\n";
        for (const std::string& line : hunk_lines(hunk, old_lines, new_lines)) {
            text += line;
            text += '\n';
        }
        std::vector<std::string> raw =
            hunk_lines_raw(hunk, old_lines, new_lines);
        escaped = escaped || std::ranges::any_of(raw, holds_escaped);
        if (json) {
            hunks.push_back({.old_start = hunk.old_start,
                             .old_lines = hunk.old_count,
                             .new_start = hunk.new_start,
                             .new_lines = hunk.new_count,
                             .lines = std::move(raw)});
        }
    }
    if (escaped) {
        text += ESCAPED_NOTE;
    }
    // The difference text of a file is its section as the text output
    // writes it: the `---` and `+++` lines, then its hunks.
    const std::string_view absent = "/dev/null";
    const std::size_t heading =
        std::string_view("--- \n+++ \n").size() +
        (file.change == FileChange::ADDED
             ? absent.size()
             : file_label(comparison.old_side, file.path).size()) +
        (file.change == FileChange::REMOVED
             ? absent.size()
             : file_label(comparison.new_side, file.path).size());
    const std::size_t size = heading + text.size();
    if (size > limits.max_output_bytes - spent.output) {
        spent.full = true;
        file.omitted = LinesOmitted::OUTPUT_LIMIT;
        return;
    }
    spent.output += size;
    if (json) {
        file.hunks = std::move(hunks);
    } else {
        file.hunk_text = std::move(text);
    }
}

// Opens the tree of `version`; `found` is false if the version is not in
// the store. Returns why it failed, or nothing.
std::string open_version_tree(const confstore::Store& store,
                              confstore::VersionNumber version,
                              std::optional<confstore::VersionNumber> active,
                              ReadTree& tree, bool& found) {
    Result<confstore::Version> opened = store.open_version(version);
    found = opened.ok() || opened.status().code() != StatusCode::NOT_FOUND;
    if (!opened.ok()) {
        return found ? std::string(opened.status().message()) : std::string();
    }
    tree.side.source = DiffSide::Source::VERSION;
    tree.side.version = version;
    tree.side.active = active.has_value() && *active == version;
    tree.dir = open_directory_at(opened.value().dir.get(),
                                 std::string(confstore::TREE_DIR));
    if (!tree.dir.valid()) {
        return "version " + std::to_string(version) +
               "'s tree/ cannot be opened";
    }
    return {};
}

// The active version's number; none before the first commit.
Result<std::optional<confstore::VersionNumber>> active_of(
    const confstore::Store& store) {
    const Result<confstore::VersionNumber> active = store.active_number();
    if (active.ok()) {
        return std::optional<confstore::VersionNumber>(active.value());
    }
    if (active.status().code() == StatusCode::NOT_FOUND) {
        return std::optional<confstore::VersionNumber>();
    }
    return active.status();
}

std::string not_in_store(confstore::VersionNumber version) {
    return "version " + std::to_string(version) + " is not in the store";
}

// The two trees the request names, opened, or why the command is refused
// (`refused`) before any tree is read. Returns why it failed, or nothing.
std::string open_sides(const ConfigRequest& request,
                       const confstore::Store& store, ReadTree& old_tree,
                       ReadTree& new_tree, std::string& refused) {
    const Result<std::optional<confstore::VersionNumber>> active =
        active_of(store);
    if (!active.ok()) {
        return std::string(active.status().message());
    }
    if (request.old_version.has_value() && request.new_version.has_value()) {
        // Each is opened before either tree is read: a refusal reads none.
        for (ReadTree* tree : {&old_tree, &new_tree}) {
            const confstore::VersionNumber version =
                tree == &old_tree ? *request.old_version : *request.new_version;
            bool found = true;
            std::string failed =
                open_version_tree(store, version, active.value(), *tree, found);
            if (!found) {
                refused = not_in_store(version);
                return {};
            }
            if (!failed.empty()) {
                return failed;
            }
        }
        return {};
    }
    new_tree.side.source = DiffSide::Source::STAGING;
    new_tree.dir = open_directory_at(store.descriptor(),
                                     std::string(confstore::STAGING_DIR));
    if (!new_tree.dir.valid()) {
        const int error = errno;
        if (error == ENOENT) {
            refused = "nothing is staged: run scadactl config stage first";
            return {};
        }
        return "staging/ cannot be opened";
    }
    const std::optional<confstore::VersionNumber> current = active.value();
    if (!current.has_value()) {
        return {};  // old: no active version
    }
    const confstore::VersionNumber number = current.value_or(0);
    bool found = true;
    std::string failed =
        open_version_tree(store, number, current, old_tree, found);
    // The active version is always in the store: its absence is damage.
    if (!found) {
        return "active names version " + std::to_string(number) +
               ", which is not in the store";
    }
    return failed;
}

// Compares one file that differs, reading both sides, one pair at a time.
// Returns why it failed, or nothing.
std::string compare_file(Comparison& comparison, const ReadTree& old_tree,
                         const ReadTree& new_tree, const FileRecord* old_record,
                         const FileRecord* new_record,
                         const ConfigRequest& request, const DiffLimits& limits,
                         Spent& spent) {
    FileDiff file;
    std::string old_bytes;
    std::string new_bytes;
    if (old_record != nullptr) {
        Result<std::string> read = read_file(old_tree.dir.get(), *old_record);
        if (!read.ok()) {
            return std::string(read.status().message());
        }
        old_bytes = std::move(read).value();
        file.path = old_record->path;
        file.old_bytes = old_record->length;
        file.old_sha256 = hex_of(old_record->sha256);
    }
    if (new_record != nullptr) {
        Result<std::string> read = read_file(new_tree.dir.get(), *new_record);
        if (!read.ok()) {
            return std::string(read.status().message());
        }
        new_bytes = std::move(read).value();
        file.path = new_record->path;
        file.new_bytes = new_record->length;
        file.new_sha256 = hex_of(new_record->sha256);
    }
    if (old_record == nullptr) {
        file.change = FileChange::ADDED;
    } else if (new_record == nullptr) {
        file.change = FileChange::REMOVED;
    }
    if (!is_text(old_bytes) || !is_text(new_bytes)) {
        file.content = FileContent::NOT_TEXT;
    } else if (line_ends_only(old_bytes, new_bytes)) {
        file.content = FileContent::LINE_ENDS_ONLY;
    } else if (request.files_only) {
        file.omitted = LinesOmitted::FILES_ONLY;
    } else {
        fill_lines(file, comparison, old_bytes, new_bytes, limits, request.json,
                   spent);
    }
    comparison.files.push_back(std::move(file));
    return {};
}

}  // namespace

Comparison compare_trees(const ConfigRequest& request, const Context& context,
                         const confstore::Store& store,
                         const DiffLimits& limits) {
    Comparison comparison;
    ReadTree old_tree;
    ReadTree new_tree;
    comparison.failed =
        open_sides(request, store, old_tree, new_tree, comparison.refused);
    if (!comparison.failed.empty() || !comparison.refused.empty()) {
        return comparison;
    }
    if (old_tree.side.source != DiffSide::Source::NONE) {
        comparison.failed = read_tree(old_tree, context);
    }
    if (comparison.failed.empty()) {
        comparison.failed = read_tree(new_tree, context);
    }
    if (!comparison.failed.empty()) {
        return comparison;
    }
    comparison.old_side = old_tree.side;
    comparison.new_side = new_tree.side;
    if (old_tree.side.source != DiffSide::Source::NONE &&
        old_tree.side.config_id == new_tree.side.config_id) {
        return comparison;  // the same bytes in the same paths
    }
    // Both lists are in byte order of the path, the order of config_id.
    Spent spent;
    spent.work.remaining = limits.max_work;
    auto old_it = old_tree.files.cbegin();
    auto new_it = new_tree.files.cbegin();
    while (old_it != old_tree.files.cend() || new_it != new_tree.files.cend()) {
        const FileRecord* old_record = nullptr;
        const FileRecord* new_record = nullptr;
        if (new_it == new_tree.files.cend() ||
            (old_it != old_tree.files.cend() && old_it->path < new_it->path)) {
            old_record = &*old_it++;
        } else if (old_it == old_tree.files.cend() ||
                   new_it->path < old_it->path) {
            new_record = &*new_it++;
        } else {
            old_record = &*old_it++;
            new_record = &*new_it++;
            if (old_record->length == new_record->length &&
                old_record->sha256 == new_record->sha256) {
                continue;
            }
        }
        comparison.failed =
            compare_file(comparison, old_tree, new_tree, old_record, new_record,
                         request, limits, spent);
        if (!comparison.failed.empty()) {
            comparison.files.clear();
            return comparison;
        }
    }
    return comparison;
}

namespace {

std::string count_of(std::size_t count, std::string_view one,
                     std::string_view many) {
    return std::to_string(count) + " " + std::string(count == 1 ? one : many);
}

std::string side_line(std::string_view label, const DiffSide& side) {
    std::string text(label);
    text += ": ";
    switch (side.source) {
        case DiffSide::Source::NONE:
            return text + "no active version\n";
        case DiffSide::Source::STAGING:
            text += "staging";
            break;
        case DiffSide::Source::VERSION:
            text += "version " + std::to_string(side.version);
            if (side.active) {
                text += " (active)";
            }
            break;
    }
    return text + ", config_id " + side.config_id + ", " +
           count_of(side.files, "file", "files") + "\n";
}

std::string_view change_word(FileChange change) noexcept {
    switch (change) {
        case FileChange::CHANGED:
            return "changed";
        case FileChange::ADDED:
            return "added";
        case FileChange::REMOVED:
            return "removed";
    }
    return "changed";
}

// The sizes and hashes of the sides a file is on.
std::string sizes_text(const FileDiff& file) {
    switch (file.change) {
        case FileChange::ADDED:
            return std::to_string(file.new_bytes) + " bytes, sha256 " +
                   file.new_sha256;
        case FileChange::REMOVED:
            return std::to_string(file.old_bytes) + " bytes, sha256 " +
                   file.old_sha256;
        case FileChange::CHANGED:
            break;
    }
    return std::to_string(file.old_bytes) + " to " +
           std::to_string(file.new_bytes) + " bytes, sha256 " +
           file.old_sha256 + " to " + file.new_sha256;
}

// What is shown of a file in place of its lines.
std::string body_text(const FileDiff& file, const DiffLimits& limits) {
    const auto mib = [](std::size_t bytes) {
        return std::to_string(bytes / conf::MIB) + " MiB";
    };
    switch (file.content) {
        case FileContent::NOT_TEXT:
            return "not text: " + sizes_text(file) + "\n";
        case FileContent::LINE_ENDS_ONLY:
            return "line ends only (CRLF/LF): " + sizes_text(file) + "\n";
        case FileContent::TEXT:
            break;
    }
    switch (file.omitted) {
        case LinesOmitted::TOO_LARGE:
            return "too large to show (over " + mib(limits.max_text_bytes) +
                   "): " + sizes_text(file) + "\n";
        case LinesOmitted::TOO_MANY_DIFFERENCES:
            return "too many differences to show (over " +
                   std::to_string(limits.max_changed_lines) +
                   " changed lines): " + sizes_text(file) + "\n";
        case LinesOmitted::OUTPUT_LIMIT:
            return "lines not shown: the differences shown reached " +
                   mib(limits.max_output_bytes) + "\n";
        case LinesOmitted::WORK_LIMIT:
            return "lines not shown: the command's work for line "
                   "differences is spent\n";
        case LinesOmitted::NONE:
        case LinesOmitted::FILES_ONLY:
            break;
    }
    return file.hunk_text;
}

}  // namespace

std::string diff_text(const Comparison& comparison, const DiffLimits& limits) {
    std::string text = side_line("old", comparison.old_side) +
                       side_line("new", comparison.new_side);
    if (comparison.files.empty()) {
        return text + "no differences\n";
    }
    std::size_t changed = 0;
    std::size_t added = 0;
    std::size_t removed = 0;
    bool files_only = false;
    for (const FileDiff& file : comparison.files) {
        const std::string_view word = change_word(file.change);
        text += std::string(word) +
                std::string(std::string_view("changed   ").size() - word.size(),
                            ' ') +
                file.path + "\n";
        changed += file.change == FileChange::CHANGED ? 1 : 0;
        added += file.change == FileChange::ADDED ? 1 : 0;
        removed += file.change == FileChange::REMOVED ? 1 : 0;
        files_only = files_only || file.omitted == LinesOmitted::FILES_ONLY;
    }
    text += count_of(comparison.files.size(), "file differs", "files differ") +
            ": " + std::to_string(changed) + " changed, " +
            std::to_string(added) + " added, " + std::to_string(removed) +
            " removed\n";
    if (files_only) {
        return text;
    }
    for (const FileDiff& file : comparison.files) {
        text += "--- " +
                (file.change == FileChange::ADDED
                     ? std::string("/dev/null")
                     : file_label(comparison.old_side, file.path)) +
                "\n+++ " +
                (file.change == FileChange::REMOVED
                     ? std::string("/dev/null")
                     : file_label(comparison.new_side, file.path)) +
                "\n" + body_text(file, limits);
    }
    return text;
}

namespace {

void append_side(std::string& out, const DiffSide& side) {
    switch (side.source) {
        case DiffSide::Source::NONE:
            out += R"({"source":"none"})";
            return;
        case DiffSide::Source::STAGING:
            out += R"({"source":"staging")";
            break;
        case DiffSide::Source::VERSION:
            out += R"({"source":"version","version":)" +
                   std::to_string(side.version) + R"(,"active":)" +
                   (side.active ? "true" : "false");
            break;
    }
    out += R"(,"config_id":)";
    append_json_string(out, side.config_id);
    out += R"(,"files":)" + std::to_string(side.files) + "}";
}

std::string_view content_word(FileContent content) noexcept {
    switch (content) {
        case FileContent::TEXT:
            return "text";
        case FileContent::NOT_TEXT:
            return "not_text";
        case FileContent::LINE_ENDS_ONLY:
            return "line_ends_only";
    }
    return "text";
}

std::string_view omitted_word(LinesOmitted omitted) noexcept {
    switch (omitted) {
        case LinesOmitted::TOO_LARGE:
            return "too_large";
        case LinesOmitted::TOO_MANY_DIFFERENCES:
            return "too_many_differences";
        case LinesOmitted::OUTPUT_LIMIT:
            return "output_limit";
        case LinesOmitted::WORK_LIMIT:
            return "work_limit";
        case LinesOmitted::FILES_ONLY:
            return "files_only";
        case LinesOmitted::NONE:
            break;
    }
    return {};
}

// `code_unit` as `\uxxxx`, in lower-case digits as `append_json_string`
// writes a control character.
void append_unicode_escape(std::string& out, std::uint32_t code_unit) {
    constexpr std::string_view HEX = "0123456789abcdef";
    constexpr unsigned NIBBLE = 4;
    constexpr std::uint32_t LOW = 0xF;
    constexpr unsigned DIGITS = 4;
    out += "\\u";
    for (unsigned digit = DIGITS; digit > 0; --digit) {
        out.push_back(HEX.at((code_unit >> ((digit - 1) * NIBBLE)) & LOW));
    }
}

// `line` as a JSON string in which each character D-110 escapes is written
// as a `\u` escape (a surrogate pair above U+FFFF), so that no viewer of
// the document renders it (D-299).
void append_json_line(std::string& out, std::string_view line) {
    constexpr unsigned char FIRST_NON_ASCII = 0x80;
    constexpr std::uint32_t FIRST_SUPPLEMENTARY = 0x10000;
    constexpr std::uint32_t HIGH_SURROGATE = 0xD800;
    constexpr std::uint32_t LOW_SURROGATE = 0xDC00;
    constexpr unsigned SURROGATE_BITS = 10;
    constexpr std::uint32_t SURROGATE_MASK = 0x3FF;
    std::string body;
    std::size_t plain_from = 0;
    std::size_t position = 0;
    const auto flush = [&](std::size_t until) {
        std::string quoted;
        append_json_string(quoted, line.substr(plain_from, until - plain_from));
        body.append(quoted, 1, quoted.size() - 2);
    };
    while (position < line.size()) {
        const std::optional<Decoded> decoded = decode_utf8(line, position);
        if (!decoded ||
            static_cast<unsigned char>(line[position]) < FIRST_NON_ASCII ||
            !conf::needs_escape(decoded->code_point)) {
            position += decoded ? decoded->length : 1;
            continue;
        }
        flush(position);
        const std::uint32_t code_point = decoded->code_point;
        if (code_point < FIRST_SUPPLEMENTARY) {
            append_unicode_escape(body, code_point);
        } else {
            const std::uint32_t offset = code_point - FIRST_SUPPLEMENTARY;
            append_unicode_escape(body,
                                  HIGH_SURROGATE + (offset >> SURROGATE_BITS));
            append_unicode_escape(body,
                                  LOW_SURROGATE + (offset & SURROGATE_MASK));
        }
        position += decoded->length;
        plain_from = position;
    }
    flush(line.size());
    out.push_back('"');
    out += body;
    out.push_back('"');
}

void append_file(std::string& out, const FileDiff& file) {
    out += R"({"path":)";
    append_json_string(out, file.path);
    out += R"(,"change":")" + std::string(change_word(file.change)) + "\"";
    if (file.change != FileChange::ADDED) {
        out += R"(,"old_bytes":)" + std::to_string(file.old_bytes) +
               R"(,"old_sha256":")" + file.old_sha256 + "\"";
    }
    if (file.change != FileChange::REMOVED) {
        out += R"(,"new_bytes":)" + std::to_string(file.new_bytes) +
               R"(,"new_sha256":")" + file.new_sha256 + "\"";
    }
    out += R"(,"content":")" + std::string(content_word(file.content)) + "\"";
    if (file.content != FileContent::TEXT) {
        out += "}";
        return;
    }
    if (file.omitted != LinesOmitted::NONE) {
        out += R"(,"hunks_omitted":")" +
               std::string(omitted_word(file.omitted)) + "\"}";
        return;
    }
    out += R"(,"hunks":[)";
    for (std::size_t index = 0; index < file.hunks.size(); ++index) {
        const DiffHunk& hunk = file.hunks[index];
        out += index == 0 ? "" : ",";
        out += R"({"old_start":)" + std::to_string(hunk.old_start) +
               R"(,"old_lines":)" + std::to_string(hunk.old_lines) +
               R"(,"new_start":)" + std::to_string(hunk.new_start) +
               R"(,"new_lines":)" + std::to_string(hunk.new_lines) +
               R"(,"lines":[)";
        for (std::size_t line = 0; line < hunk.lines.size(); ++line) {
            out += line == 0 ? "" : ",";
            append_json_line(out, hunk.lines[line]);
        }
        out += "]}";
    }
    out += "]}";
}

}  // namespace

std::string diff_json(const Comparison& comparison) {
    std::size_t changed = 0;
    std::size_t added = 0;
    std::size_t removed = 0;
    for (const FileDiff& file : comparison.files) {
        changed += file.change == FileChange::CHANGED ? 1 : 0;
        added += file.change == FileChange::ADDED ? 1 : 0;
        removed += file.change == FileChange::REMOVED ? 1 : 0;
    }
    std::string out = R"({"command":"diff","outcome":"compared","identical":)";
    out += comparison.files.empty() ? "true" : "false";
    out += R"(,"old":)";
    append_side(out, comparison.old_side);
    out += R"(,"new":)";
    append_side(out, comparison.new_side);
    out += R"(,"counts":{"changed":)" + std::to_string(changed) +
           R"(,"added":)" + std::to_string(added) + R"(,"removed":)" +
           std::to_string(removed) + R"(},"files":[)";
    for (std::size_t index = 0; index < comparison.files.size(); ++index) {
        out += index == 0 ? "" : ",";
        append_file(out, comparison.files[index]);
    }
    out += "]}\n";
    return out;
}

}  // namespace scada::confctl::detail
