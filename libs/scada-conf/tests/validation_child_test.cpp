// The validation child (configuration schemas 13.1; decision D-205), its
// code run in this process: the sanitizer builds test it this way (the
// review of 102c-5, Q5). Root's side takes the stream as a real child's;
// the tests that change it check each of root's checks (B1, B2).
// Invented names only.

#include "scada/conf/validation_child.h"
#include "expand_cases.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/config_id.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/names.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tag_set_names.h"
#include "scada/conf/tree.h"
#include "scada/conf/validation_stream.h"
#include "scada/confchild/child.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"
#include "validation_child_internal.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t CHUNK = std::size_t{16} << 10U;

// One part of a stream, for the tests that change what the child sends.
struct Part {
    std::string kind;
    std::string name;
    std::string text;
};
using Parts = std::vector<Part>;

Parts parts_of(std::string_view stream) {
    Parts parts;
    constexpr std::string_view PART = "part ";
    while (stream.starts_with(PART)) {
        const std::size_t line_end = stream.find('\n');
        std::string_view header =
            stream.substr(PART.size(), line_end - PART.size());
        stream.remove_prefix(line_end + 1);
        Part part;
        part.kind = std::string(header.substr(0, header.find(' ')));
        header.remove_prefix(part.kind.size() + 1);
        if (part.kind == "expanded") {
            part.name = std::string(header.substr(0, header.find(' ')));
            header.remove_prefix(part.name.size() + 1);
        }
        const std::size_t size = std::stoul(std::string(header));
        part.text = std::string(stream.substr(0, size));
        stream.remove_prefix(size);
        parts.push_back(std::move(part));
    }
    EXPECT_EQ(stream, END_MARK);
    return parts;
}

std::string stream_of(const Parts& parts, bool end = true) {
    std::string out;
    for (const Part& part : parts) {
        out += "part " + part.kind + " ";
        if (!part.name.empty()) {
            out += part.name + " ";
        }
        out += std::to_string(part.text.size()) + "\n" + part.text;
    }
    if (end) {
        out += END_MARK;
    }
    return out;
}

Part* find_part(Parts& parts, std::string_view kind,
                std::string_view name = {}) {
    for (Part& part : parts) {
        if (part.kind == kind && part.name == name) {
            return &part;
        }
    }
    return nullptr;
}

// What a test changes: the arguments the child gets, the stream it sends,
// and how it ends.
struct Change {
    std::function<void(std::vector<std::string>&)> arguments;
    std::function<void(std::string&)> stream;
    std::optional<int> exit_status;
    std::string errors;
};

// Runs the child's code here, its stream through a memory file and then to
// root's sink in chunks, as a pipe would.
ChildRunner in_process(const Change& change) {
    return [change](const confchild::ChildSpec& spec,
                    const confchild::ChildTarget& /*target*/)
               -> Result<confchild::ChildOutcome> {
        std::vector<std::string> arguments(spec.arguments.begin() + 1,
                                           spec.arguments.end());
        if (change.arguments) {
            change.arguments(arguments);
        }
        const Fd memory(::memfd_create("stream", MFD_CLOEXEC));
        if (!memory.valid()) {
            return Status(StatusCode::IO_ERROR, "no memory file");
        }
        const ChildExit ended =
            validation_child_main(arguments, spec.input, memory.get());
        std::string stream;
        std::string buffer(CHUNK, '\0');
        ::lseek(memory.get(), 0, SEEK_SET);
        for (ssize_t got = 0;
             (got = ::read(memory.get(), buffer.data(), buffer.size())) > 0;) {
            stream.append(buffer.data(), static_cast<std::size_t>(got));
        }
        if (change.stream) {
            change.stream(stream);
        }
        confchild::ChildOutcome outcome;
        outcome.ending = confchild::Ending::EXITED;
        outcome.code = change.exit_status.value_or(ended.status);
        outcome.errors = change.errors;
        std::string_view rest = stream;
        while (!rest.empty()) {
            const std::string_view chunk = rest.substr(0, CHUNK);
            rest.remove_prefix(chunk.size());
            outcome.output_bytes += chunk.size();
            if (!spec.output_sink(chunk)) {
                outcome.ending = confchild::Ending::OUTPUT_REFUSED;
                outcome.code = 0;
                break;
            }
        }
        return outcome;
    };
}

std::string reason_of(const Result<ChildValidation>& result);

