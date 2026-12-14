#pragma once

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>

namespace vxs {

//=============================================================================
// 64-Bit NaN-Boxed Value Representation
//
// Layout of 64-bit words:
//
// Double:   Any 64-bit IEEE-754 float where (bits & QNAN_MASK) != QNAN_MASK
//
// Tags (Upper 16 bits = 0xFFF8..0xFFFF) — the 3 tag bits available above the
// quiet-NaN boundary, so there is no room for a 9th top-level tag, and all
// eight are taken. Infrequently-tested scalars (CHAR, UNSPECIFIED, EOF)
// share TAG_SMALL and are disambiguated by a sub-tag in bits 32-39, leaving
// NIL/FALSE/TRUE as single-comparison top-level tags for the fast path.
//
// 0xFFF8: NIL          (empty list '())
// 0xFFF9: FALSE        (#f)
// 0xFFFA: TRUE         (#t)
// 0xFFFB: SMALL        (sub-tag in bits 32-39: CHAR/UNSPECIFIED/EOF; payload in bits 0-31)
// 0xFFFC: MACHINE      (sub-tag in bits 32-39: U32/I32/F32/M31; the 32-bit value in bits 0-31)
// 0xFFFD: SYMBOL       (lower 32 bits = uint32_t symbol ID)
// 0xFFFE: FIXNUM       (lower 48 bits = a signed integer, two's complement)
// 0xFFFF: POINTER      (lower 48 bits = heap Cell* address)
//=============================================================================

struct Value {
  uint64_t raw;

  // Constants
  static constexpr uint64_t QNAN_MASK = 0xFFF8000000000000ULL;
  static constexpr uint64_t TAG_MASK = 0xFFFF000000000000ULL;
  static constexpr uint64_t PTR_MASK = 0x0000FFFFFFFFFFFFULL;
  static constexpr uint64_t INT_MASK = 0x00000000FFFFFFFFULL; // symbol ids
  static constexpr uint64_t FIXNUM_MASK = 0x0000FFFFFFFFFFFFULL;

  // A fixnum holds any integer in [-2^47, 2^47). The invariant every
  // constructor of an exact integer keeps: an integer that fits here IS a
  // fixnum, never a flonum and (from step 4) never a bignum, so eqv? and
  // hashing can compare fixnums by their bits.
  static constexpr int64_t FIXNUM_MAX = (int64_t{1} << 47) - 1;
  static constexpr int64_t FIXNUM_MIN = -(int64_t{1} << 47);
  static constexpr bool fits_fixnum(int64_t i) { return i >= FIXNUM_MIN && i <= FIXNUM_MAX; }

  static constexpr uint64_t TAG_NIL = 0xFFF8000000000000ULL;
  static constexpr uint64_t TAG_FALSE = 0xFFF9000000000000ULL;
  static constexpr uint64_t TAG_TRUE = 0xFFFA000000000000ULL;
  static constexpr uint64_t TAG_SMALL = 0xFFFB000000000000ULL;
  static constexpr uint64_t TAG_SYMBOL = 0xFFFD000000000000ULL;
  static constexpr uint64_t TAG_INT = 0xFFFE000000000000ULL;
  static constexpr uint64_t TAG_PTR = 0xFFFF000000000000ULL;
  static constexpr uint64_t KEYWORD_BIT = 0x0000000080000000ULL;

  // TAG_SMALL sub-tags (bits 32-39) and payload (bits 0-31)
  static constexpr uint64_t SMALL_SUBTAG_MASK = 0x000000FF00000000ULL;
  static constexpr uint64_t SMALL_PAYLOAD_MASK = 0x00000000FFFFFFFFULL;
  static constexpr uint64_t SMALL_CHAR = 0x0000000000000000ULL;
  static constexpr uint64_t SMALL_UNDEF = 0x0000000100000000ULL;
  static constexpr uint64_t SMALL_EOF = 0x0000000200000000ULL;

