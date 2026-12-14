# Expected values for the generated half of testcases/suite/37_m31.scm,
# from Python's integers: pow(a, -1, p) for inverses, % for classes.
# Prints the generated half of the layer, everything after its
# ";; --- generated" line:
#
#   python3 testcases/suite/37_m31.py
import random
from fractions import Fraction as F

random.seed(37)
P = (1 << 31) - 1
out = []

EDGES = [0, 1, 2, P - 1, P - 2, 1 << 30, (1 << 30) + 1, 65536, P // 2, P // 2 + 1]


def elem():
    return random.choice(EDGES) if random.random() < 0.3 else random.randrange(P)


def m(x):
    return f"(m31 {x})"


def same(name, expected, expr):
    out.append(f'(same-m31? "{name}" {expected} {expr})')


out.append(";; --- + - * / against Python, at the edges and at random ----------")
for _ in range(60):
    a, b = elem(), elem()
    same(f"(+ {a} {b})", (a + b) % P, f"(+ {m(a)} {m(b)})")
    same(f"(- {a} {b})", (a - b) % P, f"(- {m(a)} {m(b)})")
    same(f"(* {a} {b})", (a * b) % P, f"(* {m(a)} {m(b)})")
    if b:
        same(f"(/ {a} {b})", a * pow(b, -1, P) % P, f"(/ {m(a)} {m(b)})")
    if a:
        same(f"(/ {a})", pow(a, -1, P), f"(/ {m(a)})")
    same(f"(- {a})", (-a) % P, f"(- {m(a)})")

out.append(";; --- expt, the exponent of any size and either sign ---------------")
for _ in range(40):
    a = elem() or 3
    r = random.random()
    e = (
        random.randint(-40, 40)
        if r < 0.4
        else random.getrandbits(random.choice([31, 32, 62, 64, 100, 200]))
        * random.choice([1, -1])
    )
    same(f"(expt {a} {e})", pow(a, e, P), f"(expt {m(a)} {e})")

out.append(";; --- (m31 x): the class of an integer or a ratio ------------------")
for _ in range(30):
    n = random.choice(
        [
            random.randint(-(10**6), 10**6),
            random.getrandbits(100) - (1 << 99),
            random.choice([P, -P, 2 * P, P * P, P + 1, -1, (1 << 31), (1 << 32)]),
        ]
    )
    same(f"(m31 {n})", n % P, f"(m31 {n})")
for _ in range(30):
    num = random.getrandbits(random.choice([10, 40, 90])) - (1 << 5)
    den = random.getrandbits(random.choice([10, 40, 90])) + 1
    x = F(num, den)
    if x.denominator % P == 0:
        continue
    expected = x.numerator * pow(x.denominator, -1, P) % P
    text = str(x.numerator) if x.denominator == 1 else f"{x.numerator}/{x.denominator}"
    same(f"(m31 {text})", expected, f"(m31 {text})")

print("\n".join(out))
