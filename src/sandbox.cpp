#include "gavel/sandbox.h"

#include <fcntl.h>
#include <grp.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <linux/securebits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>

namespace gavel {
namespace fs = std::filesystem;

const char* toString(SandboxStatus s) {
    switch (s) {
        case SandboxStatus::Ok: return "Ok";
        case SandboxStatus::NonZeroExit: return "NonZeroExit";
        case SandboxStatus::Signaled: return "Signaled";
        case SandboxStatus::CpuTimeLimit: return "CpuTimeLimit";
        case SandboxStatus::WallTimeLimit: return "WallTimeLimit";
        case SandboxStatus::OutputLimit: return "OutputLimit";
        case SandboxStatus::SandboxError: return "SandboxError";
    }
    return "?";
}

namespace {

#if defined(__x86_64__)
constexpr uint32_t kAuditArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr uint32_t kAuditArch = AUDIT_ARCH_AARCH64;
#else
#error "gavel's seccomp filter supports x86_64 and aarch64"
#endif

struct Bind {
    std::string src;
    std::string dst;  // absolute host path under the new root
    bool readOnly;
    bool isFile;
};

struct Link {
    std::string target;
    std::string path;
};

// Everything the child needs is prepared by the parent before clone(). Between clone()
// and execve() the child only makes raw system calls: the judge is multithreaded, so the
// child must not allocate memory or take locks that another thread may have held.
struct ChildArgs {
    std::string root;
    std::string oldRoot;
    std::vector<std::string> dirs;
    std::vector<Link> links;
    std::vector<Bind> binds;
    std::string tmpDir;
    std::string procDir;
    std::vector<char*> argv;
    std::vector<char*> envp;
    int stdinFd = -1;
    int stdoutFd = -1;
    int stderrFd = -1;
    int syncFd = -1;    // read end: wait for the parent to write uid/gid maps (user namespace mode)
    int errorFd = -1;   // write end: setup errors, closed by a successful execve
    int statusFd = -1;  // write end: init reports the program's wait status here
    bool userNamespace = false;
    uid_t uid = 0;
    SandboxLimits limits;
    sock_fprog filter{};
};

// --- async-signal-safe helpers used in the child ---

void writeAll(int fd, const char* s, size_t n) {
    while (n > 0) {
        ssize_t w = ::write(fd, s, n);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return;
        }
        s += w;
        n -= static_cast<size_t>(w);
    }
}

[[noreturn]] void fail(const ChildArgs* a, const char* what) {
    const int err = errno;
    char buf[256];
    size_t n = 0;
    for (const char* p = what; *p && n < 200; ++p) buf[n++] = *p;
    const char* sep = ": errno ";
    for (const char* p = sep; *p; ++p) buf[n++] = *p;
    char digits[12];
    int d = 0;
    int v = err;
    do {
        digits[d++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v > 0 && d < 11);
    while (d > 0) buf[n++] = digits[--d];
    writeAll(a->errorFd, buf, n);
    ::_exit(127);
}

void remountReadOnly(const ChildArgs* a, const char* path) {
    unsigned long flags = MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV;
    struct statvfs sv{};
    // Inside a user namespace, flags of the original mount are "locked" and must be kept.
    if (::statvfs(path, &sv) == 0) {
        if (sv.f_flag & ST_NOEXEC) flags |= MS_NOEXEC;
        if (sv.f_flag & ST_NOATIME) flags |= MS_NOATIME;
        if (sv.f_flag & ST_NODIRATIME) flags |= MS_NODIRATIME;
        if (sv.f_flag & ST_RELATIME) flags |= MS_RELATIME;
    }
    if (::mount(nullptr, path, nullptr, flags, nullptr) != 0) fail(a, "remount read-only");
}

void applyLimit(const ChildArgs* a, int resource, rlim_t soft, rlim_t hard) {
    struct rlimit rl{soft, hard};
    if (::setrlimit(resource, &rl) != 0) fail(a, "setrlimit");
}

void dropCapabilities(const ChildArgs* a) {
    // Never regain capabilities through execve, even as uid 0 inside a user namespace.
    if (::prctl(PR_SET_SECUREBITS, SECBIT_NOROOT | SECBIT_NOROOT_LOCKED | SECBIT_NO_SETUID_FIXUP |
                                       SECBIT_NO_SETUID_FIXUP_LOCKED | SECBIT_KEEP_CAPS_LOCKED,
                0, 0, 0) != 0) {
        fail(a, "set securebits");
    }
    for (int cap = 0; cap <= 63; ++cap) {
        if (::prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) != 0 && errno != EINVAL) fail(a, "drop bounding set");
    }
    ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
}

void clearCapabilitySets(const ChildArgs* a) {
    __user_cap_header_struct hdr{_LINUX_CAPABILITY_VERSION_3, 0};
    __user_cap_data_struct data[2] = {};
    if (::syscall(SYS_capset, &hdr, data) != 0) fail(a, "capset");
}

// PID 2: the user's program.
[[noreturn]] void runProgram(const ChildArgs* a) {
    if (::dup2(a->stdinFd, 0) < 0 || ::dup2(a->stdoutFd, 1) < 0 || ::dup2(a->stderrFd, 2) < 0) fail(a, "dup2");
    // Every other descriptor is closed by execve; errorFd stays usable until then.
    ::syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC */);