  // Machine numbers: the scalar types of the GPU targets, u32, i32 and f32,
  // each an unboxed 32-bit value. They are numbers of their own, not
  // members of the exact/inexact tower: arithmetic stays within one type
  // (wrapping for u32 and i32, rounding to f32 for f32), and mixing types
  // is an error. Every typed-array element type has its scalar type here
  // (f64's is the flonum).
  static constexpr uint64_t TAG_MACHINE = 0xFFFC000000000000ULL;
  static constexpr uint64_t MACHINE_U32 = 0x0000000000000000ULL;
  static constexpr uint64_t MACHINE_I32 = 0x0000000100000000ULL;
  static constexpr uint64_t MACHINE_F32 = 0x0000000200000000ULL;
  // An element of the prime field of order p = 2^31 - 1, held as its
  // representative in [0, p). Not a number of the tower and not a machine
  // number: it has no order, and mixes with nothing. It shares the tag
  // because it is a 32-bit value too.
  static constexpr uint64_t MACHINE_M31 = 0x0000000300000000ULL;
  static constexpr uint32_t M31_P = 0x7FFFFFFFu;

  // Constructors
  constexpr Value() : raw(TAG_SMALL | SMALL_UNDEF) {}
  constexpr explicit Value(uint64_t r) : raw(r) {}

  // Double
  static inline Value from_double(double d) {
    uint64_t bits;
    std::memcpy(&bits, &d, sizeof(bits));
    // EVERY NaN becomes the one canonical NaN. This is the invariant the
    // whole representation rests on: the tag space 0xFFF8-0xFFFF IS the
    // negative-quiet-NaN range, so a NaN that reaches storage unchanged
    // does not merely misprint — it becomes another type.
    //
    //   0xFFF8  the empty list        0xFFFE  an integer
    //   0xFFF9  #f                    0xFFFF  a POINTER, dereferenced
    //
    // The previous test required the exponent to be all ones AND the quiet
    // bit to be CLEAR, so it caught only SIGNALLING NaNs and let every
    // quiet one through untouched. It also never masked the sign.
    //
    // On arm64 0.0/0.0 yields +qNaN (0x7FF8...), which is harmless, so the
    // suite was green on a Mac and red on x86-64 — where 0.0/0.0 yields
    // 0xFFF8000000000000, bit-identical to the empty list. The dangerous
    // half was never architecture-specific though: any :f64 view over
    // bytes could produce 0xFFFF... and segfault on the read, and
    // gpu-buffer-read hands back device bytes a program may view that way.
    //
    // std::isnan rather than a bit test, because the bit test is the thing
    // that was wrong twice.
    if (std::isnan(d)) {
      bits = 0x7FF8000000000000ULL;
    }
    return Value(bits);
  }

  // Integer
  // Integer. The caller guarantees the range; an integer that may not fit
  // goes through vxs_integer() (vx_vm.h), which falls back past it.
  static constexpr inline Value from_int(int64_t i) {
    assert(fits_fixnum(i) && "from_int() past the fixnum range");
    return Value(TAG_INT | (static_cast<uint64_t>(i) & FIXNUM_MASK));
  }

  // Pointer
  template <typename T> static inline Value from_ptr(const T *ptr) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    assert((p & ~PTR_MASK) == 0 && "Pointer must fit in 48 bits");
    return Value(TAG_PTR | static_cast<uint64_t>(p));
  }

  // Symbol ID
  static constexpr inline Value from_symbol_id(uint32_t sym_id) {
    return Value(TAG_SYMBOL | (static_cast<uint64_t>(sym_id) & ~KEYWORD_BIT));
  }

  // Keyword ID
  static constexpr inline Value from_keyword_id(uint32_t kw_id) {
    return Value(TAG_SYMBOL | KEYWORD_BIT |
                 (static_cast<uint64_t>(kw_id) & ~KEYWORD_BIT));
  }

