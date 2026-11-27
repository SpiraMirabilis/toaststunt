# - Find libmdbx
# Find the libmdbx include directory and library, with its C++ API
#
#  MDBX_INCLUDE_DIR    - where to find <mdbx.h++>
#  MDBX_LIBRARIES      - List of libraries when using libmdbx.
#  MDBX_FOUND          - True if a libmdbx that the server can use was found.
#
# The server uses the C++ API as it is in libmdbx 0.15, so an older library
# is not "found"; the copy in src/dependencies/mdbx is then built instead.

IF (MDBX_INCLUDE_DIR)
  # Already in cache, be silent
  SET(MDBX_FIND_QUIETLY TRUE)
ENDIF (MDBX_INCLUDE_DIR)

FIND_PATH(MDBX_INCLUDE_DIR NAMES mdbx.h++)
FIND_LIBRARY(MDBX_LIBRARY NAMES mdbx)

IF (MDBX_INCLUDE_DIR AND MDBX_LIBRARY AND NOT DEFINED MDBX_API_OK)
  INCLUDE(CheckCXXSourceCompiles)
  SET(CMAKE_REQUIRED_INCLUDES ${MDBX_INCLUDE_DIR})
  SET(CMAKE_REQUIRED_LIBRARIES ${MDBX_LIBRARY})
  SET(CMAKE_REQUIRED_FLAGS "-std=c++17")
  CHECK_CXX_SOURCE_COMPILES("
    #include <mdbx.h++>
    int main() {
      mdbx::env::operate_parameters op;
      op.mode = mdbx::env::mode::write_file_io;
      op.durability = mdbx::env::durability::lazy_weak_tail;
      op.reclaiming.lifo = true;
      mdbx::env_managed::create_parameters cp;
      cp.use_subdirectory = false;
      mdbx::env_managed env(\"x\", cp, op, false);
      mdbx::env::geometry g;
      env.set_geometry(g);
      auto tx = env.start_write();
      mdbx::map_handle map = tx.create_map(\"m\", mdbx::key_mode::ordinal);
      tx.clear_map(map);
      tx.upsert(map, mdbx::slice(\"k\"), mdbx::slice(\"v\"));
      mdbx::slice v = tx.get(map, mdbx::slice(\"k\"), mdbx::slice::invalid());
      auto cur = tx.open_cursor(map);
      auto res = cur.lower_bound(mdbx::slice(\"k\"), false);
      if (res.done) cur.erase();
      res = cur.to_next(false);
      tx.commit();
      mdbx::txn_managed rtx = env.start_read();
      rtx.reset_reading();
      rtx.renew_reading();
      env.copy(std::string(\"y\"), true, true);
      env.sync_to_disk(true, false);
      return v ? 0 : 1;
    }" MDBX_API_OK)
  UNSET(CMAKE_REQUIRED_INCLUDES)
  UNSET(CMAKE_REQUIRED_LIBRARIES)
  UNSET(CMAKE_REQUIRED_FLAGS)
ENDIF ()

INCLUDE(FindPackageHandleStandardArgs)
FIND_PACKAGE_HANDLE_STANDARD_ARGS(MDBX DEFAULT_MSG MDBX_LIBRARY MDBX_INCLUDE_DIR MDBX_API_OK)

IF(MDBX_FOUND)
  SET(MDBX_LIBRARIES ${MDBX_LIBRARY})
ENDIF(MDBX_FOUND)
