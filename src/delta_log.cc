#include "lh/delta_log.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_map>

#include "lh/json.h"

namespace lh {

namespace fs = std::filesystem;

static int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static json::Value ValueToJson(const Value& v) {
  if (auto p = std::get_if<int64_t>(&v)) return *p;
  if (auto p = std::get_if<double>(&v)) return *p;
  if (auto p = std::get_if<std::string>(&v)) return *p;
  if (auto p = std::get_if<bool>(&v)) return *p;
  return nullptr;
}

static Value JsonToValue(const json::Value& j) {
  if (auto p = std::get_if<int64_t>(&j.v)) return *p;
  if (auto p = std::get_if<double>(&j.v)) return *p;
  if (auto p = std::get_if<std::string>(&j.v)) return *p;
  if (auto p = std::get_if<bool>(&j.v)) return *p;
  return std::monostate{};
}

static Type TypeFromName(const std::string& n) {
  if (n == "BIGINT") return Type::Int64;
  if (n == "DOUBLE") return Type::Double;
  if (n == "BOOLEAN") return Type::Bool;
  return Type::String;
}

static json::Value SchemaToJson(const Schema& s) {
  json::Array fields;
  for (const auto& f : s) fields.push_back(json::Object{{"name", f.name}, {"type", TypeName(f.type)}});
  return fields;
}

static json::Value AddToJson(const AddFile& f) {
  json::Object stats;
  for (const auto& [col, st] : f.stats) {
    stats[col] = json::Object{{"min", ValueToJson(st.min)}, {"max", ValueToJson(st.max)},
                              {"nullCount", st.null_count}};
  }
  return json::Object{{"path", f.path},
                      {"size", f.size_bytes},
                      {"numRecords", f.num_records},
                      {"modificationTime", f.modification_time},
                      {"stats", stats}};
}

static AddFile AddFromJson(const json::Value& j) {
  AddFile f;
  f.path = j["path"].str();
  f.size_bytes = j["size"].i64();
  f.num_records = j["numRecords"].i64();
  f.modification_time = j["modificationTime"].i64();
  for (const auto& [col, st] : j["stats"].obj()) {
    f.stats[col] = ColumnStats{JsonToValue(st["min"]), JsonToValue(st["max"]), st["nullCount"].i64()};
  }
  return f;
}

DeltaTable::DeltaTable(fs::path root) : root_(std::move(root)) {}

fs::path DeltaTable::LogPath(int64_t version) const {
  char name[32];
  std::snprintf(name, sizeof(name), "%020lld.json", static_cast<long long>(version));
  return root_ / "_delta_log" / name;
}

DeltaTable DeltaTable::Create(const fs::path& root, const Schema& schema) {
  fs::create_directories(root / "_delta_log");
  DeltaTable t(root);
  std::string body =
      json::Dump(json::Object{{"metaData", json::Object{{"schema", SchemaToJson(schema)},
                                                        {"createdTime", NowMs()}}}}) +
      "\n" +
      json::Dump(json::Object{{"commitInfo", json::Object{{"operation", "CREATE TABLE"},
                                                          {"timestamp", NowMs()}}}}) +
      "\n";
  if (!t.TryWrite(0, body)) throw std::runtime_error("table already exists at " + root.string());
  return t;
}

int64_t DeltaTable::LatestVersion() const {
  int64_t latest = -1;
  for (const auto& entry : fs::directory_iterator(root_ / "_delta_log")) {
    const auto name = entry.path().filename().string();
    if (entry.path().extension() == ".json" && name.find(".tmp") == std::string::npos) {
      latest = std::max<int64_t>(latest, std::stoll(entry.path().stem().string()));
    }
  }
  return latest;
}

// Put-if-absent: write to a temp file, then link it into place. link() fails if the
// target exists, which gives the same guarantee as a conditional PUT on object storage.
bool DeltaTable::TryWrite(int64_t version, const std::string& body) const {
  fs::path target = LogPath(version);
  fs::path tmp = target;
  tmp += ".tmp." + std::to_string(::getpid()) + "." + std::to_string(NowMs());
  {
    std::ofstream out(tmp, std::ios::binary);
    out << body;
    out.flush();
    if (!out) throw std::runtime_error("failed to write " + tmp.string());
  }
  int rc = ::link(tmp.c_str(), target.c_str());
  fs::remove(tmp);
  return rc == 0;
}

std::vector<std::string> DeltaTable::ReadCommit(int64_t version) const {
  std::ifstream in(LogPath(version));
  if (!in) throw std::runtime_error("missing commit " + std::to_string(version));
  std::vector<std::string> lines;
  for (std::string line; std::getline(in, line);)
    if (!line.empty()) lines.push_back(line);
  return lines;
}

TableSnapshot DeltaTable::Snapshot(std::optional<int64_t> version) const {
  TableSnapshot snap;
  int64_t last = LatestVersion();
  int64_t target = version.value_or(last);
  if (target < 0 || target > last) throw std::runtime_error("no such table version " + std::to_string(target));

  std::unordered_map<std::string, AddFile> live;
  std::vector<std::string> order;
  for (int64_t v = 0; v <= target; ++v) {
    for (const auto& line : ReadCommit(v)) {
      json::Value action = json::Parse(line);
      if (action.contains("metaData")) {
        snap.schema.clear();
        for (const auto& f : action["metaData"]["schema"].arr())
          snap.schema.push_back({f["name"].str(), TypeFromName(f["type"].str())});
      } else if (action.contains("add")) {
        AddFile f = AddFromJson(action["add"]);
        if (!live.count(f.path)) order.push_back(f.path);
        live[f.path] = std::move(f);
      } else if (action.contains("remove")) {
        live.erase(action["remove"]["path"].str());
      } else if (action.contains("commitInfo")) {
        snap.timestamp_ms = action["commitInfo"]["timestamp"].i64();
      }
    }
  }
  for (const auto& p : order)
    if (auto it = live.find(p); it != live.end()) snap.files.push_back(it->second);
  snap.version = target;
  return snap;
}

TableSnapshot DeltaTable::SnapshotAsOf(int64_t timestamp_ms) const {
  int64_t best = -1;
  for (int64_t v = 0; v <= LatestVersion(); ++v) {
    for (const auto& line : ReadCommit(v)) {
      json::Value a = json::Parse(line);
      if (a.contains("commitInfo") && a["commitInfo"]["timestamp"].i64() <= timestamp_ms) best = v;
    }
  }
  if (best < 0) throw std::runtime_error("no version at or before that timestamp");
  return Snapshot(best);
}

DeltaTable::Transaction DeltaTable::Begin() { return Transaction(this, LatestVersion()); }

// A concurrent commit conflicts with us if it removed a file we read or are removing,
// or if it changed the schema. Pure appends by others never conflict with appends.
void DeltaTable::CheckConflicts(const Transaction& tx, int64_t from, int64_t to) const {
  for (int64_t v = from; v <= to; ++v) {
    for (const auto& line : ReadCommit(v)) {
      json::Value a = json::Parse(line);
      if (a.contains("metaData"))
        throw ConcurrentModification("schema changed by version " + std::to_string(v));
      if (a.contains("remove")) {
        const std::string& p = a["remove"]["path"].str();
        bool touched = tx.read_files_.count(p) > 0 ||
                       std::find(tx.removes_.begin(), tx.removes_.end(), p) != tx.removes_.end();
        if (touched)
          throw ConcurrentModification("file " + p + " was removed by version " + std::to_string(v));
      }
    }
  }
}

int64_t DeltaTable::Transaction::Commit(const std::string& operation, int max_attempts) {
  std::ostringstream body;
  int64_t ts = NowMs();
  for (const auto& p : removes_)
    body << json::Dump(json::Object{{"remove", json::Object{{"path", p}, {"deletionTimestamp", ts}}}}) << "\n";
  for (const auto& f : adds_) body << json::Dump(json::Object{{"add", AddToJson(f)}}) << "\n";

  int64_t attempt_version = read_version_ + 1;
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    std::string info = json::Dump(json::Object{
        {"commitInfo", json::Object{{"operation", operation},
                                    {"timestamp", ts},
                                    {"readVersion", read_version_}}}});
    if (table_->TryWrite(attempt_version, body.str() + info + "\n")) return attempt_version;

    // Someone else took this version. Check what they did, then try the next one.
    int64_t latest = table_->LatestVersion();
    table_->CheckConflicts(*this, attempt_version, latest);
    attempt_version = latest + 1;
  }
  throw ConcurrentModification("gave up after " + std::to_string(max_attempts) + " attempts");
}

int64_t DeltaTable::AppendFile(const std::string& relative_path) {
  auto tx = Begin();
  tx.Add(DescribeParquetFile(root_, relative_path));
  return tx.Commit("WRITE");
}

}  // namespace lh
