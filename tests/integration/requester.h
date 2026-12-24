#ifndef SCADA_TESTS_INTEGRATION_REQUESTER_H
#define SCADA_TESTS_INTEGRATION_REQUESTER_H

// The requester of the driver's command process tests (decision D-151):
// attached as the process `cmd` of the fixture's tag set (RequesterSetup),
// it writes its own tags (an output's mode tag, a panel input), posts write
// requests to `cmd.test.<S>` and takes their results from
// `result.test.<S>`, as `scada-cmd` or a control task will.

#include "scada/tag/scada_tag.h"

#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

namespace scada::test::driver_it {

class Requester {
public:
    // The expiry a post gives by default, from now.
    static constexpr std::chrono::seconds DEFAULT_LIFETIME{10};
    // How long `result` waits by default.
    static constexpr std::chrono::seconds DEFAULT_WAIT{10};

    // Not attached: use `attach`.
    Requester() = default;

    // Attaches as `cmd` to the database at `base`, and opens each source's
    // request and result queues of the driver whose short name (CS 12.3)
    // is `driver`. Nothing when anything is refused.
    static std::unique_ptr<Requester> attach(
        const std::string& base, const std::vector<std::string>& sources,
        const std::string& driver = "test") {
        auto made = std::make_unique<Requester>();
        const scada_attach_opts options{.base_dir = base.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        if (scada_tag_attach_opts("cmd", &options, &made->ctx_) != SCADA_OK) {
            return nullptr;
        }
        for (const std::string& source : sources) {
            scada_queue* requests = nullptr;
            scada_queue* results = nullptr;
            std::string suffix = driver;
            suffix += '.';
            suffix += source;
            const std::string request_name = "cmd." + suffix;
            const std::string result_name = "result." + suffix;
            if (scada_queue_open(made->ctx_, request_name.c_str(), &requests) !=
                SCADA_OK) {
                return nullptr;
            }
            made->requests_.push_back(requests);
            if (scada_queue_open(made->ctx_, result_name.c_str(), &results) !=
                SCADA_OK) {
                return nullptr;
            }
            made->results_.push_back(results);
        }
        return made;
    }

    ~Requester() {
        for (scada_queue* queue : requests_) {
            scada_queue_close(queue);
        }
        for (scada_queue* queue : results_) {
            scada_queue_close(queue);
        }
        if (ctx_ != nullptr) {
            scada_tag_detach(ctx_);
        }
    }
    Requester(const Requester&) = delete;
    Requester& operator=(const Requester&) = delete;
    Requester(Requester&&) = delete;
    Requester& operator=(Requester&&) = delete;

    // The handle of `name` in this generation, as a request names it.
    [[nodiscard]] std::uint32_t handle(const std::string& name) const {
        std::uint32_t found = SCADA_INVALID_HANDLE;
        (void)scada_tag_resolve(ctx_, name.c_str(), &found);
        return found;
    }

    // Writes the INT64 or BOOL tag `name` of `cmd` GOOD, and notifies.
    bool write_int(const std::string& name, std::int64_t value) {
        return write(name, SCADA_TYPE_INT64,
                     std::bit_cast<std::uint64_t>(value));
    }
    // With another `quality`: a value its owner does not vouch for.
    bool write_bool(const std::string& name, bool value,
                    std::uint8_t quality = SCADA_QUALITY_GOOD) {
        return write(name, SCADA_TYPE_BOOL, value ? 1U : 0U, quality);
    }

    // Posts `request` to the queue of source `source` with an expiry
    // `lifetime` from now; the library's code. Notifies after a post.
    int post(std::size_t source, scada_write_request request,
             std::chrono::milliseconds lifetime = DEFAULT_LIFETIME) {
        request.expiry_mono_ns = now_ns() + (lifetime.count() * MS_NS);
        const int code =
            scada_queue_post(requests_.at(source), &request, sizeof(request));
        (void)scada_tag_heartbeat(ctx_);
        (void)scada_tag_notify(ctx_);
        return code;
    }
    // Posts every request of `requests` and then notifies once, so that
    // the driver sees them in one wake (D-151, check 10).
    int post_all(std::size_t source,
                 std::vector<scada_write_request> requests) {
        for (scada_write_request& request : requests) {
            request.expiry_mono_ns = now_ns() + (TEN_S_MS * MS_NS);
            const int code = scada_queue_post(requests_.at(source), &request,
                                              sizeof(request));
            if (code != SCADA_OK) {
                return code;
            }
        }
        (void)scada_tag_heartbeat(ctx_);
        return scada_tag_notify(ctx_);
    }

    // Marks the requester alive, so that the library does not judge it
    // down while a test waits for something else (TD 9.3).
    void heartbeat() { (void)scada_tag_heartbeat(ctx_); }

    // The next result of source `source`, waiting up to `limit`;
    // acknowledged. Nothing when none came.
    std::optional<scada_write_result> result(
        std::size_t source, std::chrono::milliseconds limit = DEFAULT_WAIT) {
        scada_write_result got{};
        const auto until = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < until) {
            (void)scada_tag_heartbeat(ctx_);
            const int code = scada_queue_next(results_.at(source), &got,
                                              sizeof(got), WAIT_SLICE_MS);
            if (code == SCADA_OK) {
                (void)scada_queue_ack(results_.at(source));
                return got;
            }
        }
        return std::nullopt;
    }

private:
    static constexpr std::int64_t MS_NS = 1'000'000;
    static constexpr std::int64_t TEN_S_MS = 10'000;
    static constexpr int WAIT_SLICE_MS = 20;

    static constexpr std::int64_t S_NS = 1'000'000'000;

    static std::int64_t now_ns() {
        timespec now{};
        (void)::clock_gettime(CLOCK_MONOTONIC, &now);
        return (static_cast<std::int64_t>(now.tv_sec) * S_NS) + now.tv_nsec;
    }

    bool write(const std::string& name, std::uint8_t type, std::uint64_t bits,
               std::uint8_t quality = SCADA_QUALITY_GOOD) {
        scada_value written{};
        written.type = type;
        written.value = bits;
        written.quality = quality;
        const std::uint32_t tag = handle(name);
        return tag != SCADA_INVALID_HANDLE &&
               scada_tag_write(ctx_, tag, &written) == SCADA_OK &&
               scada_tag_notify(ctx_) == SCADA_OK;
    }

    scada_ctx* ctx_ = nullptr;
    std::vector<scada_queue*> requests_;
    std::vector<scada_queue*> results_;
};

}  // namespace scada::test::driver_it

#endif  // SCADA_TESTS_INTEGRATION_REQUESTER_H
