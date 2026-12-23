#include <bits/stdc++.h>
int big[300'000'000];  // ~1.2 GB global array: larger than the 256 MB memory limit
int main() {
    long long a, b; std::cin >> a >> b;
    big[(a % 1000 + 1000) % 1000 * 300000] = 1;
    std::cout << a + b << "\n";
}
