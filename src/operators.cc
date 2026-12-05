#include "lh/operators.h"

#include <algorithm>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <unordered_map>

namespace lh {

Batch Collect(Operator& op) {
  Batch out;
  out.schema = op.schema();
  for (const auto& f : out.schema) out.columns.push_back(Column::Make(f.type));
  while (auto b = op.Next()) {
    for (size_t c = 0; c < out.columns.size(); ++c) {
      auto& dst = out.columns[c];
      const auto& src = b->columns[c];
      bool track = !src.valid.empty() || !dst.valid.empty();
      if (track && dst.valid.empty()) dst.valid.assign(dst.size(), 1);
      switch (dst.type) {
        case Type::Int64: dst.i64.insert(dst.i64.end(), src.i64.begin(), src.i64.end()); break;
        case Type::Double: dst.f64.insert(dst.f64.end(), src.f64.begin(), src.f64.end()); break;
        case Type::String: dst.str.insert(dst.str.end(), src.str.begin(), src.str.end()); break;
        case Type::Bool: dst.b.insert(dst.b.end(), src.b.begin(), src.b.end()); break;
      }
      if (track) {
        if (src.valid.empty()) dst.valid.insert(dst.valid.end(), src.size(), 1);
        else dst.valid.insert(dst.valid.end(), src.valid.begin(), src.valid.end());
      }
    }
    out.num_rows += b->num_rows;
  }
  return out;
}

// Slices a large batch into kBatchSize pieces for operators that materialize.
class BatchQueue : public Operator {
 public:
  BatchQueue(Batch all) : all_(std::move(all)) {}
  std::optional<Batch> Next() override {
    if (pos_ >= all_.num_rows) return std::nullopt;
    size_t end = std::min(all_.num_rows, pos_ + kBatchSize);
    std::vector<uint32_t> rows(end - pos_);
    std::iota(rows.begin(), rows.end(), static_cast<uint32_t>(pos_));
    pos_ = end;
    return all_.Take(rows);
  }
  const Schema& schema() const override { return all_.schema; }

 private:
  Batch all_;
  size_t pos_ = 0;
};

// ---------- Filter ----------

class FilterOp : public Operator {
 public:
  FilterOp(OpPtr child, ExprPtr pred) : child_(std::move(child)), pred_(std::move(pred)) {}
  std::optional<Batch> Next() override {
    while (auto b = child_->Next()) {
      auto rows = EvaluateFilter(*pred_, *b);
      if (rows.empty()) continue;
      if (rows.size() == b->num_rows) return b;
      return b->Take(rows);
    }
    return std::nullopt;
  }
  const Schema& schema() const override { return child_->schema(); }

 private:
  OpPtr child_;
  ExprPtr pred_;
};

// ---------- Project ----------

class ProjectOp : public Operator {
 public:
  ProjectOp(OpPtr child, std::vector<SelectItem> items) : child_(std::move(child)), items_(std::move(items)) {
    for (const auto& it : items_) schema_.push_back({it.alias, ResultType(*it.expr, child_->schema())});
  }
  std::optional<Batch> Next() override {
    auto b = child_->Next();
    if (!b) return std::nullopt;
    Batch out;
    out.schema = schema_;
    out.num_rows = b->num_rows;
    for (const auto& it : items_) out.columns.push_back(Evaluate(*it.expr, *b));
    return out;
  }
  const Schema& schema() const override { return schema_; }

 private:
  OpPtr child_;
  std::vector<SelectItem> items_;
  Schema schema_;
};

// ---------- Hash join ----------

// Joins on a single equality key. The build side is fully hashed first; probe
// batches then stream through and emit matching row pairs.
class HashJoinOp : public Operator {
 public:
  HashJoinOp(OpPtr probe, OpPtr build, std::string pkey, std::string bkey)
      : probe_(std::move(probe)), build_op_(std::move(build)), pkey_(std::move(pkey)), bkey_(std::move(bkey)) {
    schema_ = probe_->schema();
    const auto& bs = build_op_->schema();
    schema_.insert(schema_.end(), bs.begin(), bs.end());
  }

  std::optional<Batch> Next() override {
    if (!built_) Build();
    while (auto b = probe_->Next()) {
      const Column& key = b->column(pkey_);
      std::vector<uint32_t> probe_rows, build_rows;
      for (uint32_t i = 0; i < b->num_rows; ++i) {
        if (key.IsNull(i)) continue;
        auto [lo, hi] = table_.equal_range(KeyOf(key, i));
        for (auto it = lo; it != hi; ++it) {
          probe_rows.push_back(i);
          build_rows.push_back(it->second);
        }
      }
      if (probe_rows.empty()) continue;
      Batch left = b->Take(probe_rows);
      Batch right = build_.Take(build_rows);
      Batch out;
      out.schema = schema_;
      out.num_rows = left.num_rows;
      out.columns = std::move(left.columns);
      for (auto& c : right.columns) out.columns.push_back(std::move(c));
      return out;
    }
    return std::nullopt;
  }
  const Schema& schema() const override { return schema_; }