  // Character
  static constexpr inline Value from_char(char c) {
    return Value(TAG_SMALL | SMALL_CHAR | static_cast<uint64_t>(static_cast<uint8_t>(c)));
  }

  // Machine numbers
  static constexpr inline Value from_u32(uint32_t x) {
    return Value(TAG_MACHINE | MACHINE_U32 | x);
  }
  static constexpr inline Value from_i32(int32_t x) {
    return Value(TAG_MACHINE | MACHINE_I32 | static_cast<uint32_t>(x));
  }
  // Every f32 NaN becomes the one canonical NaN, as every flonum NaN does,
  // so that eqv? and hashing, which compare bits, treat NaNs alike.
  static inline Value from_f32(float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    if (std::isnan(f)) bits = 0x7FC00000u;
    return Value(TAG_MACHINE | MACHINE_F32 | bits);
  }

  // r must already be reduced, in [0, p): equal elements are equal bits.
  static inline Value from_m31(uint32_t r) {
    assert(r < M31_P && "from_m31() of an unreduced value");
    return Value(TAG_MACHINE | MACHINE_M31 | r);
  }

  // Booleans
  static constexpr inline Value from_bool(bool b) {
    return b ? Value(TAG_TRUE) : Value(TAG_FALSE);
  }

  // Singletons
  static constexpr inline Value nil() { return Value(TAG_NIL); }
  static constexpr inline Value boolean_true() { return Value(TAG_TRUE); }
  static constexpr inline Value boolean_false() { return Value(TAG_FALSE); }
  static constexpr inline Value unspecified() { return Value(TAG_SMALL | SMALL_UNDEF); }
  static constexpr inline Value eof_obj() { return Value(TAG_SMALL | SMALL_EOF); }

  // Predicates
  inline bool is_double() const { return (raw & QNAN_MASK) != QNAN_MASK; }

  inline bool is_int() const { return (raw & TAG_MASK) == TAG_INT; }

  inline bool is_char() const {
    return (raw & TAG_MASK) == TAG_SMALL && (raw & SMALL_SUBTAG_MASK) == SMALL_CHAR;
  }

  inline char as_char() const { return static_cast<char>(raw & 0xFF); }

  // A fixnum or a flonum. Not "a number": a bignum is a heap object this
  // header cannot see, so primitives ask vxs_is_number() (vx_vm.h).
  inline bool is_immediate_number() const { return is_int() || is_double(); }

  // A value under the machine tag: a machine number or an m31 element.
  inline bool has_machine_tag() const { return (raw & TAG_MASK) == TAG_MACHINE; }
  // A machine number: u32, i32 or f32. Not an m31 element.
  inline bool is_machine() const { return has_machine_tag() && (raw & SMALL_SUBTAG_MASK) != MACHINE_M31; }
  inline bool is_m31() const { return (raw & (TAG_MASK | SMALL_SUBTAG_MASK)) == (TAG_MACHINE | MACHINE_M31); }
  inline uint32_t as_m31() const { assert(is_m31()); return static_cast<uint32_t>(raw); }
  inline bool is_u32() const { return (raw & (TAG_MASK | SMALL_SUBTAG_MASK)) == (TAG_MACHINE | MACHINE_U32); }
  inline bool is_i32() const { return (raw & (TAG_MASK | SMALL_SUBTAG_MASK)) == (TAG_MACHINE | MACHINE_I32); }
  inline bool is_f32() const { return (raw & (TAG_MASK | SMALL_SUBTAG_MASK)) == (TAG_MACHINE | MACHINE_F32); }
  // The sub-tag of a machine number: MACHINE_U32, MACHINE_I32 or MACHINE_F32.
  inline uint64_t machine_type() const { return raw & SMALL_SUBTAG_MASK; }
  inline uint32_t machine_bits() const { return static_cast<uint32_t>(raw); }
  inline uint32_t as_u32() const { assert(is_u32()); return static_cast<uint32_t>(raw); }
  inline int32_t as_i32() const { assert(is_i32()); return static_cast<int32_t>(static_cast<uint32_t>(raw)); }
  inline float as_f32() const {
    assert(is_f32());
    const uint32_t bits = static_cast<uint32_t>(raw);
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
  }