class ValidationChild : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(temp_);
        if (!temp_) {
            return;
        }
        staging_ = temp_->path() / "staging";
        out_ = temp_->path() / "1.tmp";
        write_tree(valid_tree());
        Result<confchild::HostLock> lock = confchild::take_host_lock(
            (temp_->path() / "check.lock").string(), std::chrono::seconds(1));
        ASSERT_TRUE(lock.ok()) << lock.status().message();
        lock_ = std::move(lock).value();
    }

    void write_tree(const Files& files) {
        fs::remove_all(staging_);
        for (const auto& [path, content] : files) {
            const fs::path full = staging_ / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << content;
        }
    }

    [[nodiscard]] const fs::path& staging() const { return staging_; }
    [[nodiscard]] const fs::path& out() const { return out_; }

    Result<ChildValidation> validate(const Change& change = {}) {
        return validate_with(in_process(change));
    }

    [[nodiscard]] const confchild::HostLock* lock() const { return &lock_; }

    Result<ChildValidation> validate_with(const ChildRunner& runner) {
        fs::remove_all(out_);
        fs::create_directory(out_);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        out_dir_ = Fd(::open(out_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        return validate_in_child_with(setup(out_dir_.get()), runner);
    }

    // A validation no commit follows, its temporary directory below
    // `parent`.
    Result<ChildValidation> validate_only(
        const fs::path& parent, const ChildRunner& runner,
        const ValidatedFiles& with_files = {}) {
        return validate_only_in_child_with(setup(-1), parent, runner,
                                           with_files);
    }

    [[nodiscard]] ChildValidationSetup setup(int out_dir) const {
        ChildValidationSetup setup;
        setup.executable = "/nowhere/scada-conf";
        setup.staging = staging_;
        setup.out_dir = out_dir;
        setup.users = &lookup_;
        setup.held_lock = &lock_;
        setup.check_users = &directory_;
        setup.allow_test_build = true;
        return setup;
    }

    // The reason of the CF-1012 alone that `change` gives.
    std::string could_not_run(const Change& change) {
        return reason_of(validate(change));
    }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-validation-child-");
    fs::path staging_;
    fs::path out_;
    Fd out_dir_;
    FixedUidLookup lookup_{unit_users()};
    NobodyDirectory directory_;
    confchild::HostLock lock_;
};

// The reason of a result that is CF-1012 alone, at system.yaml; empty with
// a failure otherwise.
std::string reason_of(const Result<ChildValidation>& result) {
    constexpr std::uint16_t CF_COULD_NOT_RUN = 1012;
    constexpr std::string_view PREFIX = "validation could not run: ";
    const bool one = result.ok() && !result.value().accepted &&
                     result.value().report.error_count == 1 &&
                     result.value().report.errors.size() == 1;
    EXPECT_TRUE(one) << (result.ok() ? "" : result.status().message());
    if (!one) {
        return {};
    }
    const Diagnostic& error = result.value().report.errors.front();
    EXPECT_EQ(error.code, CF_COULD_NOT_RUN);
    EXPECT_EQ(error.location.file, "system.yaml");
    EXPECT_TRUE(error.message.starts_with(PREFIX)) << error.message;
    return error.message.substr(std::min(error.message.size(), PREFIX.size()));
}

std::string read_file(const fs::path& path) {
    // Through a string stream: GCC's release build warns of a null
    // dereference in istreambuf_iterator, a false positive.
    const std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

// A change of the stream, part by part.
Change change_parts(std::function<void(Parts&)> change, bool end = true) {
    return Change{.arguments = {},
                  .stream =
                      [change = std::move(change), end](std::string& stream) {
                          Parts parts = parts_of(stream);
                          change(parts);
                          stream = stream_of(parts, end);
                      },
                  .exit_status = std::nullopt,
                  .errors = {}};
}

// A change of one expanded file's text.
Change change_expanded(std::string process,
                       std::function<void(std::string&)> change) {
    return change_parts([process = std::move(process),
                         change = std::move(change)](Parts& parts) {
        Part* part = find_part(parts, "expanded", process);
        ASSERT_NE(part, nullptr);
        change(part->text);
    });
}

void replace_first(std::string& text, std::string_view from,
                   std::string_view with) {
    const std::size_t place = text.find(from);
    ASSERT_NE(place, std::string::npos) << from;
    text.replace(place, from.size(), with);
}

// The files of an accepted validation in `out`, with `config_hash` in the
// names.
void expect_files(const fs::path& out, const std::string& config_hash) {
    for (const std::string_view file :
         {"tag-set.json", "tag-set-names.json", "expanded/drv-modbus.json",
          "expanded/io.json"}) {
        EXPECT_TRUE(fs::is_regular_file(out / file)) << file;
    }
    std::string detail;
    const Result<TagSetNames> names =
        parse_tag_set_names(read_file(out / "tag-set-names.json"), detail);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_EQ(names.value().config_hash, config_hash);
}

// 64 zeros: a config_id or config_hash that is not the tree's.
const std::string& zeros() {
    static const std::string ZEROS(64, '0');
    return ZEROS;
}

TEST_F(ValidationChild, AValidTreeIsAcceptedAndItsFilesWritten) {
    const Result<ChildValidation> result = validate();
    ASSERT_TRUE(result.ok()) << result.status().message();
    const ChildValidation& got = result.value();
    ASSERT_TRUE(got.accepted) << ::testing::PrintToString(got.report.errors);
    Diagnostics diagnostics;
    const Result<Tree> tree = scan_tree(staging(), diagnostics);
    ASSERT_TRUE(tree.ok());
    EXPECT_EQ(got.config_id, hex_text(config_id(tree.value())));
    EXPECT_EQ(got.config_hash.size(), zeros().size());
    ASSERT_EQ(got.expanded.size(), 2U);
    EXPECT_EQ(got.expanded[0].process, "drv-modbus");
    EXPECT_EQ(got.expanded[1].process, "io");
    EXPECT_FALSE(got.expanded[0].files.empty());
    // The default limit, 5 s, in every file (D-210).
    constexpr std::int64_t DEFAULT_LIMIT_NS = 5'000'000'000;
    EXPECT_EQ(got.expanded[0].generation_change_limit_ns, DEFAULT_LIMIT_NS);
    EXPECT_EQ(got.expanded[1].generation_change_limit_ns, DEFAULT_LIMIT_NS);
    expect_files(out(), got.config_hash);
}

TEST_F(ValidationChild, ARefusedTreeGivesItsReportAndNoFile) {
    Files files = valid_tree();
    files.emplace("notes.txt", "");
    write_tree(files);
    const Result<ChildValidation> result = validate();
    ASSERT_TRUE(result.ok());
    EXPECT_FALSE(result.value().accepted);
    ASSERT_EQ(result.value().report.errors.size(), 1U);
    EXPECT_EQ(result.value().report.errors.front().code, 101);
    EXPECT_EQ(result.value().report.errors.front().location.file, "notes.txt");
    EXPECT_TRUE(fs::is_empty(out()));
}

// The uids are root's (Q1): a child that uses others is caught.
TEST_F(ValidationChild, AUidOtherThanRootsIsCaught) {
    EXPECT_EQ(
        could_not_run(Change{.arguments =
                                 [](std::vector<std::string>& arguments) {
                                     for (std::string& argument : arguments) {
                                         if (argument.starts_with("io=")) {
                                             argument = "io=4242";
                                         }
                                     }
                                 },
                             .stream = {},
                             .exit_status = std::nullopt,
                             .errors = {}}),
        "the uid of process io in its tag-set.json is not the unit's");
}

// config_id is root's own (Q3).
TEST_F(ValidationChild, AnotherConfigIdIsCaught) {
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  Part* ids = find_part(parts, "ids");
                  ASSERT_NE(ids, nullptr);
                  constexpr std::string_view KEY = "config_id\t";
                  ids->text.replace(KEY.size(), zeros().size(), zeros());
              })),
              "its config_id is not that of the staged tree");
    // The same id in the expanded file alone.
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      constexpr std::string_view KEY = "\"config_id\":";
                      const std::size_t key = text.find(KEY);
                      ASSERT_NE(key, std::string::npos);
                      const std::size_t value =
                          text.find('"', key + KEY.size()) + 1;
                      text.replace(value, zeros().size(), zeros());
                  })),
              "the config_id or config_hash of its expanded file of io is "
              "not the tree's");
}

