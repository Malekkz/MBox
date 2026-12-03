#ifndef SCADA_CONFCTL_TESTS_CONFCTL_FIXTURE_H
#define SCADA_CONFCTL_TESTS_CONFCTL_FIXTURE_H

// Shared by the tests of the config commands: a store and an operator's tree
// in a temporary directory, and a context that names them, as root by its
// credentials (C-1 is tested on its own), owned by the test's own user.

#include "scada/common/result.h"
#include "scada/conf/tree.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/writer.h"
#include "scada/confctl/context.h"
#include "scada/confctl/prompt.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl::test_support {

namespace fs = std::filesystem;

inline constexpr std::int64_t NOW_MS = 1'764'633'600'000;

// The files of a tree below `root`, by path, with their bytes.
inline std::map<std::string, std::string> tree_at(const fs::path& root) {
    std::map<std::string, std::string> files;
    if (!fs::exists(root)) {
        return files;
    }
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            // One sized read: the release build refuses
            // std::istreambuf_iterator under -Werror=null-dereference.
            std::string text(static_cast<std::size_t>(entry.file_size()), '\0');
            std::ifstream file(entry.path(), std::ios::binary);
            file.read(text.data(), static_cast<std::streamsize>(text.size()));
            files.emplace(fs::relative(entry.path(), root).string(),
                          std::move(text));
        }
    }
    return files;
}

// Reports a test sets for the observer; by default a tag set of `tagd`
// alone, no generation and nothing reported.
class FakeReports final : public confcommit::ReportSource {
public:
    Result<std::vector<std::string>> processes(
        const confstore::Store& store,
        confstore::VersionNumber version) override {
        if (!processes_status_.ok()) {
            return processes_status_;
        }
        if (refuse_next_) {
            // scada-tagd first shows another configuration, then refuses
            // this one: a refusal that appears during the observation.
            refuse_next_ = false;
            const Result<confstore::Version> opened =
                store.open_version(version);
            refusing_ =
                opened.ok()
                    ? confcommit::config_id_tag(opened.value().meta.config_id)
                    : std::nullopt;
            refusal_reads_ = 0;
        }
        return processes_;
    }
    // The next apply observed is refused by scada-tagd (state 2 for its
    // `config_id`), as a refused G2 is.
    void refuse_next_apply() { refuse_next_ = true; }
    // From now on the processes of a version cannot be had: the observer
    // fails.
    void fail_processes(Status status) { processes_status_ = status; }
    std::optional<std::string> generation_hash() override {
        return generation_;
    }
    void set_generation(std::optional<std::string> hash) {
        generation_ = std::move(hash);
    }
    confcommit::ProcessReading read(const std::string& process) override {
        if (process == "tagd" && refusing_.has_value()) {
            const std::uint64_t tag = refusing_.value_or(0);
            return refusal_reads_++ == 0
                       ? confcommit::ProcessReading{tag + 1,
                                                    confcommit::STATE_APPLIED}
                       : confcommit::ProcessReading{tag,
                                                    confcommit::STATE_REFUSED};
        }
        const auto found = readings_.find(process);
        return found == readings_.end() ? confcommit::ProcessReading{}
                                        : found->second;
    }
    void report(const std::string& process, std::uint64_t config_tag,
                std::int64_t state) {
        readings_[process] = {config_tag, state};
    }

private:
    std::vector<std::string> processes_{"tagd"};
    Status processes_status_;
    std::optional<std::string> generation_;
    std::map<std::string, confcommit::ProcessReading> readings_;
    bool refuse_next_ = false;
    std::optional<std::uint64_t> refusing_;
    std::size_t refusal_reads_ = 0;
};

// The operator, scripted: a terminal or not, the answers in order (none
// once they run out: end of input), and an action run at each question,
// before its answer, for what happens while a question is open.
class FakePrompter final : public Prompter {
public:
    bool interactive() override { return interactive_; }
    std::optional<std::string> ask(std::string_view question,
                                   std::chrono::milliseconds limit) override {
        questions_.emplace_back(question);
        limits_.push_back(limit);
        if (on_ask_) {
            on_ask_();
        }
        if (answers_.empty()) {
            return std::nullopt;
        }
        std::optional<std::string> answer = std::move(answers_.front());
        answers_.erase(answers_.begin());
        return answer;
    }

