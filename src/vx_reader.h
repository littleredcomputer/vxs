#pragma once

#include "vx_heap.h"
#include "vx_value.h"
#include "vx_vm.h"
#include <cctype>
#include <cerrno>
#include <cstring>
#include <climits>
#include <sstream>
#include <string_view>

namespace vxs {

// A malformed source text, reported rather than absorbed.
//
// It derives from std::runtime_error, so every existing catch site — the
// wasm eval entry points and main.cpp's top-level eval_string — already
// unwinds it correctly and the VM stays usable afterward. That last part
// is the whole point: a typo must cost you the form you typed, not the
// session you typed it into.
//
// Deliberately NOT RaiseEscape. That type is raise/guard's, and its
// payload lives in VM::in_flight_raises, which the reader has no business
// pushing to; a syntax fault is also not a condition a running program
// should be able to intercept, since by definition there is no program.
struct ReaderError : std::runtime_error {
  explicit ReaderError(const std::string &msg) : std::runtime_error(msg) {}
};

//=============================================================================
// Scheme S-Expression Reader / Lexer
//=============================================================================
class Reader {
public:
  // `program` is true for program text, whose string literals are immutable
  // constants (R7RS section 3.4). `read` passes false: R7RS makes the objects
  // that a procedure returns mutable, and read is a procedure.
  Reader(VM &vm, std::string_view source, bool program = true)
      : vm(vm), src(source), cursor(0), program(program) {}

  Value read_all_forms() {
    GCGuard guard(vm.heap);
    std::vector<Value> forms;
    while (true) {
      skip_whitespace_and_comments();
      if (is_at_end())
        break;
      forms.push_back(read_form());
    }
    if (forms.empty())
      return Value::nil();
    if (forms.size() == 1)
      return forms[0];

    // Wrap multiple forms in (begin ...)
    Value begin_sym = Value::from_symbol_id(vm.intern("begin"));
    Value list = Value::nil();
    for (auto it = forms.rbegin(); it != forms.rend(); ++it) {
      list = vm.heap.cons(*it, list);
    }
    return vm.heap.cons(begin_sym, list);
  }

