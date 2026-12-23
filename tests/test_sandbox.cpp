// Hostile-code suite: every test runs a program that tries to escape or harm the host and
// checks that the sandbox stopped it.

#include <dirent.h>
#include <unistd.h>

#include <atomic>
#include <thread>
#include <vector>

#include "gavel/sandbox.h"
#include "sandbox_helpers.h"
#include "test_framework.h"

using namespace gavel;

namespace {

// Counts host processes whose command line contains `marker`, waiting up to 2 s for the
// count to reach zero (namespace teardown is asynchronous).
int survivors(const std::string& marker) {
    int n = 0;
    for (int attempt = 0; attempt < 20; ++attempt) {
        n = 0;
        DIR* d = opendir("/proc");
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
            std::string cmd = slurp(std::string("/proc/") + e->d_name + "/cmdline");
            for (char& c : cmd) {
                if (c == 0) c = ' ';
            }
            if (contains(cmd, marker)) ++n;
        }
        closedir(d);
        if (n == 0) break;
        ::usleep(100 * 1000);
    }
    return n;
}

std::string uniqueMarker() {
    static std::atomic<int> counter{0};
    return "gavel-marker-" + std::to_string(::getpid()) + "-" + std::to_string(counter++);
}

BoxRun runPythonMarked(const std::string& code, const std::string& marker, SandboxLimits limits) {
    limits.memoryBytes = 512ll << 20;
    return runInBox({pythonPath(), "-B", "-S", "/box/t.py", marker}, {{"t.py", code}}, limits);
}

}  // namespace

TEST(sandbox_runs_a_program_and_captures_io) {
    const auto r = runPython("import sys\na, b = map(int, sys.stdin.read().split())\nprint(a + b)\n", {}, "3 4\n");
    CHECK_EQ(toString(r.result.status), std::string("Ok"));
    CHECK_EQ(r.out, std::string("7\n"));
    CHECK(r.result.peakMemoryBytes > 0);
}

TEST(sandbox_reports_exit_code_and_signal) {
    auto r = runPython("import sys\nsys.exit(3)\n");
    CHECK_EQ(toString(r.result.status), std::string("NonZeroExit"));
    CHECK_EQ(r.result.exitCode, 3);
    r = runPython("import os, signal\nos.kill(os.getpid(), signal.SIGSEGV)\n");
    CHECK_EQ(toString(r.result.status), std::string("Signaled"));
    CHECK_EQ(r.result.signal, 11);
}

TEST(sandbox_identity_is_isolated) {
    const auto r = runPython(
        "import os, socket\n"
        "print(os.getpid(), socket.gethostname(), os.getcwd())\n"
        "print(sorted(os.listdir('/')))\n"
        "print(os.path.exists('/etc/passwd'), os.path.exists('/home'), os.path.exists('/root'))\n"
        "print(sorted(p for p in os.listdir('/proc') if p.isdigit()))\n");
    CHECK_EQ(toString(r.result.status), std::string("Ok"));
    CHECK(contains(r.out, "2 gavel /box\n"));
    CHECK(contains(r.out, "['bin', 'box', 'dev', 'etc', 'lib"));
    CHECK(contains(r.out, "False False False\n"));
    CHECK(contains(r.out, "['2']"));  // sees only itself; init (pid 1) is hidden
}

TEST(sandbox_runs_without_privileges) {
    const auto r = runPython(
        "print(open('/proc/self/status').read())\n");
    CHECK(contains(r.out, "CapEff:\t0000000000000000"));
    CHECK(contains(r.out, "NoNewPrivs:\t1"));
    CHECK(contains(r.out, "Seccomp:\t2"));
    if (::geteuid() == 0) CHECK(contains(r.out, "Uid:\t60000"));
}

