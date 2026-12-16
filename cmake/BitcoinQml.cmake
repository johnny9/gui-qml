# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

# Qt only accepts QML cache units added from another directory scope with the
# Ninja and Visual Studio generators; Qt 6.10 and later stop with an error under
# Makefiles and Xcode. Windows builds use one of the accepted generators.
if(CMAKE_GENERATOR MATCHES "^(Ninja|Visual Studio)")
  set(BITCOIN_QML_UNITS_FROM_PROJECT_ROOT ON)
else()
  set(BITCOIN_QML_UNITS_FROM_PROJECT_ROOT OFF)
endif()

# Compile the same application QML into every executable that loads it. Keep
# resource URLs identical so tests exercise the production generated units.
function(bitcoin_qml_add_application_sources target)
  cmake_parse_arguments(arg "SCAN_IMPORTS" "" "" ${ARGN})
  foreach(qml_file IN LISTS BITCOIN_QML_FILES_ABSOLUTE)
    file(RELATIVE_PATH resource_alias "${PROJECT_SOURCE_DIR}" "${qml_file}")
    if(resource_alias MATCHES "^qml/compat/[^/]+/(.+)$")
      set(resource_alias "qml/controls/${CMAKE_MATCH_1}")
    endif()
    set_source_files_properties("${qml_file}" PROPERTIES QT_RESOURCE_ALIAS "${resource_alias}")
  endforeach()

  set(output_directory "${CMAKE_CURRENT_BINARY_DIR}/${target}/BitcoinCore/Gui")
  # Cachegen consumes this build-only descriptor even with qmldir generation off.
  file(GENERATE OUTPUT "${output_directory}/qmldir" CONTENT "module BitcoinCore.Gui\n")
  set(module_options)
  if(Qt6_VERSION VERSION_GREATER_EQUAL 6.3 AND NOT arg_SCAN_IMPORTS)
    list(APPEND module_options NO_IMPORT_SCAN)
  endif()
  # Qt 6.8 asks for this policy (QTP0004). It only matters when Qt writes the
  # qmldir files, which this module turns off, so it has no effect here.
  if(QT_KNOWN_POLICY_QTP0004)
    qt_policy(SET QTP0004 NEW)
  endif()
  # Qt names each generated unit after the file's path from the current source
  # directory. From test/ the first directory would be "<target>_..", and
  # Windows drops trailing dots from directory names, so the build cannot
  # create it. Name the units from the project root in every directory.
  if(BITCOIN_QML_UNITS_FROM_PROJECT_ROOT)
    set(CMAKE_CURRENT_SOURCE_DIR "${PROJECT_SOURCE_DIR}")
  endif()
  qt6_add_qml_module(${target}
    URI BitcoinCore.Gui
    VERSION 1.0
    OUTPUT_DIRECTORY "${output_directory}"
    RESOURCE_PREFIX /
    NO_RESOURCE_TARGET_PATH
    NO_GENERATE_QMLDIR
    NO_GENERATE_QMLTYPES
    ${module_options}
    NO_LINT
    QML_FILES ${BITCOIN_QML_FILES_ABSOLUTE}
  )
  # qmlcachegen can indent the C++ it generates with tabs and leave trailing
  # whitespace, which GCC 15's whitespace warnings reject.
  get_target_property(warn_flags warn_interface INTERFACE_COMPILE_OPTIONS)
  set(generated_options)
  if("-Wleading-whitespace=spaces" IN_LIST warn_flags)
    list(APPEND generated_options -Wleading-whitespace=none)
  endif()
  if("-Wtrailing-whitespace=any" IN_LIST warn_flags)
    list(APPEND generated_options -Wno-trailing-whitespace)
  endif()
  if(generated_options)
    get_target_property(generated_units ${target} SOURCES)
    list(FILTER generated_units INCLUDE REGEX "/\\.rcc/qmlcache/")
    set_source_files_properties(${generated_units} TARGET_DIRECTORY ${target}
      PROPERTIES COMPILE_OPTIONS "${generated_options}"
    )
  endif()
  # bitcoinqml_qmlcache_paths checks these generated unit paths.
  file(GENERATE OUTPUT "${PROJECT_BINARY_DIR}/qmlcache-sources/${target}.txt"
    CONTENT "$<JOIN:$<TARGET_PROPERTY:${target},SOURCES>,\n>\n")
endfunction()
