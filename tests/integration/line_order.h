// Whether the records of scada-trace-lines show a program that gives up and
// takes GPIO lines in the right order (#107 slice 107-g3d-2, D-411; driver
// interface contract 13.4 and 13.5). One checker for the product's programs
// and for the control program that does it wrongly on purpose, so that what
// passes the one is known to fail the other.

#ifndef SCADA_TESTS_INTEGRATION_LINE_ORDER_H
#define SCADA_TESTS_INTEGRATION_LINE_ORDER_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace scada::test {

// What is checked of one line.
struct LineRule {
    unsigned offset = 0;
    // The value to be written last before the line is given up; nothing for a
    // line to be left at the level it has (`on_shutdown: hold`).
    std::optional<bool> safe;
};

// The rule of a line whose output goes to `on` before it is given up, as the
// process tests' trees have it (`safe_state: on, on_shutdown: safe`). The
// control program is judged by the same.
[[nodiscard]] inline LineRule safe_when_on(unsigned offset) {
    return LineRule{.offset = offset, .safe = true};
}

// How the program of the records ended.
enum class ProgramEnd : std::uint8_t {
    BY_ITSELF,
    // By SIGKILL: it gave up nothing itself, and the kernel may end it with
    // no stop for the tracer. A missing `exit` is expected then, and one that
    // is there says nothing of the program's order.
    KILLED,
};

// What `records`, one record of scada-trace-lines each, show done to the
// rule's line against the order, in their order; empty if nothing:
// - it is given up (`close`, `exit`) only after its safe value was written,
//   and at that level; under `hold`, at the level it last had;
// - it is requested only once it is given up: by this program, or by any
//   holder, for a request the kernel refused (`busy`);
// - requested as it is, it is made an output by one configuration that names
//   its level, before its first write and never again; requested as an output,
//   by none;
// - it is given up before the program ends.
[[nodiscard]] std::vector<std::string> order_violations(
    const std::vector<std::string>& records, const LineRule& rule,
    ProgramEnd end = ProgramEnd::BY_ITSELF);

// The lines of `out`, as scada-trace-lines prints its records.
[[nodiscard]] std::vector<std::string> records_of(const std::string& out);

}  // namespace scada::test

#endif  // SCADA_TESTS_INTEGRATION_LINE_ORDER_H
