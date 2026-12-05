#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace lh::json {

// Minimal JSON value, enough for the transaction log format.
struct Value;
using Array = std::vector<Value>;
using Object = std::map<std::string, Value>;

struct Value {
  std::variant<std::nullptr_t, bool, int64_t, double, std::string, std::shared_ptr<Array>,
               std::shared_ptr<Object>>
      v = nullptr;

  Value() = default;
  Value(std::nullptr_t) {}
  Value(bool b) : v(b) {}
  Value(int x) : v(static_cast<int64_t>(x)) {}
  Value(int64_t x) : v(x) {}
  Value(double x) : v(x) {}
  Value(const char* s) : v(std::string(s)) {}
  Value(std::string s) : v(std::move(s)) {}
  Value(Array a) : v(std::make_shared<Array>(std::move(a))) {}
  Value(Object o) : v(std::make_shared<Object>(std::move(o))) {}

  bool is_object() const { return std::holds_alternative<std::shared_ptr<Object>>(v); }
  bool contains(const std::string& k) const { return is_object() && obj().count(k) > 0; }
  const Object& obj() const { return *std::get<std::shared_ptr<Object>>(v); }
  const Array& arr() const { return *std::get<std::shared_ptr<Array>>(v); }
  const std::string& str() const { return std::get<std::string>(v); }
  int64_t i64() const;
  const Value& operator[](const std::string& k) const { return obj().at(k); }
};

std::string Dump(const Value& v);
Value Parse(const std::string& text);

}  // namespace lh::json
