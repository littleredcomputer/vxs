# Expected values for testcases/suite/34_rationals.scm, from Python's
# fractions.Fraction (exact) and its int / int true division, which rounds
# to nearest, ties to even, subnormals included. Prints the body of the
# layer (everything after its helper definitions):
#
#   python3 testcases/suite/34_rationals.py
#
# A ratio is written (/ n d), so this layer tests division as well as the
# ratio; layer 35 tests reading 1/3.
import math
import random
from fractions import Fraction as F

random.seed(34)
out = []


def scm(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def q(x):
    x = F(x)
    return (
        str(x.numerator) if x.denominator == 1 else f"(/ {x.numerator} {x.denominator})"
    )


def fl(x):
    if math.isinf(x):
        return "(/ 1.0 0.0)" if x > 0 else "(/ -1.0 0.0)"
    r = repr(x)
    return r if ("." in r or "e" in r) else r + ".0"


def to_float(x):
    x = F(x)
    try:
        return x.numerator / x.denominator
    except OverflowError:
        return math.inf if x > 0 else -math.inf


def same(name, expr, val):
    out.append(f"(same? {scm(name)} {val} {expr})")


def true(name, expr):
    out.append(f"(assert-true {scm(name)} {expr})")


def false(name, expr):
    out.append(f"(assert-false {scm(name)} {expr})")


def sec(t):
    out.append("")
    out.append(f";; --- {t} " + "-" * max(4, 68 - len(t)))


def rnd_int(bits):
    return random.choice([-1, 1]) * random.getrandbits(bits)


def rnd_ratio():
    while True:
        n, d = (
            rnd_int(random.choice([3, 20, 60, 130])),
            random.getrandbits(random.choice([3, 20, 60, 130])),
        )
        if d:
            return F(n, d)


sec("reduction and sign")
for n, d in [
    (6, 4),
    (6, -4),
    (-6, -4),
    (0, 7),
    (14, 7),
    (-14, 7),
    (2**100, 2**98),
    (3**40, 3**38 * 2),
]:
    same(f"(/ {n} {d})", f"(/ {n} {d})", q(F(n, d)))
true("a ratio is never an integer", "(not (integer? (/ 1 3)))")
same("(/ x) is the reciprocal", "(/ (/ 2 3))", q(F(3, 2)))
same("-2^47 / -1 leaves the fixnums", "(/ -140737488355328 -1)", q(2**47))

sec("arithmetic")
for i in range(12):
    a, b = rnd_ratio(), rnd_ratio()
    for op, f in [("+", a + b), ("-", a - b), ("*", a * b)]:
        same(f"{op} of ratios, #{i}", f"({op} {q(a)} {q(b)})", q(f))
    if b != 0:
        same(f"/ of ratios, #{i}", f"(/ {q(a)} {q(b)})", q(a / b))
for e in [-5, -1, 0, 3, 11]:
    same(f"(expt 2/3 {e})", f"(expt (/ 2 3) {e})", q(F(2, 3) ** e))
same("(expt -7 -3)", "(expt -7 -3)", q(F(-7) ** -3))

sec("to a double: nearest, ties to even, subnormals and overflow")
hard = [
    F(1, 3),
    F(2, 3),
    F(1, 10),
    F(2**53 + 1, 2),
    F(2**54 + 1, 2**54),
    F(2**53 + 1, 2**53 * 2),
    F(3, 2**1076),
    F(1, 2**1075),
    F(3, 2**1075),
    F(1, 2**1074),
    F(2**52 + 1, 2**1074 * 2**52),
    F(2**1024 - 2**970, 1),
    F(2**1024 - 2**970 - 1, 1),
    F(10**400, 3),
    F(1, 10**400),
    F(2**60 + 2**7, 1),
    F(2**60 + 2**7 + 1, 1),
    F(-(2**60 + 3 * 2**7), 1) / 3,
]
hard += [rnd_ratio() for _ in range(10)]
for i, x in enumerate(hard):
    same(f"inexact, #{i}", f"(inexact {q(x)})", fl(to_float(x)))

sec("the exact value of a double")
for x in [
    2.5,
    0.1,
    -0.75,
    1e-300,
    5e-324,
    1.7976931348623157e308,
    123456.789,
    -(2.0**-1074) * 3,
]:
    same(f"(exact {fl(x)})", f"(exact {fl(x)})", q(F(x)))

sec("floor, ceiling, round, truncate")
for x in [
    F(7, 2),
    F(5, 2),
    F(-5, 2),
    F(-7, 2),
    F(7, 3),
    F(-7, 3),
    F(1, 2),
    F(-1, 2),
    F(2**100 + 1, 2),
    F(-(2**100) - 1, 2),
] + [rnd_ratio() for _ in range(6)]:
    for name, f in [
        ("floor", math.floor),
        ("ceiling", math.ceil),
        ("truncate", math.trunc),
        ("round", round),
    ]:
        same(f"({name} {x})", f"({name} {q(x)})", q(f(x)))

sec("comparison with doubles is exact")
for x, d in [
    (F(1, 3), 1 / 3),
    (F(1, 10), 0.1),
    (F(2**53 + 1), float(2**53)),
    (F(1, 2**1075), 0.0),
    (F(1, 2**1075), 5e-324),
    (F(-1, 3), -1 / 3),
] + [(r, to_float(r)) for r in [rnd_ratio() for _ in range(6)]]:
    if math.isinf(d):
        continue
    for op, f in [("<", x < F(d)), ("=", x == F(d)), (">", x > F(d))]:
        (true if f else false)(f"({op} {x} {d!r})", f"({op} {q(x)} {fl(d)})")

sec("text, numerator, denominator")
for x, r in [
    (F(255, 256), 16),
    (F(-1, 3), 2),
    (F(2**70 + 1, 3**30), 36),
    (F(5, 7), 10),
]:

    def b(n):
        s = ""
        neg = n < 0
        n = abs(n)
        dg = "0123456789abcdefghijklmnopqrstuvwxyz"
        while n:
            s = dg[n % r] + s
            n //= r
        return ("-" if neg else "") + (s or "0")

    out.append(
        f"(assert-equal {scm(f'number->string {x} radix {r}')} {scm(b(x.numerator) + '/' + b(x.denominator))} (number->string {q(x)} {r}))"
    )
for x in [F(6, 4), F(-3, 4), F(2**80, 3)]:
    same(f"(numerator {x})", f"(numerator {q(x)})", q(x.numerator))
    same(f"(denominator {x})", f"(denominator {q(x)})", q(x.denominator))
same("(numerator 0.75)", "(numerator 0.75)", "3.0")
same("(denominator 0.75)", "(denominator 0.75)", "4.0")

sec("rationalize: the simplest rational within y of x")


def simplest(lo, hi):  # the textbook recursion, 0 < lo <= hi
    fl = math.floor(lo)
    if fl == lo:
        return F(fl)
    if fl < math.floor(hi):
        return F(fl + 1)
    return fl + 1 / simplest(1 / (hi - fl), 1 / (lo - fl))


def rationalize(x, y):
    y = abs(y)
    lo, hi = x - y, x + y
    if lo <= 0 <= hi:
        return F(0)
    return -simplest(-hi, -lo) if hi < 0 else simplest(lo, hi)


same(
    "(rationalize 3/10 1/10), R7RS's example",
    "(rationalize (/ 3 10) (/ 1 10))",
    q(F(1, 3)),
)
same("(rationalize .3 1/10), inexact", "(rationalize .3 (/ 1 10))", fl(1 / 3))
for i in range(12):
    x = rnd_ratio()
    y = rnd_ratio() / random.choice([1, 10, 10**6, 2**60])
    same(f"rationalize, #{i}", f"(rationalize {q(x)} {q(y)})", q(rationalize(x, y)))
same("an interval about 0 gives 0", "(rationalize (/ -1 2) 1)", "0")
same("a zero tolerance gives x", "(rationalize (/ 1 3) 0)", q(F(1, 3)))

sec("exact-integer-sqrt and integer-length")
for k in [0, 1, 2, 17, 2**47 - 1, 2**47, 2**94 + 5, 10**60]:
    s_ = math.isqrt(k)
    true(
        f"(exact-integer-sqrt {k})",
        f"(call-with-values (lambda () (exact-integer-sqrt {k})) (lambda (s r) (and (eqv? s {s_}) (eqv? r {k - s_ * s_}))))",
    )
for n in [
    0,
    -1,
    1,
    7,
    -8,
    8,
    2**47 - 1,
    -(2**47),
    2**47,
    2**64,
    -(2**64),
    -(2**64) - 1,
]:
    same(
        f"(integer-length {n})",
        f"(integer-length {n})",
        str((n if n >= 0 else ~n).bit_length()),
    )

print("\n".join(out))