// One limit for the tree: a file that gives another is caught (D-210).
TEST_F(ValidationChild, AnotherGenerationChangeLimitIsCaught) {
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      replace_first(text, R"("generation_change_limit":"5s")",
                                    R"("generation_change_limit":"6s")");
                  })),
              "the generation_change_limit of its expanded file of io is not "
              "that of the other files");
}

TEST_F(ValidationChild, AnotherConfigHashIsCaught) {
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  Part* ids = find_part(parts, "ids");
                  ASSERT_NE(ids, nullptr);
                  // The hash, before the last line feed.
                  ids->text.replace(ids->text.size() - zeros().size() - 1,
                                    zeros().size(), zeros());
              })),
              "the config_hash of its tag-set.json is not the one it gave");
}

// A change of the names file the child sends.
Change names_change(std::function<void(TagSetNames&)> change) {
    return change_parts([change = std::move(change)](Parts& parts) {
        Part* part = find_part(parts, "names");
        ASSERT_NE(part, nullptr);
        std::string detail;
        Result<TagSetNames> names = parse_tag_set_names(part->text, detail);
        ASSERT_TRUE(names.ok()) << detail;
        change(names.value());
        const Result<std::string> text = write_tag_set_names(names.value());
        ASSERT_TRUE(text.ok());
        part->text = text.value();
    });
}

