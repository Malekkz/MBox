// The validation child (configuration schemas 13.1; decision D-205), its
// code run in this process: the sanitizer builds test it this way (the
// review of 102c-5, Q5). Root's side takes the stream as a real child's;
// the tests that change it check each of root's checks (B1, B2).
// Invented names only.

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
#include "scada/conf/validation_child.h"
#include "scada/conf/validation_stream.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"
#include "validation_child_internal.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

constexpr uid_t NOBODY_UID = 65534;
constexpr gid_t NOBODY_GID = 65534;
constexpr std::size_t CHUNK = std::size_t{16} << 10U;

// A database whose scada-check is nobody, as root.
class NobodyDirectory final : public confchild::UserDirectory {
public:
    [[nodiscard]] Result<std::optional<confchild::ChildUser>> user(
        std::string_view name) const override {
        if (name != confchild::CHECK_USER) {
            return std::optional<confchild::ChildUser>{};
        }
        return std::optional<confchild::ChildUser>{
            confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID}};
    }
    [[nodiscard]] Result<std::optional<gid_t>> group(
        std::string_view /*name*/) const override {
        return std::optional<gid_t>{};
    }
};

constexpr std::string_view METER =
    "template: meter_b\nprotocol: modbus\npoints:\n"
    "  - { name: c1, access: rw, storage: volatile, address: { table: coil, "
    "register: 10 } }\n";
constexpr std::string_view IO_TEMPLATE =
    "template: io_b\nprotocol: io\npoints:\n"
    "  - { name: lamp, access: rw, storage: volatile, address: { line: 1, "
    "direction: output, at_start: safe } }\n";
constexpr std::string_view IO_CHANNEL =
    "channel: { name: local, backend: gpio, chip: gpiochip0 }\n"
    "devices:\n  - { name: ps1.io, template: io_b }\n";
constexpr std::string_view OUTPUTS =
    "outputs:\n"
    "  - { name: ps1.a, area: ps1, kind: single, target: ps1.m1.c1, "
    "no_feedback: true, interlocks: [], safe_state: off }\n"
    "  - { name: ps1.e, area: ps1, kind: single, target: ps1.io.lamp, "
    "no_feedback: true, interlocks: [], safe_state: off }\n";

