#ifndef SCADA_MODBUS_SIM_SERVER_H
#define SCADA_MODBUS_SIM_SERVER_H

// The Modbus TCP simulator's server (driver interface contract 14; decision
// D-243): TCP listeners on the loopback address, each serving the devices
// of its unit ids, and a control socket the test drives. One thread, one
// `poll` loop. It reports on standard output, one line per event, with the
// monotonic time in nanoseconds (CLOCK_MONOTONIC, the clock the driver
// uses), so that a test reads what was asked and answered, in order (item
// 11):
//
//   listening NAME PORT        once a listener is open (port 0 binds any)
//   control PATH               once the control socket is open
//   accepted NAME CLIENT       a connection taken; CLIENT counts from 1
//   refused NAME               a connection closed at once (max_connections)
//   request TIME NAME CLIENT UNIT FUNCTION ADDRESS QUANTITY TID
//   answer TIME NAME CLIENT BYTES
//   closed TIME NAME CLIENT WHY   peer, fault, broken, idle, command, error
//   stopped NAME / reading NAME   a stop of reading begins and ends

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/modbus_sim/command.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace scada::modbus_sim {

struct ServerOptions {
    // The listeners, by name; each binds 127.0.0.1 on `ports[i]` (0: any).
    std::vector<std::string> listeners;
    std::vector<std::uint16_t> ports;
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