// Q6: every owner and queue exactly once, both ways.
TEST_F(ValidationChild, TheNamesAreCheckedBothWays) {
    EXPECT_EQ(could_not_run(names_change(
                  [](TagSetNames& names) { names.names.erase("io"); })),
              "its tag-set-names.json does not name owner io");
    EXPECT_EQ(could_not_run(names_change([](TagSetNames& names) {
                  names.names.emplace(
                      "zz", GeneratedName{.kind = GeneratedKind::PROCESS,
                                          .of = "io",
                                          .protocol = {}});
              })),
              "its tag-set-names.json names what is no owner or queue of the "
              "tag set");
}

TEST_F(ValidationChild, TheExpandedFilesAreThoseOfTheTagSet) {
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  std::erase_if(parts, [](const Part& part) {
                      return part.kind == "expanded" && part.name == "io";
                  });
              })),
              "its expanded files are not those of the tag set's processes");
}

TEST_F(ValidationChild, TheSourcesAreTheCommandQueues) {
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      replace_first(text, "\"sources\":[\"cmd\"]",
                                    "\"sources\":[]");
                  })),
              "the sources of its expanded file of io are not the command "
              "queues of the tag set");
}

TEST_F(ValidationChild, AnOutputTargetIsATagOfItsProcess) {
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      replace_first(text, " ps1.io.lamp\"", " ps1.m1.c1\"");
                  })),
              "an output target of its expanded file of io is not a tag of "
              "that process");
}

TEST_F(ValidationChild, AnAreaHasOneAuthority) {
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      // A panel the other file does not have, which the
                      // loader takes: the input is a tag of the tree.
                      replace_first(
                          text, "\"panel_input\":\"\",\"panel_active\":\"\"",
                          "\"panel_input\":\"ps1.m1.c1\","
                          "\"panel_active\":\"true\"");
                  })),
              "area ps1 has another authority in another place");
}

TEST_F(ValidationChild, AnExpandedFileTheLoaderRefusesIsCaught) {
    const std::string reason = could_not_run(change_expanded(
        "io", [](std::string& text) { replace_first(text, "{", "["); }));
    EXPECT_TRUE(reason.starts_with("its expanded file of io was refused: "))
        << reason;
}

// Q2: the report through the strict parser, with root's own places.
TEST_F(ValidationChild, TheReportIsRootsToCheck) {
    Files files = valid_tree();
    files.emplace("notes.txt", "");
    write_tree(files);
    std::string reason = could_not_run(change_parts([](Parts& parts) {
        replace_first(find_part(parts, "report")->text, "notes.txt",
                      "other.txt");
    }));
    EXPECT_EQ(reason,
              "its report was refused: line 1: a file that is not in the "
              "tree");
    // Exit 0 with an error, exit 1 without one.
    reason = could_not_run(
        Change{.arguments = {}, .stream = {}, .exit_status = 0, .errors = {}});
    EXPECT_TRUE(reason.starts_with("its report was refused: ")) << reason;
    write_tree(valid_tree());
    reason = could_not_run(Change{
        .arguments = {},
        .stream = [](std::string& stream) { stream = "part report 0\nend\n"; },
        .exit_status = 1,
        .errors = {}});
    EXPECT_TRUE(reason.starts_with("its report was refused: ")) << reason;
}

TEST_F(ValidationChild, AnyOtherEndIsCF1012) {
    EXPECT_EQ(
        could_not_run(Change{
            .arguments = {}, .stream = {}, .exit_status = 2, .errors = {}}),
        "it exited with status 2; its standard error is in the log");
    EXPECT_EQ(
        could_not_run(Change{
            .arguments = {}, .stream = {}, .exit_status = 3, .errors = {}}),
        "it exited with status 3; its standard error is in the log");
    EXPECT_EQ(could_not_run(change_parts([](Parts& /*parts*/) {}, false)),
              "its output ended before its end mark");
    EXPECT_EQ(could_not_run(change_parts(
                  [](Parts& parts) { find_part(parts, "ids")->kind = "id"; })),
              "its output was refused: a part of an unknown kind: id");
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  find_part(parts, "expanded", "io")->name = "../io";
              })),
              "its output was refused: a part expanded out of its place");
}

// S1: root's own stage 1 refuses what it found, whatever the child says.
TEST_F(ValidationChild, RootsStageOneErrorsRefuseTheTree) {
    Files files = valid_tree();
    files.emplace("notes.txt", "");
    write_tree(files);
    const std::string reason = could_not_run(Change{
        .arguments = {},
        .stream = [](std::string& stream) { stream = "part report 0\nend\n"; },
        .exit_status = 0,
        .errors = {}});
    EXPECT_EQ(reason,
              "it accepted a tree whose stage 1 root refuses: notes.txt:1:1: "
              "error CF-101: notes.txt is not a file of the configuration "
              "tree");
}

