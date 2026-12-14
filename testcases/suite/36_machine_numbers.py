# Expected values for the generated half of
# testcases/suite/36_machine_numbers.scm, from Python's integers and
# fractions.Fraction. Nothing here uses a float: an f32 result is
# checked by its exact value, against rounding done here by hand
# (nearest, ties to even, subnormals included). Prints the generated half
# of the layer, everything after its ";; --- generated" line:
#
#   python3 testcases/suite/36_machine_numbers.py
import math
import random
from fractions import Fraction as F

random.seed(36)
out = []

M32 = 1 << 32


def u(x):
    return f"{x}u"


def i(x):
    return f"{x}i32"


def i32(x):
    x &= M32 - 1
    return x - M32 if x >= 1 << 31 else x


def q(x):
    x = F(x)
    return (
        str(x.numerator) if x.denominator == 1 else f"(/ {x.numerator} {x.denominator})"
    )


# --- f32 rounding, exactly ------------------------------------------------
# The f32 nearest a nonzero rational, ties to even; above means the true
# value is a hair above x (for a square root cut short). None past the
# largest float.
def round_f32(x, above=False):
    if x == 0:
        return F(0)
    neg = x < 0
    a = abs(x)
    e = a.numerator.bit_length() - a.denominator.bit_length()
    if F(2) ** e > a:
        e -= 1
    quantum = max(e, -126) - 23
    scaled = a / F(2) ** quantum
    n = scaled.numerator // scaled.denominator
    rem = scaled - n
    if rem > F(1, 2) or (rem == F(1, 2) and (above or n % 2 == 1)):
        n += 1
    r = F(n) * F(2) ** quantum
    if r >= F(2) ** 128:
        return None
    return -r if neg else r


def f32_value(bits):
    sign = -1 if bits >> 31 else 1
    exp = (bits >> 23) & 0xFF
    frac = bits & 0x7FFFFF
    if exp == 0:
        return sign * F(frac) * F(2) ** -149
    return sign * F((1 << 23) | frac) * F(2) ** (exp - 150)


def random_f32():
    while True:
        r = random.random()
        if r < 0.5:  # moderate magnitudes
            exp = random.randint(127 - 20, 127 + 20)
        elif r < 0.6:  # subnormal
            exp = 0
        else:
            exp = random.randint(1, 254)
        bits = (random.getrandbits(1) << 31) | (exp << 23) | random.getrandbits(23)
        v = f32_value(bits)
        if v != 0:
            return v


# An f32 operand, written as the conversion of its exact value, which a
# float holds without rounding.
def f(v):
    return f"(f32 {q(v)})"


def f_expect(name, expected, expr):
    if expected is None:
        out.append(f"(same? {name!r} +inf.0f (abs {expr}))".replace("'", '"'))
    else:
        out.append(f'(exactly? "{name}" {q(expected)} {expr})')


# --- u32 and i32 --------------------------------------------------------------
EDGES_U = [
    0,
    1,
    2,
    3,
    (1 << 31) - 1,
    1 << 31,
    (1 << 31) + 1,
    M32 - 2,
    M32 - 1,
    65535,
    65536,
]
EDGES_I = [0, 1, -1, 2, -2, (1 << 31) - 1, -(1 << 31), -(1 << 31) + 1, 65536, -65536]


def ru():
    return random.choice(EDGES_U) if random.random() < 0.3 else random.getrandbits(32)


def ri():
    return (
        random.choice(EDGES_I) if random.random() < 0.3 else i32(random.getrandbits(32))
    )


out.append(";; --- u32: wrapping arithmetic, truncating division, bitwise ---------")
for _ in range(40):
    a, b = ru(), ru()
    out.append(f'(same? "(+ {a}u {b}u)" {u((a + b) % M32)} (+ {u(a)} {u(b)}))')
    out.append(f'(same? "(- {a}u {b}u)" {u((a - b) % M32)} (- {u(a)} {u(b)}))')
    out.append(f'(same? "(* {a}u {b}u)" {u((a * b) % M32)} (* {u(a)} {u(b)}))')
    if b:
        out.append(
            f'(same? "(quotient {a}u {b}u)" {u(a // b)} (quotient {u(a)} {u(b)}))'
        )
        out.append(
            f'(same? "(remainder {a}u {b}u)" {u(a % b)} (remainder {u(a)} {u(b)}))'
        )
    out.append(
        f'(same? "(bitwise-xor {a}u {b}u)" {u(a ^ b)} (bitwise-xor {u(a)} {u(b)}))'
    )
    s = random.randint(-31, 31)
    expect = (a << s) % M32 if s >= 0 else a >> -s
    out.append(
        f'(same? "(arithmetic-shift {a}u {s})" {u(expect)} (arithmetic-shift {u(a)} {s}))'
    )