    const SandboxLimits& L = a->limits;
    // RLIMIT_CPU has 1-second granularity: SIGXCPU at the next whole second, SIGKILL one later.
    // The exact verdict comes from the measured CPU time in the parent.
    const rlim_t cpuSec = static_cast<rlim_t>((L.cpuTimeMs + 999) / 1000);
    applyLimit(a, RLIMIT_CPU, cpuSec, cpuSec + 1);
    applyLimit(a, RLIMIT_AS, static_cast<rlim_t>(L.memoryBytes), static_cast<rlim_t>(L.memoryBytes));
    const rlim_t stack = static_cast<rlim_t>(L.stackBytes > 0 ? L.stackBytes : L.memoryBytes);
    applyLimit(a, RLIMIT_STACK, stack, stack);
    applyLimit(a, RLIMIT_FSIZE, static_cast<rlim_t>(L.maxOutputBytes), static_cast<rlim_t>(L.maxOutputBytes));
    applyLimit(a, RLIMIT_NOFILE, static_cast<rlim_t>(L.maxOpenFiles), static_cast<rlim_t>(L.maxOpenFiles));
    applyLimit(a, RLIMIT_CORE, 0, 0);
    applyLimit(a, RLIMIT_MEMLOCK, 0, 0);
    applyLimit(a, RLIMIT_MSGQUEUE, 0, 0);

    dropCapabilities(a);
    if (a->userNamespace) {
        // uid 0 inside the namespace maps to the unprivileged judge user outside.
        clearCapabilitySets(a);
    } else {
        // Judge runs as root: switch to a dedicated unprivileged uid for this sandbox slot.
        // Raw syscalls on purpose: glibc's wrappers broadcast the change to every thread the
        // parent process had (nptl "setxid"), which do not exist here and can deadlock us.
        if (::syscall(SYS_setgroups, 0, nullptr) != 0) fail(a, "setgroups");
        if (::syscall(SYS_setresgid, a->uid, a->uid, a->uid) != 0) fail(a, "setresgid");
        if (::syscall(SYS_setresuid, a->uid, a->uid, a->uid) != 0) fail(a, "setresuid");
    }
    // RLIMIT_NPROC is checked against the current uid, so set it after switching users.
    applyLimit(a, RLIMIT_NPROC, static_cast<rlim_t>(L.maxProcesses), static_cast<rlim_t>(L.maxProcesses));

    // Let init observe our exit, so it can read the program's own peak memory (see childMain).
    // If ptrace is unavailable (e.g. Yama scope 3), init falls back to rusage.
    ::syscall(SYS_ptrace, PTRACE_TRACEME, 0, nullptr, nullptr);
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fail(a, "no_new_privs");
    if (::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &a->filter, 0, 0) != 0) fail(a, "seccomp");
    ::execve(a->argv[0], a->argv.data(), a->envp.data());
    fail(a, "execve");
}