// S4: a refused tree sends no file.
TEST_F(ValidationChild, ARefusalWithFilesIsCF1012) {
    EXPECT_EQ(
        could_not_run(Change{
            .arguments = {}, .stream = {}, .exit_status = 1, .errors = {}}),
        "its stream carries files for a refused tree; its standard error is "
        "in the log");
}

// S2: the config_hash of the names file and of an expanded file.
TEST_F(ValidationChild, EachConfigHashIsChecked) {
    EXPECT_EQ(could_not_run(names_change(
                  [](TagSetNames& names) { names.config_hash = zeros(); })),
              "the config_hash of its tag-set-names.json is not the one it "
              "gave");
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      constexpr std::string_view KEY = "\"config_hash\":";
                      const std::size_t key = text.find(KEY);
                      ASSERT_NE(key, std::string::npos);
                      const std::size_t value =
                          text.find('"', key + KEY.size()) + 1;
                      text.replace(value, zeros().size(), zeros());
                  })),
              "the config_id or config_hash of its expanded file of io is "
              "not the tree's");
}

// S2: a panel input the loader takes but the tag set does not have.
TEST_F(ValidationChild, APanelInputIsATag) {
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      replace_first(text,
                                    R"("panel_input":"","panel_active":"")",
                                    R"("panel_input":"ps1.nosuch",)"
                                    R"("panel_active":"true")");
                  })),
              "a panel input of its expanded file of io is not a tag");
}

// S3: an expanded file names only files root scanned.
TEST_F(ValidationChild, AnExpandedFileNamesOnlyFilesOfTheTree) {
    EXPECT_EQ(could_not_run(change_expanded(
                  "io",
                  [](std::string& text) {
                      replace_first(text, R"("outputs/ps1.yaml")",
                                    R"("outputs/ps2.yaml")");
                  })),
              "its expanded file of io names a file that is not in the tree");
}

// The child's standard error goes with the result, for the caller's log.
TEST_F(ValidationChild, TheChildsStandardErrorIsKept) {
    const Result<ChildValidation> result = validate(Change{
        .arguments = {}, .stream = {}, .exit_status = 2, .errors = "boom"});
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.value().errors, "boom");
}

// An accepted tree's stream: the files first, the report last (D-205).
TEST_F(ValidationChild, TheReportComesAfterTheFiles) {
    std::vector<std::string> kinds;
    const Result<ChildValidation> result = validate(
        Change{.arguments = {},
               .stream =
                   [&kinds](std::string& stream) {
                       for (const Part& part : parts_of(stream)) {
                           kinds.push_back(part.kind + " " + part.name);
                       }
                   },
               .exit_status = std::nullopt,
               .errors = {}});
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value().accepted);
    EXPECT_EQ(kinds, (std::vector<std::string>{"ids ", "tag-set ", "names ",
                                               "expanded drv-modbus",
                                               "expanded io", "report "}));
}

// Item 6 of the review: a validation no commit follows writes only in a
// private temporary directory, removed on every path; a commit's goes to the
// version's directory (the tests above).
TEST_F(ValidationChild, AValidationWithoutACommitLeavesNothing) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    std::string made;
    const ChildRunner inner = in_process({});
    const auto watching = [&](const confchild::ChildSpec& spec,
                              const confchild::ChildTarget& target) {
        // The directory exists while the child runs.
        for (const fs::directory_entry& entry :
             fs::directory_iterator(parent)) {
            made = entry.path().filename().string();
        }
        return inner(spec, target);
    };
    const Result<ChildValidation> accepted = validate_only(parent, watching);
    ASSERT_TRUE(accepted.ok()) << accepted.status().message();
    EXPECT_TRUE(accepted.value().accepted);
    EXPECT_TRUE(made.starts_with("scada-validate-")) << made;
    EXPECT_TRUE(fs::is_empty(parent));
    EXPECT_FALSE(fs::exists(out()));
}

// Refused, and failed: removed too.
TEST_F(ValidationChild, ARefusedOrFailedValidationLeavesNothing) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    Files files = valid_tree();
    files.emplace("notes.txt", "");
    write_tree(files);
    EXPECT_TRUE(validate_only(parent, in_process({})).ok());
    EXPECT_TRUE(fs::is_empty(parent));
    const Result<ChildValidation> failed =
        validate_only(parent,
                      [](const confchild::ChildSpec& /*spec*/,
                         const confchild::ChildTarget& /*target*/)
                          -> Result<confchild::ChildOutcome> {
                          return Status(StatusCode::IO_ERROR, "no child");
                      });
    EXPECT_EQ(failed.status().code(), StatusCode::IO_ERROR);
    EXPECT_TRUE(fs::is_empty(parent));
}

