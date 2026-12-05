#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "lh/delta_log.h"
#include "lh/parquet_scan.h"
#include "lh/plan.h"

namespace lh {

struct QueryResult {
  Batch batch;
  std::string plan;
  ScanStats scan;
  double millis = 0;
  int64_t committed_version = -1;  // set by DELETE and INSERT
};

// Ties the pieces together: a warehouse directory where each subdirectory is a table,
// a SQL front end, the optimizer, and the vectorized executor.
class Engine {
 public:
  explicit Engine(std::filesystem::path warehouse);

  // Creates a table (if needed) and appends Parquet files to it. Files are copied into
  // the table directory first so the table owns its data.
  int64_t LoadParquet(const std::string& table, const std::vector<std::filesystem::path>& files);

  // SELECT ..., DELETE FROM ..., or EXPLAIN SELECT ...
  QueryResult Execute(const std::string& sql);

  std::vector<std::string> Tables() const;
  DeltaTable Table(const std::string& name) const;

 private:
  OpPtr BuildOperators(const PlanPtr& node, ScanStats* stats) const;
  QueryResult Select(const std::string& sql, bool explain_only);
  QueryResult Delete(const std::string& sql);
  Schema SchemaOf(const std::string& table, std::optional<int64_t> version) const;

  std::filesystem::path warehouse_;
};

std::string FormatTable(const Batch& b, size_t max_rows = 50);

}  // namespace lh
