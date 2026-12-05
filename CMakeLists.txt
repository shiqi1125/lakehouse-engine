cmake_minimum_required(VERSION 3.20)
project(lakehouse_engine CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=native -DNDEBUG")

find_package(Arrow REQUIRED)
find_package(Parquet REQUIRED)

add_library(lh
  src/batch.cc
  src/json.cc
  src/expr.cc
  src/sql_parser.cc
  src/planner.cc
  src/operators.cc
  src/parquet_scan.cc
  src/delta_log.cc
  src/engine.cc
)
target_include_directories(lh PUBLIC include)
target_link_libraries(lh PUBLIC Arrow::arrow_shared Parquet::parquet_shared)

add_executable(lhsql tools/lhsql.cc)
target_link_libraries(lhsql PRIVATE lh)

add_executable(tpch_bench bench/tpch_bench.cc)
target_link_libraries(tpch_bench PRIVATE lh)
