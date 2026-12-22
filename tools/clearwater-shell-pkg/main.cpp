#include "chrome_shell_model.h"
#include "chrome_shell_wire.h"
#include "session_services.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace brook;

static ShellSnapshot snapshot;
// Wire 33: header + named section table + the kernel's snapshot bytes.
alignas(16) static uint8_t received[ShellReceiveCapacity];
static ChromeShellStorage storage;
static ShellWireList submission;
static ChromeMaterialCache material;

static long Exchange(ShellServiceOp op, ShellExchange* exchange, void* data, size_t bytes)
{
    return syscall(ShellServiceSyscall, uint64_t(op), exchange, data, bytes, 0, 0);
}

static pid_t StartSessionServices()
{
    const auto parent = getpid();
    const pid_t pid = fork();
    if (pid < 0) { std::perror("clearwater-shell fork"); return pid; }
    if (pid > 0) {
        std::fprintf(stderr, "CLEARWATER_TRAY_STARTED pid=%ld\n", static_cast<long>(pid));
        return pid;
    }
    if (setgid(100) || setuid(1000)) {
        std::perror("clearwater session service credentials");
        _exit(1);
    }
    const auto publish = [](const ChromeTrayState& state) {
        return Exchange(ShellServiceOp::TrayPublish, nullptr, const_cast<ChromeTrayState*>(&state), sizeof(state)) == 0;
    };
    const auto input = [](TrayInput& event) {
        if (!Exchange(ShellServiceOp::TrayNextInput, nullptr, &event, sizeof(event))) return 1;
        return errno == EAGAIN || errno == EINTR ? 0 : -1;
    };
    const auto players = [](unsigned count) {
        // An older kernel refuses the op; media keys then stay with the focused client.
        (void)Exchange(ShellServiceOp::TrayMediaPlayers, nullptr, nullptr, count);
    };
    const MediaPanelCallbacks panel{
        [] { return Exchange(ShellServiceOp::TrayMediaAvailable, nullptr, nullptr, 0) == 1; },
        [](const MediaPanelSnapshot& view) {
            return Exchange(ShellServiceOp::TrayMediaPanel, nullptr, const_cast<MediaPanelSnapshot*>(&view), sizeof(view)) == 0;
        },
        [] { (void)Exchange(ShellServiceOp::TrayMediaClear, nullptr, nullptr, 0); },
    };
    _exit(RunSessionServices(publish, input, parent, players, panel));
}

static pid_t StartRobotServices()
{
    constexpr char helper[] = "/nix/profile/bin/brook-coordinator-chat";
    if (access(helper, X_OK)) return -1;
    const auto parent = getpid();
    const pid_t child = fork();
    if (child != 0) return child;
    if (getppid() != parent || setgid(100) || setuid(1000)) _exit(1);
    execl(helper, "brook-coordinator-chat", "session", nullptr);
    _exit(1);
}

// Interrupt a blocked Receive. The timer also covers exits between waitpid
// and Receive, and lets a failed worker restart even on an idle desktop.
static void WakeForSessionServices(int) {}

static void InstallSessionServiceWakeups()
{
    struct sigaction act{};
    act.sa_handler = WakeForSessionServices;
    sigemptyset(&act.sa_mask);
    act.sa_flags = SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &act, nullptr)) std::perror("clearwater-shell SIGCHLD");
    act.sa_flags = 0;
    if (sigaction(SIGALRM, &act, nullptr)) {
        std::perror("clearwater-shell SIGALRM");
        return;
    }
    const itimerval timer{{1, 0}, {1, 0}};
    if (setitimer(ITIMER_REAL, &timer, nullptr)) std::perror("clearwater-shell setitimer");
}

struct SessionServiceChild {
    using Clock = std::chrono::steady_clock;
    pid_t pid = -1;
    Clock::time_point started{}, retry{};
    unsigned delay = 1;

