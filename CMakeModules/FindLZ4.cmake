# - Find LZ4
# Find the LZ4 include directory and library
#
#  LZ4_INCLUDE_DIR    - where to find <lz4.h>
#  LZ4_LIBRARIES      - List of libraries when using LZ4.
#  LZ4_FOUND          - True if LZ4 found.

IF (LZ4_INCLUDE_DIR)
  # Already in cache, be silent
  SET(LZ4_FIND_QUIETLY TRUE)
ENDIF (LZ4_INCLUDE_DIR)

FIND_PATH(LZ4_INCLUDE_DIR NAMES lz4.h)
FIND_LIBRARY(LZ4_LIBRARY NAMES lz4)

INCLUDE(FindPackageHandleStandardArgs)
FIND_PACKAGE_HANDLE_STANDARD_ARGS(LZ4 DEFAULT_MSG LZ4_LIBRARY LZ4_INCLUDE_DIR)

IF(LZ4_FOUND)
  SET(LZ4_LIBRARIES ${LZ4_LIBRARY})
ENDIF(LZ4_FOUND)