  inline bool is_ptr() const { return (raw & TAG_MASK) == TAG_PTR; }

  inline bool is_symbol() const {
    return (raw & TAG_MASK) == TAG_SYMBOL && !(raw & KEYWORD_BIT);
  }

  inline bool is_keyword() const {
    return (raw & TAG_MASK) == TAG_SYMBOL && (raw & KEYWORD_BIT);
  }

  inline bool is_bool() const { return raw == TAG_FALSE || raw == TAG_TRUE; }

  inline bool is_true() const { return raw != TAG_FALSE; }

  inline bool is_false() const { return raw == TAG_FALSE; }

  inline bool is_nil() const { return raw == TAG_NIL; }

  inline bool is_unspecified() const { return raw == (TAG_SMALL | SMALL_UNDEF); }

  inline bool is_eof() const { return raw == (TAG_SMALL | SMALL_EOF); }

  // Unboxers
  inline double as_double() const {
    assert(is_double() && "Value is not a double");
    double d;
    std::memcpy(&d, &raw, sizeof(d));
    return d;
  }

  // as_int() and as_immediate_real() are total over is_immediate_number()
  // and refuse
  // anything else. They used to return 0 and 0.0 for a non-number, which
  // turned every unchecked call site into a source of plausible wrong
  // answers. A primitive reading an argument should use vxs_real_arg,
  // vxs_index_arg or vxs_count_arg (vx_vm.cpp), which report a contract
  // violation instead of reaching this assert.
  //
  // as_int() of a flonum truncates toward zero, saturating at the int64
  // range and giving 0 for a NaN, because a plain cast of those is
  // undefined behaviour. A primitive that must refuse a non-integral or
  // out-of-range flonum checks before it gets here.
  inline int64_t as_int() const {
    if (is_int())
      // Shift the 48-bit payload up to the top and back down, which
      // sign-extends it.
      return static_cast<int64_t>(raw << 16) >> 16;
    if (is_double()) {
      double d = as_double();
      if (std::isnan(d)) return 0;
      if (d >= 9223372036854775807.0) return INT64_MAX;
      if (d <= -9223372036854775808.0) return INT64_MIN;
      return static_cast<int64_t>(d);
    }
    assert(false && "as_int() on a non-number");
    return 0;
  }

  inline double as_immediate_real() const {
    if (is_int())
      return static_cast<double>(as_int());
    if (is_double())
      return as_double();
    assert(false && "as_immediate_real() on a non-number");
    return 0.0;
  }

  template <typename T> inline T *as_ptr() const {
    assert(is_ptr() && "Value is not a pointer");
    return reinterpret_cast<T *>(raw & PTR_MASK);
  }

  inline uint32_t as_symbol_id() const {
    assert(is_symbol() && "Value is not a symbol");
    return static_cast<uint32_t>(raw & ~KEYWORD_BIT & INT_MASK);
  }

  inline uint32_t as_keyword_id() const {
    assert(is_keyword() && "Value is not a keyword");
    return static_cast<uint32_t>(raw & ~KEYWORD_BIT & INT_MASK);
  }

  inline bool as_bool() const {
    assert(is_bool() && "Value is not a boolean");
    return raw == TAG_TRUE;
  }

  // Equality
  inline bool operator==(const Value &o) const { return raw == o.raw; }

  inline bool operator!=(const Value &o) const { return raw != o.raw; }
};

static_assert(sizeof(Value) == 8, "Value must be exactly 8 bytes (64 bits)");
static_assert(std::is_trivially_copyable_v<Value>,
              "Value must be trivially copyable for register/memcpy speed");

} // namespace vxs
