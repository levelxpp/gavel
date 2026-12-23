#include <bits/stdc++.h>
int main() {
    unsigned long long n; std::cin >> n;
    const long long M = 1000000007; long long a = 0, b = 1;
    for (unsigned long long i = 0; i < n; ++i) { long long c = (a + b) % M; a = b; b = c; }
    std::cout << a << "\n";
}
