#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "lh/batch.h"

namespace lh {

struct ColumnStats {
  Value min, max;
  int64_t null_count = 0;
};

struct AddFile {
  std::string path;  // relative to the table root
  int64_t size_bytes = 0;
  int64_t num_records = 0;
  int64_t modification_time = 0;
  std::map<std::string, ColumnStats> stats;
};

struct TableSnapshot {
  int64_t version = -1;
  int64_t timestamp_ms = 0;
  Schema schema;
  std::vector<AddFile> files;
};

class ConcurrentModification : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// A table stored as Parquet data files plus an ordered transaction log in
// _delta_log/. Commit N is the file 000...N.json, one JSON action per line:
//   {"metaData": {...}}   schema
//   {"add": {...}}        a data file becomes part of the table
//   {"remove": {...}}     a data file stops being part of the table
//   {"commitInfo": {...}} operation name, timestamp, read version
// Commits are written with create-if-absent, so two writers can never both own the
// same version; the loser checks for real conflicts and retries on the next version.
class DeltaTable {
 public:
  explicit DeltaTable(std::filesystem::path root);

  static DeltaTable Create(const std::filesystem::path& root, const Schema& schema);

  const std::filesystem::path& root() const { return root_; }
  int64_t LatestVersion() const;

  // Replays the log up to `version` (latest when empty). Time travel is just an older
  // version number.
  TableSnapshot Snapshot(std::optional<int64_t> version = std::nullopt) const;
  TableSnapshot SnapshotAsOf(int64_t timestamp_ms) const;

  class Transaction {
   public:
    // Data files this transaction depends on; a concurrent removal of any of them is
    // a conflict.
    void MarkRead(const std::string& path) { read_files_.insert(path); }
    void Add(AddFile f) { adds_.push_back(std::move(f)); }
    void Remove(const std::string& path) { removes_.push_back(path); }
    int64_t read_version() const { return read_version_; }

    // Returns the committed version. Retries on non-conflicting races up to
    // max_attempts, throws ConcurrentModification on a real conflict.
    int64_t Commit(const std::string& operation, int max_attempts = 10);

   private:
    friend class DeltaTable;
    Transaction(DeltaTable* t, int64_t v) : table_(t), read_version_(v) {}
    DeltaTable* table_;
    int64_t read_version_;
    std::set<std::string> read_files_;
    std::vector<AddFile> adds_;
    std::vector<std::string> removes_;
  };

  Transaction Begin();

  // Appends a Parquet file that already sits under the table root.
  int64_t AppendFile(const std::string& relative_path);

 private:
  std::filesystem::path LogPath(int64_t version) const;
  bool TryWrite(int64_t version, const std::string& body) const;
  std::vector<std::string> ReadCommit(int64_t version) const;
  void CheckConflicts(const Transaction& tx, int64_t from, int64_t to) const;

  std::filesystem::path root_;
};

// Reads file-level min/max statistics from a Parquet footer.
AddFile DescribeParquetFile(const std::filesystem::path& root, const std::string& relative_path);

}  // namespace lh
