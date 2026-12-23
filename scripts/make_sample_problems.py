#!/usr/bin/env python3
"""Generates the sample problems in ./problems (deterministic, safe to re-run)."""
import json, math, os, random

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "problems")
random.seed(2026)

def problem(pid, title, statement, tests, time_ms=1000, mem_mb=256, checker="tokens"):
    d = os.path.join(ROOT, pid)
    os.makedirs(os.path.join(d, "tests"), exist_ok=True)
    with open(os.path.join(d, "problem.json"), "w") as f:
        json.dump({"title": title, "time_limit_ms": time_ms, "memory_limit_mb": mem_mb, "checker": checker}, f, indent=2)
        f.write("\n")
    with open(os.path.join(d, "statement.md"), "w") as f:
        f.write(statement.strip() + "\n")
    for i, (inp, out) in enumerate(tests, 1):
        with open(os.path.join(d, "tests", f"{i}.in"), "w") as f: f.write(inp)
        with open(os.path.join(d, "tests", f"{i}.out"), "w") as f: f.write(out)

# 1. A + B
tests = [("3 4\n", "7\n"), ("-5 5\n", "0\n"), ("1000000000000 999999999999\n", "1999999999999\n")]
for _ in range(3):
    a, b = random.randint(-10**17, 10**17), random.randint(-10**17, 10**17)
    tests.append((f"{a} {b}\n", f"{a+b}\n"))
problem("a-plus-b", "A + B", """
# A + B
Read two integers `a` and `b` (|a|, |b| ≤ 10^17) and print `a + b`.
""", tests)

# 2. Sum of an array (fast input matters)
tests = []
for n in [1, 5, 1000, 200000, 200000]:
    arr = [random.randint(-10**9, 10**9) for _ in range(n)]
    tests.append((f"{n}\n{' '.join(map(str, arr))}\n", f"{sum(arr)}\n"))
problem("array-sum", "Array Sum", """
# Array Sum
The first line contains `n` (1 ≤ n ≤ 2·10^5). The second line contains `n` integers
(|a_i| ≤ 10^9). Print their sum.
""", tests)

# 3. Fibonacci modulo 1e9+7 for huge n (a naive loop gets TLE)
MOD = 10**9 + 7
def fib(n):  # fast doubling
    def go(k):
        if k == 0: return (0, 1)
        a, b = go(k >> 1)
        c = a * ((2 * b - a) % MOD) % MOD
        d = (a * a + b * b) % MOD
        return (d, (c + d) % MOD) if k & 1 else (c, d)
    return go(n)[0]
tests = [(f"{n}\n", f"{fib(n)}\n") for n in [1, 2, 10, 90, 10**9, 10**18, random.randint(1, 10**18)]]
problem("fib-mod", "Huge Fibonacci", """
# Huge Fibonacci
Given `n` (1 ≤ n ≤ 10^18), print F(n) mod 1 000 000 007, where F(1) = F(2) = 1.
A simple loop is far too slow; use matrix exponentiation or fast doubling.
""", tests, time_ms=1000)

# 4. Circle area (floating-point checker)
tests = []
for r in [1, 2.5, 10, 1234.5678, random.uniform(0, 10**4)]:
    tests.append((f"{r}\n", f"{math.pi * r * r:.9f}\n"))
problem("circle-area", "Circle Area", """
# Circle Area
Given a radius `r` (0 ≤ r ≤ 10^4), print the area of the circle.
Answers within 1e-6 absolute or relative error are accepted.
""", tests, checker="float:1e-6")

print("problems written to", os.path.normpath(ROOT))
