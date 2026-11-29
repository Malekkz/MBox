// The file of a built tag set (configuration schemas contract 13.2;
// decision D-164).

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <string>

namespace scada::conf {

Result<std::string> tag_set_file(const BuiltTagSet& built,
                                 std::string& detail) {
    if (!built.config_hash) {
        detail =
            "the tag set was built offline: its uids are placeholders and it "
            "has no config_hash";
        return Status(StatusCode::FAILED_PRECONDITION,
                      "an offline tag set is not written");
    }
    return scada::tag::write_tag_set_json(built.tag_set, detail);
}

}  // namespace scada::conf
