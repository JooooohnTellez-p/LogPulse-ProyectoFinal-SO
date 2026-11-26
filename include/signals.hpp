#ifndef LOGPULSE_SIGNALS_HPP
#define LOGPULSE_SIGNALS_HPP

#include <csignal>

namespace logpulse {

// Async-signal-safe self-pipe signal channel for SIGINT, SIGTERM, and SIGCHLD.
class SignalChannel {
public:
    SignalChannel() = default;
    ~SignalChannel();

    SignalChannel(const SignalChannel&) = delete;
    SignalChannel& operator=(const SignalChannel&) = delete;

    bool install();
    void restore();
    void reset_for_child();

    int read_fd() const noexcept { return fds_[0]; }
    void drain_signals(bool& stop_requested, bool& chld_received);

private:
    int fds_[2] = {-1, -1};
    bool installed_ = false;
    struct sigaction prev_int_ {};
    struct sigaction prev_term_ {};
    struct sigaction prev_chld_ {};
};

}  // namespace logpulse

#endif  // LOGPULSE_SIGNALS_HPP
