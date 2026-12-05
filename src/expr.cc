#include "lh/expr.h"

#include <algorithm>
#include <stdexcept>

namespace lh {

ExprPtr ColRef(std::string name) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Column;
  e->name = std::move(name);
  return e;
}

ExprPtr Lit(Value v) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Literal;
  e->literal = std::move(v);
  return e;
}

ExprPtr Cmp(CmpOp op, ExprPtr l, ExprPtr r) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Compare;
  e->cmp = op;
  e->args = {std::move(l), std::move(r)};
  return e;
}

ExprPtr AndOf(ExprPtr l, ExprPtr r) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::And;
  e->args = {std::move(l), std::move(r)};
  return e;
}

ExprPtr OrOf(ExprPtr l, ExprPtr r) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Or;
  e->args = {std::move(l), std::move(r)};
  return e;
}

ExprPtr NotOf(ExprPtr x) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Not;
  e->args = {std::move(x)};
  return e;
}

ExprPtr Arith(ArithOp op, ExprPtr l, ExprPtr r) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Arith;
  e->arith = op;
  e->args = {std::move(l), std::move(r)};
  return e;
}

ExprPtr Agg(AggFn fn, ExprPtr arg, bool star) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Agg;
  e->agg = fn;
  e->count_star = star;
  if (arg) e->args = {std::move(arg)};
  return e;
}

ExprPtr Like(ExprPtr x, std::string pattern) {
  auto e = std::make_shared<Expr>();
  e->kind = ExprKind::Like;
  e->name = std::move(pattern);
  e->args = {std::move(x)};
  return e;
}

static const char* CmpStr(CmpOp op) {
  switch (op) {
    case CmpOp::Eq: return "=";
    case CmpOp::Ne: return "<>";
    case CmpOp::Lt: return "<";
    case CmpOp::Le: return "<=";
    case CmpOp::Gt: return ">";
    case CmpOp::Ge: return ">=";
  }
  return "?";
}

std::string Expr::ToString() const {
  switch (kind) {
    case ExprKind::Column: return name;
    case ExprKind::Literal:
      return std::holds_alternative<std::string>(literal) ? "'" + std::get<std::string>(literal) + "'"
                                                          : ValueToString(literal);
    case ExprKind::Compare:
      return "(" + args[0]->ToString() + " " + CmpStr(cmp) + " " + args[1]->ToString() + ")";
    case ExprKind::And: return "(" + args[0]->ToString() + " AND " + args[1]->ToString() + ")";
    case ExprKind::Or: return "(" + args[0]->ToString() + " OR " + args[1]->ToString() + ")";
    case ExprKind::Not: return "NOT " + args[0]->ToString();
    case ExprKind::Like: return args[0]->ToString() + " LIKE '" + name + "'";
    case ExprKind::Arith: {
      const char* ops = "+-*/";
      return "(" + args[0]->ToString() + " " + ops[static_cast<int>(arith)] + " " +
             args[1]->ToString() + ")";
    }
    case ExprKind::Agg: {
      static const char* fns[] = {"count", "sum", "avg", "min", "max"};
      return std::string(fns[static_cast<int>(agg)]) + "(" +
             (count_star ? std::string("*") : args[0]->ToString()) + ")";
    }
  }
  return "?";
}

void Expr::CollectColumns(std::set<std::string>& out) const {
  if (kind == ExprKind::Column) out.insert(name);
  for (const auto& a : args) a->CollectColumns(out);
}

bool Expr::HasAggregate() const {
  if (kind == ExprKind::Agg) return true;
  return std::any_of(args.begin(), args.end(), [](const ExprPtr& a) { return a->HasAggregate(); });
}

void SplitConjuncts(const ExprPtr& e, std::vector<ExprPtr>& out) {
  if (!e) return;
  if (e->kind == ExprKind::And) {
    SplitConjuncts(e->args[0], out);
    SplitConjuncts(e->args[1], out);
  } else {
    out.push_back(e);
  }
}

ExprPtr JoinConjuncts(const std::vector<ExprPtr>& terms) {
  ExprPtr out;
  for (const auto& t : terms) out = out ? AndOf(out, t) : t;
  return out;
}

Type ResultType(const Expr& e, const Schema& schema) {
  switch (e.kind) {
    case ExprKind::Column: {
      int i = FieldIndex(schema, e.name);
      if (i < 0) throw std::runtime_error("unknown column: " + e.name);
      return schema[i].type;
    }
    case ExprKind::Literal:
      if (std::holds_alternative<int64_t>(e.literal)) return Type::Int64;
      if (std::holds_alternative<double>(e.literal)) return Type::Double;
      if (std::holds_alternative<bool>(e.literal)) return Type::Bool;
      return Type::String;
    case ExprKind::Arith: {
      Type l = ResultType(*e.args[0], schema), r = ResultType(*e.args[1], schema);
      if (e.arith == ArithOp::Div || l == Type::Double || r == Type::Double) return Type::Double;
      return Type::Int64;
    }
    case ExprKind::Agg:
      if (e.agg == AggFn::Count) return Type::Int64;
      if (e.agg == AggFn::Avg) return Type::Double;
      return ResultType(*e.args[0], schema);
    default:
      return Type::Bool;
  }
}

