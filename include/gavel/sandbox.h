#pragma once
// Process sandbox built directly on Linux kernel primitives (no Docker).
//
// Every run gets:
//   * fresh PID, mount, network, IPC and UTS namespaces (plus a user namespace when the
//     judge itself is not root): the program sees only its own processes, has no network
//     interfaces at all, and cannot affect the host's mounts or hostname;
//   * a minimal root filesystem on tmpfs: read-only binds of /usr (and the /bin, /lib...
//     links), a few files from /etc, a tiny /dev, private /tmp and /proc, and the work
//     directory at /box (read-only while running user code);
//   * a tiny init process (PID 1) that starts the program as PID 2 and reports its exit
//     status, so killing PID 1 on timeout takes down everything the program spawned;
//   * resource limits (CPU time, address space, processes, output size, open files),
//     enforced with rlimits plus a wall-clock watchdog in the parent;
//   * a dedicated unprivileged uid (when the judge runs as root), no capabilities,
//     no_new_privs, and a seccomp-BPF filter that blocks dangerous system calls such as
//     ptrace, mount, namespace creation, kernel module loading, bpf and sockets.

#include <sys/types.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gavel {

struct SandboxLimits {
    int64_t cpuTimeMs = 1000;                 // CPU time (user + sys) of everything inside
    int64_t wallTimeMs = 5000;                // real time before the whole sandbox is killed
    int64_t memoryBytes = 256ll << 20;        // address-space limit per process (RLIMIT_AS)
    int64_t stackBytes = 0;                   // 0 = same as memoryBytes
    int64_t maxOutputBytes = 64ll << 20;      // largest file the program may write (RLIMIT_FSIZE)
    int maxProcesses = 1;                     // processes/threads the program may have (RLIMIT_NPROC)
    int maxOpenFiles = 64;
};

struct SandboxConfig {
    std::vector<std::string> argv;            // argv[0] must be an absolute path inside the sandbox
    std::vector<std::string> env;             // "KEY=value"
    std::filesystem::path boxDir;             // host directory mounted at /box
    bool boxWritable = false;                 // true for compilation, false for running user code
    std::filesystem::path stdinPath;          // host paths; empty = /dev/null
    std::filesystem::path stdoutPath;
    std::filesystem::path stderrPath;
    std::filesystem::path workRoot;           // host scratch dir for the sandbox root (must exist)
    uid_t sandboxUid = 60000;                 // used when the judge runs as root
    SandboxLimits limits;
};

enum class SandboxStatus {
    Ok,              // exited with status 0
    NonZeroExit,     // exited with a non-zero status
    Signaled,        // killed by a signal (segfault, abort, ...)
    CpuTimeLimit,    // used more CPU time than allowed
    WallTimeLimit,   // ran longer than the wall-clock limit (e.g. sleeping or blocked)
    OutputLimit,     // tried to write more than maxOutputBytes (SIGXFSZ)
    SandboxError,    // the sandbox itself failed to start the program
};

const char* toString(SandboxStatus s);

struct SandboxResult {
    SandboxStatus status = SandboxStatus::SandboxError;
    int exitCode = -1;
    int signal = 0;
    int64_t cpuTimeMs = 0;
    int64_t wallTimeMs = 0;
    int64_t peakMemoryBytes = 0;  // max resident set size
    std::string error;            // set for SandboxError
};

// Runs one program in a fresh sandbox and waits for it. Thread-safe: several sandboxes can
// run concurrently as long as each uses its own workRoot and sandboxUid.
SandboxResult runSandboxed(const SandboxConfig& config);

// True if this process can create sandboxes (root, or unprivileged user namespaces allowed).
bool sandboxSupported(std::string* reason = nullptr);

}  // namespace gavel
