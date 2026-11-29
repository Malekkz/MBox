// Fuzz target for the parser of the tag-set file, which is input from
// outside the process. A document that parses is also validated, hashed and
// built into a header image, so that the builder sees every tag set the
// parser can produce. A valid one goes round the writer (D-164): parsed,
// written, parsed again, it has the same hash, and the writer writes the
// same text again.

#include "scada/common/status.h"
#include "scada/tag/header_builder.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> input(data, size);
    // libFuzzer hands over bytes; the parser takes the same bytes as text.
    std::string text;
    text.reserve(input.size());
    for (const std::uint8_t byte : input) {
        text.push_back(static_cast<char>(byte));
    }
    std::string detail;
    const auto tag_set = scada::tag::parse_tag_set_json(text, detail);
    if (!tag_set.ok()) {
        // Rejecting input is correct behaviour.
        return 0;
    }
    // The result is not needed: an invalid tag set is rejected here.
    static_cast<void>(scada::tag::build_header(tag_set.value(), {}, detail));
    const auto hash = scada::tag::config_hash(tag_set.value(), detail);
    if (!hash.ok()) {
        return 0;  // not a valid tag set: the writer refuses it too
    }
    const auto text_out =
        scada::tag::write_tag_set_json(tag_set.value(), detail);
    if (!text_out.ok()) {
        // Every field written can be longer than the input that left them
        // to their defaults: only the size may refuse a valid tag set.
        if (text_out.status().code() == scada::StatusCode::OUT_OF_RANGE) {
            return 0;
        }
        std::abort();
    }
    const auto again = scada::tag::parse_tag_set_json(text_out.value(), detail);
    if (!again.ok()) {
        std::abort();
    }
    const auto hash_again = scada::tag::config_hash(again.value(), detail);
    if (!hash_again.ok() || hash_again.value() != hash.value()) {
        std::abort();
    }
    const auto text_again =
        scada::tag::write_tag_set_json(again.value(), detail);
    if (!text_again.ok() || text_again.value() != text_out.value()) {
        std::abort();
    }
    return 0;
}
