#ifndef LOGPULSE_TUI_HPP
#define LOGPULSE_TUI_HPP

#include "ipc.hpp"
#include "types.hpp"

#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace logpulse {

enum class PanelAction {
    None,
    Quit,
    TogglePause,
    ExportCsv,
    Resize
};

struct WorkerDisplayInfo {
    uint32_t index = 0;
    pid_t pid = 0;
    std::string file;
    WorkerState state = WorkerState::Starting;
    int term_signal = 0;
    uint32_t restarts = 0;
    uint64_t rotations = 0;
    uint64_t lines = 0;
};

struct PanelState {
    std::string mode_label;
    int threads = 4;
    bool paused = false;
    bool finished = false;
    double elapsed_sec = 0.0;
    uint64_t total_rotations = 0;
    std::string status_banner;
    Metrics metrics;
    IoStats stats;
    std::vector<WorkerDisplayInfo> workers;
};

// RAII terminal dashboard powered by ncurses (non-blocking keyboard + resize handling).
class NcursesPanel {
public:
    NcursesPanel() = default;
    ~NcursesPanel();

    NcursesPanel(const NcursesPanel&) = delete;
    NcursesPanel& operator=(const NcursesPanel&) = delete;

    bool open();
    void close();
    bool is_open() const noexcept { return open_; }

    void render(const PanelState& state);
    PanelAction poll_key();

private:
    bool open_ = false;
    bool has_colors_ = false;
    pid_t owner_pid_ = -1;
};

}  // namespace logpulse

#endif  // LOGPULSE_TUI_HPP
