#pragma once

#include <filesystem>
#include <vector>

#include "lh/delta_log.h"
#include "lh/operators.h"

namespace lh {

struct ScanStats {
  int64_t files_total = 0;
  int64_t files_skipped = 0;
  int64_t row_groups_total = 0;
  int64_t row_groups_skipped = 0;
  int64_t bytes_read = 0;
};

// Scans the data files of a table snapshot.
//  - column pruning: only `columns` are decoded
//  - data skipping: files are skipped using min/max stats from the log, and row groups
//    using the Parquet footer statistics, whenever a pushed predicate cannot match
//  - pushed predicates are applied to each batch before it leaves the scan
OpPtr MakeParquetScan(const std::filesystem::path& table_root, const TableSnapshot& snapshot,
                      std::vector<std::string> columns, std::vector<ExprPtr> predicates,
                      ScanStats* stats = nullptr);

// Writes a batch as a single Parquet file, used when DELETE rewrites a data file.
void WriteParquet(const Batch& batch, const std::filesystem::path& path);

}  // namespace lh