// ---------- scalar evaluation ----------

static Column Broadcast(const Value& v, size_t n, Type t) {
  Column c = Column::Make(t);
  c.Reserve(n);
  for (size_t i = 0; i < n; ++i) c.Append(v);
  return c;
}

static Column ToDouble(const Column& c) {
  if (c.type == Type::Double) return c;
  Column out = Column::Make(Type::Double);
  out.f64.assign(c.i64.begin(), c.i64.end());
  out.valid = c.valid;
  return out;
}

Column Evaluate(const Expr& e, const Batch& batch) {
  size_t n = batch.num_rows;
  switch (e.kind) {
    case ExprKind::Column:
      return batch.column(e.name);
    case ExprKind::Literal:
      return Broadcast(e.literal, n, ResultType(e, batch.schema));
    case ExprKind::Arith: {
      Column l = Evaluate(*e.args[0], batch), r = Evaluate(*e.args[1], batch);
      if (l.type == Type::Int64 && r.type == Type::Int64 && e.arith != ArithOp::Div) {
        Column out = Column::Make(Type::Int64);
        out.i64.resize(n);
        for (size_t i = 0; i < n; ++i) {
          switch (e.arith) {
            case ArithOp::Add: out.i64[i] = l.i64[i] + r.i64[i]; break;
            case ArithOp::Sub: out.i64[i] = l.i64[i] - r.i64[i]; break;
            default: out.i64[i] = l.i64[i] * r.i64[i];
          }
        }
        return out;
      }
      Column a = ToDouble(l), b = ToDouble(r);
      Column out = Column::Make(Type::Double);
      out.f64.resize(n);
      for (size_t i = 0; i < n; ++i) {
        switch (e.arith) {
          case ArithOp::Add: out.f64[i] = a.f64[i] + b.f64[i]; break;
          case ArithOp::Sub: out.f64[i] = a.f64[i] - b.f64[i]; break;
          case ArithOp::Mul: out.f64[i] = a.f64[i] * b.f64[i]; break;
          case ArithOp::Div: out.f64[i] = b.f64[i] == 0 ? 0 : a.f64[i] / b.f64[i]; break;
        }
      }
      return out;
    }
    default: {
      // Boolean expression: evaluate as a filter and expand to a column.
      Column out = Column::Make(Type::Bool);
      out.b.assign(n, 0);
      for (uint32_t r : EvaluateFilter(e, batch)) out.b[r] = 1;
      return out;
    }
  }
}

// ---------- filters ----------

template <typename T>
static bool Compare(CmpOp op, const T& a, const T& b) {
  switch (op) {
    case CmpOp::Eq: return a == b;
    case CmpOp::Ne: return a != b;
    case CmpOp::Lt: return a < b;
    case CmpOp::Le: return a <= b;
    case CmpOp::Gt: return a > b;
    case CmpOp::Ge: return a >= b;
  }
  return false;
}

template <typename T>
static void FilterAgainst(const std::vector<T>& col, const Column& c, CmpOp op, const T& lit,
                          std::vector<uint32_t>& out) {
  const size_t n = col.size();
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    if (!c.IsNull(i) && Compare(op, col[i], lit)) out.push_back(static_cast<uint32_t>(i));
  }
}

static CmpOp Flip(CmpOp op) {
  switch (op) {
    case CmpOp::Lt: return CmpOp::Gt;
    case CmpOp::Le: return CmpOp::Ge;
    case CmpOp::Gt: return CmpOp::Lt;
    case CmpOp::Ge: return CmpOp::Le;
    default: return op;
  }
}

static bool LikeMatch(const std::string& s, const std::string& p, size_t si = 0, size_t pi = 0) {
  while (pi < p.size()) {
    if (p[pi] == '%') {
      for (size_t k = si; k <= s.size(); ++k)
        if (LikeMatch(s, p, k, pi + 1)) return true;
      return false;
    }
    if (si >= s.size() || (p[pi] != '_' && p[pi] != s[si])) return false;
    ++si;
    ++pi;
  }
  return si == s.size();
}

static std::vector<uint32_t> Intersect(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
  std::vector<uint32_t> out;
  std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
  return out;
}

static std::vector<uint32_t> Union(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
  std::vector<uint32_t> out;
  std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
  return out;
}