  Value read_form() {
    GCGuard guard(vm.heap);
    skip_whitespace_and_comments();
    if (is_at_end())
      return Value::eof_obj();

    char c = peek();

    // Quotes and abbreviations
    if (c == '\'') {
      advance();
      return make_quote("quote", read_form());
    }
    if (c == '`') {
      advance();
      return make_quote("quasiquote", read_form());
    }
    if (c == ',') {
      advance();
      if (peek() == '@') {
        advance();
        return make_quote("unquote-splicing", read_form());
      }
      return make_quote("unquote", read_form());
    }

    // List
    if (c == '(') {
      return read_list();
    }

    // Bracketed Vector [ ... ]
    if (c == '[') {
      return read_bracket_vector();
    }

    // Braced Map { ... }
    if (c == '{') {
      return read_brace_map();
    }

    // Character literal #\c, #\space, #\newline, etc.
    if (c == '#' && peek_next() == '\\') {
      advance(); // hash
      advance(); // backslash
      if (is_at_end())
        return Value::from_char('\0');
      // The character immediately after #\ is always the literal itself —
      // #\; #\( #\) #\space all just mean "that character" — regardless
      // of whether it looks like a delimiter elsewhere in the grammar.
      // Only when it's alphabetic can it possibly be the start of a
      // multi-character name like #\space or #\newline, so only then do
      // we keep scanning. (Previously the scan loop excluded delimiter
      // characters up front, so #\; produced an empty name — undefined
      // behavior on name[0] — and never consumed the ';', which then got
      // swallowed as a line comment by the next read, eating everything
      // up to the next newline including any closing parens.)
      size_t start = cursor;
      char first = advance();
      if (std::isalpha(static_cast<unsigned char>(first))) {
        while (!is_at_end() && std::isalnum(static_cast<unsigned char>(peek()))) {
          advance();
        }
      }
      std::string_view name = src.substr(start, cursor - start);
      if (name.size() > 1) {
        // R7RS's #\x41, by its hex code. A char is a byte here, so a code
        // above #\xff has no char; in a string, \x3bb; is λ's UTF-8 bytes.
        if ((name[0] == 'x' || name[0] == 'X') && is_hex(name.substr(1))) {
          unsigned long code = std::strtoul(std::string(name.substr(1)).c_str(), nullptr, 16);
          if (name.size() > 7 || code > 0xff)
            fault(start - 2, "#\\" + std::string(name) + ": a char is a byte, and this is past #\\xff");
          return Value::from_char(static_cast<char>(code));
        }
        // R7RS's names. Case-insensitive, as in R4RS, unlike everything
        // else in this dialect.
        static const std::pair<const char *, char> names[] = {
            {"space", ' '},     {"newline", '\n'}, {"tab", '\t'},     {"return", '\r'},
            {"alarm", '\a'},    {"backspace", '\b'}, {"delete", '\x7f'}, {"escape", '\x1b'},
            {"null", '\0'}};
        for (const auto &[n, c] : names)
          if (iequals(name, n)) return Value::from_char(c);
        // #\ab used to be #\a, and the b vanished.
        fault(start - 2, "unknown character name #\\" + std::string(name));
      }
      return Value::from_char(name[0]);
    }

    // Vector #( ... )
    if (c == '#' && peek_next() == '(') {
      advance(); // #
      advance(); // (
      return read_vector();
    }

    // Set #{ ... }, the set literal of EDN. It reads as the list (set ...),
    // as 'x reads as (quote x): vxs has no set type, and a quoted EDN form
    // carries its sets as data. It used to read as the symbol # and then a
    // map, with no error.
    if (c == '#' && peek_next() == '{') {
      advance(); // #
      advance(); // {
      return read_set();
    }

    // String
    if (c == '"') {
      return read_string();
    }

    // Atom (number, boolean, character, symbol, keyword)
    return read_atom();
  }

private:
  // Reports a fault at a byte offset, as line:column.
  //
  // The line and column are recomputed by walking the source from the
  // start, which is linear — and free, because this runs exactly once,
  // on the way out. Tracking a line counter through every advance() to
  // save a walk that only ever happens when the program is already
  // wrong would be paying on the fast path for the slow one.
  [[noreturn]] void fault(size_t at, const std::string &what) const {
    size_t line = 1, col = 1;
    for (size_t i = 0; i < at && i < src.size(); ++i) {
      if (src[i] == '\n') { line++; col = 1; } else { col++; }
    }
    std::ostringstream os;
    os << "read error at line " << line << ", column " << col << ": " << what;
    throw ReaderError(os.str());
  }