    void BackOff(Clock::time_point now)
    {
        retry = now + std::chrono::seconds(delay);
        if (delay < 8) delay *= 2;
    }

    void Poll(pid_t (*start)())
    {
        const auto now = Clock::now();
        if (pid > 0) {
            const pid_t exited = waitpid(pid, nullptr, WNOHANG);
            if (exited != pid && !(exited < 0 && errno == ECHILD)) return;
            pid = -1;
            if (now - started >= std::chrono::seconds(10)) delay = 1;
            BackOff(now);
        }
        if (now < retry) return;
        pid = start();
        if (pid > 0) started = now;
        else BackOff(now);
    }
};

int main()
{
    std::fprintf(stderr, "CLEARWATER_SHELL_START %s\n", ShellSchemaMarker.text);
    for (unsigned retries = 0; ; ++retries) {
        if (!syscall(ShellServiceSyscall, uint64_t(ShellServiceOp::Register), uint64_t{0},
                     ShellLocalSections.entries, uint64_t{ShellServiceVersion}, ShellSchemaHash,
                     uint64_t{ShellSnapshotSectionCount})) break;
        const int error = errno;
        if (error == EPROTO || error == EINVAL || error == ENOSYS) {
            // The kernel log names the differing sections (CLEARWATER_SHELL_SCHEMA).
            std::fprintf(stderr, "CLEARWATER_SHELL_HANDSHAKE_REJECT %s errno=%d\n", ShellSchemaMarker.text, error);
            return BROOK_CLEARWATER_INCOMPATIBLE_EXIT;
        }
        if (error != EBUSY || retries == 50) {
            std::perror("clearwater-shell register");
            return 1;
        }
        usleep(100000);
    }
    InstallSessionServiceWakeups();
    SessionServiceChild tray, robot;
    bool ready = false;
    for (;;) {
        tray.Poll(StartSessionServices);
        robot.Poll(StartRobotServices);
        ShellExchange offer{};
        if (Exchange(ShellServiceOp::Receive, &offer, received, sizeof(received))) {
            if (errno == EINTR) continue;
            std::perror("clearwater-shell receive");
            return errno == ENOBUFS ? BROOK_CLEARWATER_INCOMPATIBLE_EXIT : 1;
        }
        static bool loggedSchema = false;
        const auto note = [](ShellSectionDiff diff, const char* name, bool required, uint32_t shellBytes,
                             uint32_t kernelBytes) {
            if (!loggedSchema)
                std::fprintf(stderr, "CLEARWATER_SHELL_SCHEMA %s section=%s%s shell_bytes=%u kernel_bytes=%u\n",
                             ShellSectionDiffName(diff), name, required ? " required" : "", shellBytes, kernelBytes);
        };
        const bool decoded = DecodeShellSnapshot(received, sizeof(received), snapshot, note);
        loggedSchema = true;
        if (!decoded) {
            std::fprintf(stderr, "CLEARWATER_SHELL_SNAPSHOT_REJECT %s\n", ShellSchemaMarker.text);
            return BROOK_CLEARWATER_INCOMPATIBLE_EXIT;
        }
        const auto scale = snapshot.config.metrics.percent;
        const auto& fonts = ChromeFontsForScale(scale);
        auto list = ChromeListOn(storage);
        BuildShellModel(snapshot.model, snapshot.config.Style(fonts, material), list);
        if (!PackShellList(list, submission)) {
            std::fputs("clearwater-shell display list exceeded its budget\n", stderr);
            return 1;
        }
        if (Exchange(ShellServiceOp::Present, &offer, &submission, sizeof(submission))) {
            if (errno == ESTALE) continue;
            std::perror("clearwater-shell present");
            return 1;
        }
        if (!ready && snapshot.model.kind == ChromeShellKind::Taskbar) {
            ready = true;
            std::fprintf(stderr, "CLEARWATER_SHELL_READY pid=%ld\n", static_cast<long>(getpid()));
        }
    }
}
