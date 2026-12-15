#ifndef SCADA_MODBUS_SIM_SERVER_H
#define SCADA_MODBUS_SIM_SERVER_H

// The Modbus simulator's server (driver interface contract 14; decisions
// D-243, D-288, D-293): listeners on the loopback address, or another
// address a test gives (in a network namespace of its own), in Modbus TCP or
// RTU framing (`rtu_over_tcp`), and pseudo-terminals in RTU framing, each
// serving the devices of its unit ids, and a control socket the test
// drives. One thread, one `poll` loop. It reports on standard output, one
// line per event, with the monotonic time in nanoseconds (CLOCK_MONOTONIC,
// the clock the driver uses), so that a test reads what was asked and
// answered, in order (item 11):
//
//   listening NAME PORT        once a listener is open (port 0 binds any)
//   pty NAME PATH              once a pseudo-terminal is open; PATH is the
//                              end a driver opens
//   control PATH               once the control socket is open
//   accepted NAME CLIENT       a connection taken; CLIENT counts from 1
//   refused NAME               a connection closed at once (max_connections)
//   request TIME NAME CLIENT UNIT FUNCTION ADDRESS QUANTITY TID
//                              TIME: when the read that brought the
//                              request's first byte returned
//   answer TIME NAME CLIENT BYTES
//                              TIME: just before its first byte was
//                              written; the line comes once all are
//   discarded TIME NAME CLIENT BYTES
//                              RTU: bytes that are no frame (a CRC that does
//                              not match), dropped and not answered
//   closed TIME NAME CLIENT WHY   peer, fault, broken, idle, command, error
//   hangup TIME NAME / opened TIME NAME
//                              a pty's other end is closed (the master is
//                              kept open) / is open again
//   stopped NAME / reading NAME   a stop of reading begins and ends
//
// A pty is one connection, its CLIENT given at the start; it is never
// closed, so `refuse`, `accept`, `close`, `idle_close` and
// `max_connections` do not apply to it, and a `close` fault answers
// nothing.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/modbus_sim/command.h"
#include "scada/modbus_sim/frame.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::modbus_sim {

// 127.0.0.1, in host order: where a listener binds unless told.
inline constexpr std::uint32_t LOOPBACK_ADDRESS = 0x7F00'0001U;

struct ServerOptions {
    // The listeners, by name; each binds `addresses[i]` (IPv4, host order;
    // missing: 127.0.0.1) on `ports[i]` (0: any).
    std::vector<std::string> listeners;
    std::vector<std::uint16_t> ports;
    std::vector<std::uint32_t> addresses;
    // Each listener's framing (missing: TCP); RTU is `rtu_over_tcp`.
    std::vector<Framing> framings;
    // The pseudo-terminals, by name, each served in RTU framing.
    std::vector<std::string> ptys;
    // `--pty-owner`: the user each pty's other end is given to, mode 0600,
    // before it is reported, so that a driver run as that user opens it
    // (#106, r-3c); none: the pty stays the simulator's user's.
    std::optional<std::uint32_t> pty_owner;
    // The path of the control socket (a Unix stream socket); empty: none.
    std::string control_path;
};

class Server {
public:
    // Where each report line goes (standard output in the executable). Kept
    // for the server's life.
    using Say = std::function<void(std::string_view)>;

    // Opens the listeners and the control socket and reports each.
    [[nodiscard]] static Result<std::unique_ptr<Server>> create(
        const ServerOptions& options, Say say);

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    Server(Server&&) = delete;
    Server& operator=(Server&&) = delete;
    ~Server();

    // Carries out one command (a map file's line, or the control socket's);
    // an error names why it was not carried out.
    [[nodiscard]] Status apply(const Command& command, std::string& why);

    // Serves until `stop_fd` becomes readable (a signalfd of the stop
    // signals in the executable). Returns an error only when `poll` fails.
    [[nodiscard]] Status run(int stop_fd);

    class State;

    // Only `create` makes a Server (the key is private to it).
    class Key {
        friend class Server;
        Key() = default;
    };
    Server(Key key, std::unique_ptr<State> state);

private:
    std::unique_ptr<State> state_;
};

}  // namespace scada::modbus_sim

#endif  // SCADA_MODBUS_SIM_SERVER_H