// A tree of two processes with an output each, in one area.
Files valid_tree() {
    return {
        {"system.yaml", std::string(SYSTEM)},
        {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
        {"templates/meter_b.yaml", std::string(METER)},
        {"drivers/modbus/line1.yaml",
         channel("  - name: ps1.m1\n    template: meter_b\n    unit_id: 1\n")},
        {"templates/io_b.yaml", std::string(IO_TEMPLATE)},
        {"drivers/io/local.yaml", std::string(IO_CHANNEL)},
        {"outputs/ps1.yaml", std::string(OUTPUTS)},
    };
}

// One part of a stream, for the tests that change what the child sends.
struct Part {
    std::string kind;
    std::string name;
    std::string text;
};
using Parts = std::vector<Part>;

Parts parts_of(std::string_view stream) {
    Parts parts;
    while (stream.starts_with("part ")) {
        const std::size_t line_end = stream.find('\n');
        std::string_view header = stream.substr(5, line_end - 5);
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
        fs::remove_all(out_);
        fs::create_directory(out_);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        out_dir_ = Fd(::open(out_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        ChildValidationSetup setup;
        setup.executable = "/nowhere/scada-conf";
        setup.staging = staging_;
        setup.out_dir = out_dir_.get();
        setup.users = &lookup_;
        setup.held_lock = &lock_;
        setup.check_users = &directory_;
        setup.allow_test_build = true;
        return validate_in_child_with(setup, in_process(change));
    }

    // The reason of the CF-1012 alone that `change` gives.
    std::string could_not_run(const Change& change) {
        const Result<ChildValidation> result = validate(change);
        EXPECT_TRUE(result.ok()) << result.status().message();
        if (!result.ok()) {
            return {};
        }
        const Report& report = result.value().report;
        EXPECT_FALSE(result.value().accepted);
        EXPECT_EQ(report.error_count, 1U);
        if (report.errors.size() != 1) {
            return {};
        }
        EXPECT_EQ(report.errors.front().code, 1012);
        EXPECT_EQ(report.errors.front().location.file, "system.yaml");
        constexpr std::string_view PREFIX = "validation could not run: ";
        const std::string& message = report.errors.front().message;
        EXPECT_TRUE(message.starts_with(PREFIX)) << message;
        return message.substr(std::min(message.size(), PREFIX.size()));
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

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in),
            std::istreambuf_iterator<char>()};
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
                  .exit_status = std::nullopt};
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
                   std::string_view to) {
    const std::size_t at = text.find(from);
    ASSERT_NE(at, std::string::npos) << from;
    text.replace(at, from.size(), to);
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
    EXPECT_EQ(got.config_hash.size(), 64U);
    ASSERT_EQ(got.expanded.size(), 2U);
    EXPECT_EQ(got.expanded[0].process, "drv-modbus");
    EXPECT_EQ(got.expanded[1].process, "io");
    EXPECT_FALSE(got.expanded[0].files.empty());
    for (const std::string_view file :
         {"tag-set.json", "tag-set-names.json", "expanded/drv-modbus.json",
          "expanded/io.json"}) {
        EXPECT_TRUE(fs::is_regular_file(out() / file)) << file;
    }
    std::string detail;
    const Result<TagSetNames> names =
        parse_tag_set_names(read_file(out() / "tag-set-names.json"), detail);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_EQ(names.value().config_hash, got.config_hash);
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
    EXPECT_EQ(result.value().report.errors.front().location.file,
              "notes.txt");
    EXPECT_TRUE(fs::is_empty(out()));
}

// The uids are root's (Q1): a child that uses others is caught.
TEST_F(ValidationChild, AUidOtherThanRootsIsCaught) {
    EXPECT_EQ(could_not_run(Change{
                  .arguments =
                      [](std::vector<std::string>& arguments) {
                          for (std::string& argument : arguments) {
                              if (argument.starts_with("io=")) {
                                  argument = "io=4242";
                              }
                          }
                      },
                  .stream = {},
                  .exit_status = std::nullopt}),
              "the uid of process io in its tag-set.json is not the unit's");
}

// config_id is root's own (Q3).
TEST_F(ValidationChild, AnotherConfigIdIsCaught) {
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  Part* ids = find_part(parts, "ids");
                  ASSERT_NE(ids, nullptr);
                  ids->text.replace(10, 64, std::string(64, '0'));
              })),
              "its config_id is not that of the staged tree");
    // The same id in the expanded file alone.
    EXPECT_EQ(could_not_run(change_expanded("io",
                                            [](std::string& text) {
                                                const std::size_t at =
                                                    text.find("\"config_id\"");
                                                ASSERT_NE(at,
                                                          std::string::npos);
                                                const std::size_t value =
                                                    text.find('"', at + 12) + 1;
                                                text.replace(value, 64,
                                                             std::string(64, '0'));
                                            })),
              "the config_id or config_hash of its expanded file of io is "
              "not the tree's");
}

TEST_F(ValidationChild, AnotherConfigHashIsCaught) {
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  Part* ids = find_part(parts, "ids");
                  ASSERT_NE(ids, nullptr);
                  ids->text.replace(ids->text.size() - 65, 64,
                                    std::string(64, '0'));
              })),
              "the config_hash of its tag-set.json is not the one it gave");
}

