#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "lh/sql.h"

namespace lh {

enum class NodeKind { Scan, Filter, Project, HashJoin, Aggregate, Sort, Limit };

struct PlanNode;
using PlanPtr = std::shared_ptr<PlanNode>;

struct PlanNode {
  NodeKind kind;
  std::vector<PlanPtr> children;

  // Scan
  std::string table;
  std::optional<int64_t> version;
  std::vector<std::string> columns;  // empty means all columns
  std::vector<ExprPtr> pushed;       // predicates evaluated inside the scan

  // Filter
  ExprPtr predicate;

  // Project, and the output list of Aggregate
  std::vector<SelectItem> items;

  // HashJoin (right side is the build side)
  std::string left_key, right_key;

  // Aggregate
  std::vector<std::string> group_by;

  // Sort / Limit
  std::vector<OrderItem> order_by;
  int64_t limit = -1;

  std::string Explain(int indent = 0) const;
};

// Looks up a table's schema, optionally at an older version.
using SchemaLookup = std::function<Schema(const std::string& table, std::optional<int64_t> version)>;

PlanPtr BuildPlan(const SelectStmt& stmt, const SchemaLookup& schemas);

// Rule-based rewrites:
//   1. predicate pushdown: split WHERE into conjuncts and move each one below joins to
//      the side whose columns it references, ending up inside the scan
//   2. column pruning: scans read only the columns some operator above them uses
PlanPtr Optimize(PlanPtr plan, const SchemaLookup& schemas);

Schema OutputSchema(const PlanNode& node, const SchemaLookup& schemas);

}  // namespace lh