 private:
  static std::string KeyOf(const Column& c, size_t i) {
    switch (c.type) {
      case Type::Int64: return std::to_string(c.i64[i]);
      case Type::String: return c.str[i];
      case Type::Double: return std::to_string(c.f64[i]);
      case Type::Bool: return c.b[i] ? "1" : "0";
    }
    return {};
  }

  void Build() {
    build_ = Collect(*build_op_);
    const Column& key = build_.column(bkey_);
    table_.reserve(build_.num_rows);
    for (uint32_t i = 0; i < build_.num_rows; ++i)
      if (!key.IsNull(i)) table_.emplace(KeyOf(key, i), i);
    built_ = true;
  }

  OpPtr probe_, build_op_;
  std::string pkey_, bkey_;
  Schema schema_;
  Batch build_;
  std::unordered_multimap<std::string, uint32_t> table_;
  bool built_ = false;
};

// ---------- Hash aggregate ----------

struct AggState {
  int64_t count = 0;
  double sum = 0;
  int64_t isum = 0;
  Value min, max;
};

class HashAggOp : public Operator {
 public:
  HashAggOp(OpPtr child, std::vector<std::string> group_by, std::vector<SelectItem> items)
      : child_(std::move(child)), group_by_(std::move(group_by)) {
    const Schema& in = child_->schema();
    for (const auto& g : group_by_) schema_.push_back(in[FieldIndex(in, g)]);
    for (auto& it : items) {
      if (!it.expr->HasAggregate()) continue;
      if (it.expr->kind != ExprKind::Agg) throw std::runtime_error("expressions over aggregates are not supported");
      aggs_.push_back(it);
      schema_.push_back({it.alias, ResultType(*it.expr, in)});
    }
  }

  std::optional<Batch> Next() override {
    if (!out_) Run();
    return out_->Next();
  }
  const Schema& schema() const override { return schema_; }

 private:
  void Run() {
    std::unordered_map<std::string, size_t> index;
    std::vector<std::vector<Value>> keys;
    std::vector<std::vector<AggState>> states;

    while (auto b = child_->Next()) {
      std::vector<const Column*> gcols;
      for (const auto& g : group_by_) gcols.push_back(&b->column(g));
      std::vector<Column> inputs;
      for (const auto& a : aggs_) {
        if (a.expr->count_star) inputs.emplace_back();
        else inputs.push_back(Evaluate(*a.expr->args[0], *b));
      }

      for (size_t r = 0; r < b->num_rows; ++r) {
        std::string k;
        for (const auto* c : gcols) {
          k += ValueToString(c->Get(r));
          k += '\x1f';
        }
        auto [it, inserted] = index.try_emplace(k, keys.size());
        if (inserted) {
          std::vector<Value> kv;
          for (const auto* c : gcols) kv.push_back(c->Get(r));
          keys.push_back(std::move(kv));
          states.emplace_back(aggs_.size());
        }
        auto& st = states[it->second];
        for (size_t a = 0; a < aggs_.size(); ++a) Update(st[a], *aggs_[a].expr, inputs[a], r);
      }
    }

    // A global aggregate over zero rows still returns one row.
    if (group_by_.empty() && keys.empty()) {
      keys.emplace_back();
      states.emplace_back(aggs_.size());
    }

    Batch out;
    out.schema = schema_;
    for (const auto& f : schema_) out.columns.push_back(Column::Make(f.type));
    for (size_t g = 0; g < keys.size(); ++g) {
      size_t c = 0;
      for (const auto& v : keys[g]) out.columns[c++].Append(v);
      for (size_t a = 0; a < aggs_.size(); ++a) out.columns[c++].Append(Final(states[g][a], *aggs_[a].expr));
    }
    out.num_rows = keys.size();
    out_ = std::make_unique<BatchQueue>(std::move(out));
  }

  static void Update(AggState& s, const Expr& e, const Column& in, size_t r) {
    if (e.count_star) {
      ++s.count;
      return;
    }
    if (in.IsNull(r)) return;
    ++s.count;
    Value v = in.Get(r);
    if (e.agg == AggFn::Sum || e.agg == AggFn::Avg) {
      if (in.type == Type::Int64) s.isum += in.i64[r];
      else s.sum += AsDouble(v);
    }
    if (e.agg == AggFn::Min || e.agg == AggFn::Max) {
      auto less = [&](const Value& a, const Value& b) {
        if (std::holds_alternative<std::string>(a)) return std::get<std::string>(a) < std::get<std::string>(b);
        return AsDouble(a) < AsDouble(b);
      };
      if (IsNull(s.min) || less(v, s.min)) s.min = v;
      if (IsNull(s.max) || less(s.max, v)) s.max = v;
    }
  }

