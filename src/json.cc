#include "lh/json.h"

#include <cctype>
#include <sstream>
#include <stdexcept>

namespace lh::json {

int64_t Value::i64() const {
  if (auto p = std::get_if<int64_t>(&v)) return *p;
  if (auto p = std::get_if<double>(&v)) return static_cast<int64_t>(*p);
  throw std::runtime_error("json: not a number");
}

static void Escape(std::ostringstream& os, const std::string& s) {
  os << '"';
  for (char c : s) {
    switch (c) {
      case '"': os << "\\\""; break;
      case '\\': os << "\\\\"; break;
      case '\n': os << "\\n"; break;
      case '\t': os << "\\t"; break;
      default: os << c;
    }
  }
  os << '"';
}

static void DumpTo(std::ostringstream& os, const Value& v) {
  std::visit(
      [&](auto&& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::nullptr_t>) os << "null";
        else if constexpr (std::is_same_v<T, bool>) os << (x ? "true" : "false");
        else if constexpr (std::is_same_v<T, int64_t> || std::is_same_v<T, double>) os << x;
        else if constexpr (std::is_same_v<T, std::string>) Escape(os, x);
        else if constexpr (std::is_same_v<T, std::shared_ptr<Array>>) {
          os << '[';
          for (size_t i = 0; i < x->size(); ++i) {
            if (i) os << ',';
            DumpTo(os, (*x)[i]);
          }
          os << ']';
        } else {
          os << '{';
          bool first = true;
          for (const auto& [k, val] : *x) {
            if (!first) os << ',';
            first = false;
            Escape(os, k);
            os << ':';
            DumpTo(os, val);
          }
          os << '}';
        }
      },
      v.v);
}

std::string Dump(const Value& v) {
  std::ostringstream os;
  DumpTo(os, v);
  return os.str();
}

namespace {
struct Parser {
  const std::string& s;
  size_t i = 0;

  void Ws() {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  }
  char Peek() {
    Ws();
    if (i >= s.size()) throw std::runtime_error("json: unexpected end");
    return s[i];
  }
  void Expect(char c) {
    if (Peek() != c) throw std::runtime_error(std::string("json: expected ") + c);
    ++i;
  }
  std::string ParseString() {
    Expect('"');
    std::string out;
    while (i < s.size() && s[i] != '"') {
      if (s[i] == '\\' && i + 1 < s.size()) {
        char e = s[++i];
        out += e == 'n' ? '\n' : e == 't' ? '\t' : e;
      } else {
        out += s[i];
      }
      ++i;
    }
    ++i;
    return out;
  }
  Value ParseValue() {
    char c = Peek();
    if (c == '{') {
      ++i;
      Object o;
      if (Peek() == '}') { ++i; return o; }
      while (true) {
        std::string k = ParseString();
        Expect(':');
        o[k] = ParseValue();
        if (Peek() == ',') { ++i; continue; }
        Expect('}');
        return o;
      }
    }
    if (c == '[') {
      ++i;
      Array a;
      if (Peek() == ']') { ++i; return a; }
      while (true) {
        a.push_back(ParseValue());
        if (Peek() == ',') { ++i; continue; }
        Expect(']');
        return a;
      }
    }
    if (c == '"') return ParseString();
    if (s.compare(i, 4, "true") == 0) { i += 4; return true; }
    if (s.compare(i, 5, "false") == 0) { i += 5; return false; }
    if (s.compare(i, 4, "null") == 0) { i += 4; return nullptr; }
    size_t start = i;
    bool is_double = false;
    while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '-' ||
                            s[i] == '+' || s[i] == '.' || s[i] == 'e' || s[i] == 'E')) {
      if (s[i] == '.' || s[i] == 'e' || s[i] == 'E') is_double = true;
      ++i;
    }
    std::string num = s.substr(start, i - start);
    if (num.empty()) throw std::runtime_error("json: bad token");
    if (is_double) return std::stod(num);
    return static_cast<int64_t>(std::stoll(num));
  }
};
}  // namespace

Value Parse(const std::string& text) {
  Parser p{text};
  return p.ParseValue();
}

}  // namespace lh::json