struct ProgramReport {
    int status = 0;
    int64_t peakKb = -1;  // VmHWM of the program, -1 if unknown
};

// Reads VmHWM (kB) from /proc/<pid>/status using only system calls.
int64_t readVmHwmKb(pid_t pid) {
    char path[32] = "/proc/";
    size_t n = 6;
    char digits[12];
    int d = 0;
    for (unsigned v = static_cast<unsigned>(pid); d == 0 || v > 0; v /= 10) digits[d++] = static_cast<char>('0' + v % 10);
    while (d > 0) path[n++] = digits[--d];
    for (const char* p = "/status"; *p; ++p) path[n++] = *p;
    path[n] = 0;
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[4096];
    size_t len = 0;
    while (len < sizeof(buf) - 1) {
        const ssize_t r = ::read(fd, buf + len, sizeof(buf) - 1 - len);
        if (r <= 0) break;
        len += static_cast<size_t>(r);
    }
    ::close(fd);
    buf[len] = 0;
    for (size_t i = 0; i + 6 < len; ++i) {
        if ((i == 0 || buf[i - 1] == '\n') && std::memcmp(buf + i, "VmHWM:", 6) == 0) {
            int64_t kb = 0;
            for (size_t j = i + 6; j < len && buf[j] != '\n'; ++j) {
                if (buf[j] >= '0' && buf[j] <= '9') kb = kb * 10 + (buf[j] - '0');
            }
            return kb;
        }
    }
    return -1;
}