std::vector<uint32_t> EvaluateFilter(const Expr& e, const Batch& batch) {
  std::vector<uint32_t> out;
  switch (e.kind) {
    case ExprKind::And: {
      // Evaluate the left side, then run the right side only on surviving rows.
      auto left = EvaluateFilter(*e.args[0], batch);
      if (left.empty()) return left;
      if (left.size() == batch.num_rows) return EvaluateFilter(*e.args[1], batch);
      Batch sub = batch.Take(left);
      auto right = EvaluateFilter(*e.args[1], sub);
      out.reserve(right.size());
      for (uint32_t r : right) out.push_back(left[r]);
      return out;
    }
    case ExprKind::Or:
      return Union(EvaluateFilter(*e.args[0], batch), EvaluateFilter(*e.args[1], batch));
    case ExprKind::Not: {
      auto inner = EvaluateFilter(*e.args[0], batch);
      size_t j = 0;
      for (uint32_t i = 0; i < batch.num_rows; ++i) {
        if (j < inner.size() && inner[j] == i) ++j;
        else out.push_back(i);
      }
      return out;
    }
    case ExprKind::Like: {
      Column c = Evaluate(*e.args[0], batch);
      for (uint32_t i = 0; i < c.str.size(); ++i)
        if (!c.IsNull(i) && LikeMatch(c.str[i], e.name)) out.push_back(i);
      return out;
    }
    case ExprKind::Compare: {
      const Expr* l = e.args[0].get();
      const Expr* r = e.args[1].get();
      CmpOp op = e.cmp;
      if (l->kind == ExprKind::Literal && r->kind != ExprKind::Literal) {
        std::swap(l, r);
        op = Flip(op);
      }
      if (r->kind == ExprKind::Literal) {
        Column c = Evaluate(*l, batch);
        const Value& v = r->literal;
        switch (c.type) {
          case Type::Int64:
            if (std::holds_alternative<double>(v)) {
              Column d = ToDouble(c);
              FilterAgainst(d.f64, d, op, std::get<double>(v), out);
            } else {
              FilterAgainst(c.i64, c, op, std::get<int64_t>(v), out);
            }
            break;
          case Type::Double: FilterAgainst(c.f64, c, op, AsDouble(v), out); break;
          case Type::String: FilterAgainst(c.str, c, op, std::get<std::string>(v), out); break;
          case Type::Bool: FilterAgainst(c.b, c, op, static_cast<uint8_t>(std::get<bool>(v)), out); break;
        }
        return out;
      }
      Column a = Evaluate(*l, batch), b = Evaluate(*r, batch);
      if (a.type == Type::String) {
        for (uint32_t i = 0; i < batch.num_rows; ++i)
          if (!a.IsNull(i) && !b.IsNull(i) && Compare(op, a.str[i], b.str[i])) out.push_back(i);
      } else {
        Column x = ToDouble(a), y = ToDouble(b);
        for (uint32_t i = 0; i < batch.num_rows; ++i)
          if (!x.IsNull(i) && !y.IsNull(i) && Compare(op, x.f64[i], y.f64[i])) out.push_back(i);
      }
      return out;
    }
    default: {
      Column c = Evaluate(e, batch);
      if (c.type != Type::Bool) throw std::runtime_error("predicate is not boolean: " + e.ToString());
      for (uint32_t i = 0; i < c.b.size(); ++i)
        if (c.b[i] && !c.IsNull(i)) out.push_back(i);
      return out;
    }
  }
}

// ---------- data skipping ----------

static int CompareValues(const Value& a, const Value& b) {
  if (std::holds_alternative<std::string>(a) && std::holds_alternative<std::string>(b)) {
    return std::get<std::string>(a).compare(std::get<std::string>(b));
  }
  double x = AsDouble(a), y = AsDouble(b);
  return x < y ? -1 : (x > y ? 1 : 0);
}

bool MayMatch(const Expr& e, const std::string& column, const Value& min, const Value& max) {
  if (IsNull(min) || IsNull(max)) return true;
  if (e.kind == ExprKind::And)
    return MayMatch(*e.args[0], column, min, max) && MayMatch(*e.args[1], column, min, max);
  if (e.kind == ExprKind::Or)
    return MayMatch(*e.args[0], column, min, max) || MayMatch(*e.args[1], column, min, max);
  if (e.kind != ExprKind::Compare) return true;

  const Expr* l = e.args[0].get();
  const Expr* r = e.args[1].get();
  CmpOp op = e.cmp;
  if (l->kind == ExprKind::Literal) {
    std::swap(l, r);
    op = Flip(op);
  }
  if (l->kind != ExprKind::Column || l->name != column || r->kind != ExprKind::Literal) return true;

  const Value& v = r->literal;
  try {
    switch (op) {
      case CmpOp::Eq: return CompareValues(min, v) <= 0 && CompareValues(v, max) <= 0;
      case CmpOp::Lt: return CompareValues(min, v) < 0;
      case CmpOp::Le: return CompareValues(min, v) <= 0;
      case CmpOp::Gt: return CompareValues(max, v) > 0;
      case CmpOp::Ge: return CompareValues(max, v) >= 0;
      case CmpOp::Ne: return true;
    }
  } catch (const std::exception&) {
    return true;
  }
  return true;
}

}  // namespace lh
