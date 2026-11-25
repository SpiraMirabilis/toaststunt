# - Find the MySQL or MariaDB client library
#
#  MYSQL_INCLUDE_DIRS - where to find <mysql.h>
#  MYSQL_LIBRARIES    - libraries to link against
#  MYSQL_FOUND        - true if the client library was found
#
# pkg-config (mysqlclient, then libmariadb) is tried first, then
# mysql_config / mariadb_config.

find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_search_module(PC_MYSQL QUIET mysqlclient libmariadb)
endif()

if(PC_MYSQL_FOUND)
    set(MYSQL_INCLUDE_DIRS ${PC_MYSQL_INCLUDE_DIRS})
    set(MYSQL_LIBRARIES ${PC_MYSQL_LINK_LIBRARIES})
    if(NOT MYSQL_LIBRARIES)
        set(MYSQL_LIBRARIES ${PC_MYSQL_LDFLAGS})
    endif()
else()
    find_program(MYSQL_CONFIG_EXECUTABLE NAMES mysql_config mariadb_config)
    if(MYSQL_CONFIG_EXECUTABLE)
        execute_process(COMMAND ${MYSQL_CONFIG_EXECUTABLE} --include
            OUTPUT_VARIABLE _mysql_include OUTPUT_STRIP_TRAILING_WHITESPACE)
        execute_process(COMMAND ${MYSQL_CONFIG_EXECUTABLE} --libs
            OUTPUT_VARIABLE _mysql_libs OUTPUT_STRIP_TRAILING_WHITESPACE)
        string(REPLACE "-I" "" _mysql_include "${_mysql_include}")
        separate_arguments(MYSQL_INCLUDE_DIRS UNIX_COMMAND "${_mysql_include}")
        separate_arguments(MYSQL_LIBRARIES UNIX_COMMAND "${_mysql_libs}")
    endif()
endif()

if(MYSQL_INCLUDE_DIRS OR MYSQL_LIBRARIES)
    find_path(MYSQL_HEADER mysql.h HINTS ${MYSQL_INCLUDE_DIRS} PATH_SUFFIXES mysql mariadb)
    if(MYSQL_HEADER)
        list(APPEND MYSQL_INCLUDE_DIRS ${MYSQL_HEADER})
    endif()
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(MySQL DEFAULT_MSG MYSQL_LIBRARIES MYSQL_HEADER)
mark_as_advanced(MYSQL_HEADER MYSQL_CONFIG_EXECUTABLE)