// PID 1 of the new PID namespace. Builds the filesystem, starts the program, reports.
int childMain(void* p) {
    const auto* a = static_cast<const ChildArgs*>(p);
    if (a->syncFd >= 0) {
        char c;
        if (::read(a->syncFd, &c, 1) != 1) fail(a, "wait for uid map");
        ::close(a->syncFd);
    }
    // Nothing inside may ptrace us or open /proc/1/mem (in user-namespace mode the program has
    // the same uid as init). Only after the parent wrote our uid/gid maps: becoming
    // non-dumpable makes /proc/<pid>/uid_map owned by root, which the parent could not write.
    if (::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) fail(a, "set non-dumpable");

    // Our mount changes must never propagate back to the host.
    if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) fail(a, "make mounts private");
    if (::mount("tmpfs", a->root.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "size=16m,mode=755") != 0) {
        fail(a, "mount root tmpfs");
    }
    for (const auto& d : a->dirs) {
        if (::mkdir(d.c_str(), 0755) != 0 && errno != EEXIST) fail(a, "mkdir");
    }
    for (const auto& l : a->links) {
        if (::symlink(l.target.c_str(), l.path.c_str()) != 0) fail(a, "symlink");
    }
    for (const auto& b : a->binds) {
        if (b.isFile) {
            int fd = ::open(b.dst.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
            if (fd < 0) fail(a, "create bind target");
            ::close(fd);
        }
        if (::mount(b.src.c_str(), b.dst.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) fail(a, "bind mount");
        if (b.readOnly) remountReadOnly(a, b.dst.c_str());
    }
    if (::mount("tmpfs", a->tmpDir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "size=64m,mode=1777") != 0) {
        fail(a, "mount /tmp");
    }
    // hidepid=2: the program cannot see processes of other users (PID 1 runs as root).
    if (::mount("proc", a->procDir.c_str(), "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, "hidepid=2") != 0) {
        fail(a, "mount /proc");
    }

    // Switch to the new root and detach the host's filesystem completely.
    if (::mkdir(a->oldRoot.c_str(), 0700) != 0) fail(a, "mkdir old root");
    if (::syscall(SYS_pivot_root, a->root.c_str(), a->oldRoot.c_str()) != 0) fail(a, "pivot_root");
    if (::chdir("/") != 0) fail(a, "chdir /");
    if (::umount2("/.old", MNT_DETACH) != 0) fail(a, "detach old root");
    if (::rmdir("/.old") != 0) fail(a, "rmdir old root");
    if (::mount(nullptr, "/", nullptr, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, nullptr) != 0) {
        fail(a, "remount / read-only");
    }
    if (::sethostname("gavel", 5) != 0) fail(a, "sethostname");
    if (::chdir("/box") != 0) fail(a, "chdir /box");

    // Raw clone instead of fork(): we were cloned from a multithreaded process, so glibc's fork
    // (atfork handlers, malloc and stack-list locks) could block forever on a lock that some
    // other judge thread held at the moment of our clone.
    const pid_t prog = static_cast<pid_t>(::syscall(SYS_clone, SIGCHLD, nullptr, nullptr, nullptr, nullptr));
    if (prog < 0) fail(a, "fork");
    if (prog == 0) runProgram(a);

    // Init: reap everything until the program itself exits, then report its status.
    // Returning ends the namespace, and the kernel kills anything the program left behind.
    //
    // Memory: ru_maxrss also counts the pages the program inherited from the judge before
    // execve (the judge's own RSS), so it overstates small programs. Instead the program is
    // traced for one event only, PTRACE_EVENT_EXIT: at that stop its address space still
    // exists and /proc/<pid>/status:VmHWM is the peak RSS of the executed program alone.
    ::close(a->errorFd);
    ProgramReport report;
    bool optionsSet = false;
    while (true) {
        int st = 0;
        const pid_t w = ::waitpid(-1, &st, __WALL);
        if (w < 0) {
            if (errno == EINTR) continue;
            ::_exit(1);
        }
        if (w != prog) continue;
        if (WIFSTOPPED(st)) {
            int inject = 0;
            if (st >> 8 == (SIGTRAP | (PTRACE_EVENT_EXIT << 8))) {
                report.peakKb = readVmHwmKb(prog);
            } else if (!optionsSet && WSTOPSIG(st) == SIGTRAP) {
                // First stop: right after a successful execve.
                ::syscall(SYS_ptrace, PTRACE_SETOPTIONS, prog, nullptr,
                          reinterpret_cast<void*>(static_cast<long>(PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL)));
                optionsSet = true;
            } else {
                siginfo_t si;
                // A real signal is delivered unchanged; a group-stop (GETSIGINFO fails) is resumed.
                if (::syscall(SYS_ptrace, PTRACE_GETSIGINFO, prog, nullptr, &si) == 0) inject = WSTOPSIG(st);
            }
            ::syscall(SYS_ptrace, PTRACE_CONT, prog, nullptr, reinterpret_cast<void*>(static_cast<long>(inject)));
            continue;
        }
        report.status = st;
        break;
    }
    writeAll(a->statusFd, reinterpret_cast<const char*>(&report), sizeof(report));
    ::_exit(0);
}

std::vector<sock_filter> buildSeccompFilter() {
    std::vector<sock_filter> f;
    auto stmt = [&](uint16_t code, uint32_t k) { f.push_back(BPF_STMT(code, k)); };
    auto jump = [&](uint16_t code, uint32_t k, uint8_t jt, uint8_t jf) { f.push_back(BPF_JUMP(code, k, jt, jf)); };
    const uint32_t eperm = SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA);

    // Wrong architecture (e.g. a 32-bit syscall trick) -> kill.
    stmt(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch));
    jump(BPF_JMP | BPF_JEQ | BPF_K, kAuditArch, 1, 0);
    stmt(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    stmt(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr));
#if defined(__x86_64__)
    jump(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1);  // x32 ABI
    stmt(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif

    const long denied[] = {
        SYS_ptrace, SYS_process_vm_readv, SYS_process_vm_writev, SYS_mount, SYS_umount2, SYS_pivot_root,
        SYS_chroot, SYS_unshare, SYS_setns, SYS_reboot, SYS_kexec_load, SYS_init_module, SYS_finit_module,
        SYS_delete_module, SYS_bpf, SYS_perf_event_open, SYS_userfaultfd, SYS_keyctl, SYS_add_key,
        SYS_request_key, SYS_swapon, SYS_swapoff, SYS_sethostname, SYS_setdomainname, SYS_settimeofday,
        SYS_clock_settime, SYS_clock_adjtime, SYS_adjtimex, SYS_acct, SYS_quotactl, SYS_syslog, SYS_vhangup,
        SYS_open_by_handle_at, SYS_name_to_handle_at, SYS_kcmp, SYS_socket, SYS_fanotify_init, SYS_mknodat,
        SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register, SYS_fsopen, SYS_fsmount, SYS_fspick,
        SYS_move_mount, SYS_open_tree, SYS_mount_setattr, SYS_personality,
#ifdef SYS_kexec_file_load
        SYS_kexec_file_load,
#endif
#ifdef SYS_iopl
        SYS_iopl,
#endif
#ifdef SYS_ioperm
        SYS_ioperm,
#endif
#ifdef SYS_mknod
        SYS_mknod,
#endif
#ifdef SYS_lookup_dcookie
        SYS_lookup_dcookie,
#endif
    };
    for (long nr : denied) {
        jump(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(nr), 0, 1);
        stmt(BPF_RET | BPF_K, eperm);
    }

    // clone3 passes flags in memory that seccomp cannot inspect: report "not implemented"
    // so libc falls back to clone(), whose flags we can check.
    jump(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1);
    stmt(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA));

    // clone() is fine for threads and processes, but not for creating namespaces.
    const uint32_t newNamespaces =
        CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET;
    jump(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 0, 4);
    stmt(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args[0]));  // low 32 bits (little-endian)
    jump(BPF_JMP | BPF_JSET | BPF_K, newNamespaces, 0, 1);
    stmt(BPF_RET | BPF_K, eperm);
    stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

    stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    return f;
}