out.append(
    ";; --- i32: two's complement, as WGSL defines it --------------------------"
)
for _ in range(40):
    a, b = ri(), ri()
    out.append(f'(same? "(+ {a}i32 {b}i32)" {i(i32(a + b))} (+ {i(a)} {i(b)}))')
    out.append(f'(same? "(- {a}i32 {b}i32)" {i(i32(a - b))} (- {i(a)} {i(b)}))')
    out.append(f'(same? "(* {a}i32 {b}i32)" {i(i32(a * b))} (* {i(a)} {i(b)}))')
    if b:
        t = abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)  # truncating
        out.append(
            f'(same? "(quotient {a}i32 {b}i32)" {i(i32(t))} (quotient {i(a)} {i(b)}))'
        )
        out.append(
            f'(same? "(remainder {a}i32 {b}i32)" {i(a - b * t if not (a == -(1 << 31) and b == -1) else 0)} (remainder {i(a)} {i(b)}))'
        )
        out.append(
            f'(same? "(modulo {a}i32 {b}i32)" {i(a % b)} (modulo {i(a)} {i(b)}))'
        )
    s = random.randint(-31, 31)
    expect = i32(a << s) if s >= 0 else a >> -s
    out.append(
        f'(same? "(arithmetic-shift {a}i32 {s})" {i(expect)} (arithmetic-shift {i(a)} {s}))'
    )

out.append(";; --- f32: + - * / and sqrt, each correctly rounded -------------------")
for _ in range(60):
    a, b = random_f32(), random_f32()
    f_expect(f"+ {a} {b}", round_f32(a + b), f"(+ {f(a)} {f(b)})")
    f_expect(f"- {a} {b}", round_f32(a - b), f"(- {f(a)} {f(b)})")
    f_expect(f"* {a} {b}", round_f32(a * b), f"(* {f(a)} {f(b)})")
    f_expect(f"/ {a} {b}", round_f32(a / b), f"(/ {f(a)} {f(b)})")
    x = abs(a)
    # sqrt to 300 bits, then rounded; above says the root was cut short.
    k = 300
    scaled = x * F(2) ** (2 * k)
    r = math.isqrt(scaled.numerator // scaled.denominator)
    exact = r * r * scaled.denominator == scaled.numerator
    f_expect(f"sqrt {x}", round_f32(F(r, 1 << k), above=not exact), f"(sqrt {f(x)})")

out.append(";; --- (f32 x) of exact numbers: one rounding, though through a double ---")
# Random rationals, then the cases where rounding to the nearest double
# first lands exactly on a midpoint between two floats.
for _ in range(30):
    x = F(random.getrandbits(80) - (1 << 79), random.getrandbits(60) + 1)
    out.append(f'(exactly? "(f32 {x})" {q(round_f32(x))} (f32 {q(x)}))')
for _ in range(30):
    v = random_f32()
    nxt = v + (
        F(2)
        ** (
            max(
                abs(v).numerator.bit_length() - abs(v).denominator.bit_length() - 1,
                -126,
            )
            - 23
        )
    ) * (1 if v > 0 else -1)
    mid = (v + nxt) / 2
    for tiny in (F(1, 1 << 200), -F(1, 1 << 200)):
        x = mid + tiny * abs(mid)
        out.append(
            f'(exactly? "(f32 midpoint {"+" if tiny > 0 else "-"} tiny)" {q(round_f32(x))} (f32 {q(x)}))'
        )
for e in (60, 80, 100, 127):
    for k in (1, -1):
        x = (1 << e) + (1 << (e - 24)) + k  # an integer a hair off a float midpoint
        out.append(
            f'(exactly? "(f32 2^{e} + half an ulp {k:+d})" {q(round_f32(F(x)))} (f32 {x}))'
        )

out.append(";; --- reading 1.5f: the text's nearest f32 --------------------------")


def decimal_text(x, digits):
    # x's decimal expansion to `digits` significant digits, as text.
    s = f"{float(x):.{digits - 1}e}"
    return s


for _ in range(40):
    v = random_f32()
    if random.random() < 0.5:
        text = decimal_text(v, random.randint(1, 12))
    else:
        # a midpoint, written out in full and nudged by a final digit
        nxt = v + (
            F(2)
            ** (
                max(
                    abs(v).numerator.bit_length() - abs(v).denominator.bit_length() - 1,
                    -126,
                )
                - 23
            )
        ) * (1 if v > 0 else -1)
        mid = (v + nxt) / 2
        if not (F(1, 10**30) < abs(mid) < F(10**30)):
            continue
        d = 0
        while (mid * 10**d).denominator != 1:
            d += 1
        n = mid * 10**d
        digits = str(abs(n.numerator)).rjust(d + 1, "0")
        text = (
            ("-" if mid < 0 else "")
            + digits[:-d]
            + "."
            + digits[-d:]
            + random.choice(["", "0001", "9999"])
        )
        if text.endswith("9999"):
            text = text[:-4]
            text = (
                text[:-1] + str(int(text[-1]) - 1) + "9999"
                if text[-1] != "0"
                else text + "0001"
            )
    val = F(text)
    r = round_f32(val) if val != 0 else F(0)
    if r is None:
        continue
    out.append(f'(exactly? "{text}f" {q(r)} {text}f)')

print("\n".join(out))
