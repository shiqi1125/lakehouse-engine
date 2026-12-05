#pragma once

#include <memory>
#include <optional>

#include "lh/plan.h"

namespace lh {

// Pull-based operator. Each call to Next returns up to kBatchSize rows, or nothing
// when the input is exhausted.
class Operator {
 public:
  virtual ~Operator() = default;
  virtual std::optional<Batch> Next() = 0;
  virtual const Schema& schema() const = 0;
};

using OpPtr = std::unique_ptr<Operator>;

OpPtr MakeFilter(OpPtr child, ExprPtr predicate);
OpPtr MakeProject(OpPtr child, std::vector<SelectItem> items);
OpPtr MakeHashJoin(OpPtr probe, OpPtr build, std::string probe_key, std::string build_key);
OpPtr MakeHashAggregate(OpPtr child, std::vector<std::string> group_by, std::vector<SelectItem> aggs);
OpPtr MakeSort(OpPtr child, std::vector<OrderItem> order);
OpPtr MakeLimit(OpPtr child, int64_t n);

// Drains an operator into a single batch.
Batch Collect(Operator& op);

}  // namespace lh
