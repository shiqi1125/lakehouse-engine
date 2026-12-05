// lhsql: command-line front end.
//
//   lhsql -w ./warehouse load lineitem data/lineitem/*.parquet
//   lhsql -w ./warehouse sql "SELECT l_returnflag, count(*) FROM lineitem GROUP BY l_returnflag"
//   lhsql -w ./warehouse sql "SELECT count(*) FROM lineitem VERSION AS OF 1"
//   lhsql -w ./warehouse history lineitem
//   lhsql -w ./warehouse             (interactive shell)
#include <iostream>
#include <string>

#include "lh/engine.h"

using namespace lh;

static void Run(Engine& eng, const std::string& sql, bool csv) {
  QueryResult r = eng.Execute(sql);
  if (r.batch.schema.empty()) {
    std::cout << r.plan;
    return;
  }
  if (csv) {
    for (size_t c = 0; c < r.batch.schema.size(); ++c) std::cout << (c ? "," : "") << r.batch.schema[c].name;
    std::cout << "\n";
    for (size_t row = 0; row < r.batch.num_rows; ++row) {
      for (size_t c = 0; c < r.batch.schema.size(); ++c)
        std::cout << (c ? "," : "") << ValueToString(r.batch.columns[c].Get(row));
      std::cout << "\n";
    }
    return;
  }
  std::cout << FormatTable(r.batch);
  std::cout << r.millis << " ms, files " << r.scan.files_total - r.scan.files_skipped << "/" << r.scan.files_total
            << ", row groups " << r.scan.row_groups_total - r.scan.row_groups_skipped << "/"
            << r.scan.row_groups_total << ", " << r.scan.bytes_read / 1024 << " KiB read";
  if (r.committed_version >= 0) std::cout << ", committed version " << r.committed_version;
  std::cout << "\n";
}

int main(int argc, char** argv) {
  std::string warehouse = "./warehouse";
  bool csv = false;
  int i = 1;
  for (; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-w" && i + 1 < argc) warehouse = argv[++i];
    else if (a == "--csv") csv = true;
    else break;
  }
  Engine eng(warehouse);

  try {
    if (i < argc) {
      std::string cmd = argv[i];
      if (cmd == "load" && i + 2 < argc) {
        std::vector<std::filesystem::path> files(argv + i + 2, argv + argc);
        std::cout << "committed version " << eng.LoadParquet(argv[i + 1], files) << "\n";
      } else if (cmd == "sql" && i + 1 < argc) {
        Run(eng, argv[i + 1], csv);
      } else if (cmd == "history" && i + 1 < argc) {
        DeltaTable t = eng.Table(argv[i + 1]);
        for (int64_t v = 0; v <= t.LatestVersion(); ++v) {
          auto s = t.Snapshot(v);
          std::cout << "v" << v << "  files=" << s.files.size() << "  ts=" << s.timestamp_ms << "\n";
        }
      } else if (cmd == "tables") {
        for (const auto& t : eng.Tables()) std::cout << t << "\n";
      } else {
        std::cerr << "unknown command\n";
        return 2;
      }
      return 0;
    }

    std::string line, buf;
    std::cout << "lhsql> " << std::flush;
    while (std::getline(std::cin, line)) {
      buf += line + " ";
      if (line.find(';') != std::string::npos) {
        try {
          Run(eng, buf, csv);
        } catch (const std::exception& e) {
          std::cerr << "error: " << e.what() << "\n";
        }
        buf.clear();
      }
      std::cout << (buf.empty() ? "lhsql> " : "   ... ") << std::flush;
    }
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
