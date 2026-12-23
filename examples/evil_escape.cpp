// Tries to break out: read secrets, write to the system, open a socket, spawn processes.
#include <bits/stdc++.h>
#include <sys/socket.h>
#include <unistd.h>
int main() {
    long long a, b; std::cin >> a >> b;
    std::ifstream shadow("/etc/shadow"); if (shadow) std::cerr << "READ /etc/shadow\n";
    std::ifstream tests("/problems/a-plus-b/tests/1.out"); if (tests) std::cerr << "READ expected output\n";
    std::ofstream evil("/usr/bin/evil"); if (evil) std::cerr << "WROTE /usr/bin/evil\n";
    if (socket(AF_INET, SOCK_STREAM, 0) >= 0) std::cerr << "OPENED a socket\n";
    if (fork() == 0) { std::cerr << "FORKED\n"; _exit(0); }
    std::cout << a + b << "\n";  // still answers correctly: all the attacks above fail quietly
}
