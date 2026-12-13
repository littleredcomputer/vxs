# libtommath, vendored

- Version: 1.3.0 (27 March 2024)
- Source: https://github.com/libtom/libtommath/releases/download/v1.3.0/ltm-1.3.0.tar.xz
- SHA-256 of that tarball: `296272d93435991308eb73607600c034b558807a07e829e751142e65ccfa9d08`
- License: public domain (the Unlicense); see `LICENSE` here. It puts no
  conditions on vxs, which is MIT.
- What was copied: every `*.c` and `*.h` at the top of the release, and
  `LICENSE`, unchanged. Nothing else (demos, docs, build files).

The `.c` files are compiled as C++, as one unit, by `src/vx_tommath_unity.inc`,
which `src/vx_vm.cpp` includes at its end; regenerate its list of includes
if this directory is replaced. libtommath is used by `src/vx_heap.h` (the
bignum object), `src/vx_vm.h` (conversions and helpers) and the numeric
primitives in `src/vx_vm.cpp`, and nowhere else, so that another bignum
library (GMP, say) can replace it if a measured workload asks for one.

Why libtommath rather than mini-gmp: mini-gmp is LGPLv3/GPLv2+, which would
put LGPL obligations on every vxs binary. libtommath has what vxs needs
(two's-complement bitwise operations, radix conversion, square roots,
gcd and lcm) and Karatsuba and Toom-3 multiplication, which mini-gmp
lacks. GMP's assembly kernels would not reach the wasm build in any case.

Two things in it that vxs does not use: `mp_set_double` disables itself
when compiled as C++ (its IEEE-754 test looks at a C macro), and
`mp_get_double` is not promised to round to nearest. vxs converts between
bignums and doubles itself (`vxs_bignum_to_double`, `vxs_double_to_mp`).