TEST(sandbox_filesystem_is_read_only_except_tmp) {
    const auto r = runPython(
        "import os\n"
        "res = []\n"
        "for p in ['/usr/evil', '/box/evil', '/evil', '/etc/evil', '/bin/evil']:\n"
        "    try:\n"
        "        open(p, 'w').write('x'); res.append('WROTE ' + p)\n"
        "    except OSError as e:\n"
        "        res.append(e.errno)\n"
        "for p in ['/usr/bin/env', '/box/t.py']:\n"
        "    try:\n"
        "        os.unlink(p); res.append('DELETED ' + p)\n"
        "    except OSError as e:\n"
        "        res.append(e.errno)\n"
        "open('/tmp/ok', 'w').write('fine')\n"
        "print(res, open('/tmp/ok').read())\n");
    CHECK_EQ(toString(r.result.status), std::string("Ok"));
    CHECK(!contains(r.out, "WROTE"));
    CHECK(!contains(r.out, "DELETED"));
    CHECK(contains(r.out, "fine"));
}

TEST(sandbox_blocks_network) {
    const auto r = runPython(
        "import socket\n"
        "try:\n"
        "    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM); s.connect(('1.1.1.1', 80)); print('CONNECTED')\n"
        "except OSError as e:\n"
        "    print('blocked', e.errno)\n"
        "try:\n"
        "    socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); print('UNIX SOCKET')\n"
        "except OSError as e:\n"
        "    print('blocked', e.errno)\n");
    CHECK(!contains(r.out, "CONNECTED"));
    CHECK(!contains(r.out, "UNIX SOCKET"));
    CHECK(contains(r.out, "blocked 1"));
}

TEST(sandbox_blocks_dangerous_syscalls) {
    const auto r = runPython(
        "import ctypes, os\n"
        "libc = ctypes.CDLL(None, use_errno=True)\n"
        "def t(name, rc):\n"
        "    print(name, 'ALLOWED' if rc == 0 else 'denied')\n"
        "t('unshare', libc.unshare(0x10000000))\n"            // CLONE_NEWUSER
        "t('mount', libc.mount(b'none', b'/tmp', b'tmpfs', 0, None))\n"
        "t('chroot', libc.chroot(b'/tmp'))\n"
        "t('ptrace', libc.ptrace(0, 0, 0, 0))\n"              // PTRACE_TRACEME
        "t('sethostname', libc.sethostname(b'pwned', 5))\n"
        "t('mknod', libc.mknod(b'/tmp/sda', 0o60600, 0x800))\n"
        "t('setuid0', libc.setuid(0) if os.getuid() != 0 else -1)\n"
        "libc.kill(1, 9)\n"   // either EPERM, or silently ignored by the kernel for a namespace init
        "import time; time.sleep(0.1)\n"
        "for path in ['/proc/1/mem', '/proc/1/environ', '/proc/1/root/box']:\n"
        "    try:\n"
        "        open(path, 'rb').read(1); print('OPENED', path)\n"
        "    except OSError:\n"
        "        pass\n"
        "print('still running')\n");
    CHECK_EQ(toString(r.result.status), std::string("Ok"));
    CHECK(!contains(r.out, "ALLOWED"));
    CHECK(contains(r.out, "unshare denied"));
    CHECK(!contains(r.out, "OPENED"));
    CHECK(contains(r.out, "still running"));
}

TEST(sandbox_enforces_cpu_time_limit) {
    SandboxLimits lim;
    lim.cpuTimeMs = 500;
    const auto r = runPython("while True: pass\n", lim);
    CHECK_EQ(toString(r.result.status), std::string("CpuTimeLimit"));
    CHECK(r.result.cpuTimeMs >= 500);
    CHECK(r.result.cpuTimeMs < 1600);
}

TEST(sandbox_enforces_wall_time_limit) {
    SandboxLimits lim;
    lim.wallTimeMs = 700;
    const auto r = runPython("import time\ntime.sleep(60)\n", lim);
    CHECK_EQ(toString(r.result.status), std::string("WallTimeLimit"));
    CHECK(r.result.wallTimeMs < 3000);
}