const std::vector<sock_filter>& seccompFilter() {
    static const std::vector<sock_filter> filter = buildSeccompFilter();
    return filter;
}

int openOrNull(const fs::path& p, int flags) {
    const std::string path = p.empty() ? std::string("/dev/null") : p.string();
    return ::open(path.c_str(), flags | O_CLOEXEC, 0644);
}

bool writeFile(const std::string& path, const std::string& content) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size());
    ::close(fd);
    return ok;
}

}  // namespace

bool sandboxSupported(std::string* reason) {
    if (::geteuid() == 0) return true;
    const pid_t pid = ::fork();
    if (pid == 0) ::_exit(::unshare(CLONE_NEWUSER) == 0 ? 0 : 1);
    int st = 0;
    ::waitpid(pid, &st, 0);
    const bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (!ok && reason) *reason = "not root and unprivileged user namespaces are disabled";
    return ok;
}

SandboxResult runSandboxed(const SandboxConfig& cfg) {
    SandboxResult result;
    if (cfg.argv.empty() || cfg.argv[0].empty() || cfg.argv[0][0] != '/') {
        result.error = "argv[0] must be an absolute path";
        return result;
    }

    ChildArgs a;
    a.userNamespace = ::geteuid() != 0;
    a.uid = cfg.sandboxUid;
    a.limits = cfg.limits;

    std::error_code ec;
    const fs::path root = cfg.workRoot / "root";
    fs::create_directories(root, ec);
    a.root = root.string();
    a.oldRoot = a.root + "/.old";

    // Minimal filesystem: system directories read-only, nothing from the host's /home,
    // /root, /var or /etc except what compilers and interpreters actually need.
    for (const char* dir : {"/bin", "/sbin", "/lib", "/lib32", "/lib64", "/libx32", "/usr"}) {
        struct stat st{};
        if (::lstat(dir, &st) != 0) continue;
        const std::string dst = a.root + dir;
        if (S_ISLNK(st.st_mode)) {
            char target[4096];
            const ssize_t n = ::readlink(dir, target, sizeof(target) - 1);
            if (n > 0) a.links.push_back({std::string(target, static_cast<size_t>(n)), dst});
        } else if (S_ISDIR(st.st_mode)) {
            a.dirs.push_back(dst);
            a.binds.push_back({dir, dst, true, false});
        }
    }
    a.dirs.push_back(a.root + "/etc");
    for (const char* file : {"/etc/ld.so.cache", "/etc/localtime"}) {
        if (fs::is_regular_file(file, ec)) a.binds.push_back({file, a.root + file, true, true});
    }
    if (fs::is_directory("/etc/alternatives", ec)) {  // Debian/Ubuntu compiler symlinks
        a.dirs.push_back(a.root + "/etc/alternatives");
        a.binds.push_back({"/etc/alternatives", a.root + "/etc/alternatives", true, false});
    }
    a.dirs.push_back(a.root + "/dev");
    for (const char* dev : {"/dev/null", "/dev/zero", "/dev/random", "/dev/urandom"}) {
        a.binds.push_back({dev, a.root + dev, false, true});
    }
    a.dirs.push_back(a.root + "/box");
    a.binds.push_back({cfg.boxDir.string(), a.root + "/box", !cfg.boxWritable, false});
    a.tmpDir = a.root + "/tmp";
    a.procDir = a.root + "/proc";
    a.dirs.push_back(a.tmpDir);
    a.dirs.push_back(a.procDir);

    if (!a.userNamespace && cfg.boxWritable) {
        // The compiler runs as the sandbox uid and must be able to write its output.
        if (::chown(cfg.boxDir.c_str(), cfg.sandboxUid, cfg.sandboxUid) != 0) {
            result.error = std::string("chown box: ") + std::strerror(errno);
            return result;
        }
    }

    std::vector<std::string> argvStore = cfg.argv;
    std::vector<std::string> envStore = cfg.env;
    for (auto& s : argvStore) a.argv.push_back(s.data());
    a.argv.push_back(nullptr);
    for (auto& s : envStore) a.envp.push_back(s.data());
    a.envp.push_back(nullptr);
    a.filter.len = static_cast<unsigned short>(seccompFilter().size());
    a.filter.filter = const_cast<sock_filter*>(seccompFilter().data());

    a.stdinFd = openOrNull(cfg.stdinPath, O_RDONLY);
    a.stdoutFd = cfg.stdoutPath.empty() ? openOrNull({}, O_WRONLY) : openOrNull(cfg.stdoutPath, O_WRONLY | O_CREAT | O_TRUNC);
    a.stderrFd = cfg.stderrPath.empty() ? openOrNull({}, O_WRONLY) : openOrNull(cfg.stderrPath, O_WRONLY | O_CREAT | O_TRUNC);
    int errPipe[2], statusPipe[2], syncPipe[2] = {-1, -1};
    const bool fdsOk = a.stdinFd >= 0 && a.stdoutFd >= 0 && a.stderrFd >= 0 && ::pipe2(errPipe, O_CLOEXEC) == 0 &&
                       ::pipe2(statusPipe, O_CLOEXEC) == 0 && (!a.userNamespace || ::pipe2(syncPipe, O_CLOEXEC) == 0);
    auto closeAll = [&] {
        for (int fd : {a.stdinFd, a.stdoutFd, a.stderrFd}) {
            if (fd >= 0) ::close(fd);
        }
    };
    if (!fdsOk) {
        result.error = std::string("open files/pipes: ") + std::strerror(errno);
        closeAll();
        return result;
    }
    a.errorFd = errPipe[1];
    a.statusFd = statusPipe[1];
    a.syncFd = syncPipe[0];

    int flags = CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS | CLONE_PIDFD | SIGCHLD;
    if (a.userNamespace) flags |= CLONE_NEWUSER;
    std::vector<char> stack(512 * 1024);
    int pidfd = -1;
    const auto start = std::chrono::steady_clock::now();
    const pid_t pid = ::clone(childMain, stack.data() + stack.size(), flags, &a, &pidfd);
    const int cloneErrno = errno;

    closeAll();
    ::close(errPipe[1]);
    ::close(statusPipe[1]);
    if (syncPipe[0] >= 0) ::close(syncPipe[0]);
    if (pid < 0) {
        result.error = std::string("clone: ") + std::strerror(cloneErrno);
        ::close(errPipe[0]);
        ::close(statusPipe[0]);
        if (syncPipe[1] >= 0) ::close(syncPipe[1]);
        return result;
    }

    if (a.userNamespace) {
        // Map uid/gid 0 inside the namespace to the (unprivileged) judge user outside.
        const std::string proc = "/proc/" + std::to_string(pid);
        const bool mapped = writeFile(proc + "/uid_map", "0 " + std::to_string(::geteuid()) + " 1\n") &&
                            writeFile(proc + "/setgroups", "deny\n") &&
                            writeFile(proc + "/gid_map", "0 " + std::to_string(::getegid()) + " 1\n");
        if (mapped) {
            const char go = 'x';
            (void)!::write(syncPipe[1], &go, 1);
        }
        ::close(syncPipe[1]);  // without the byte, the child fails with "wait for uid map"
        if (!mapped) result.error = "writing uid/gid map failed: " + std::string(std::strerror(errno));
    }

    // Wall-clock watchdog: killing PID 1 of the namespace kills every process inside it.
    bool wallTimedOut = false;
    const auto deadline = start + std::chrono::milliseconds(cfg.limits.wallTimeMs);
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            ::syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, nullptr, 0);
            wallTimedOut = true;
            break;
        }
        pollfd pfd{pidfd, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, static_cast<int>(left.count()));
        if (rc > 0) break;
        if (rc < 0 && errno != EINTR) {
            ::syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, nullptr, 0);
            break;
        }
    }

    int initStatus = 0;
    struct rusage ru{};
    while (::wait4(pid, &initStatus, 0, &ru) < 0 && errno == EINTR) {
    }
    const auto end = std::chrono::steady_clock::now();
    ::close(pidfd);

    std::string setupError;
    char buf[512];
    ssize_t n;
    while ((n = ::read(errPipe[0], buf, sizeof(buf))) > 0) setupError.append(buf, static_cast<size_t>(n));
    ::close(errPipe[0]);
    ProgramReport report;
    const bool haveStatus = ::read(statusPipe[0], &report, sizeof(report)) == sizeof(report);
    const int progStatus = report.status;
    ::close(statusPipe[0]);

    // wait4 on PID 1 also accounts for the program, which PID 1 waited for.
    result.cpuTimeMs = (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000 +
                       (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000;
    // Prefer the program's own peak (VmHWM at exit); fall back to rusage, which also counts the
    // pages inherited from the judge (e.g. when the program was SIGKILLed: no exit stop).
    result.peakMemoryBytes = haveStatus && report.peakKb >= 0 ? report.peakKb * 1024
                                                              : static_cast<int64_t>(ru.ru_maxrss) * 1024;
    result.wallTimeMs = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    if (!setupError.empty()) {
        result.status = SandboxStatus::SandboxError;
        result.error = result.error.empty() ? setupError : result.error + " (" + setupError + ")";
        return result;
    }
    // Some runtimes (e.g. Python) ignore SIGXFSZ and just get EFBIG from write(), so also
    // detect the output limit from the size of the captured files.
    auto hitOutputLimit = [&](const fs::path& p) {
        if (p.empty()) return false;
        std::error_code sizeEc;
        const auto size = fs::file_size(p, sizeEc);
        return !sizeEc && static_cast<int64_t>(size) >= cfg.limits.maxOutputBytes;
    };
    if (result.cpuTimeMs > cfg.limits.cpuTimeMs) {
        result.status = SandboxStatus::CpuTimeLimit;
    } else if (hitOutputLimit(cfg.stdoutPath) || hitOutputLimit(cfg.stderrPath)) {
        result.status = SandboxStatus::OutputLimit;
    } else if (wallTimedOut) {
        result.status = SandboxStatus::WallTimeLimit;
    } else if (!haveStatus) {
        result.status = SandboxStatus::SandboxError;
        result.error = "sandbox init exited without a status";
    } else if (WIFSIGNALED(progStatus)) {
        result.signal = WTERMSIG(progStatus);
        if (result.signal == SIGXCPU) result.status = SandboxStatus::CpuTimeLimit;
        else if (result.signal == SIGXFSZ) result.status = SandboxStatus::OutputLimit;
        else result.status = SandboxStatus::Signaled;
    } else {
        result.exitCode = WEXITSTATUS(progStatus);
        result.status = result.exitCode == 0 ? SandboxStatus::Ok : SandboxStatus::NonZeroExit;
    }
    return result;
}

}  // namespace gavel
