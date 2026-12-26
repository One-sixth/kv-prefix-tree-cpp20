#----------------------------------------------------------------
# Generated CMake target import file.
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "kv_prefix_store::kv_prefix_store" for configuration ""
set_property(TARGET kv_prefix_store::kv_prefix_store APPEND PROPERTY IMPORTED_CONFIGURATIONS NOCONFIG)
set_target_properties(kv_prefix_store::kv_prefix_store PROPERTIES
  IMPORTED_LINK_INTERFACE_LANGUAGES_NOCONFIG "CXX"
  IMPORTED_LOCATION_NOCONFIG "${_IMPORT_PREFIX}/lib/libkv_prefix_store.a"
  )

list(APPEND _cmake_import_check_targets kv_prefix_store::kv_prefix_store )
list(APPEND _cmake_import_check_files_for_kv_prefix_store::kv_prefix_store "${_IMPORT_PREFIX}/lib/libkv_prefix_store.a" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)
