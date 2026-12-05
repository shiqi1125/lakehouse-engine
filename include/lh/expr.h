#pragma once

#include <memory>
#include <set>
#include <string>
#include <vector>

#include "lh/batch.h"

namespace lh {

enum class ExprKind { Column, Literal, Compare, And, Or, Not, Arith, Agg, Like };
enum class CmpOp { Eq, Ne, Lt, Le, Gt, Ge };
enum class ArithOp { Add, Sub, Mul, Div };
enum class AggFn { Count, Sum, Avg, Min, Max };

struct Expr;
using ExprPtr = std::shared_ptr<Expr>;

struct Expr {
  ExprKind kind;
  std::string name;  // column name, or LIKE pattern
  Value literal;
  CmpOp cmp = CmpOp::Eq;
  ArithOp arith = ArithOp::Add;
  AggFn agg = AggFn::Count;
  bool count_star = false;
  std::vector<ExprPtr> args;

  std::string ToString() const;
  void CollectColumns(std::set<std::string>& out) const;
  bool HasAggregate() const;
};

ExprPtr ColRef(std::string name);
ExprPtr Lit(Value v);
ExprPtr Cmp(CmpOp op, ExprPtr l, ExprPtr r);
ExprPtr AndOf(ExprPtr l, ExprPtr r);
ExprPtr OrOf(ExprPtr l, ExprPtr r);
ExprPtr NotOf(ExprPtr e);
ExprPtr Arith(ArithOp op, ExprPtr l, ExprPtr r);
ExprPtr Agg(AggFn fn, ExprPtr arg, bool star = false);
ExprPtr Like(ExprPtr e, std::string pattern);

// Splits a predicate into its top-level AND terms.
void SplitConjuncts(const ExprPtr& e, std::vector<ExprPtr>& out);
ExprPtr JoinConjuncts(const std::vector<ExprPtr>& terms);

Type ResultType(const Expr& e, const Schema& schema);

// Evaluates a scalar expression over every row of the batch.
Column Evaluate(const Expr& e, const Batch& batch);

// Returns the rows where the predicate is true. Column-vs-literal comparisons and
// conjunctions run as tight loops over the column vectors.
std::vector<uint32_t> EvaluateFilter(const Expr& e, const Batch& batch);

// For a predicate of the form `column OP literal`, decides whether a block whose values
// lie in [min, max] can contain a match. Anything else returns true (cannot skip).
bool MayMatch(const Expr& e, const std::string& column, const Value& min, const Value& max);

}  // namespace lh
