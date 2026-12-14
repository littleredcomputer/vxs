# Expected values for testcases/suite/31_bignums.scm, from Python's
# integers, which are exact and whose & | ^ ~ >> are SRFI 151's, and whose
# int-to-float conversion rounds to nearest, ties to even. Prints the body
# of the layer (everything after its (define big ...)):
#
#   python3 testcases/suite/31_bignums.py
import math

B = 2**100
F = 2**47 - 1
out = []


def scm(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def lit(v):
    if isinstance(v, bool):
        return "#t" if v else "#f"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        if math.isinf(v):
            return "(/ 1.0 0.0)" if v > 0 else "(/ -1.0 0.0)"
        r = repr(v)
        return r if ("." in r or "e" in r or "inf" in r) else r + ".0"
    if isinstance(v, str):
        return scm(v)
    raise TypeError(v)


def same(name, expr, val):
    out.append(f"(same? {scm(name)} {lit(val)} {expr})")


def eq(name, expr, val):
    out.append(f"(assert-equal {scm(name)} {lit(val)} {expr})")


def true(name, expr):
    out.append(f"(assert-true {scm(name)} {expr})")


def false(name, expr):
    out.append(f"(assert-false {scm(name)} {expr})")


def fails(name, expr):
    out.append(f"(assert-true {scm(name)} (fails? (lambda () {expr})))")


def sec(t):
    out.append("")
    out.append(f";; --- {t} " + "-" * max(4, 68 - len(t)))


def base(n, b):
    if n == 0:
        return "0"
    d = "0123456789abcdefghijklmnopqrstuvwxyz"
    s = ""
    neg = n < 0
    n = abs(n)
    while n:
        s = d[n % b] + s
        n //= b
    return "-" + s if neg else s


def quot(a, b):
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q


def rem(a, b):
    return a - b * quot(a, b)


sec("reading and writing")
same("a literal past 2^100", "1267650600228229401496703205376", B)
same("a negative literal", "-1267650600228229401496703205377", -B - 1)
same("a literal with a plus sign", "+1267650600228229401496703205376", B)
same(
    "string->number",
    '(string->number "123456789012345678901234567890")',
    123456789012345678901234567890,
)
same(
    "string->number in hex",
    '(string->number "FFFFffffffffffffffffffff" 16)',
    int("f" * 24, 16),
)
same("and in binary", '(string->number "-1' + "0" * 80 + '" 2)', -(2**80))
false(
    "not a number: trailing junk", '(string->number "123456789012345678901234567890x")'
)
eq("number->string", "(number->string big)", str(B))
eq(
    "number->string in hex, lower case",
    "(number->string (- big 1) 16)",
    base(B - 1, 16),
)
eq("and in base 36", "(number->string (expt 7 50) 36)", base(7**50, 36))
eq("and negative in binary", "(number->string (- (expt 2 70)) 2)", base(-(2**70), 2))
same(
    "write and read round-trip",
    "(string->number (number->string (expt 3 200)))",
    3**200,
)

sec("the invariant: an integer that fits is a fixnum")
same("a bignum result back in range is a fixnum", "(- (+ big 1) big)", 1)
same("(* big 0) is the fixnum 0", "(* big 0)", 0)
same("quotient back into range", "(quotient big (expt 2 60))", 2**40)
same("2^47 - 1 from bignums", "(- (expt 2 47) 1)", F)
same("-2^47 from a bignum", "(- (expt 2 47))", -(2**47))
same("exact of a flonum in range", "(exact 1e10)", 10**10)

sec("arithmetic")
same("+", "(+ big big 1)", 2 * B + 1)
same("+ across the fixnum boundary", f"(+ {F} {F} {F})", 3 * F)
same("-", "(- big (expt 2 99) 1)", B - 2**99 - 1)
same("unary -", "(- big)", -B)
same("*", "(* big big)", B * B)
same("* of many fixnums past int64", "(* 4294967296 4294967296 4294967296)", 2**96)
same("* mixed signs", "(* (- big) 3 -5)", B * 15)
same("square", "(square (- big))", B * B)
same("abs", "(abs (- big))", B)
same("expt", "(expt 3 200)", 3**200)
same("expt of a negative base", "(expt -7 41)", (-7) ** 41)
same("expt of a bignum base", "(expt big 3)", B**3)
same("sqrt of an exact square is exact", "(sqrt (expt 3 200))", 3**100)
same(
    "sqrt of a non-square is a flonum",
    "(sqrt (+ (expt 3 200) 1))",
    math.sqrt(float(3**200 + 1)),
)
same("max with a flonum is inexact", "(max big 1.0)", float(B))
same("min of exact integers", "(min big (- big) 7)", -B)
same("floor of a bignum is itself", "(floor big)", B)
same("round of a bignum is itself", "(round (- big))", -B)
same("truncate of a bignum is itself", "(truncate big)", B)

sec("quotient, remainder, modulo, in every sign")
for a, b in [
    (B + 7, 3),
    (-(B + 7), 3),
    (B + 7, -3),
    (-(B + 7), -3),
    (B * B + 5, B),
    (-(B * B + 5), B),
    (B * B + 5, -B),
]:
    sa = str(a)
    sb = str(b)
    same(
        f"quotient {'-' if a < 0 else '+'}/{'-' if b < 0 else '+'}{' (big divisor)' if abs(b) > 2**47 else ''}",
        f"(quotient {sa} {sb})",
        quot(a, b),
    )
    same(
        f"remainder {'-' if a < 0 else '+'}/{'-' if b < 0 else '+'}{' (big divisor)' if abs(b) > 2**47 else ''}",
        f"(remainder {sa} {sb})",
        rem(a, b),
    )
    same(
        f"modulo {'-' if a < 0 else '+'}/{'-' if b < 0 else '+'}{' (big divisor)' if abs(b) > 2**47 else ''}",
        f"(modulo {sa} {sb})",
        a % b,
    )
same(
    "an inexact divisor gives an inexact quotient", "(quotient big 4.0)", float(B // 4)
)
fails("quotient by zero", "(quotient big 0)")
fails("modulo by an exact zero", "(modulo big 0)")

sec("gcd, lcm, parity")
same("gcd", "(gcd big (expt 6 40))", math.gcd(B, 6**40))
same("gcd of a negative", "(gcd (- big) (expt 10 40))", math.gcd(B, 10**40))
same("lcm", "(lcm (expt 2 70) (expt 3 50))", 2**70 * 3**50)
same("gcd with an inexact operand is inexact", "(gcd big 6.0)", 2.0)
true("even?", "(even? big)")
true("odd?", "(odd? (+ big 1))")
false("even? of an odd negative", "(even? (- -1 big))")

sec("conversion to inexact rounds to nearest, ties to even")
same("2^53 + 1 rounds to even, down", "(inexact (+ (expt 2 53) 1))", float(2**53 + 1))
same("2^53 + 3 rounds to even, up", "(inexact (+ (expt 2 53) 3))", float(2**53 + 3))
same("2^54 + 3 rounds up", "(inexact (+ (expt 2 54) 3))", float(2**54 + 3))
same(
    "past the halfway point by a far bit (sticky)",
    "(inexact (+ (expt 2 100) (expt 2 47) 1))",
    float(2**100 + 2**47 + 1),
)
same(
    "exactly halfway, odd mantissa: up",
    "(inexact (+ (expt 2 100) (expt 2 47) (expt 2 48)))",
    float(2**100 + 2**47 + 2**48),
)
same("a negative bignum", "(inexact (- (+ (expt 2 53) 3)))", -float(2**53 + 3))
same(
    "the largest double",
    "(inexact (- (expt 2 1024) (expt 2 971)))",
    float(2**1024 - 2**971),
)
try:
    float(2**1024 - 2**970)
    raise SystemExit("expected overflow")
except OverflowError:
    pass
same(
    "halfway above the largest double rounds to infinity",
    "(inexact (- (expt 2 1024) (expt 2 970)))",
    float("inf"),
)
same("exact of 1e300 is its exact value", "(exact 1e300)", int(1e300))
same("exact of -2^80 as a flonum", "(exact (- (expt 2.0 80)))", -(2**80))
same("+ with a flonum is inexact", "(+ big 0.5)", float(B) + 0.5)
same("* with a flonum is inexact", "(* 1.5 big)", 1.5 * float(B))

sec("comparison is exact, so = and < are transitive (R7RS 6.2.6)")
true(
    "the R7RS example: (- (inexact big) 1) = (inexact big), in floating point",
    "(= (- (inexact (expt 2 1000)) 1) (inexact (expt 2 1000)))",
)
false(
    "but (inexact big) is not = (+ big 1)",
    "(= (inexact (expt 2 1000)) (+ (expt 2 1000) 1))",
)
true("(inexact big) = big", "(= (inexact (expt 2 1000)) (expt 2 1000))")
true("< against a flonum just below", "(< (inexact (expt 2 100)) (+ (expt 2 100) 1))")
# Past 2^53 a double has no fraction to compare across; just past 2^47,
# where bignums start, it still does.
false(
    "a bignum is not = to a flonum with a fraction", "(= (expt 2 48) 281474976710656.5)"
)
true("and is < it", "(< (expt 2 48) 281474976710656.5)")
true("and the next bignum is > it", "(> (+ (expt 2 48) 1) 281474976710656.5)")
true(
    "negative: < the flonum just above", "(< (- (+ (expt 2 48) 1)) -281474976710656.5)"
)
true("a bignum < +inf.0", "(< big (/ 1.0 0.0))")
true("a negative bignum > -inf.0", "(> (- big) (/ -1.0 0.0))")
false("nothing is = to a NaN", "(= big (- (/ 1.0 0.0) (/ 1.0 0.0)))")
true("a chain", "(< -1e300 (- big) -5 0 5 big 1e300)")
true("<= with equal bignums", "(<= big (expt 2 100) (+ big 1))")

sec("equivalence and lookup: bignums by value")
true("eqv? of equal bignums", "(eqv? big (expt 2 100))")
false("eqv? of a bignum and its flonum", "(eqv? big (inexact big))")
true("equal? inside lists", "(equal? (list big 1) (list (expt 2 100) 1))")
true("memv", "(pair? (memv (expt 2 100) (list 1 big 2)))")
true("assv", "(pair? (assv (expt 2 100) (list (cons big 'x))))")
out.append(
    "(assert-equal \"case matches a bignum\" 'found (case (expt 2 100) ((1267650600228229401496703205376) 'found) (else 'not)))"
)
out.append("(define bm (map-copy {}))")
out.append("(map-set! bm (expt 2 100) 'a)")
out.append(
    "(assert-equal \"a map finds a bignum key by value\" 'a (map-ref bm (* (expt 2 50) (expt 2 50)) 'missing))"
)
out.append(
    "(assert-equal \"and not its negation\" 'missing (map-ref bm (- (expt 2 100)) 'missing))"
)
out.append("(define bm2 (map-copy {}))")
out.append(
    "(let loop ((i 0)) (if (< i 100) (begin (map-set! bm2 (+ (expt 2 80) i) i) (loop (+ i 1)))))"
)
out.append(
    '(assert-equal "and once the map is indexed" 57 (map-ref bm2 (+ (expt 2 80) 57) \'missing))'
)
out.append("(map-set! bm2 (+ (expt 2 80) 57) 'again)")
out.append(
    '(assert-equal "setting an equal key replaces, not adds" 100 (map-count bm2))'
)

sec("the bitwise family and ash (SRFI 151: two's complement, any width)")
same("and", "(bitwise-and big (- big 1))", B & (B - 1))
same(
    "and with a negative",
    "(bitwise-and (- big) (- (expt 2 120) 1))",
    (-B) & (2**120 - 1),
)
same("ior", "(bitwise-ior big 12345)", B | 12345)
same("xor of a negative", "(bitwise-xor (- big) 1)", (-B) ^ 1)
same("xor of two negatives", "(bitwise-xor (- big) (- (expt 3 70)))", (-B) ^ (-(3**70)))
same("not", "(bitwise-not big)", ~B)
same("ash left", "(ash 3 200)", 3 << 200)
same("ash right", "(ash big -98)", B >> 98)
same("ash right of a negative floors", "(ash (- (+ big 1)) -99)", (-(B + 1)) >> 99)
same("ash right past every bit of a negative", "(ash (- big) -500)", -1)
same("ash by a huge negative count", "(ash big (- (expt 2 40)))", 0)
same("u32 takes the low 32 bits", "(u32 (+ big 5))", 5)
same("u32 of a negative bignum", "(u32 (- big))", (-B) % 2**32)

sec("predicates")
true("number?", "(number? big)")
true("integer?", "(integer? big)")
true("exact?", "(exact? big)")
true("exact-integer?", "(exact-integer? big)")
true("rational?", "(rational? big)")
false("inexact?", "(inexact? big)")
true("finite?", "(finite? big)")
false("zero?", "(zero? big)")
true("negative?", "(negative? (- big))")

sec("the math library takes a bignum as a real")
true(
    "log of a bignum past the double range is finite",
    "(< (abs (- (log (expt 10 400)) (* 400 (log 10)))) 1e-9)",
)
true("sin of a bignum is a number", "(real? (sin big))")
true(
    "exp of a small bignum's log",
    "(< (abs (- (exp (log big)) (inexact big))) (* 1e-12 (inexact big)))",
)

sec("sizes vxs refuses rather than attempts")
fails("expt past 2^27 bits", "(expt 3 (expt 2 30))")
fails("expt to a bignum power", "(expt 2 big)")
fails("ash left past 2^27 bits", "(ash 1 (expt 2 40))")
out.append(
    '(assert-equal "0, 1 and -1 to a bignum power need no digits" \'(0 1 -1) (list (expt 0 big) (expt 1 big) (expt -1 (+ big 1))))'
)

print("\n".join(out))
