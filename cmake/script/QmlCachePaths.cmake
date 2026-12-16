# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

# Check that every generated QML cache unit has a path Windows can create.
# Usage: cmake -DSOURCE_LISTS=<dir> -P QmlCachePaths.cmake

file(GLOB source_lists "${SOURCE_LISTS}/*.txt")
if(NOT source_lists)
  message(FATAL_ERROR "No generated QML source lists in ${SOURCE_LISTS}")
endif()
foreach(source_list IN LISTS source_lists)
  file(STRINGS "${source_list}" sources)
  set(units 0)
  foreach(source IN LISTS sources)
    if(NOT source MATCHES "/\\.rcc/qmlcache/(.+)$")
      continue()
    endif()
    math(EXPR units "${units} + 1")
    string(REPLACE "/" ";" names "${CMAKE_MATCH_1}")
    foreach(name IN LISTS names)
      if(name MATCHES "[. ]$")
        message(SEND_ERROR "${source_list}: \"${name}\" in ${source} ends in a dot or space")
      endif()
    endforeach()
  endforeach()
  if(units EQUAL 0)
    message(SEND_ERROR "${source_list}: no generated QML cache units")
  endif()
endforeach()
