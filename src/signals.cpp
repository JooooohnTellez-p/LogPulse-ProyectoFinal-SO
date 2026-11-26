#include "signals.hpp"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

namespace logpulse {

namespace {

volatile std::sig_atomic_t g_signal_write_fd = -1;

void signal_trampoline(int sig) {
    const int fd = g_signal_write_fd;
    if (fd < 0) {
        return;
    }
    const int saved_errno = errno;
    char code = 0;
    if (sig == SIGINT) {
        code = 'I';
    } else if (sig == SIGTERM) {
        code = 'T';
    } else if (sig == SIGCHLD) {
        code = 'C';
    }
    if (code != 0) {
        ssize_t ignored = ::write(fd, &code, 1);
        (void)ignored;
    }
    errno = saved_errno;
}

}  // namespace

SignalChannel::~SignalChannel() {
    restore();
}

bool SignalChannel::install() {
    restore();

    if (::pipe2(fds_, O_NONBLOCK | O_CLOEXEC) != 0) {
        std::perror("pipe2(SignalChannel)");
        fds_[0] = -1;
        fds_[1] = -1;
        return false;
    }

    g_signal_write_fd = fds_[1];

    struct sigaction sa {};
    sa.sa_handler = signal_trampoline;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    if (::sigaction(SIGINT, &sa, &prev_int_) != 0 ||
        ::sigaction(SIGTERM, &sa, &prev_term_) != 0 ||
        ::sigaction(SIGCHLD, &sa, &prev_chld_) != 0) {
        std::perror("sigaction");
        installed_ = true;
        restore();
        return false;
    }

    installed_ = true;
    return true;
}

void SignalChannel::restore() {
    if (installed_) {
        g_signal_write_fd = -1;
        ::sigaction(SIGINT, &prev_int_, nullptr);
        ::sigaction(SIGTERM, &prev_term_, nullptr);
        ::sigaction(SIGCHLD, &prev_chld_, nullptr);
        installed_ = false;
    }
    if (fds_[0] >= 0) {
        ::close(fds_[0]);
        fds_[0] = -1;
    }
    if (fds_[1] >= 0) {
        ::close(fds_[1]);
        fds_[1] = -1;
    }
}

void SignalChannel::reset_for_child() {
    g_signal_write_fd = -1;
    if (installed_) {
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        ::sigaction(SIGINT, &dfl, nullptr);
        ::sigaction(SIGTERM, &dfl, nullptr);
        ::sigaction(SIGCHLD, &dfl, nullptr);
        installed_ = false;
    }
    if (fds_[0] >= 0) {
        ::close(fds_[0]);
        fds_[0] = -1;
    }
    if (fds_[1] >= 0) {
        ::close(fds_[1]);
        fds_[1] = -1;
    }
}

void SignalChannel::drain_signals(bool& stop_requested, bool& chld_received) {
    if (fds_[0] < 0) {
        return;
    }
    char buf[64];
    while (true) {
        ssize_t n = ::read(fds_[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == 'I' || buf[i] == 'T') {
                stop_requested = true;
            } else if (buf[i] == 'C') {
                chld_received = true;
            }
        }
    }
}

}  // namespace logpulse
