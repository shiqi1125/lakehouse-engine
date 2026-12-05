#include "lh/engine.h"

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <parquet/arrow/reader.h>

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <random>
#include <sstream>

namespace lh {

namespace fs = std::filesystem;

Engine::Engine(fs::path warehouse) : warehouse_(std::move(warehouse)) {
  fs::create_directories(warehouse_);
}

DeltaTable Engine::Table(const std::string& name) const {
  fs::path root = warehouse_ / name;
  if (!fs::exists(root / "_delta_log")) throw std::runtime_error("no such table: " + name);
  return DeltaTable(root);
}

std::vector<std::string> Engine::Tables() const {
  std::vector<std::string> out;
  for (const auto& e : fs::directory_iterator(warehouse_))
    if (fs::exists(e.path() / "_delta_log")) out.push_back(e.path().filename().string());
  std::sort(out.begin(), out.end());
  return out;
}

Schema Engine::SchemaOf(const std::string& table, std::optional<int64_t> version) const {
  return Table(table).Snapshot(version).schema;
}

static std::string RandomName() {
  static std::mt19937_64 rng(std::random_device{}());
  std::ostringstream os;
  os << "part-" << std::hex << rng() << ".parquet";
  return os.str();
}

static Schema ParquetSchema(const fs::path& file) {
  auto in = arrow::io::ReadableFile::Open(file.string()).ValueOrDie();
  auto reader = parquet::arrow::OpenFile(in, arrow::default_memory_pool()).ValueOrDie();
  std::shared_ptr<arrow::Schema> s;
  if (!reader->GetSchema(&s).ok()) throw std::runtime_error("cannot read schema of " + file.string());
  Schema out;
  for (const auto& f : s->fields()) {
    Type t = Type::String;
    switch (f->type()->id()) {
      case arrow::Type::INT8: case arrow::Type::INT16: case arrow::Type::INT32:
      case arrow::Type::INT64: case arrow::Type::UINT32: t = Type::Int64; break;
      case arrow::Type::FLOAT: case arrow::Type::DOUBLE: case arrow::Type::DECIMAL128: t = Type::Double; break;
      case arrow::Type::BOOL: t = Type::Bool; break;
      default: break;
    }
    out.push_back({f->name(), t});
  }
  return out;
}

int64_t Engine::LoadParquet(const std::string& table, const std::vector<fs::path>& files) {
  if (files.empty()) throw std::runtime_error("no files to load");
  fs::path root = warehouse_ / table;
  if (!fs::exists(root / "_delta_log")) DeltaTable::Create(root, ParquetSchema(files.front()));
  DeltaTable t(root);
  auto tx = t.Begin();
  for (const auto& f : files) {
    std::string name = RandomName();
    fs::copy_file(f, root / name);
    tx.Add(DescribeParquetFile(root, name));
  }
  return tx.Commit("WRITE");
}

OpPtr Engine::BuildOperators(const PlanPtr& n, ScanStats* stats) const {
  switch (n->kind) {
    case NodeKind::Scan: {
      DeltaTable t = Table(n->table);
      return MakeParquetScan(t.root(), t.Snapshot(n->version), n->columns, n->pushed, stats);
    }
    case NodeKind::Filter: return MakeFilter(BuildOperators(n->children[0], stats), n->predicate);
    case NodeKind::Project: return MakeProject(BuildOperators(n->children[0], stats), n->items);
    case NodeKind::HashJoin:
      return MakeHashJoin(BuildOperators(n->children[0], stats), BuildOperators(n->children[1], stats),
                          n->left_key, n->right_key);
    case NodeKind::Aggregate:
      return MakeHashAggregate(BuildOperators(n->children[0], stats), n->group_by, n->items);
    case NodeKind::Sort: return MakeSort(BuildOperators(n->children[0], stats), n->order_by);
    case NodeKind::Limit: return MakeLimit(BuildOperators(n->children[0], stats), n->limit);
  }
  throw std::runtime_error("unknown plan node");
}

static bool StartsWithWord(const std::string& sql, const std::string& word) {
  size_t i = sql.find_first_not_of(" \t\n");
  if (i == std::string::npos || sql.size() < i + word.size()) return false;
  for (size_t k = 0; k < word.size(); ++k)
    if (std::toupper(static_cast<unsigned char>(sql[i + k])) != word[k]) return false;
  return true;
}

QueryResult Engine::Execute(const std::string& sql) {
  if (StartsWithWord(sql, "EXPLAIN")) {
    size_t i = sql.find_first_not_of(" \t\n");
    return Select(sql.substr(i + 7), true);
  }
  if (StartsWithWord(sql, "DELETE")) return Delete(sql);
  return Select(sql, false);
}

QueryResult Engine::Select(const std::string& sql, bool explain_only) {
  auto start = std::chrono::steady_clock::now();
  SchemaLookup lookup = [this](const std::string& t, std::optional<int64_t> v) { return SchemaOf(t, v); };
  PlanPtr plan = Optimize(BuildPlan(ParseSelect(sql), lookup), lookup);

  QueryResult r;
  r.plan = plan->Explain();
  if (!explain_only) {
    OpPtr root = BuildOperators(plan, &r.scan);
    r.batch = Collect(*root);
  }
  r.millis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  return r;
}

// DELETE rewrites every data file that contains a matching row: the surviving rows go to
// a new file, and one commit removes the old file and adds the new one. Files whose
// statistics rule out a match are never opened.
QueryResult Engine::Delete(const std::string& sql) {
  auto start = std::chrono::steady_clock::now();
  DeleteStmt st = ParseDelete(sql);
  DeltaTable table = Table(st.table);
  auto tx = table.Begin();
  TableSnapshot snap = table.Snapshot(tx.read_version());

  QueryResult r;
  int64_t deleted = 0;
  for (const auto& file : snap.files) {
    TableSnapshot one = snap;
    one.files = {file};
    std::vector<ExprPtr> preds;
    if (st.where) preds.push_back(st.where);
    ScanStats probe;
    auto matches = MakeParquetScan(table.root(), one, {}, preds, &probe);
    Batch hit = Collect(*matches);
    if (hit.num_rows == 0) continue;

    tx.MarkRead(file.path);
    auto keep_pred = st.where ? std::vector<ExprPtr>{NotOf(st.where)} : std::vector<ExprPtr>{Lit(false)};
    auto keep_scan = MakeParquetScan(table.root(), one, {}, keep_pred);
    Batch keep = Collect(*keep_scan);
    deleted += hit.num_rows;

    tx.Remove(file.path);
    if (keep.num_rows > 0) {
      std::string name = RandomName();
      WriteParquet(keep, table.root() / name);
      tx.Add(DescribeParquetFile(table.root(), name));
    }
  }

  if (deleted > 0) r.committed_version = tx.Commit("DELETE");
  r.batch.schema = {{"deleted_rows", Type::Int64}};
  r.batch.columns = {Column::Make(Type::Int64)};
  r.batch.columns[0].Append(deleted);
  r.batch.num_rows = 1;
  r.millis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  return r;
}

std::string FormatTable(const Batch& b, size_t max_rows) {
  size_t n = std::min(b.num_rows, max_rows);
  std::vector<size_t> width(b.schema.size());
  for (size_t c = 0; c < b.schema.size(); ++c) {
    width[c] = b.schema[c].name.size();
    for (size_t r = 0; r < n; ++r) width[c] = std::max(width[c], ValueToString(b.columns[c].Get(r)).size());
  }
  std::ostringstream os;
  for (size_t c = 0; c < b.schema.size(); ++c) os << std::left << std::setw(width[c] + 2) << b.schema[c].name;
  os << "\n";
  for (size_t c = 0; c < b.schema.size(); ++c) os << std::string(width[c], '-') << "  ";
  os << "\n";
  for (size_t r = 0; r < n; ++r) {
    for (size_t c = 0; c < b.schema.size(); ++c)
      os << std::left << std::setw(width[c] + 2) << ValueToString(b.columns[c].Get(r));
    os << "\n";
  }
  os << "(" << b.num_rows << " rows)\n";
  return os.str();
}

}  // namespace lh