TEST(sandbox_enforces_memory_limit) {
    SandboxLimits lim;
    lim.memoryBytes = 128ll << 20;
    auto r = runPython("x = bytearray(400 * 1024 * 1024)\nprint('ALLOCATED')\n", lim);
    CHECK(!contains(r.out, "ALLOCATED"));
    CHECK(contains(r.err, "MemoryError"));
    lim.memoryBytes = 256ll << 20;
    r = runPython("x = bytearray(100 * 1024 * 1024)\nprint('ok')\n", lim);
    CHECK_EQ(r.out, std::string("ok\n"));
    CHECK(r.result.peakMemoryBytes > (100ll << 20));
}

TEST(sandbox_enforces_output_limit) {
    SandboxLimits lim;
    lim.maxOutputBytes = 1 << 20;
    const auto r = runPython("import sys\nwhile True: sys.stdout.write('x' * 65536)\n", lim);
    CHECK_EQ(toString(r.result.status), std::string("OutputLimit"));
    CHECK(r.out.size() <= (1u << 20));
}

TEST(sandbox_contains_fork_bomb) {
    const std::string marker = uniqueMarker();
    SandboxLimits lim;
    lim.maxProcesses = 20;
    lim.wallTimeMs = 1500;
    const auto r = runPythonMarked(
        "import os\n"
        "while True:\n"
        "    try:\n"
        "        os.fork()\n"
        "    except OSError:\n"
        "        pass\n",
        marker, lim);
    CHECK(r.result.status == SandboxStatus::WallTimeLimit || r.result.status == SandboxStatus::CpuTimeLimit);
    CHECK_EQ(survivors(marker), 0);  // everything inside died with the PID namespace
}

TEST(sandbox_kills_orphaned_background_processes) {
    // The program forks a child that sleeps forever and exits immediately. The child must not
    // survive: when the program exits, the sandbox's init exits and the kernel kills the namespace.
    const std::string marker = uniqueMarker();
    SandboxLimits lim;
    lim.maxProcesses = 4;
    const auto r =
        runPythonMarked("import os, time\nif os.fork() == 0:\n    time.sleep(300)\nprint('parent done')\n", marker, lim);
    CHECK_EQ(r.out, std::string("parent done\n"));
    CHECK(r.result.wallTimeMs < 2000);
    CHECK_EQ(survivors(marker), 0);
}

TEST(sandbox_rejects_relative_argv) {
    const auto r = runInBox({"python3"}, {});
    CHECK_EQ(toString(r.result.status), std::string("SandboxError"));
}

TEST(sandbox_compiles_cpp_in_writable_box) {
    if (gppPath().empty()) return;
    SandboxLimits lim;
    lim.cpuTimeMs = 15000;
    lim.wallTimeMs = 30000;
    lim.memoryBytes = 1ll << 30;
    lim.maxProcesses = 32;
    const auto r = runInBox({gppPath(), "-O2", "-o", "/box/main", "/box/main.cpp"},
                            {{"main.cpp", "#include <cstdio>\nint main(){std::puts(\"hi\");}\n"}}, lim, "", true);
    CHECK_EQ(toString(r.result.status), std::string("Ok"));
    CHECK(r.err.empty());
}

TEST(sandbox_is_safe_to_start_while_other_threads_churn) {
    // Regression test: the sandbox child is created with clone() from a multithreaded judge. If it
    // used glibc's fork()/setresuid() it could deadlock on a lock another thread held at clone time.
    std::atomic<bool> stop{false};
    std::vector<std::thread> churners;
    for (int i = 0; i < 2; ++i) {
        churners.emplace_back([&] {
            while (!stop) {
                std::thread([] { std::vector<char> v(1 << 16); (void)v; }).join();
            }
        });
    }
    SandboxLimits lim;
    lim.wallTimeMs = 3000;
    int ok = 0;
    for (int i = 0; i < 40; ++i) {
        const auto r = runPython("print('hi')\n", lim);
        if (r.result.status == SandboxStatus::Ok && r.out == "hi\n") ++ok;
    }
    stop = true;
    for (auto& t : churners) t.join();
    CHECK_EQ(ok, 40);
}
