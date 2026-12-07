// The corpus's pinned Modbus files (`libs/scada-conf/tests/corpus/*/
// expanded-files/drv-modbus.json`) through the framework's compile step with
// the Modbus protocol: what validation accepted, the driver accepts (D-185,
// D-242). The files with outputs (s5-valid-contract-examples,
// s5-valid-fail-safe-defaults, s5-valid-process-settings) join the list
// with slice 105b-2, which compiles the write lists of CS A.5: until then
// the framework's compile refuses an output without them.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/drv_modbus/protocol.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <system_error>

namespace scada::drv_modbus {
namespace {

std::string corpus_file(const std::string& name) {
    const std::filesystem::path path(std::string(SCADA_CONF_CORPUS_DIR) + "/" +
                                     name + "/expanded-files/drv-modbus.json");
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    return input.gcount() == static_cast<std::streamsize>(text.size())
               ? text
               : std::string();
}

std::string all_errors(conf::Diagnostics& errors) {
    conf::Report report;
    errors.move_into(report);
    std::ostringstream out;
    for (const conf::Diagnostic& error : report.errors) {
        out << conf::format(error) << "\n";
    }
    return out.str();
}

TEST(Corpus, EveryPinnedModbusFileCompiles) {
    for (const char* name :
         {"s3-valid-power-meter", "s5-valid-enums-from-file"}) {
        Result<conf::ExpandedConfig> file =
            conf::load_expanded_config(corpus_file(name), "drv-modbus");
        ASSERT_TRUE(file.ok()) << name << ": " << file.status().message();
        const ModbusProtocol protocol;
        driver::CompiledConfig compiled;
        conf::Diagnostics errors;
        const Status status =
            driver::compile_config(driver::CompileSource{.file = &file.value()},
                                   protocol, compiled, errors);
        EXPECT_TRUE(status.ok()) << name << ": " << status.message() << "\n"
                                 << all_errors(errors);
        EXPECT_FALSE(compiled.channels.empty()) << name;
    }
}

}  // namespace
}  // namespace scada::drv_modbus
