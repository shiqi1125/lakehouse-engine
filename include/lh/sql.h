#pragma once

#include <optional>
#include <string>
#include <vector>

#include "lh/expr.h"

namespace lh {

struct SelectItem {
  ExprPtr expr;
  std::string alias;  // output name; defaults to the expression text
};

struct JoinClause {
  std::string table;
  std::string left_key;
  std::string right_key;
};

struct OrderItem {
  std::string column;
  bool desc = false;
};

struct SelectStmt {
  bool star = false;
  std::vector<SelectItem> items;
  std::string from;
  std::optional<int64_t> as_of_version;
  std::vector<JoinClause> joins;
  ExprPtr where;
  std::vector<std::string> group_by;
  std::vector<OrderItem> order_by;
  int64_t limit = -1;
};

struct DeleteStmt {
  std::string table;
  ExprPtr where;
};

// Supported subset:
//   SELECT expr [AS alias], ... | *
//   FROM t [VERSION AS OF n] [JOIN t2 ON a = b]...
//   [WHERE pred] [GROUP BY col, ...] [ORDER BY col [ASC|DESC], ...] [LIMIT n]
// Predicates support AND, OR, NOT, comparisons, BETWEEN, LIKE, IN (literal list),
// arithmetic, and DATE 'yyyy-mm-dd' literals (compared as ISO strings).
SelectStmt ParseSelect(const std::string& sql);
DeleteStmt ParseDelete(const std::string& sql);

}  // namespace lh
