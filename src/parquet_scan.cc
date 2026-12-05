#include "lh/parquet_scan.h"

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/file_reader.h>
#include <parquet/statistics.h>

#include <chrono>
#include <numeric>
#include <stdexcept>

namespace lh {

namespace fs = std::filesystem;

static void Check(const arrow::Status& s) {
  if (!s.ok()) throw std::runtime_error(s.ToString());
}

template <typename T>
static T Unwrap(arrow::Result<T> r) {
  if (!r.ok()) throw std::runtime_error(r.status().ToString());
  return std::move(r).ValueUnsafe();
}

// Days since epoch to "YYYY-MM-DD" (Howard Hinnant's civil_from_days).
static std::string DateString(int32_t days) {
  int64_t z = days + 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  int64_t doe = z - era * 146097;
  int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = yoe + era * 400;
  int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  int64_t mp = (5 * doy + 2) / 153;
  int64_t d = doy - (153 * mp + 2) / 5 + 1;
  int64_t m = mp < 10 ? mp + 3 : mp - 9;
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%04lld-%02lld-%02lld", static_cast<long long>(y + (m <= 2)),
                static_cast<long long>(m), static_cast<long long>(d));
  return buf;
}

static Type FromArrow(const arrow::DataType& t) {
  switch (t.id()) {
    case arrow::Type::INT8:
    case arrow::Type::INT16:
    case arrow::Type::INT32:
    case arrow::Type::INT64:
    case arrow::Type::UINT32: return Type::Int64;
    case arrow::Type::FLOAT:
    case arrow::Type::DOUBLE:
    case arrow::Type::DECIMAL128: return Type::Double;
    case arrow::Type::BOOL: return Type::Bool;
    default: return Type::String;  // strings, dates
  }
}

// Appends rows [offset, offset + length) of an Arrow array to a column.
static void AppendArrow(Column& col, const arrow::Array& arr, int64_t offset, int64_t length) {
  bool track = arr.null_count() > 0 || !col.valid.empty();
  if (track && col.valid.empty()) col.valid.assign(col.size(), 1);
  for (int64_t i = offset; i < offset + length; ++i) {
    bool is_null = arr.IsNull(i);
    if (track) col.valid.push_back(is_null ? 0 : 1);
    switch (arr.type_id()) {
      case arrow::Type::INT64: col.i64.push_back(static_cast<const arrow::Int64Array&>(arr).Value(i)); break;
      case arrow::Type::INT32: col.i64.push_back(static_cast<const arrow::Int32Array&>(arr).Value(i)); break;
      case arrow::Type::INT16: col.i64.push_back(static_cast<const arrow::Int16Array&>(arr).Value(i)); break;
      case arrow::Type::INT8: col.i64.push_back(static_cast<const arrow::Int8Array&>(arr).Value(i)); break;
      case arrow::Type::UINT32: col.i64.push_back(static_cast<const arrow::UInt32Array&>(arr).Value(i)); break;
      case arrow::Type::DOUBLE: col.f64.push_back(static_cast<const arrow::DoubleArray&>(arr).Value(i)); break;
      case arrow::Type::FLOAT: col.f64.push_back(static_cast<const arrow::FloatArray&>(arr).Value(i)); break;
      case arrow::Type::DECIMAL128: {
        const auto& d = static_cast<const arrow::Decimal128Array&>(arr);
        const auto& dt = static_cast<const arrow::Decimal128Type&>(*arr.type());
        col.f64.push_back(is_null ? 0.0 : arrow::Decimal128(d.GetValue(i)).ToDouble(dt.scale()));
        break;
      }
      case arrow::Type::BOOL: col.b.push_back(static_cast<const arrow::BooleanArray&>(arr).Value(i)); break;
      case arrow::Type::DATE32:
        col.str.push_back(is_null ? std::string() : DateString(static_cast<const arrow::Date32Array&>(arr).Value(i)));
        break;
      case arrow::Type::STRING:
        col.str.push_back(std::string(static_cast<const arrow::StringArray&>(arr).GetView(i)));
        break;
      case arrow::Type::LARGE_STRING:
        col.str.push_back(std::string(static_cast<const arrow::LargeStringArray&>(arr).GetView(i)));
        break;
      default:
        throw std::runtime_error("unsupported Parquet column type " + arr.type()->ToString());
    }
  }
}

