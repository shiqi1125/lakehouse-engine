#include "lh/batch.h"

#include <charconv>
#include <sstream>
#include <string_view>
#include <stdexcept>

namespace lh {

const char* TypeName(Type t) {
  switch (t) {
    case Type::Int64: return "BIGINT";
    case Type::Double: return "DOUBLE";
    case Type::String: return "VARCHAR";
    case Type::Bool: return "BOOLEAN";
  }
  return "?";
}

bool IsNull(const Value& v) { return std::holds_alternative<std::monostate>(v); }

double AsDouble(const Value& v) {
  if (auto p = std::get_if<int64_t>(&v)) return static_cast<double>(*p);
  if (auto p = std::get_if<double>(&v)) return *p;
  if (auto p = std::get_if<bool>(&v)) return *p ? 1.0 : 0.0;
  throw std::runtime_error("value is not numeric");
}

std::string ValueToString(const Value& v) {
  std::ostringstream os;
  std::visit(
      [&](auto&& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::monostate>) os << "NULL";
        else if constexpr (std::is_same_v<T, bool>) os << (x ? "true" : "false");
        else if constexpr (std::is_same_v<T, double>) {
          char buf[32];
          auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), x);
          os << std::string_view(buf, end - buf);
        } else os << x;
      },
      v);
  return os.str();
}

size_t Column::size() const {
  switch (type) {
    case Type::Int64: return i64.size();
    case Type::Double: return f64.size();
    case Type::String: return str.size();
    case Type::Bool: return b.size();
  }
  return 0;
}

Value Column::Get(size_t i) const {
  if (IsNull(i)) return std::monostate{};
  switch (type) {
    case Type::Int64: return i64[i];
    case Type::Double: return f64[i];
    case Type::String: return str[i];
    case Type::Bool: return b[i] != 0;
  }
  return std::monostate{};
}

void Column::Append(const Value& v) {
  bool null = lh::IsNull(v);
  if (null || !valid.empty()) {
    if (valid.empty()) valid.assign(size(), 1);
    valid.push_back(null ? 0 : 1);
  }
  switch (type) {
    case Type::Int64:
      i64.push_back(null ? 0 : (std::holds_alternative<int64_t>(v) ? std::get<int64_t>(v)
                                                                   : static_cast<int64_t>(AsDouble(v))));
      break;
    case Type::Double: f64.push_back(null ? 0.0 : AsDouble(v)); break;
    case Type::String: str.push_back(null ? std::string() : std::get<std::string>(v)); break;
    case Type::Bool: b.push_back(null ? 0 : std::get<bool>(v)); break;
  }
}

void Column::Reserve(size_t n) {
  switch (type) {
    case Type::Int64: i64.reserve(n); break;
    case Type::Double: f64.reserve(n); break;
    case Type::String: str.reserve(n); break;
    case Type::Bool: b.reserve(n); break;
  }
}

template <typename V>
static V Gather(const V& src, const std::vector<uint32_t>& rows) {
  V out;
  out.reserve(rows.size());
  for (uint32_t r : rows) out.push_back(src[r]);
  return out;
}

Column Column::Take(const std::vector<uint32_t>& rows) const {
  Column out = Make(type);
  switch (type) {
    case Type::Int64: out.i64 = Gather(i64, rows); break;
    case Type::Double: out.f64 = Gather(f64, rows); break;
    case Type::String: out.str = Gather(str, rows); break;
    case Type::Bool: out.b = Gather(b, rows); break;
  }
  if (!valid.empty()) out.valid = Gather(valid, rows);
  return out;
}

int FieldIndex(const Schema& schema, const std::string& name) {
  for (size_t i = 0; i < schema.size(); ++i) {
    if (schema[i].name == name) return static_cast<int>(i);
  }
  return -1;
}

const Column& Batch::column(const std::string& name) const {
  int i = FieldIndex(name);
  if (i < 0) throw std::runtime_error("unknown column: " + name);
  return columns[i];
}

Batch Batch::Take(const std::vector<uint32_t>& rows) const {
  Batch out;
  out.schema = schema;
  out.num_rows = rows.size();
  out.columns.reserve(columns.size());
  for (const auto& c : columns) out.columns.push_back(c.Take(rows));
  return out;
}

}  // namespace lh