// Q6: every owner and queue exactly once, both ways.
TEST_F(ValidationChild, TheNamesAreCheckedBothWays) {
    const auto names_change = [](std::function<void(TagSetNames&)> change) {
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
    };
    EXPECT_EQ(could_not_run(names_change([](TagSetNames& names) {
                  names.names.erase("io");
              })),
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
                      replace_first(text,
                                    "\"panel_input\":\"\",\"panel_active\":\"\"",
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
        replace_first(parts.front().text, "notes.txt", "other.txt");
    }));
    EXPECT_EQ(reason,
              "its report was refused: line 1: a file that is not in the "
              "tree");
    // Exit 0 with an error, exit 1 without one.
    reason = could_not_run(Change{.arguments = {},
                                  .stream = {},
                                  .exit_status = 0});
    EXPECT_TRUE(reason.starts_with("its report was refused: ")) << reason;
    write_tree(valid_tree());
    reason = could_not_run(Change{.arguments = {},
                                  .stream = {},
                                  .exit_status = 1});
    EXPECT_TRUE(reason.starts_with("its report was refused: ")) << reason;
}

TEST_F(ValidationChild, AnyOtherEndIsCF1012) {
    EXPECT_EQ(could_not_run(
                  Change{.arguments = {}, .stream = {}, .exit_status = 2}),
              "it exited with status 2");
    EXPECT_EQ(could_not_run(
                  Change{.arguments = {}, .stream = {}, .exit_status = 3}),
              "it exited with status 3");
    EXPECT_EQ(could_not_run(change_parts([](Parts& /*parts*/) {}, false)),
              "its output ended before its end mark");
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  parts.at(1).kind = "id";
              })),
              "its output was refused: a part of an unknown kind: id");
    EXPECT_EQ(could_not_run(change_parts([](Parts& parts) {
                  find_part(parts, "expanded", "io")->name = "../io";
              })),
              "its output was refused: a part expanded out of its place");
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

// What root gives the child: the held lock, an oom score of 1000, its own
// limits, a bound of every part, and staging/ as a directory.
TEST_F(ValidationChild, TheChildsSpec) {
    std::optional<confchild::ChildSpec> seen;
    const ChildRunner inner = in_process({});
    ChildValidationSetup setup;
    fs::create_directory(out());
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd dir(::open(out().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    FixedUidLookup lookup(unit_users());
    NobodyDirectory directory;
    Result<confchild::HostLock> lock = confchild::take_host_lock(
        (out().parent_path() / "other.lock").string(), std::chrono::seconds(1));
    ASSERT_TRUE(lock.ok());
    setup.executable = "/nowhere/scada-conf";
    setup.staging = staging();
    setup.out_dir = dir.get();
    setup.users = &lookup;
    setup.held_lock = &lock.value();
    setup.check_users = &directory;
    setup.allow_test_build = true;
    const Result<ChildValidation> result = validate_in_child_with(
        setup, [&](const confchild::ChildSpec& spec,
                   const confchild::ChildTarget& target) {
            seen = spec;
            struct stat status {};
            EXPECT_EQ(::fstat(spec.input, &status), 0);
            EXPECT_TRUE(S_ISDIR(status.st_mode));
            return inner(spec, target);
        });
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value().accepted);
    ASSERT_TRUE(seen);
    EXPECT_EQ(seen->executable, "/nowhere/scada-conf");
    EXPECT_EQ(seen->arguments.front(), "--validate-child");
    EXPECT_EQ(seen->arguments.size(), 1 + unit_processes().size());
    EXPECT_EQ(seen->held_lock, &lock.value());
    EXPECT_EQ(seen->oom_score_adj, 1000);
    EXPECT_EQ(seen->limits.cpu_seconds, validation_child_limits().cpu_seconds);
    EXPECT_EQ(seen->limits.data_bytes, validation_child_limits().data_bytes);
    EXPECT_EQ(seen->limits.file_bytes, 0U);
    EXPECT_EQ(seen->output_limit, max_stream_bytes(unit_processes().size()));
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
    EXPECT_EQ(processes,
              (std::vector<std::string>{"alarm", "api", "audit", "cmd",
                                        "control", "drv-modbus", "hist", "io",
                                        "tagd"}));
    for (const std::string& process : processes) {
        EXPECT_TRUE(is_process_name(process)) << process;
    }
}

}  // namespace
}  // namespace scada::conf
