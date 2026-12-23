#include <bits/stdc++.h>
using u64 = unsigned long long; const u64 M = 1000000007;
std::pair<u64, u64> go(u64 n) {  // fast doubling: (F(n), F(n+1))
    if (n == 0) return {0, 1};
    auto [a, b] = go(n >> 1);
    u64 c = a * ((2 * b % M + M - a) % M) % M, d = (a * a + b * b) % M;
    return n & 1 ? std::make_pair(d, (c + d) % M) : std::make_pair(c, d);
}
int main() { u64 n; std::cin >> n; std::cout << go(n).first << "\n"; }