// Converts Parquet footer statistics for one column chunk to Values.
static bool ChunkMinMax(const parquet::ColumnChunkMetaData& chunk, const parquet::ColumnDescriptor* descr,
                        Value& min, Value& max) {
  auto stats = chunk.statistics();
  if (!stats || !stats->HasMinMax()) return false;
  switch (stats->physical_type()) {
    case parquet::Type::INT32: {
      auto s = std::static_pointer_cast<parquet::Int32Statistics>(stats);
      if (descr->logical_type()->is_date()) {
        min = DateString(s->min());
        max = DateString(s->max());
      } else {
        min = static_cast<int64_t>(s->min());
        max = static_cast<int64_t>(s->max());
      }
      return true;
    }
    case parquet::Type::INT64: {
      auto s = std::static_pointer_cast<parquet::Int64Statistics>(stats);
      min = s->min();
      max = s->max();
      return true;
    }
    case parquet::Type::DOUBLE: {
      auto s = std::static_pointer_cast<parquet::DoubleStatistics>(stats);
      min = s->min();
      max = s->max();
      return true;
    }
    case parquet::Type::BYTE_ARRAY: {
      auto s = std::static_pointer_cast<parquet::ByteArrayStatistics>(stats);
      min = std::string(reinterpret_cast<const char*>(s->min().ptr), s->min().len);
      max = std::string(reinterpret_cast<const char*>(s->max().ptr), s->max().len);
      return true;
    }
    default:
      return false;
  }
}

static std::unique_ptr<parquet::arrow::FileReader> OpenReader(const fs::path& path) {
  auto file = Unwrap(arrow::io::ReadableFile::Open(path.string()));
  return Unwrap(parquet::arrow::OpenFile(file, arrow::default_memory_pool()));
}

AddFile DescribeParquetFile(const fs::path& root, const std::string& relative_path) {
  fs::path full = root / relative_path;
  auto reader = OpenReader(full);
  auto md = reader->parquet_reader()->metadata();

  AddFile f;
  f.path = relative_path;
  f.size_bytes = static_cast<int64_t>(fs::file_size(full));
  f.num_records = md->num_rows();
  f.modification_time = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count();

  for (int c = 0; c < md->num_columns(); ++c) {
    std::string name = md->schema()->Column(c)->name();
    ColumnStats agg;
    bool have = true;
    for (int rg = 0; rg < md->num_row_groups() && have; ++rg) {
      auto chunk = md->RowGroup(rg)->ColumnChunk(c);
      Value mn, mx;
      if (!ChunkMinMax(*chunk, md->schema()->Column(c), mn, mx)) {
        have = false;
        break;
      }
      if (auto st = chunk->statistics()) agg.null_count += st->null_count();
      auto less = [](const Value& a, const Value& b) {
        if (std::holds_alternative<std::string>(a)) return std::get<std::string>(a) < std::get<std::string>(b);
        return AsDouble(a) < AsDouble(b);
      };
      if (IsNull(agg.min) || less(mn, agg.min)) agg.min = mn;
      if (IsNull(agg.max) || less(agg.max, mx)) agg.max = mx;
    }
    if (have) f.stats[name] = agg;
  }
  return f;
}

namespace {

class ParquetScanOp : public Operator {
 public:
  ParquetScanOp(fs::path root, TableSnapshot snap, std::vector<std::string> columns,
                std::vector<ExprPtr> preds, ScanStats* stats)
      : root_(std::move(root)), columns_(std::move(columns)), preds_(std::move(preds)), stats_(stats) {
    for (const auto& c : columns_) {
      int i = FieldIndex(snap.schema, c);
      if (i < 0) throw std::runtime_error("unknown column " + c);
      schema_.push_back(snap.schema[i]);
    }
    for (auto& f : snap.files) {
      if (stats_) ++stats_->files_total;
      if (FileMayMatch(f)) files_.push_back(std::move(f));
      else if (stats_) ++stats_->files_skipped;
    }
    for (const auto& p : preds_) pred_ = pred_ ? AndOf(pred_, p) : p;
  }

  std::optional<Batch> Next() override {
    while (true) {
      if (table_ && offset_ < table_->num_rows()) return Emit();
      if (!NextRowGroup()) return std::nullopt;
    }
  }

  const Schema& schema() const override { return schema_; }

 private:
  bool FileMayMatch(const AddFile& f) const {
    for (const auto& p : preds_) {
      std::set<std::string> cols;
      p->CollectColumns(cols);
      for (const auto& c : cols) {
        auto it = f.stats.find(c);
        if (it != f.stats.end() && !MayMatch(*p, c, it->second.min, it->second.max)) return false;
      }
    }
    return true;
  }

  bool RowGroupMayMatch(const parquet::FileMetaData& md, int rg) const {
    auto group = md.RowGroup(rg);
    for (const auto& p : preds_) {
      std::set<std::string> cols;
      p->CollectColumns(cols);
      for (const auto& c : cols) {
        int ci = md.schema()->ColumnIndex(c);
        if (ci < 0) continue;
        Value mn, mx;
        if (ChunkMinMax(*group->ColumnChunk(ci), md.schema()->Column(ci), mn, mx) && !MayMatch(*p, c, mn, mx))
          return false;
      }
    }
    return true;
  }