    void set_interactive(bool interactive) { interactive_ = interactive; }
    void answer(std::optional<std::string> text) {
        answers_.push_back(std::move(text));
    }
    void on_ask(std::function<void()> action) { on_ask_ = std::move(action); }
    [[nodiscard]] const std::vector<std::string>& questions() const {
        return questions_;
    }
    [[nodiscard]] const std::vector<std::chrono::milliseconds>& limits() const {
        return limits_;
    }

private:
    bool interactive_ = false;
    std::vector<std::optional<std::string>> answers_;
    std::function<void()> on_ask_;
    std::vector<std::string> questions_;
    std::vector<std::chrono::milliseconds> limits_;
};

// Time that passes only when the observer waits.
class FakeObserverClock final : public confcommit::ObserverClock {
public:
    std::int64_t now_ms() override { return NOW_MS + steady_; }
    std::int64_t steady_ms() override { return steady_; }
    void wait(std::chrono::milliseconds duration) override {
        steady_ += duration.count();
        if (on_wait_) {
            on_wait_();
        }
    }
    // Runs `action` at each wait.
    void on_wait(std::function<void()> action) { on_wait_ = std::move(action); }

private:
    std::int64_t steady_ = 0;
    std::function<void()> on_wait_;
};

class ConfctlFixture : public ::testing::Test {
protected:
    void SetUp() override {
        if (!temp_.has_value()) {
            FAIL() << "no temporary directory";
        }
        base_ = temp_.value().path();
        fs::create_directory(store());
        fs::create_directory(source());
        context_.credentials =
            Credentials{.real_uid = 0, .effective_uid = 0, .secure = false};
        context_.store_root = store();
        context_.validation_executable = base_ / "nowhere";
        context_.driver_dir = base_ / "no-drivers";
        context_.host_lock = (base_ / "host.lock").string();
        context_.store_lock_wait = std::chrono::milliseconds(0);
        context_.host_lock_wait = std::chrono::milliseconds(0);
        context_.owner =
            confcommit::StoreOwner{.uid = ::geteuid(), .gid = ::getegid()};
        context_.staging_group = ::getegid();
        context_.temporary_parent = base_;
        context_.allow_test_build = true;
        context_.now_ms = [] { return NOW_MS; };
        context_.reports = &reports_;
        context_.observer_clock = &observer_clock_;
        context_.refused.path = (base_ / "refused.json").string();
        context_.refused.tagd_uid = ::geteuid();
        context_.prompter = &prompter_;
        context_.author_name = "root";
    }

    [[nodiscard]] FakeReports& reports() { return reports_; }
    [[nodiscard]] FakePrompter& prompter() { return prompter_; }
    [[nodiscard]] FakeObserverClock& observer_clock() {
        return observer_clock_;
    }

    [[nodiscard]] fs::path store() const { return base_ / "store"; }
    [[nodiscard]] fs::path source() const { return base_ / "tree"; }
    [[nodiscard]] fs::path staging() const { return store() / "staging"; }
    [[nodiscard]] Context& context() { return context_; }

    // Writes `files` as the operator's tree, replacing what was there.
    void write_source(const std::map<std::string, std::string>& files) {
        fs::remove_all(source());
        fs::create_directory(source());
        for (const auto& [path, text] : files) {
            const fs::path full = source() / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << text;
        }
    }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-confctl-");
    fs::path base_;
    FakeReports reports_;
    FakeObserverClock observer_clock_;
    FakePrompter prompter_;
    Context context_;
};

// A small tree that passes stage 1.
inline std::map<std::string, std::string> tree_a() {
    return {{"system.yaml", "unit: { id: site-0042, name: A }\n"},
            {"areas.yaml", "areas:\n  ps1: { description: Station }\n"},
            {"drivers/modbus/line1.yaml", "channel: a\n"}};
}

inline std::map<std::string, std::string> tree_b() {
    return {{"system.yaml", "unit: { id: site-0042, name: B }\n"},
            {"tags/site.yaml", "tags: []\n"}};
}

}  // namespace scada::confctl::test_support

#endif  // SCADA_CONFCTL_TESTS_CONFCTL_FIXTURE_H
