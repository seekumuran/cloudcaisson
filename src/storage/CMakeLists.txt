# bb-storage: fixed 8 KiB page files: direct block I/O, free-page bitmaps and deterministic
# torn-write fault injection.

add_library(blackbox_storage STATIC
  fault_injection.cpp
  b_plus_tree.cpp
  buffer_pool.cpp
  cdc.cpp
  log_manager.cpp
  lsm/bloom_filter.cpp
  lsm/file_system.cpp
  lsm/lsm_tree.cpp
  lsm/memtable.cpp
  lsm/sstable.cpp
  log_record.cpp
  log_storage.cpp
  lru_k_replacer.cpp
  mvcc.cpp
  page.cpp
  page_store.cpp
  iceberg/avro.cpp
  iceberg/cdc_iceberg.cpp
  iceberg/catalog.cpp
  iceberg/json.cpp
  iceberg/manifest.cpp
  iceberg/object_store.cpp
  iceberg/table_metadata.cpp
  parquet/cdc_parquet.cpp
  parquet/encoding.cpp
  parquet/parquet_reader.cpp
  parquet/parquet_writer.cpp
  parquet/thrift_compact.cpp
  recovery.cpp
  slotted_page.cpp
  sql/access_summary.cpp
  sql/ast.cpp
  sql/binder.cpp
  sql/catalog.cpp
  sql/codec.cpp
  sql/database.cpp
  sql/evaluate.cpp
  sql/lexer.cpp
  sql/logical_plan.cpp
  sql/parser.cpp
  sql/physical_plan.cpp
  sql/operators.cpp
  sql/optimizer.cpp
  sql/statistics.cpp
  sql/table_access.cpp
  sql/types.cpp
  transaction_manager.cpp
  wal_apply.cpp
  storage_error.cpp)
add_library(blackbox::storage ALIAS blackbox_storage)

# DiskManager needs a block-I/O backend. Only the Win32 backend exists so far; DiskManager
# itself is portable and sits on the internal BlockFile interface (block_file.hpp).
if(WIN32)
  target_sources(blackbox_storage PRIVATE
    block_file_win32.cpp
    disk_manager.cpp
    file_log_storage.cpp
    iceberg/directory_object_store_win32.cpp
    parquet/cdc_parquet_files_win32.cpp
    lsm/directory_file_system.cpp)
  # FILE_ALIGNMENT_INFO / FILE_STORAGE_INFO (direct-I/O probing) need the Windows 8+ API surface.
  target_compile_definitions(blackbox_storage PRIVATE _WIN32_WINNT=0x0A00)
  set(BLACKBOX_STORAGE_HAS_DISK_MANAGER ON CACHE INTERNAL "bb-storage has a block-I/O backend for this platform")
else()
  set(BLACKBOX_STORAGE_HAS_DISK_MANAGER OFF CACHE INTERNAL "bb-storage has a block-I/O backend for this platform")
  message(STATUS "bb-storage: no block-I/O backend for ${CMAKE_SYSTEM_NAME} yet (Win32 only); "
                 "building page buffers and fault injection only")
endif()

set_target_properties(blackbox_storage PROPERTIES OUTPUT_NAME bb-storage)

target_include_directories(blackbox_storage
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_storage PUBLIC cxx_std_20)
target_link_libraries(blackbox_storage PRIVATE blackbox::warnings)