// The processes of `result` whose expanded file is a regular file with
// bytes below `dir`.
std::vector<std::string> files_there(int dir, const ChildValidation& result) {
    std::vector<std::string> seen;
    for (const ReceivedExpanded& file : result.expanded) {
        struct stat info {};
        const std::string path = "expanded/" + file.process + ".json";
        if (::fstatat(dir, path.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(info.st_mode) && info.st_size > 0) {
            seen.push_back(file.process);
        }
    }
    return seen;
}

// The files of an accepted validation are there for stage 7 (102d) while
// `with_files` runs, and gone after.
TEST_F(ValidationChild, TheFilesAreThereWhileTheCallerChecksThem) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    write_tree(valid_tree());
    std::vector<std::string> seen;
    const Result<ChildValidation> accepted = validate_only(
        parent, in_process({}), [&seen](int dir, ChildValidation& result) {
            seen = files_there(dir, result);
            return Status();
        });
    ASSERT_TRUE(accepted.ok()) << accepted.status().message();
    ASSERT_FALSE(accepted.value().expanded.empty());
    EXPECT_EQ(seen.size(), accepted.value().expanded.size());
    EXPECT_TRUE(fs::is_empty(parent));
}

// The caller's error is the result, and the files are gone all the same.
TEST_F(ValidationChild, TheCallersErrorIsTheResult) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    write_tree(valid_tree());
    const Result<ChildValidation> failed = validate_only(
        parent, in_process({}), [](int /*dir*/, ChildValidation& /*result*/) {
            return Status(StatusCode::IO_ERROR, "check failed");
        });
    EXPECT_EQ(failed.status().code(), StatusCode::IO_ERROR);
    EXPECT_TRUE(fs::is_empty(parent));
}

// A refused tree is not handed to the caller.
TEST_F(ValidationChild, ARefusedTreeIsNotHandedOn) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    Files refused = valid_tree();
    refused.emplace("notes.txt", "");
    write_tree(refused);
    bool ran = false;
    EXPECT_TRUE(validate_only(parent, in_process({}),
                              [&ran](int /*dir*/, ChildValidation& /*result*/) {
                                  ran = true;
                                  return Status();
                              })
                    .ok());
    EXPECT_FALSE(ran);
}

// The parent of the private directory (the review of PR 255): one others may
// write is refused unless it is sticky, as /var/tmp is; a link in its place
// is not followed.
TEST_F(ValidationChild, ThePrivateDirectorysParentIsChecked) {
    const fs::path parent = out().parent_path() / "shared";
    fs::create_directory(parent);
    write_tree(valid_tree());
    fs::permissions(parent, fs::perms::owner_all | fs::perms::group_all |
                                fs::perms::others_all);
    EXPECT_EQ(validate_only(parent, in_process({})).status().code(),
              StatusCode::FAILED_PRECONDITION);
    EXPECT_TRUE(fs::is_empty(parent));
    fs::permissions(parent, fs::perms::sticky_bit,
                    std::filesystem::perm_options::add);
    EXPECT_TRUE(validate_only(parent, in_process({})).ok());
    EXPECT_TRUE(fs::is_empty(parent));
    const fs::path link = out().parent_path() / "link";
    fs::create_directory_symlink(parent, link);
    EXPECT_EQ(validate_only(link, in_process({})).status().code(),
              StatusCode::IO_ERROR);
}

// The private directory is removed through descriptors: a link planted in it
// is removed, never followed, and what it named stays.
TEST_F(ValidationChild, TheRemovalFollowsNoLink) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    const fs::path outside = out().parent_path() / "outside";
    fs::create_directories(outside / "inner");
    std::ofstream(outside / "inner" / "kept") << "kept";
    write_tree(valid_tree());
    const Result<ChildValidation> result = validate_only(
        parent, in_process({}), [&outside](int dir, ChildValidation& /*r*/) {
            EXPECT_EQ(::symlinkat(outside.c_str(), dir, "expanded/elsewhere"),
                      0);
            EXPECT_EQ(::symlinkat(outside.c_str(), dir, "elsewhere"), 0);
            return Status();
        });
    ASSERT_TRUE(result.ok()) << result.status().message();
    EXPECT_TRUE(fs::is_empty(parent));
    EXPECT_TRUE(fs::exists(outside / "inner" / "kept"));
}