  static inline bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i])))
        return false;
    }
    return true;
  }

  inline bool is_at_end() const { return cursor >= src.size(); }

  inline char peek() const {
    if (is_at_end())
      return '\0';
    return src[cursor];
  }

  inline char peek_next() const {
    if (cursor + 1 >= src.size())
      return '\0';
    return src[cursor + 1];
  }

  inline char advance() { return src[cursor++]; }

  void skip_whitespace_and_comments() {
    while (!is_at_end()) {
      char c = peek();
      if (std::isspace(static_cast<unsigned char>(c))) {
        advance();
      } else if (c == ';') {
        // Comment until newline
        while (!is_at_end() && peek() != '\n') {
          advance();
        }
      } else {
        break;
      }
    }
  }

  Value make_quote(const char *quote_name, Value inner) {
    Value sym = Value::from_symbol_id(vm.intern(quote_name));
    return vm.heap.cons(sym, vm.heap.cons(inner, Value::nil()));
  }

  Value read_list() {
    const size_t open_at = cursor;
    advance(); // '('
    skip_whitespace_and_comments();
    if (peek() == ')') {
      advance();
      return Value::nil();
    }

    std::vector<Value> elements;
    Value tail = Value::nil();
    bool is_dotted = false;
    bool closed = false;

    while (!is_at_end()) {
      skip_whitespace_and_comments();
      if (peek() == ')') {
        advance();
        closed = true;
        break;
      }

      // Check for dotted pair '.'
      if (peek() == '.' &&
          std::isspace(static_cast<unsigned char>(peek_next()))) {
        advance(); // '.'
        skip_whitespace_and_comments();
        tail = read_form();
        is_dotted = true;
        skip_whitespace_and_comments();
        if (peek() == ')') {
          advance();
          closed = true;
        }
        break;
      }

      elements.push_back(read_form());
    }

    // THE SILENT ONE. This loop used to end on is_at_end() and return the
    // elements it had, which is a perfectly well-formed list — so a file
    // missing one ')' did not fail to load, it loaded something else, and
    // the only symptom was an expression sitting one level deeper than it
    // was written. Nothing downstream can detect that, because by then it
    // is indistinguishable from what you meant to type.
    if (!closed)
      fault(open_at, "'(' is never closed");

    Value result = is_dotted ? tail : Value::nil();
    for (auto it = elements.rbegin(); it != elements.rend(); ++it) {
      result = vm.heap.cons(*it, result);
    }
    return result;
  }

  // [e1 e2 ...] desugars to a (%bracket-vector e1 e2 ...) call form, NOT a
  // literal ObjVector like read_vector() below builds for #(...) —
  // deliberately: Clojure-style bracket vectors evaluate their elements
  // when used as an expression (e.g. `[(v 1) (:y a)]`), unlike R4RS's
  // self-evaluating #(...) vectors. %bracket-vector is a reserved alias
  // for the `vector` procedure (see vx_vm.cpp) rather than the symbol
  // `vector` itself, so that a user's own quoted list headed by the
  // ordinary symbol `vector` (e.g. `'vector`, `'(vector 1 2)`) can't be
  // confused for a desugared bracket form. The compiler's
  // `quote`/`quasiquote`/`do`/`let` handling recognizes
  // (%bracket-vector ...)-headed lists specially and materializes a real
  // ObjVector (or binding list) out of them instead of leaving them as an
  // inert call form — see quote_materialize in vx_compiler.h.
  Value read_bracket_vector() {
    const size_t open_at = cursor;
    advance(); // '['
    skip_whitespace_and_comments();
    std::vector<Value> elements;
    bool closed = false;
    while (!is_at_end()) {
      skip_whitespace_and_comments();
      if (peek() == ']') {
        advance();
        closed = true;
        break;
      }
      elements.push_back(read_form());
    }
    if (!closed)
      fault(open_at, "'[' is never closed");
    Value list = Value::nil();
    for (auto it = elements.rbegin(); it != elements.rend(); ++it) {
      list = vm.heap.cons(*it, list);
    }
    Value vec_sym = Value::from_symbol_id(vm.intern("%bracket-vector"));
    return vm.heap.cons(vec_sym, list);
  }

  // {k1 v1 ...} desugars to a (%brace-map k1 v1 ...) call form — same
  // reasoning as read_bracket_vector above.
  Value read_brace_map() {
    const size_t open_at = cursor;
    advance(); // '{'
    skip_whitespace_and_comments();
    std::vector<Value> elements;
    bool closed = false;
    while (!is_at_end()) {
      skip_whitespace_and_comments();
      if (peek() == '}') {
        advance();
        closed = true;
        break;
      }
      elements.push_back(read_form());
    }
    if (!closed)
      fault(open_at, "'{' is never closed");
    // Refused here, where the literal is still in hand with its position:
    // an odd count used to reach the constructor and lose the unpaired key,
    // so {:a 1 :b} read as {:a 1} and nothing said so.
    if (elements.size() % 2 != 0)
      fault(open_at, "'{' needs key/value pairs, and the last key has no value");
    Value list = Value::nil();
    for (auto it = elements.rbegin(); it != elements.rend(); ++it) {
      list = vm.heap.cons(*it, list);
    }
    Value map_sym = Value::from_symbol_id(vm.intern("%brace-map"));
    return vm.heap.cons(map_sym, list);
  }

  Value read_vector() {
    // The caller consumed both '#' and '(' before handing over, so the
    // opening is two bytes back from here.
    const size_t open_at = cursor >= 2 ? cursor - 2 : 0;
    std::vector<Value> elements;
    bool closed = false;
    while (!is_at_end()) {
      skip_whitespace_and_comments();
      if (peek() == ')') {
        advance();
        closed = true;
        break;
      }
      elements.push_back(read_form());
    }
    if (!closed)
      fault(open_at, "'#(' is never closed");
    Value vec = vm.heap.make_vector(static_cast<uint32_t>(elements.size()));
    ObjVector *ov = vec.as_ptr<ObjVector>();
    for (size_t i = 0; i < elements.size(); ++i) {
      ov->set(static_cast<uint32_t>(i), elements[i]);
    }
    return vec;
  }

  Value read_set() {
    // The caller consumed both '#' and '{', so the opening is two bytes back.
    const size_t open_at = cursor >= 2 ? cursor - 2 : 0;
    std::vector<Value> elements;
    bool closed = false;
    while (!is_at_end()) {
      skip_whitespace_and_comments();
      if (peek() == '}') {
        advance();
        closed = true;
        break;
      }
      elements.push_back(read_form());
    }
    if (!closed)
      fault(open_at, "'#{' is never closed");
    Value list = Value::nil();
    for (auto it = elements.rbegin(); it != elements.rend(); ++it) {
      list = vm.heap.cons(*it, list);
    }
    return vm.heap.cons(Value::from_symbol_id(vm.intern("set")), list);
  }

  Value read_string() {
    const size_t open_at = cursor;
    advance(); // '"'
    std::string s;
    while (!is_at_end() && peek() != '"') {
      char c = advance();
      if (c == '\\' && !is_at_end()) {
        char esc = advance();
        if (esc == 'n')
          s += '\n';
        else if (esc == 't')
          s += '\t';
        else if (esc == 'r')
          s += '\r';
        else if (esc == '"')
          s += '"';
        else if (esc == '\\')
          s += '\\';
        else if (esc == 'a')
          s += '\a';
        else if (esc == 'b')
          s += '\b';
        else if (esc == 'x' || esc == 'X')
          read_hex_escape(s);
        else if (esc == ' ' || esc == '\t' || esc == '\n' || esc == '\r')
          skip_line_continuation(esc);
        else
          s += esc;
      } else {
        s += c;
      }
    }
    // An unterminated string used to swallow the entire rest of the file
    // and return it as a perfectly good string, so every definition after
    // the stray quote quietly vanished from the program.
    if (peek() != '"')
      fault(open_at, "string is never closed");
    advance();
    // In program text, a literal constant: immutable (R7RS section 3.4).
    return program ? vm.heap.make_immutable_string(s) : vm.heap.make_string(s);
  }

  static bool is_hex(std::string_view t) {
    if (t.empty()) return false;
    for (char c : t)
      if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    return true;
  }

  // \x<hex>; in a string: a code point, put in as its UTF-8 bytes, as a
  // literal λ in the source already is.
  void read_hex_escape(std::string &s) {
    const size_t at = cursor - 2;
    size_t start = cursor;
    while (!is_at_end() && std::isxdigit(static_cast<unsigned char>(peek()))) advance();
    std::string_view digits = src.substr(start, cursor - start);
    if (digits.empty() || is_at_end() || peek() != ';')
      fault(at, "a \\x escape in a string is hex digits and a ;, as \\x41;");
    advance(); // ';'
    unsigned long cp = digits.size() > 6 ? 0x110000 : std::strtoul(std::string(digits).c_str(), nullptr, 16);
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
      fault(at, "\\x" + std::string(digits) + "; is not a Unicode code point");
    if (cp < 0x80) {
      s += static_cast<char>(cp);
    } else if (cp < 0x800) {
      s += static_cast<char>(0xc0 | (cp >> 6));
      s += static_cast<char>(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
      s += static_cast<char>(0xe0 | (cp >> 12));
      s += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
      s += static_cast<char>(0x80 | (cp & 0x3f));
    } else {
      s += static_cast<char>(0xf0 | (cp >> 18));
      s += static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
      s += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
      s += static_cast<char>(0x80 | (cp & 0x3f));
    }
  }

  // R7RS's line continuation: a backslash, spaces or tabs, a line ending,
  // and the next line's leading spaces and tabs are all nothing.
  void skip_line_continuation(char esc) {
    const size_t at = cursor - 2;
    auto blank = [](char c) { return c == ' ' || c == '\t'; };
    if (blank(esc)) {
      while (!is_at_end() && blank(peek())) advance();
      if (is_at_end() || (peek() != '\n' && peek() != '\r'))
        fault(at, "a backslash before a space in a string must end its line");
      esc = advance();
    }
    if (esc == '\r' && !is_at_end() && peek() == '\n') advance();
    while (!is_at_end() && blank(peek())) advance();
  }

  Value read_atom() {
    size_t start = cursor;
    while (!is_at_end()) {
      char c = peek();
      if (std::isspace(static_cast<unsigned char>(c)) || c == '(' || c == ')' ||
          c == '[' || c == ']' || c == '{' || c == '}' || c == '"' ||
          c == ';') {
        break;
      }
      advance();
    }

    // THE HANG. read_atom stops at a delimiter without consuming it, so
    // reaching here on a stray ')' produced a zero-length token and left
    // the cursor exactly where it was — and read_all_forms' loop, seeing
    // input remaining, called straight back in. Measured: 53 seconds of
    // appending the empty symbol to a vector, then std::bad_alloc, and a
    // VM too damaged to evaluate anything afterward. In a browser tab
    // that is a freeze followed by a dead interpreter, from one keystroke.
    if (cursor == start)
      fault(start, std::string("unexpected '") + peek() + "'");

    std::string_view token = src.substr(start, cursor - start);

    // Booleans
    if (token == "#t" || token == "#true")
      return Value::boolean_true();
    if (token == "#f" || token == "#false")
      return Value::boolean_false();

    // Keywords (:foo)
    if (token.size() > 1 && token[0] == ':') {
      std::string kw_name = std::string(token.substr(1));
      uint32_t kw_id = vm.intern(kw_name);
      return Value::from_keyword_id(kw_id);
    }

    // A number, by R7RS's grammar (vxs_parse_number): 42, -7/3, #xff,
    // #e1.5, 6.02e23, +inf.0. An integer is exact whatever its size.
    // Reading one too wide as int32_t, as this once did, turned 4294967295
    // into -1; reading one past 2^53 as a double rounded it. Either is a
    // literal quietly becoming a different number, which is about the
    // worst failure a reader has; so a literal with no value vxs can hold,
    // 1e500 or 1/0, is an error rather than an infinity.
    Value number;
    std::string why;
    switch (vxs_parse_number(vm, token, 10, number, why)) {
      case NumberSyntax::Number: return number;
      case NumberSyntax::Unrepresentable: fault(start, std::string(token) + " " + why);
      case NumberSyntax::None: break;
    }
    // A radix or exactness prefix promises a number.
    if (token.size() >= 2 && token[0] == '#' && std::strchr("xXbBoOdDeEiI", token[1]))
      fault(start, "bad number: " + std::string(token));

    // Otherwise it's a symbol
    uint32_t sym_id = vm.intern(std::string(token));
    return Value::from_symbol_id(sym_id);
  }

  VM &vm;
  std::string_view src;
  size_t cursor;
  bool program;
};

} // namespace vxs
