#include <cctype>
#include <stdexcept>

#include "lh/sql.h"

namespace lh {
namespace {

enum class Tok { Ident, Number, String, Symbol, End };

struct Token {
  Tok kind;
  std::string text;
};

std::vector<Token> Lex(const std::string& s) {
  std::vector<Token> out;
  size_t i = 0;
  while (i < s.size()) {
    char c = s[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
    } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      size_t j = i;
      while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_' || s[j] == '.')) ++j;
      std::string word = s.substr(i, j - i);
      // Drop table qualifiers: column names are unique across tables in our schemas.
      if (auto dot = word.rfind('.'); dot != std::string::npos) word = word.substr(dot + 1);
      out.push_back({Tok::Ident, word});
      i = j;
    } else if (std::isdigit(static_cast<unsigned char>(c))) {
      size_t j = i;
      while (j < s.size() && (std::isdigit(static_cast<unsigned char>(s[j])) || s[j] == '.')) ++j;
      out.push_back({Tok::Number, s.substr(i, j - i)});
      i = j;
    } else if (c == '\'') {
      size_t j = s.find('\'', i + 1);
      if (j == std::string::npos) throw std::runtime_error("unterminated string literal");
      out.push_back({Tok::String, s.substr(i + 1, j - i - 1)});
      i = j + 1;
    } else {
      std::string two = s.substr(i, 2);
      if (two == "<=" || two == ">=" || two == "<>" || two == "!=") {
        out.push_back({Tok::Symbol, two == "!=" ? "<>" : two});
        i += 2;
      } else {
        out.push_back({Tok::Symbol, std::string(1, c)});
        ++i;
      }
    }
  }
  out.push_back({Tok::End, ""});
  return out;
}

std::string Upper(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

class Parser {
 public:
  explicit Parser(const std::string& sql) : toks_(Lex(sql)) {}

  SelectStmt Select() {
    SelectStmt st;
    ExpectKw("SELECT");
    if (PeekSym("*")) {
      Next();
      st.star = true;
    } else {
      do {
        SelectItem item;
        item.expr = ParseExpr();
        if (AcceptKw("AS")) item.alias = Ident();
        else if (Peek().kind == Tok::Ident && !IsKeyword(Peek().text)) item.alias = Ident();
        if (item.alias.empty()) item.alias = item.expr->ToString();
        st.items.push_back(item);
      } while (AcceptSym(","));
    }
    ExpectKw("FROM");
    st.from = Ident();
    if (AcceptKw("VERSION")) {
      ExpectKw("AS");
      ExpectKw("OF");
      st.as_of_version = std::stoll(Next().text);
    }
    while (AcceptKw("JOIN") || (AcceptKw("INNER") && (ExpectKw("JOIN"), true))) {
      JoinClause j;
      j.table = Ident();
      ExpectKw("ON");
      j.left_key = Ident();
      ExpectSym("=");
      j.right_key = Ident();
      st.joins.push_back(j);
    }
    if (AcceptKw("WHERE")) st.where = ParseExpr();
    if (AcceptKw("GROUP")) {
      ExpectKw("BY");
      do st.group_by.push_back(Ident());
      while (AcceptSym(","));
    }
    if (AcceptKw("ORDER")) {
      ExpectKw("BY");
      do {
        OrderItem o;
        o.column = Ident();
        if (AcceptKw("DESC")) o.desc = true;
        else AcceptKw("ASC");
        st.order_by.push_back(o);
      } while (AcceptSym(","));
    }
    if (AcceptKw("LIMIT")) st.limit = std::stoll(Next().text);
    AcceptSym(";");
    if (Peek().kind != Tok::End) throw std::runtime_error("unexpected token: " + Peek().text);
    return st;
  }

  DeleteStmt Delete() {
    DeleteStmt st;
    ExpectKw("DELETE");
    ExpectKw("FROM");
    st.table = Ident();
    if (AcceptKw("WHERE")) st.where = ParseExpr();
    AcceptSym(";");
    return st;
  }

 private:
  std::vector<Token> toks_;
  size_t pos_ = 0;

  const Token& Peek() const { return toks_[pos_]; }
  Token Next() { return toks_[pos_++]; }

  static bool IsKeyword(const std::string& w) {
    static const char* kws[] = {"FROM", "WHERE", "GROUP", "ORDER", "LIMIT", "JOIN", "INNER", "ON",
                                "AND", "OR", "NOT", "AS", "BY", "DESC", "ASC", "VERSION", "BETWEEN",
                                "LIKE", "IN"};
    std::string u = Upper(w);
    for (const char* k : kws)
      if (u == k) return true;
    return false;
  }

  bool PeekKw(const char* kw) const { return Peek().kind == Tok::Ident && Upper(Peek().text) == kw; }
  bool PeekSym(const char* s) const { return Peek().kind == Tok::Symbol && Peek().text == s; }
  bool AcceptKw(const char* kw) {
    if (!PeekKw(kw)) return false;
    ++pos_;
    return true;
  }
  bool AcceptSym(const char* s) {
    if (!PeekSym(s)) return false;
    ++pos_;
    return true;
  }
  void ExpectKw(const char* kw) {
    if (!AcceptKw(kw)) throw std::runtime_error(std::string("expected ") + kw + " near '" + Peek().text + "'");
  }
  void ExpectSym(const char* s) {
    if (!AcceptSym(s)) throw std::runtime_error(std::string("expected '") + s + "' near '" + Peek().text + "'");
  }
  std::string Ident() {
    if (Peek().kind != Tok::Ident) throw std::runtime_error("expected identifier near '" + Peek().text + "'");
    return Next().text;
  }

  // expr := or
  ExprPtr ParseExpr() { return ParseOr(); }

  ExprPtr ParseOr() {
    auto e = ParseAnd();
    while (AcceptKw("OR")) e = OrOf(e, ParseAnd());
    return e;
  }

  ExprPtr ParseAnd() {
    auto e = ParseNot();
    while (AcceptKw("AND")) e = AndOf(e, ParseNot());
    return e;
  }

  ExprPtr ParseNot() {
    if (AcceptKw("NOT")) return NotOf(ParseNot());
    return ParseComparison();
  }

  ExprPtr ParseComparison() {
    auto left = ParseAdditive();
    if (AcceptKw("BETWEEN")) {
      auto lo = ParseAdditive();
      ExpectKw("AND");
      auto hi = ParseAdditive();
      return AndOf(Cmp(CmpOp::Ge, left, lo), Cmp(CmpOp::Le, left, hi));
    }
    bool negate = AcceptKw("NOT");
    if (AcceptKw("LIKE")) {
      if (Peek().kind != Tok::String) throw std::runtime_error("LIKE needs a string pattern");
      auto e = Like(left, Next().text);
      return negate ? NotOf(e) : e;
    }
    if (AcceptKw("IN")) {
      ExpectSym("(");
      ExprPtr any;
      do {
        auto eq = Cmp(CmpOp::Eq, left, ParsePrimary());
        any = any ? OrOf(any, eq) : eq;
      } while (AcceptSym(","));
      ExpectSym(")");
      return negate ? NotOf(any) : any;
    }
    static const std::pair<const char*, CmpOp> ops[] = {
        {"=", CmpOp::Eq}, {"<>", CmpOp::Ne}, {"<=", CmpOp::Le},
        {">=", CmpOp::Ge}, {"<", CmpOp::Lt}, {">", CmpOp::Gt}};
    for (const auto& [sym, op] : ops) {
      if (AcceptSym(sym)) return Cmp(op, left, ParseAdditive());
    }
    return left;
  }

  ExprPtr ParseAdditive() {
    auto e = ParseMultiplicative();
    while (true) {
      if (AcceptSym("+")) e = Arith(ArithOp::Add, e, ParseMultiplicative());
      else if (AcceptSym("-")) e = Arith(ArithOp::Sub, e, ParseMultiplicative());
      else return e;
    }
  }

  ExprPtr ParseMultiplicative() {
    auto e = ParsePrimary();
    while (true) {
      if (AcceptSym("*")) e = Arith(ArithOp::Mul, e, ParsePrimary());
      else if (AcceptSym("/")) e = Arith(ArithOp::Div, e, ParsePrimary());
      else return e;
    }
  }

  ExprPtr ParsePrimary() {
    const Token& t = Peek();
    if (AcceptSym("(")) {
      auto e = ParseExpr();
      ExpectSym(")");
      return e;
    }
    if (AcceptSym("-")) return Arith(ArithOp::Sub, Lit(int64_t{0}), ParsePrimary());
    if (t.kind == Tok::Number) {
      std::string n = Next().text;
      if (n.find('.') != std::string::npos) return Lit(std::stod(n));
      return Lit(static_cast<int64_t>(std::stoll(n)));
    }
    if (t.kind == Tok::String) return Lit(Next().text);
    if (t.kind == Tok::Ident) {
      std::string word = Upper(t.text);
      if (word == "DATE" && toks_[pos_ + 1].kind == Tok::String) {
        Next();
        return Lit(Next().text);
      }
      if (word == "TRUE" || word == "FALSE") {
        Next();
        return Lit(word == "TRUE");
      }
      static const std::pair<const char*, AggFn> aggs[] = {
          {"COUNT", AggFn::Count}, {"SUM", AggFn::Sum}, {"AVG", AggFn::Avg},
          {"MIN", AggFn::Min}, {"MAX", AggFn::Max}};
      for (const auto& [name, fn] : aggs) {
        if (word == name && toks_[pos_ + 1].text == "(") {
          Next();
          Next();
          if (fn == AggFn::Count && AcceptSym("*")) {
            ExpectSym(")");
            return Agg(fn, nullptr, true);
          }
          auto arg = ParseExpr();
          ExpectSym(")");
          return Agg(fn, arg);
        }
      }
      return ColRef(Next().text);
    }
    throw std::runtime_error("unexpected token '" + t.text + "'");
  }
};

}  // namespace

SelectStmt ParseSelect(const std::string& sql) { return Parser(sql).Select(); }
DeleteStmt ParseDelete(const std::string& sql) { return Parser(sql).Delete(); }

}  // namespace lh
