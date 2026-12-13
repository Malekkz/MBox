#ifndef SCADA_TESTS_INTEGRATION_DRV_MODBUS_WRITES_H
#define SCADA_TESTS_INTEGRATION_DRV_MODBUS_WRITES_H

// What the Modbus process tests of writes check (#105, slices f-2 and f-3):
// the write requests in the simulator's lines, and the results of orders.

#include "drv_modbus_fixture.h"
#include "scada/tag/scada_tag.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>

namespace scada::test::driver_it {

// The Modbus write functions: write single coil, single register, multiple
// coils, multiple registers.
inline constexpr std::array<int, 4> WRITE_FUNCTIONS{5, 6, 15, 16};

// Requests of a Modbus write function the simulator read.
inline std::size_t write_requests(const std::string& out) {
    std::size_t count = 0;
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string kind;
        std::string time;
        std::string name;
        std::string client;
        std::string unit;
        int function = 0;
        if (words >> kind >> time >> name >> client >> unit >> function &&
            kind == "request" &&
            std::ranges::find(WRITE_FUNCTIONS, function) !=
                WRITE_FUNCTIONS.end()) {
            ++count;
        }
    }
    return count;
}

// `result` is OK; `request_id` takes the id of the request it answers.
inline ::testing::AssertionResult answered_ok(
    const std::optional<scada_write_result>& result,
    std::uint64_t& request_id) {
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != SCADA_RESULT_OK) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    request_id = result->request_id;
    return ::testing::AssertionSuccess();
}

// One write request in the simulator's lines `out`, and the simulator's
// count of writes of the register, `counted`, is 1.
inline ::testing::AssertionResult wrote_once(const std::string& out,
                                             const std::string& counted) {
    if (write_requests(out) != 1U || counted != "writes 1") {
        return ::testing::AssertionFailure()
               << write_requests(out) << " write requests, " << counted << "\n"
               << out;
    }
    return ::testing::AssertionSuccess();
}

// `result` is TIMEOUT NO_RESPONSE (DI 8.8: 40 in the upper half) with
// `raw`, the device's exception code if it answered one, in the lower.
inline ::testing::AssertionResult no_response(
    const std::optional<scada_write_result>& result, std::int32_t raw = 0) {
    constexpr std::int32_t NO_RESPONSE = 40 << 16;
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != SCADA_RESULT_TIMEOUT ||
        result->protocol_error != (NO_RESPONSE | raw)) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

// The result is REJECTED NOT_SUPPORTED: check 3 refused it.
inline ::testing::AssertionResult rejected_not_supported(
    const std::optional<scada_write_result>& result) {
    if (!result.has_value()) {
        return ::testing::AssertionFailure() << "no result";
    }
    if (result->status != SCADA_RESULT_REJECTED ||
        result->protocol_error != NOT_SUPPORTED) {
        return ::testing::AssertionFailure()
               << "status " << int{result->status} << ", protocol_error "
               << result->protocol_error;
    }
    return ::testing::AssertionSuccess();
}

// No write request in the simulator's lines `out`, and the simulator's
// count of writes of the register, `counted`, is 0.
inline ::testing::AssertionResult wrote_nothing(const std::string& out,
                                                const std::string& counted) {
    if (write_requests(out) != 0 || counted != "writes 0") {
        return ::testing::AssertionFailure()
               << write_requests(out) << " write requests, " << counted << "\n"
               << out;
    }
    return ::testing::AssertionSuccess();
}

}  // namespace scada::test::driver_it

#endif  // SCADA_TESTS_INTEGRATION_DRV_MODBUS_WRITES_H