  // Advances to the next row group that survives statistics pruning and reads only the
  // projected columns.
  bool NextRowGroup() {
    while (true) {
      if (!reader_ || rg_ >= reader_->num_row_groups()) {
        if (file_idx_ >= files_.size()) return false;
        reader_ = OpenReader(root_ / files_[file_idx_++].path);
        rg_ = 0;
        std::shared_ptr<arrow::Schema> as;
        Check(reader_->GetSchema(&as));
        indices_.clear();
        for (const auto& c : columns_) indices_.push_back(as->GetFieldIndex(c));
        continue;
      }
      int rg = rg_++;
      auto md = reader_->parquet_reader()->metadata();
      if (stats_) ++stats_->row_groups_total;
      if (!RowGroupMayMatch(*md, rg)) {
        if (stats_) ++stats_->row_groups_skipped;
        continue;
      }
      if (stats_) stats_->bytes_read += md->RowGroup(rg)->total_byte_size();
      auto t = Unwrap(reader_->ReadRowGroup(rg, indices_));
      table_ = Unwrap(t->CombineChunks());
      offset_ = 0;
      return true;
    }
  }

  std::optional<Batch> Emit() {
    int64_t len = std::min<int64_t>(kBatchSize, table_->num_rows() - offset_);
    Batch b;
    b.schema = schema_;
    b.num_rows = static_cast<size_t>(len);
    for (size_t c = 0; c < schema_.size(); ++c) {
      Column col = Column::Make(schema_[c].type);
      col.Reserve(len);
      AppendArrow(col, *table_->column(static_cast<int>(c))->chunk(0), offset_, len);
      b.columns.push_back(std::move(col));
    }
    offset_ += len;
    if (pred_) {
      auto rows = EvaluateFilter(*pred_, b);
      if (rows.size() != b.num_rows) b = b.Take(rows);
    }
    return b;
  }

  fs::path root_;
  std::vector<std::string> columns_;
  std::vector<ExprPtr> preds_;
  ExprPtr pred_;
  ScanStats* stats_;
  Schema schema_;
  std::vector<AddFile> files_;
  size_t file_idx_ = 0;
  std::unique_ptr<parquet::arrow::FileReader> reader_;
  int rg_ = 0;
  std::vector<int> indices_;
  std::shared_ptr<arrow::Table> table_;
  int64_t offset_ = 0;
};

}  // namespace

OpPtr MakeParquetScan(const fs::path& root, const TableSnapshot& snapshot, std::vector<std::string> columns,
                      std::vector<ExprPtr> predicates, ScanStats* stats) {
  if (columns.empty())
    for (const auto& f : snapshot.schema) columns.push_back(f.name);
  return std::make_unique<ParquetScanOp>(root, snapshot, std::move(columns), std::move(predicates), stats);
}

void WriteParquet(const Batch& batch, const fs::path& path) {
  std::vector<std::shared_ptr<arrow::Field>> fields;
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  for (size_t c = 0; c < batch.schema.size(); ++c) {
    const auto& col = batch.columns[c];
    std::shared_ptr<arrow::Array> arr;
    switch (col.type) {
      case Type::Int64: {
        arrow::Int64Builder b;
        for (size_t i = 0; i < col.size(); ++i) Check(col.IsNull(i) ? b.AppendNull() : b.Append(col.i64[i]));
        Check(b.Finish(&arr));
        fields.push_back(arrow::field(batch.schema[c].name, arrow::int64()));
        break;
      }
      case Type::Double: {
        arrow::DoubleBuilder b;
        for (size_t i = 0; i < col.size(); ++i) Check(col.IsNull(i) ? b.AppendNull() : b.Append(col.f64[i]));
        Check(b.Finish(&arr));
        fields.push_back(arrow::field(batch.schema[c].name, arrow::float64()));
        break;
      }
      case Type::String: {
        arrow::StringBuilder b;
        for (size_t i = 0; i < col.size(); ++i) Check(col.IsNull(i) ? b.AppendNull() : b.Append(col.str[i]));
        Check(b.Finish(&arr));
        fields.push_back(arrow::field(batch.schema[c].name, arrow::utf8()));
        break;
      }
      case Type::Bool: {
        arrow::BooleanBuilder b;
        for (size_t i = 0; i < col.size(); ++i) Check(col.IsNull(i) ? b.AppendNull() : b.Append(col.b[i] != 0));
        Check(b.Finish(&arr));
        fields.push_back(arrow::field(batch.schema[c].name, arrow::boolean()));
        break;
      }
    }
    arrays.push_back(arr);
  }
  auto table = arrow::Table::Make(arrow::schema(fields), arrays);
  auto out = Unwrap(arrow::io::FileOutputStream::Open(path.string()));
  Check(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, 128 * 1024));
  Check(out->Close());
}

}  // namespace lh
