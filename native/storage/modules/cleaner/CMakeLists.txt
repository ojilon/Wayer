# wayer_storage_cleaner — duplicates, large files, future junk cleanup
# Duplicate finder is split by scan phase so the v3 route is easy to follow:
#   duplicate_finder.cpp (entry) + src/duplicates/*.cpp (helpers per step).
add_library(wayer_storage_cleaner STATIC
    src/duplicate_finder.cpp
    src/duplicates/hash_util.cpp
    src/duplicates/temp_db.cpp
    src/duplicates/scan_pipeline.cpp
    src/duplicates/result_writer.cpp
    src/large_files.cpp
)

# Needs parent storage/include for header-only walker/safety/extension_map.
# (Include dir only — no link to wayer_storage to keep the graph acyclic.)
target_include_directories(wayer_storage_cleaner
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)

target_link_libraries(wayer_storage_cleaner
    PUBLIC
        wayer_core
    PRIVATE
        # File-backed scan staging (temp SQLite DB) + result streaming.
        wayer_sqlite3
        project_warnings
)

target_compile_features(wayer_storage_cleaner PUBLIC cxx_std_23)
