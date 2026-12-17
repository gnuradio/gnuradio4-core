# Plugins based on the blocklib generator
gr_add_block_plugin(
  GoodBase
  NO_INSTALL
  SOURCES
  good_base_plugin.cpp
  HEADERS
  good_base_plugin.hpp)

# the same, registering into an instance the plugin declares in a header of its own, which is how a plugin built outside
# this tree names its registry
gr_add_block_plugin(
  GoodRegistry
  NO_INSTALL
  REGISTRY_HEADER
  good_registry_instance.hpp
  REGISTRY_INSTANCE
  grPluginInstance
  SOURCES
  good_registry_plugin.cpp
  HEADERS
  good_registry_plugin.hpp)
target_include_directories(GoodRegistry PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Ordinary plugins
function(add_non_blocklib_plugin PLUGIN_NAME)
  add_library(${PLUGIN_NAME} MODULE ${PLUGIN_NAME}.cpp)

  # target_compile_options(${PLUGIN_NAME} PRIVATE -fsanitize=address -Wall)
  if(NOT MSVC) # existing /W4 setting from general GR compilation applies here for msvc
    target_compile_options(${PLUGIN_NAME} PRIVATE -Wall)
  endif()

  target_include_directories(${PLUGIN_NAME} PUBLIC ${CMAKE_BINARY_DIR}/include)
  target_link_libraries(${PLUGIN_NAME} PUBLIC gnuradio-options gnuradio-core gnuradio-plugin)
endfunction()

add_non_blocklib_plugin(good_math_plugin)
add_non_blocklib_plugin(good_conversion_plugin)
add_non_blocklib_plugin(bad_plugin)

# Shared objects that register blocks without being plugins: no gr_plugin_make, entries reaching the registry from
# static initializers. Two go in one directory, because one alone does not show what unloading it does to a neighbor.
function(add_block_library LIBRARY_NAME DIRECTORY_NAME)
  add_library(${LIBRARY_NAME} MODULE ${LIBRARY_NAME}.cpp)
  target_link_libraries(${LIBRARY_NAME} PRIVATE gnuradio-options gnuradio-core gnuradio-blocklib-core)
  set_target_properties(${LIBRARY_NAME} PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${TESTS_BINARY_PATH}/${DIRECTORY_NAME})
endfunction()

add_block_library(block_library block_library)
add_block_library(block_library_second block_library)

# The pair in this directory register one block under the same type name and alias, as duplicate installations of a
# block library do. The second to load replaces the first one's entries without changing how many there are.
add_block_library(block_library_duplicate block_library_duplicate)
add_block_library(block_library_duplicate_second block_library_duplicate)

# blocks and a scheduler whose code runs beside the loading program's code
add_block_library(cross_object_library cross_object_library)

# two blocks whose port value types have no external linkage, with the names of different types in the program that
# loads them
add_block_library(opaque_stage_library opaque_stage_library)

# blocks whose type names and setting default test the anchors and the escaping of grinfo's documents
add_block_library(doc_probe_library doc_probe_library)

# One plugin at two plugin ABI versions, in a directory of their own: one at the version this core implements and one at
# version 1. A third plugin is at the version this core implements and registers a scheduler at version 1 when it loads.
# A single load of that directory reaches every outcome of the loader's version checks for plugins.
function(add_abi_probe_plugin PLUGIN_NAME)
  add_library(${PLUGIN_NAME} MODULE ${PLUGIN_NAME}.cpp)
  if(NOT MSVC) # existing /W4 setting from general GR compilation applies here for msvc
    target_compile_options(${PLUGIN_NAME} PRIVATE -Wall)
  endif()
  target_include_directories(${PLUGIN_NAME} PUBLIC ${CMAKE_BINARY_DIR}/include)
  target_link_libraries(${PLUGIN_NAME} PUBLIC gnuradio-options gnuradio-core gnuradio-plugin)
  set_target_properties(${PLUGIN_NAME} PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${TESTS_BINARY_PATH}/plugin_abi)
endfunction()

add_abi_probe_plugin(abi_probe_plugin)
add_abi_probe_plugin(abi_probe_plugin_v1)
add_abi_probe_plugin(abi_probe_plugin_foreign_scheduler)

# The probe that records the version below the one this core implements, in a directory of its own. It is built from
# this core's headers like the other probes. A host at another version refuses it.
add_abi_probe_plugin(abi_probe_plugin_previous)
set_target_properties(abi_probe_plugin_previous PROPERTIES LIBRARY_OUTPUT_DIRECTORY
                                                           ${TESTS_BINARY_PATH}/plugin_abi_previous)
target_compile_definitions(abi_probe_plugin_previous
                           PRIVATE ABI_PROBE_PLUGIN_ABI_VERSION=GR_PLUGIN_CURRENT_ABI_VERSION-1)

# A scheduler-providing plugin with the preceding ABI must be rejected before its factory can expose an incompatible
# SchedulerModel vtable to the host.
add_abi_probe_plugin(abi_probe_scheduler_previous)
set_target_properties(abi_probe_scheduler_previous PROPERTIES LIBRARY_OUTPUT_DIRECTORY
                                                              ${TESTS_BINARY_PATH}/plugin_abi_previous)

# One shared object that registers a scheduler without being a plugin. It is built at the plugin ABI version this core
# implements, at version 1 and without a version. The three builds share a directory of their own. A load of that
# directory keeps the first and refuses the other two.
function(add_scheduler_library LIBRARY_NAME)
  add_library(${LIBRARY_NAME} MODULE scheduler_library.cpp)
  target_link_libraries(${LIBRARY_NAME} PRIVATE gnuradio-options gnuradio-core gnuradio-blocklib-core)
  set_target_properties(${LIBRARY_NAME} PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${TESTS_BINARY_PATH}/scheduler_library)
endfunction()

add_scheduler_library(scheduler_library)
add_scheduler_library(scheduler_library_v1)
target_compile_definitions(scheduler_library_v1 PRIVATE SCHEDULER_LIBRARY_ABI_VERSION=1)
add_scheduler_library(scheduler_library_unversioned)
target_compile_definitions(scheduler_library_unversioned PRIVATE SCHEDULER_LIBRARY_UNVERSIONED)

# The block library above, built with the call a generated registration unit makes, at the plugin ABI version below this
# core's and with the call of insertBlockFactory() that takes no version, in a directory of their own. A load of that
# directory keeps the first and refuses the other two.
function(add_abi_block_library LIBRARY_NAME)
  add_library(${LIBRARY_NAME} MODULE block_library.cpp)
  target_link_libraries(${LIBRARY_NAME} PRIVATE gnuradio-options gnuradio-core gnuradio-blocklib-core)
  set_target_properties(${LIBRARY_NAME} PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${TESTS_BINARY_PATH}/block_library_abi)
endfunction()

add_abi_block_library(block_library_abi)
target_compile_definitions(block_library_abi PRIVATE BLOCK_LIBRARY_DEFAULT_VERSION)
add_abi_block_library(block_library_abi_previous)
target_compile_definitions(block_library_abi_previous PRIVATE BLOCK_LIBRARY_ABI_VERSION=GR_PLUGIN_CURRENT_ABI_VERSION-1)
add_abi_block_library(block_library_abi_two_argument)
target_compile_definitions(block_library_abi_two_argument PRIVATE BLOCK_LIBRARY_TWO_ARGUMENT)

# A block library and a plugin that register device listings of invented units, in a directory of their own. In a second
# directory a library registers one of the same family words, which the first directory's library holds.
add_block_library(device_listing_library device_listing)
add_non_blocklib_plugin(device_listing_plugin)
set_target_properties(device_listing_plugin PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${TESTS_BINARY_PATH}/device_listing)
add_block_library(device_listing_duplicate_library device_listing_duplicate)

# Three files that each register a device listing, in a directory of their own: a library with a scheduler at plugin ABI
# version 1, a plugin at version 1, and a plugin whose load registers a scheduler at version 1. A loader refuses each of
# them, and their listings go with them.
add_block_library(device_listing_stale_library device_listing_stale)
add_non_blocklib_plugin(device_listing_stale_plugin)
add_non_blocklib_plugin(device_listing_foreign_scheduler_plugin)
set_target_properties(device_listing_stale_plugin device_listing_foreign_scheduler_plugin
                      PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${TESTS_BINARY_PATH}/device_listing_stale)

# A shared object that is neither a plugin nor a block library, and a file that exports gr_plugin_make without
# gr_plugin_free, in a directory of their own. A load of that directory lists the first apart from the failed plugins
# and reports the second among them.
add_library(ordinary_library MODULE ordinary_library.cpp)
target_link_libraries(ordinary_library PRIVATE gnuradio-options)
add_non_blocklib_plugin(entry_point_only_plugin)
set_target_properties(ordinary_library entry_point_only_plugin PROPERTIES LIBRARY_OUTPUT_DIRECTORY
                                                                          ${TESTS_BINARY_PATH}/ordinary_library)

# a name that reads as a shared object but is not one the scan opens; it is never dlopened, so an empty file suffices
file(MAKE_DIRECTORY ${TESTS_BINARY_PATH}/block_library_skipped)
file(TOUCH ${TESTS_BINARY_PATH}/block_library_skipped/libnotopened.so.1)
