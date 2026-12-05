#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace lh {

constexpr size_t kBatchSize = 4096;

enum class Type { Int64, Double, String, Bool };

const char* TypeName(Type t);

using Value = std::variant<std::monostate, int64_t, double, std::string, bool>;

std::string ValueToString(const Value& v);
bool IsNull(const Value& v);
double AsDouble(const Value& v);

// A column of one type. Only the vector matching `type` is used; `valid` is empty
// when the column has no nulls, which keeps the common case branch-free.
struct Column {
  Type type = Type::Int64;
  std::vector<int64_t> i64;
  std::vector<double> f64;
  std::vector<std::string> str;
  std::vector<uint8_t> b;
  std::vector<uint8_t> valid;

  static Column Make(Type t) {
    Column c;
    c.type = t;
    return c;
  }

  size_t size() const;
  bool IsNull(size_t i) const { return !valid.empty() && !valid[i]; }
  Value Get(size_t i) const;
  void Append(const Value& v);
  void Reserve(size_t n);
  Column Take(const std::vector<uint32_t>& rows) const;
};

struct Field {
  std::string name;
  Type type;
};

using Schema = std::vector<Field>;

int FieldIndex(const Schema& schema, const std::string& name);

struct Batch {
  Schema schema;
  std::vector<Column> columns;
  size_t num_rows = 0;

  int FieldIndex(const std::string& name) const { return lh::FieldIndex(schema, name); }
  const Column& column(const std::string& name) const;
  Batch Take(const std::vector<uint32_t>& rows) const;
};

}  // namespace lh
