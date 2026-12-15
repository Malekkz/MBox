#ifndef SCADA_DRIVER_TRANSPORT_H
#define SCADA_DRIVER_TRANSPORT_H

// What the channel engine needs of a connection and of time (driver
// interface contract 7.1 to 7.3). The real TCP and serial transports
// (connections.h) keep the rules stated here; the conformance tests drive a
// simulated one on an injected clock, so every deadline is exact and
// nothing sleeps.

#include "scada/common/realtime.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace scada::driver {

// The result of one transport call.
enum class IoStatus : std::uint8_t {
    OK = 1,
    TIMEOUT,  // the deadline passed first; nothing readable, nothing sent
    CLOSED,   // the peer closed the connection, or the port went away
    REFUSED,  // connect: the peer refused (a diagnostic of its own, 7.3)
    FAILED,   // connect or send: failed with nothing sent
    PARTIAL,  // send: the frame was not taken whole (7.2, 7.3)
    // connect or receive: the wake descriptor became readable first; the
    // wait was given up, nothing more was read (a stop abandons a read in
    // flight, DI 10, R-14). A connect given up leaves the transport closed.
    ABANDONED,
};

// The RS-485 settings of a serial port as read at its open with
// TIOCGRS485, which the driver only reads and logs, never sets (DI 7.2,
// 11.3; 0.27, the owner's ruling on #106 Q15).
struct Rs485 {
    enum class State : std::uint8_t {
        NOT_READ = 0,   // not a serial port, or not opened yet
        OFF,            // read: RS-485 mode off
        ON,             // read: RS-485 mode on, with the fields below
        NOT_SUPPORTED,  // the port refused the request: ENOTTY or EINVAL
        UNREADABLE,     // the request failed with another `error`
    };
    State state = State::NOT_READ;
    bool rts_on_send = false;           // ON: RTS's logical level while sending
    bool rts_after_send = false;        // ON: RTS's logical level after sending
    std::uint32_t delay_before_ms = 0;  // ON: RTS before a send, in ms
    std::uint32_t delay_after_ms = 0;   // ON: RTS after a send, in ms
    int error = 0;  // NOT_SUPPORTED, UNREADABLE: the request's errno

    friend bool operator==(const Rs485&, const Rs485&) = default;
};

// One connection of a channel: a TCP socket or a serial port, opened
// non-blocking (7.2). Written by the channel's worker only. None of these
// calls is real-time: each may block up to its deadline and makes system
// calls (DI 2.5); the engine calls them outside every SCADA_RT function.
//
// Waiting: the engine does not wait while idle. The worker's loop
// (driver.h) waits, in one `poll`, on the time `ChannelEngine::step` returned,
// on the order eventfd of the command thread (slices 6 and 7) and, for a stream
// only, on `poll_fd()` for POLLRDHUP alone; then it calls `step` again.
// Never POLLIN: bytes that arrive on an idle connection are read by nobody
// until the next exchange, so POLLIN would wake the loop at once in every
// round. A serial port is not waited on: `step` discards what arrived
// before its next send (7.2). `closed_by_peer` is how the engine learns of
// an idle close (7.3 "Idle close"; review G4).
class Transport {
public:
    Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    Transport(Transport&&) = delete;
    Transport& operator=(Transport&&) = delete;
    virtual ~Transport() = default;

    // The descriptor whose readability ends every wait of `connect` and
    // `receive` with ABANDONED: the worker's stop eventfd (DI 10). -1, the
    // default, for none. It is borrowed and must stay open while set.
    void set_wake(int descriptor) noexcept { wake_ = descriptor; }
    [[nodiscard]] int wake() const noexcept { return wake_; }

    // Opens the connection, giving up at `deadline_ns` (the channel's
    // `connect_timeout`): OK, TIMEOUT, REFUSED, FAILED or ABANDONED. A
    // connect that does not return OK leaves the transport closed.
    virtual IoStatus connect(std::int64_t deadline_ns) noexcept = 0;

    // Closes the connection. `abortive`: unsent and unacknowledged bytes
    // are discarded (`SO_LINGER` 0, 7.3); on a serial port, the bytes not
    // yet sent or read are discarded first (`tcflush`, both queues).
    virtual void close(bool abortive) noexcept = 0;

    // The descriptor the worker's idle wait polls for POLLRDHUP on a stream
    // (see above); -1 while closed. Not real-time.
    [[nodiscard]] virtual int poll_fd() const noexcept = 0;

    // True when the peer has closed the connection or the port went away,
    // learnt without blocking and without reading: a `poll` of `poll_fd()`
    // with time-out 0 for POLLRDHUP, POLLHUP or POLLERR, so that no byte of
    // a later answer is consumed. The engine asks before every send and at
    // every idle boundary, since a send is accepted after the peer's FIN.
    [[nodiscard]] virtual bool closed_by_peer() noexcept = 0;

    // Sends one whole frame: OK, CLOSED, FAILED (nothing sent) or PARTIAL
    // (some bytes left: on `tcp` and `rtu_over_tcp` the engine closes the
    // connection, on a serial line it treats the request as timed out).
    virtual IoStatus send(std::span<const std::byte> frame) noexcept = 0;

    // Waits until some bytes are readable or `deadline_ns` passed, then
    // reads once without blocking: at most `into.size()` bytes into `into`,
    // setting `received`. OK with `received` > 0; TIMEOUT only when nothing
    // is readable after the wait (a worker stalled past its deadline still
    // reads what arrived); CLOSED; ABANDONED when the wake descriptor is
    // readable, before anything is read. An empty `into` is FAILED, a
    // caller's fault: the engine never passes one (S5).
    virtual IoStatus receive(std::span<std::byte> into,
                             std::int64_t deadline_ns,
                             std::size_t& received) noexcept = 0;

    // From a write's first byte to its answer or deadline (D-181; the
    // committee on 6b, MUST 6): `abortive` makes a close of the connection in
    // that span abortive whatever its kind, a process that ends included
    // (`SO_LINGER` 0 on a stream); `false` restores the orderly close. A
    // serial port has nothing to do. Never fails: a stream on which it
    // cannot be set is closed abortively by the engine anyway (7.3).
    virtual void abort_on_close(bool abortive) noexcept { (void)abortive; }

    // Drops every byte received and not yet read (7.2), and returns true
    // when there was any: the line was not quiet, so the engine keeps
    // another quiet time before it sends (review G3). Bytes that arrive
    // later are not affected.
    virtual bool discard_input() noexcept = 0;

    // True when the last connect failed for want of permission to open
    // the endpoint (a serial port's EACCES or EPERM); a stream never does.
    [[nodiscard]] virtual bool denied() const noexcept { return false; }

    // A serial port's RS-485 settings as its last successful connect read
    // them; NOT_READ for a stream.
    [[nodiscard]] virtual Rs485 rs485() const noexcept { return {}; }

    // The path of a serial port, for its records; empty for a stream.
    [[nodiscard]] virtual std::string_view port() const noexcept { return {}; }

private:
    int wake_ = -1;
};

// The two clocks of the worker: CLOCK_MONOTONIC for deadlines and
// staleness, CLOCK_REALTIME for the receive time of samples (5.1).
class Clock {
public:
    Clock() = default;
    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;
    Clock(Clock&&) = delete;
    Clock& operator=(Clock&&) = delete;
    virtual ~Clock() = default;

    SCADA_RT [[nodiscard]] virtual std::int64_t monotonic_ns()
        const noexcept = 0;
    SCADA_RT [[nodiscard]] virtual std::int64_t realtime_ns()
        const noexcept = 0;
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_TRANSPORT_H