  static Value Final(const AggState& s, const Expr& e) {
    switch (e.agg) {
      case AggFn::Count: return s.count;
      case AggFn::Sum:
        if (s.count == 0) return std::monostate{};
        return s.sum == 0 ? Value(s.isum) : Value(s.sum + static_cast<double>(s.isum));
      case AggFn::Avg:
        if (s.count == 0) return std::monostate{};
        return (s.sum + static_cast<double>(s.isum)) / static_cast<double>(s.count);
      case AggFn::Min: return s.min;
      case AggFn::Max: return s.max;
    }
    return std::monostate{};
  }

  OpPtr child_;
  std::vector<std::string> group_by_;
  std::vector<SelectItem> aggs_;
  Schema schema_;
  std::unique_ptr<BatchQueue> out_;
};

// ---------- Sort ----------

class SortOp : public Operator {
 public:
  SortOp(OpPtr child, std::vector<OrderItem> order) : child_(std::move(child)), order_(std::move(order)) {}
  std::optional<Batch> Next() override {
    if (!out_) {
      Batch all = Collect(*child_);
      std::vector<uint32_t> idx(all.num_rows);
      std::iota(idx.begin(), idx.end(), 0u);
      std::vector<const Column*> cols;
      for (const auto& o : order_) cols.push_back(&all.column(o.column));
      std::stable_sort(idx.begin(), idx.end(), [&](uint32_t a, uint32_t b) {
        for (size_t k = 0; k < cols.size(); ++k) {
          int c = CompareRows(*cols[k], a, b);
          if (c != 0) return order_[k].desc ? c > 0 : c < 0;
        }
        return false;
      });
      out_ = std::make_unique<BatchQueue>(all.Take(idx));
    }
    return out_->Next();
  }
  const Schema& schema() const override { return child_->schema(); }

 private:
  static int CompareRows(const Column& c, uint32_t a, uint32_t b) {
    bool na = c.IsNull(a), nb = c.IsNull(b);
    if (na || nb) return na == nb ? 0 : (na ? 1 : -1);  // nulls last
    switch (c.type) {
      case Type::Int64: return (c.i64[a] > c.i64[b]) - (c.i64[a] < c.i64[b]);
      case Type::Double: return (c.f64[a] > c.f64[b]) - (c.f64[a] < c.f64[b]);
      case Type::String: return c.str[a].compare(c.str[b]);
      case Type::Bool: return c.b[a] - c.b[b];
    }
    return 0;
  }

  OpPtr child_;
  std::vector<OrderItem> order_;
  std::unique_ptr<BatchQueue> out_;
};

// ---------- Limit ----------

class LimitOp : public Operator {
 public:
  LimitOp(OpPtr child, int64_t n) : child_(std::move(child)), left_(n) {}
  std::optional<Batch> Next() override {
    if (left_ <= 0) return std::nullopt;
    auto b = child_->Next();
    if (!b) return std::nullopt;
    if (static_cast<int64_t>(b->num_rows) > left_) {
      std::vector<uint32_t> rows(left_);
      std::iota(rows.begin(), rows.end(), 0u);
      *b = b->Take(rows);
    }
    left_ -= static_cast<int64_t>(b->num_rows);
    return b;
  }
  const Schema& schema() const override { return child_->schema(); }

 private:
  OpPtr child_;
  int64_t left_;
};

OpPtr MakeFilter(OpPtr c, ExprPtr p) { return std::make_unique<FilterOp>(std::move(c), std::move(p)); }
OpPtr MakeProject(OpPtr c, std::vector<SelectItem> i) { return std::make_unique<ProjectOp>(std::move(c), std::move(i)); }
OpPtr MakeHashJoin(OpPtr p, OpPtr b, std::string pk, std::string bk) {
  return std::make_unique<HashJoinOp>(std::move(p), std::move(b), std::move(pk), std::move(bk));
}
OpPtr MakeHashAggregate(OpPtr c, std::vector<std::string> g, std::vector<SelectItem> a) {
  return std::make_unique<HashAggOp>(std::move(c), std::move(g), std::move(a));
}
OpPtr MakeSort(OpPtr c, std::vector<OrderItem> o) { return std::make_unique<SortOp>(std::move(c), std::move(o)); }
OpPtr MakeLimit(OpPtr c, int64_t n) { return std::make_unique<LimitOp>(std::move(c), n); }

}  // namespace lh
