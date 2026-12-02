// Fuzz target of root's readers of the validation child (configuration
// schemas 13.1; decision D-205), both outside input: the stream receiver
// and the reader of tag-set-names.json. Bit 0 of the first byte picks the
// reader; for the receiver, the second byte sets the chunk size, so that
// every cut of a header or a part is reached. A names file the reader takes
// is written again and read back equal; the receiver never writes a file
// outside its directory, and refuses a stream or takes it whole.

#include "scada/common/panic.h"
#include "scada/common/result.h"
#include "scada/common/static_string.h"
#include "scada/conf/tag_set_names.h"
#include "scada/conf/validation_stream.h"

#include <fcntl.h>
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): mkdtemp is POSIX, declared here
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

// Ends the run with `message` if `holds` is false.
void require(bool holds, scada::StaticString message) {
    if (!holds) {
        scada::panic(message);
    }
}

void names(std::string_view text) {
    std::string detail;
    const scada::Result<scada::conf::TagSetNames> parsed =
        scada::conf::parse_tag_set_names(text, detail);
    if (!parsed.ok()) {
        return;
    }
    const scada::Result<std::string> written =
        scada::conf::write_tag_set_names(parsed.value());
    require(written.ok(), "a property of the readers failed");
    const scada::Result<scada::conf::TagSetNames> again =
        scada::conf::parse_tag_set_names(written.value(), detail);
    require(again.ok(), "a property of the readers failed");
    require(again.value().config_hash == parsed.value().config_hash,
            "a property of the readers failed");
    require(again.value().names.size() == parsed.value().names.size(),
            "a property of the readers failed");
    for (const auto& [name, entry] : parsed.value().names) {
        const auto found = again.value().names.find(name);
        require(found != again.value().names.end(),
                "a property of the readers failed");
        require(found->second.kind == entry.kind &&
                    found->second.of == entry.of &&
                    found->second.protocol == entry.protocol,
                "a property of the readers failed");
    }
}

// One directory for the whole run, emptied after each input and removed
// at the end of the run, so that no run leaves anything behind.
class RunDirectory {
public:
    RunDirectory() {
        std::string pattern =
            (fs::temp_directory_path() / "scada-stream-fuzz-XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr,
                "no temporary directory for the fuzz run");
        path_ = pattern;
    }
    RunDirectory(const RunDirectory&) = delete;
    RunDirectory& operator=(const RunDirectory&) = delete;
    RunDirectory(RunDirectory&&) = delete;
    RunDirectory& operator=(RunDirectory&&) = delete;
    ~RunDirectory() {
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }
    [[nodiscard]] const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

const fs::path& directory() {
    static const RunDirectory MADE;
    return MADE.path();
}

void stream(std::string_view text, std::size_t chunk) {
    const fs::path& out = directory() / "1.tmp";
    fs::remove_all(out);
    fs::create_directory(out);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const int dir = ::open(out.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    require(dir >= 0, "a property of the readers failed");
    const std::vector<std::string> processes{"drv-modbus", "io"};
    {
        scada::conf::StreamReceiver receiver(dir, processes);
        bool taken = true;
        while (!text.empty() && taken) {
            const std::string_view next = text.substr(0, chunk);
            text.remove_prefix(next.size());
            taken = receiver.take(next);
        }
        require(receiver.failure().ok(), "a property of the readers failed");
        require(!receiver.complete() || receiver.refusal().empty(),
                "a property of the readers failed");
        for (const std::string& process : receiver.received().expanded) {
            require(process == "drv-modbus" || process == "io",
                    "a property of the readers failed");
        }
    }
    ::close(dir);
    // Nothing but the files of the stream.
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(out)) {
        const std::string name =
            fs::relative(entry.path(), out).generic_string();
        require(name == "tag-set.json" || name == "tag-set-names.json" ||
                    name == "expanded" || name == "expanded/io.json" ||
                    name == "expanded/drv-modbus.json",
                "a property of the readers failed");
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> bytes(data, size);
    if (bytes.size() < 2) {
        return 0;
    }
    std::string text;
    text.reserve(bytes.size() - 2);
    for (const std::uint8_t byte : bytes.subspan(2)) {
        text.push_back(static_cast<char>(byte));
    }
    if ((bytes[0] & 1U) != 0) {
        names(text);
    } else {
        stream(text, std::size_t{bytes[1]} + 1);
    }
    return 0;
}
