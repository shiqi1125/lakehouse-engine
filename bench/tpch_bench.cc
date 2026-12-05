// Runs each query file in a directory several times and reports the median time.
//
//   tpch_bench -w ./warehouse -q bench/queries -n 5
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "lh/engine.h"

using namespace lh;
namespace fs = std::filesystem;

int main(int argc, char** argv) {
  std::string warehouse = "./warehouse", qdir = "bench/queries";
  int runs = 5;
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string a = argv[i];
    if (a == "-w") warehouse = argv[i + 1];
    else if (a == "-q") qdir = argv[i + 1];
    else if (a == "-n") runs = std::stoi(argv[i + 1]);
  }

  std::vector<fs::path> files;
  for (const auto& e : fs::directory_iterator(qdir))
    if (e.path().extension() == ".sql") files.push_back(e.path());
  std::sort(files.begin(), files.end());

  Engine eng(warehouse);
  std::cout << "query      median_ms   rows   row_groups_read   KiB_read\n";
  for (const auto& f : files) {
    std::ifstream in(f);
    std::stringstream ss;
    ss << in.rdbuf();
    std::vector<double> times;
    QueryResult last;
    for (int r = 0; r < runs; ++r) {
      last = eng.Execute(ss.str());
      times.push_back(last.millis);
    }
    std::sort(times.begin(), times.end());
    std::printf("%-10s %9.1f %6zu %10lld/%-6lld %10lld\n", f.stem().c_str(), times[times.size() / 2],
                last.batch.num_rows,
                static_cast<long long>(last.scan.row_groups_total - last.scan.row_groups_skipped),
                static_cast<long long>(last.scan.row_groups_total),
                static_cast<long long>(last.scan.bytes_read / 1024));
  }
  return 0;
}