// Standard error sent to `path` while this lives, then restored.
class StderrTo {
public:
    explicit StderrTo(const fs::path& path) : saved_(::dup(STDERR_FILENO)) {
        EXPECT_EQ(std::fflush(stderr), 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd sink(::open(path.c_str(),
                             O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
        EXPECT_TRUE(saved_.valid() && sink.valid() &&
                    ::dup2(sink.get(), STDERR_FILENO) == STDERR_FILENO);
    }
    ~StderrTo() {
        if (saved_.valid()) {
            EXPECT_EQ(::dup2(saved_.get(), STDERR_FILENO), STDERR_FILENO);
        }
    }
    StderrTo(const StderrTo&) = delete;
    StderrTo& operator=(const StderrTo&) = delete;
    StderrTo(StderrTo&&) = delete;
    StderrTo& operator=(StderrTo&&) = delete;

private:
    Fd saved_;
};

// What `dir` holds.
std::vector<fs::path> entries_of(const fs::path& dir) {
    std::vector<fs::path> entries;
    for (const fs::directory_entry& entry : fs::directory_iterator(dir)) {
        entries.push_back(entry.path());
    }
    return entries;
}

// A files hook that plants a directory two levels down in `expanded/`, which
// the removal, one level deep, does not take.
Status plant_deep_directories(int dir, ChildValidation& /*result*/) {
    EXPECT_EQ(::mkdirat(dir, "expanded/deep", 0700), 0);
    EXPECT_EQ(::mkdirat(dir, "expanded/deep/deeper", 0700), 0);
    return {};
}

// A private directory that cannot be removed is named on standard error,
// so expanded files are not left silently below /var/tmp (the review of PR
// 255). Here a directory two levels down keeps it from being removed.
TEST_F(ValidationChild, ADirectoryNotRemovedIsNamed) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    write_tree(valid_tree());
    const fs::path errors = out().parent_path() / "errors";
    Result<ChildValidation> result = Status(StatusCode::INTERNAL, "not run");
    {
        const StderrTo redirected(errors);
        result = validate_only(parent, in_process({}), plant_deep_directories);
    }
    ASSERT_TRUE(result.ok()) << result.status().message();
    const std::vector<fs::path> left = entries_of(parent);
    ASSERT_EQ(left.size(), 1U);
    std::ifstream file(errors);
    std::string line;
    ASSERT_TRUE(std::getline(file, line));
    EXPECT_EQ(line, "the private validation directory " +
                        left.front().string() + " was not removed");
    EXPECT_FALSE(std::getline(file, line)) << line;
}

TEST_F(ValidationChild, ATemporaryDirectoryIsPrivate) {
    const fs::path parent = out().parent_path() / "private";
    fs::create_directory(parent);
    fs::perms mode = fs::perms::none;
    const ChildRunner inner = in_process({});
    const Result<ChildValidation> result =
        validate_only(parent, [&](const confchild::ChildSpec& spec,
                                  const confchild::ChildTarget& target) {
            for (const fs::directory_entry& entry :
                 fs::directory_iterator(parent)) {
                mode = fs::symlink_status(entry.path()).permissions();
            }
            return inner(spec, target);
        });
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(mode, fs::perms::owner_all);
    EXPECT_EQ(validate_only(parent / "missing", inner).status().code(),
              StatusCode::IO_ERROR);
}

// The child with stage 7's limits given, on staging/: its exit and its
// stream.
struct ChildRunResult {
    ChildExit ended;
    std::string stream;
};

ChildRunResult run_child_mode(
    const fs::path& staging, const ExpandedFileLimits& limits,
    const std::optional<ExpandedFileLimits>& second_pass = std::nullopt) {
    std::vector<std::string> arguments;
    for (const auto& [user, uid] : unit_users()) {
        arguments.push_back(user.substr(std::string_view("scada-").size()) +
                            "=" + std::to_string(uid));
    }
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd tree(::open(staging.c_str(), FLAGS));
    const Fd memory(::memfd_create("stream", MFD_CLOEXEC));
    ChildRunResult out{
        .ended = validation_child_main_with(arguments, tree.get(), memory.get(),
                                            limits, second_pass),
        .stream = {}};
    ::lseek(memory.get(), 0, SEEK_SET);
    std::string buffer(CHUNK, '\0');
    for (ssize_t got = 0;
         (got = ::read(memory.get(), buffer.data(), buffer.size())) > 0;) {
        out.stream.append(buffer.data(), static_cast<std::size_t>(got));
    }
    return out;
}

// The review of PR 250's delta: a tree over stage 7's limits, through child
// mode, is refused with CF-1016, streams no file and exits 1. A node limit
// of 1 beside the byte limit tells the builder's early refusal (its scalars
// alone pass the bytes, so nothing is copied) from the writer's, which
// checks the nodes first.
TEST_F(ValidationChild, AnOverLimitTreeInChildModeIsRefusedAndSendsNoFile) {
    ExpandedFileLimits limits;
    constexpr std::size_t FEW_BYTES = 16;
    limits.bytes = FEW_BYTES;
    limits.nodes = 1;
    const ChildRunResult got = run_child_mode(staging(), limits);
    EXPECT_EQ(got.ended.status, 1) << got.ended.message;
    std::vector<std::string> kinds;
    for (const Part& part : parts_of(got.stream)) {
        kinds.push_back(part.kind);
    }
    EXPECT_EQ(kinds, std::vector<std::string>{"report"});
    for (const std::string_view process : {"drv-modbus", "io"}) {
        EXPECT_NE(got.stream.find("CF-1016\tsystem.yaml\t1\t1\tprocess " +
                                  std::string(process) +
                                  ": the expanded configuration has more "
                                  "than 16 bytes, the limit is 16"),
                  std::string::npos)
            << process << "\n"
            << got.stream;
    }
}

// The guard of the second pass: a file that passed its limits in the first
// pass and not in the second is the child's failure (exit 2), never a file
// sent short.
TEST_F(ValidationChild, AFileThatFailsOnlyTheSecondPassIsAFailure) {
    ExpandedFileLimits tighter;
    constexpr std::size_t FEW_BYTES = 16;
    tighter.bytes = FEW_BYTES;
    const ChildRunResult got =
        run_child_mode(staging(), ExpandedFileLimits{}, tighter);
    EXPECT_EQ(got.ended.status, 2);
    EXPECT_EQ(got.ended.message,
              "an expanded file passed its limits once only");
}

TEST_F(ValidationChild, AnArgumentOutsideItsFormEndsTheChildWithTwo) {
    for (const std::string& bad :
         {std::string("io"), std::string("io=01"), std::string("io=-1"),
          std::string("nobody=1"), std::string("io=4294967295"),
          std::string("io=1")}) {
        SCOPED_TRACE(bad);
        std::vector<std::string> arguments{"io=1", bad};
        if (bad == "io=1") {
            arguments = {"io=1", "io=1"};
        }
        const ChildExit ended = validation_child_main(arguments, -1, -1);
        EXPECT_EQ(ended.status, 2);
        EXPECT_FALSE(ended.message.empty());
    }
}

// The spec of `validate_in_child`, holding `lock`.
void expect_spec(const confchild::ChildSpec& seen,
                 const confchild::HostLock* lock) {
    constexpr int FIRST_TO_GO = 1000;
    EXPECT_EQ(seen.executable, "/nowhere/scada-conf");
    EXPECT_EQ(seen.arguments.size(), 1 + unit_processes().size());
    EXPECT_EQ(seen.held_lock, lock);
    EXPECT_EQ(seen.oom_score_adj, FIRST_TO_GO);
}

// The limits of that spec: the child's own, and a bound of every part.
void expect_limits(const confchild::ChildSpec& seen) {
    EXPECT_EQ(seen.limits.cpu_seconds, validation_child_limits().cpu_seconds);
    EXPECT_EQ(seen.limits.data_bytes, validation_child_limits().data_bytes);
    EXPECT_EQ(seen.output_limit, max_stream_bytes(unit_processes().size()));
}

// What root gives the child: the held lock, an oom score of 1000, its own
// limits, a bound of every part, and staging/ as a directory.
TEST_F(ValidationChild, TheChildsSpec) {
    confchild::ChildSpec seen;
    const ChildRunner inner = in_process({});
    const Result<ChildValidation> result =
        validate_with([&](const confchild::ChildSpec& spec,
                          const confchild::ChildTarget& target) {
            seen = spec;
            struct stat status {};
            const bool directory =
                ::fstat(spec.input, &status) == 0 && S_ISDIR(status.st_mode);
            EXPECT_TRUE(directory);
            return inner(spec, target);
        });
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value().accepted);
    expect_spec(seen, lock());
    expect_limits(seen);
}

// staging/ is opened without following a link (the review of 102c-5).
TEST_F(ValidationChild, AStagingLinkIsNotFollowed) {
    const fs::path real = staging().parent_path() / "real";
    fs::rename(staging(), real);
    fs::create_directory_symlink(real, staging());
    EXPECT_EQ(validate().status().code(), StatusCode::NOT_FOUND);
}

// Root's own failures are errors, not CF-1012.
TEST_F(ValidationChild, RootsOwnFailuresAreErrors) {
    ChildValidationSetup setup;
    const confchild::HostLock not_held;
    setup.held_lock = &not_held;
    EXPECT_EQ(validate_in_child(setup).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

TEST(ValidationChildProcesses, TheUnitsProcesses) {
    const std::vector<std::string> processes = unit_processes();
    EXPECT_EQ(processes, (std::vector<std::string>{
                             "alarm", "api", "audit", "cmd", "control",
                             "drv-modbus", "hist", "io", "tagd"}));
    for (const std::string& process : processes) {
        EXPECT_TRUE(is_process_name(process)) << process;
    }
}

}  // namespace
}  // namespace scada::conf
