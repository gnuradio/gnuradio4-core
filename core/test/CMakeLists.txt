set(TESTS_BINARY_PATH ${CMAKE_CURRENT_BINARY_DIR})
set(TESTS_SOURCE_PATH ${CMAKE_CURRENT_SOURCE_DIR})

configure_file(build_configure.hpp.in build_configure.hpp @ONLY)

function(add_app_test TEST_NAME)
  add_executable(${TEST_NAME} ${TEST_NAME}.cpp)
  setup_test(${TEST_NAME})
  target_link_libraries(${TEST_NAME} PRIVATE gnuradio-core gnuradio-blocklib-core gnuradio-plugin)
  add_dependencies(
    ${TEST_NAME}
    GoodBasePlugin
    GoodRegistryPlugin
    good_math_plugin
    good_conversion_plugin
    bad_plugin)
endfunction()

set(_CORE_TESTS
    qa_buffer
    qa_BufferEdgeCases
    qa_AtomicBitset
    qa_Value
    qa_ValueHelper
    qa_BlockDiagnostics
    qa_BlockMerging
    qa_BlockMessages
    qa_BlockRegistration
    qa_ComputeDomain
    qa_GraphAtExit
    qa_DataSet
    qa_DestructionSafety
    qa_DynamicPort
    qa_ErasedRuntime
    qa_GraphEdit
    qa_grc
    qa_LifeCycle
    qa_MemoryAllocators
    qa_MessagePlane
    qa_PluginInstalledDirectory
    qa_PmtCollections
    qa_Port
    qa_PortSchema
    qa_ProcessOnePure
    qa_ProcessOneSimd
    qa_Profiler
    qa_SchedulerDrain
    qa_SchedulerExchange
    qa_SchedulerLifecycle
    qa_SchedulerStartStop
    qa_Settings
    qa_SettingsConcurrency
    qa_SettingDeclaration
    qa_SettingValue
    qa_BlockSettings
    qa_SettingsLifecycle
    qa_SettingsMessages
    qa_SettingsCheck
    qa_SettingsStatus
    qa_SubnormalFlush
    qa_RecipeParameters
    qa_TagForwarding
    qa_TagStore
    qa_TagPropagation
    qa_Tensor
    qa_TriggerMatcher
    qa_BinaryMessage
    qa_BinaryPmt
    qa_YamlPmt
    qa_PortableTypeName
    qa_reader_writer_lock
    qa_thread_affinity
    qa_thread_pool
    qa_thread_pool_limit)

set(_STANDARD_BLOCK_INTEGRATION_TESTS
    qa_DynamicBlock
    qa_Block
    qa_BlockingSync
    qa_BlockModel
    qa_Scheduler
    qa_Graph
    qa_Merge
    qa_ManagedSubGraph
    qa_UnmanagedSubGraph
    qa_Tags
    qa_Messages
    qa_PerformanceMonitor)

# loadGrc resolves a block id through the registry, so the round trip needs one
if(NOT GR_ENABLE_BLOCK_REGISTRY)
  list(REMOVE_ITEM _CORE_TESTS qa_grc)
endif()

message(
  STATUS
    "Standard-block integration tests removed from gnuradio4-core and should move to gnuradio4-blocks or cross-repo CI: ${_STANDARD_BLOCK_INTEGRATION_TESTS}"
)

if(NOT GR_ENABLE_BLOCK_REGISTRY)
  list(
    REMOVE_ITEM
    _CORE_TESTS
    qa_BlockRegistration
    qa_ErasedRuntime
    qa_SettingsMessages)
endif()

foreach(TEST_NAME IN LISTS _CORE_TESTS)
  add_ut_test(${TEST_NAME})
endforeach()

# the value core/CMakeLists.txt compiles into the library
target_compile_definitions(qa_PluginInstalledDirectory
                           PRIVATE GR_TEST_INSTALLED_PLUGIN_DIRECTORY="${GR_INSTALLED_PLUGIN_DIRECTORY}")

# only the cases that emplace a block by name need the registry, so those cases are compiled out rather than the whole
# test being dropped
if(NOT GR_ENABLE_BLOCK_REGISTRY)
  target_compile_definitions(qa_GraphEdit PRIVATE GR_TEST_WITHOUT_BLOCK_REGISTRY)
endif()

# Each program under compile_fail/ must fail to compile, with the guard's own diagnostic: a predicate that is true
# proves nothing about whether the static_assert reads it. The targets are excluded from the default build, and the
# nested build they drive shares one binary directory, so they may not run concurrently. The guards do not depend on the
# target platform, and Emscripten's compiler is a Clang, so the native builds cover them.
if(NOT EMSCRIPTEN)
  # adds a program from compile_fail/; the arguments after SOURCE_NAME name the cases it compiles
  function(add_compile_fail_program TARGET_NAME SOURCE_NAME)
    add_executable(${TARGET_NAME} EXCLUDE_FROM_ALL compile_fail/${SOURCE_NAME}.cpp)
    target_compile_definitions(${TARGET_NAME} PRIVATE ${ARGN})
    target_include_directories(${TARGET_NAME} PRIVATE ${CMAKE_BINARY_DIR}/include ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(${TARGET_NAME} PRIVATE gnuradio-options gnuradio-core)
  endfunction()

  # adds a test that builds one case and passes when the output holds GUARD_TEXT
  function(
    add_compile_fail_case
    TEST_NAME
    SOURCE_NAME
    GUARD_TEXT)
    add_compile_fail_program(${TEST_NAME} ${SOURCE_NAME} ${TEST_NAME})
    add_test(NAME ${TEST_NAME} COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target ${TEST_NAME} --config
                                       $<CONFIG>)
    set_tests_properties(
      ${TEST_NAME}
      PROPERTIES PASS_REGULAR_EXPRESSION
                 "${GUARD_TEXT}"
                 RESOURCE_LOCK
                 gr_core_build_tree
                 TIMEOUT
                 300)
  endfunction()

  foreach(TEST_NAME cf_KeepsTagOffsets_forwardtags_deduced cf_Resampling_forwardtags_deduced)
    add_compile_fail_case(${TEST_NAME} ${TEST_NAME}
                          "calls a forwardTags\\(\\) that hasForwardTagsOverride\\(\\) does not see")
  endforeach()

  # the cases of each program, with the text of the guard that refuses each
  set(_COMPILE_FAIL_PROGRAMS
      cf_DroppedTagKeys
      cf_Settings
      cf_PortCountFor
      cf_Limits)
  set(cf_DroppedTagKeys_CASES
      "cf_DroppedTagKeys_twice|A block declares at most one DroppedTagKeys list"
      "cf_DroppedTagKeys_leading_colon|a DroppedTagKeys key is domain:name, with no leading colon and no space")
  set(cf_Settings_CASES
      "cf_Settings_base_name_const|a block's member takes the name of a setting of its base block, which is reserved"
      "cf_Settings_direct_setting|a block declares each setting of its own in its struct Settings"
      "cf_Settings_struct_check_without_member|a check that takes `const Settings& s` needs the block to reflect a member of type `Settings`"
      "cf_Settings_hook_without_settings|the settings hook takes the block's settings"
      "cf_Settings_call_name_member|a block's member takes the name of one of the block's settings calls, which are reserved"
      "cf_Settings_status_setting_name|a member of struct Status takes the name of a setting of the block"
      "cf_Settings_notification_level_member|notification_level is a scheduler's setting, which no block declares as a member"
      "cf_Settings_list_leaves_out_member|the GR_MAKE_REFLECTABLE of a block's struct Settings or Status lists each of its members"
      "cf_Settings_older_hook|the settings hook is `applySettings`, and a member named settingsChanged is no hook"
      "cf_Settings_mutable_check|the check hook is `std::optional<gr::Refused> checkSettings.const Settings& s. const`")
  set(cf_PortCountFor_CASES
      "cf_PortCountFor_float|PortCountFor annotates an integer setting"
      "cf_PortCountFor_no_collection|PortCountFor names a dynamic port collection of the block"
      "cf_PortCountFor_twice|PortCountFor: two settings size one port collection")
  set(cf_Limits_CASES
      "cf_Limits_type_cannot_hold|a predicate of Limits names a value the setting's type cannot hold"
      "cf_Limits_short_form|Limits takes predicates alone: Min, Max, Over, Under and OneOf"
      "cf_Limits_two_lower_ends|Limits holds one lower end at most: Min or Over"
      "cf_Limits_two_upper_ends|Limits holds one upper end at most: Max or Under"
      "cf_Limits_ends_out_of_order|the lower end of Limits lies below its upper end, or at it where Min and Max both include it"
      "cf_Limits_oneof_repeated|OneOf lists each value once"
      "cf_Limits_oneof_excluded|each value OneOf lists passes the other predicates of Limits"
      "cf_Limits_enum_end|Limits on an enumeration takes OneOf alone: Min, Max, Over and Under bound a number"
      "cf_Limits_enum_other_type|a predicate of Limits names a value the setting's type cannot hold")
  foreach(PROGRAM IN LISTS _COMPILE_FAIL_PROGRAMS)
    set(CASE_NAMES ${${PROGRAM}_CASES})
    list(TRANSFORM CASE_NAMES REPLACE "\\|.*" "")
    set(GUARD_TEXTS ${${PROGRAM}_CASES})
    list(TRANSFORM GUARD_TEXTS REPLACE "^[^|]*\\|" "")
    if(MSVC)
      # MSVC may stop at one case's errors before it reaches the next, so each case is a program of its own
      foreach(
        CASE_NAME
        GUARD_TEXT
        IN
        ZIP_LISTS
        CASE_NAMES
        GUARD_TEXTS)
        add_compile_fail_case(${CASE_NAME} ${PROGRAM} "${GUARD_TEXT}")
      endforeach()
    else()
      # one build shows every case; the script needs the text of each guard, and PASS_REGULAR_EXPRESSION passes at any
      # one
      add_compile_fail_program(${PROGRAM} ${PROGRAM} ${CASE_NAMES})
      # Clang stops after 20 errors otherwise
      target_compile_options(${PROGRAM} PRIVATE $<$<CXX_COMPILER_ID:Clang,AppleClang>:-ferror-limit=0>)
      add_test(NAME ${PROGRAM}
               COMMAND ${CMAKE_COMMAND} -DBUILD_DIR=${CMAKE_BINARY_DIR} -DTARGET=${PROGRAM} -DCONFIG=$<CONFIG>
                       "-DGUARD_TEXTS=${GUARD_TEXTS}" -P ${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/CompileFail.cmake)
      set_tests_properties(
        ${PROGRAM}
        PROPERTIES RESOURCE_LOCK
                   gr_core_build_tree
                   TIMEOUT
                   300)
    endif()
  endforeach()
endif()

if(GR_ENABLE_BLOCK_REGISTRY)
  # The wiring half includes Runtime.hpp alone. The factory half is the only place a block type is named.
  add_executable(qa_RuntimeConsumer qa_RuntimeConsumer.cpp qa_RuntimeConsumerBlocks.cpp)
  setup_test(qa_RuntimeConsumer)

  # the gate reads clang's -ftime-trace record of the wiring half's template instantiations, through a POSIX shell
  # script that runs Python
  find_program(GR_CASCADE_GATE_CLANG NAMES clang++)
  find_package(Python3 COMPONENTS Interpreter)
  if(UNIX
     AND GR_CASCADE_GATE_CLANG
     AND Python3_Interpreter_FOUND)
    add_test(
      NAME qa_RuntimeCascade
      COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/check_runtime_cascade.sh ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../include ${CMAKE_CURRENT_BINARY_DIR}/../include
        ${CMAKE_CURRENT_SOURCE_DIR}/../../meta/include
        $<TARGET_PROPERTY:vir-simd::vir-simd,INTERFACE_INCLUDE_DIRECTORIES>
        $<TARGET_PROPERTY:magic_enum::magic_enum,INTERFACE_INCLUDE_DIRECTORIES>)
    set_tests_properties(
      qa_RuntimeCascade
      PROPERTIES ENVIRONMENT
                 "CXX_FOR_CASCADE_GATE=${GR_CASCADE_GATE_CLANG};PYTHON_FOR_CASCADE_GATE=${Python3_EXECUTABLE}"
                 TIMEOUT
                 300)
  else()
    message(STATUS "clang++, a POSIX shell or Python 3 not found: the erased-runtime cascade gate is not configured")
  endif()
endif()

# regression tests for control-plane wedges: a failure shows up as a hang, so cap them
set(_CORE_DEADLOCK_TESTS
    qa_BlockSettings
    qa_DestructionSafety
    qa_GraphEdit
    qa_MessagePlane
    qa_SchedulerDrain
    qa_SchedulerExchange
    qa_SchedulerLifecycle
    qa_SchedulerStartStop
    qa_SettingsConcurrency
    qa_SettingsLifecycle
    qa_SettingsMessages
    qa_SettingsCheck
    qa_SettingsStatus
    qa_reader_writer_lock)
if(GR_ENABLE_BLOCK_REGISTRY)
  list(
    APPEND
    _CORE_DEADLOCK_TESTS
    qa_ErasedRuntime
    qa_grc)
endif()
set_tests_properties(${_CORE_DEADLOCK_TESTS} PROPERTIES TIMEOUT 120)

# a thread that outlives a case stalls the case's wait on the thread count
set_tests_properties(qa_thread_pool_limit PROPERTIES TIMEOUT 60)

# a program that does not end at its exit stalls the test
set_tests_properties(qa_GraphAtExit PROPERTIES TIMEOUT 60)

# waiters of the graph's progress sequence, woken by the blocks' work calls
add_ut_test(qa_ProgressWake)
set_tests_properties(qa_ProgressWake PROPERTIES TIMEOUT 60)

add_ut_test(qa_SubGraphAssets)
# only the case that instantiates an asset needs the registry; the rest run without one
if(NOT GR_ENABLE_BLOCK_REGISTRY)
  target_compile_definitions(qa_SubGraphAssets PRIVATE GR_TEST_WITHOUT_BLOCK_REGISTRY)
endif()
set(_QA_SUBGRAPH_HTTP_PORT 18765)
target_compile_definitions(qa_SubGraphAssets PRIVATE HTTP_SERVER_PORT=${_QA_SUBGRAPH_HTTP_PORT})
if(EMSCRIPTEN)
  set(ASSETS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/assets")
  set(HTTP_SERVER_PORT ${_QA_SUBGRAPH_HTTP_PORT})
  configure_file(subgraph_assets_pre.js.in subgraph_assets_pre.js @ONLY)
  target_link_options(
    qa_SubGraphAssets
    PRIVATE
    --pre-js=${CMAKE_CURRENT_BINARY_DIR}/subgraph_assets_pre.js
    "SHELL:-s PROXY_TO_PTHREAD=1")
  set_property(
    TARGET qa_SubGraphAssets
    APPEND
    PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/subgraph_assets_pre.js)
else()
  target_link_libraries(qa_SubGraphAssets PRIVATE httplib::httplib)
endif()
if(GR_ENABLE_BLOCK_REGISTRY AND INTERNAL_ENABLE_BLOCK_PLUGINS)
  add_subdirectory(plugins)

  # the cases with blocks or a scheduler from a shared object load that object
  add_dependencies(qa_SchedulerLifecycle cross_object_library)
  target_compile_definitions(qa_SchedulerLifecycle PRIVATE GR_TEST_WITH_BLOCK_LIBRARY)

  # the cases compare the values that a shared object's code reads with the program's
  add_ut_test(qa_SharedObjectState)
  add_dependencies(qa_SharedObjectState cross_object_library)

  add_dependencies(
    qa_SubGraphAssets
    GoodBasePlugin
    good_math_plugin
    good_conversion_plugin
    bad_plugin)

  # qa_ErasedRuntime loads a graph document and a scheduler through a loader over the test plugin directory
  add_dependencies(qa_ErasedRuntime GoodBasePlugin good_math_plugin)

  add_app_test(qa_PluginRegistration)
  add_dependencies(
    qa_PluginRegistration
    abi_probe_plugin
    abi_probe_plugin_v1
    abi_probe_plugin_foreign_scheduler
    opaque_stage_library)

  add_app_test(qa_PluginBlockLibrary)
  add_dependencies(
    qa_PluginBlockLibrary
    block_library
    block_library_second
    block_library_duplicate
    block_library_duplicate_second
    ordinary_library
    entry_point_only_plugin)

  # covers the default branch of globalPluginLoader(): it compiles its own copy of the loader's source, with the
  # installed plugin directory set to the directory of the test plugins, and runs with GNURADIO4_PLUGIN_DIRECTORIES
  # removed from its environment, in a directory that holds no core/test/plugins. The value the library compiles in is
  # covered by qa_PluginInstalledDirectory.
  add_executable(qa_PluginGlobalDefault qa_PluginGlobalDefault.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/PluginLoader.cpp)
  setup_test(qa_PluginGlobalDefault)
  file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/global_default_cwd)
  set_tests_properties(qa_PluginGlobalDefault PROPERTIES WORKING_DIRECTORY
                                                         ${CMAKE_CURRENT_BINARY_DIR}/global_default_cwd)
  set_property(
    TEST qa_PluginGlobalDefault
    APPEND
    PROPERTY ENVIRONMENT_MODIFICATION "GNURADIO4_PLUGIN_DIRECTORIES=unset:")
  target_link_libraries(qa_PluginGlobalDefault PRIVATE gnuradio-core gnuradio-blocklib-core gnuradio-plugin)
  # relative to global_default_cwd, where the test runs, so the test compiles in no path of its own
  target_compile_definitions(qa_PluginGlobalDefault PRIVATE GR_INSTALLED_PLUGIN_DIRECTORY="../plugins")
  add_dependencies(
    qa_PluginGlobalDefault
    GoodBasePlugin
    GoodRegistryPlugin
    good_math_plugin
    good_conversion_plugin
    bad_plugin)

  add_app_test(qa_PluginAbiVersion)
  add_dependencies(
    qa_PluginAbiVersion
    abi_probe_plugin
    abi_probe_plugin_v1
    abi_probe_plugin_foreign_scheduler
    abi_probe_plugin_previous
    abi_probe_scheduler_previous
    scheduler_library
    scheduler_library_v1
    scheduler_library_unversioned
    block_library_abi
    block_library_abi_previous
    block_library_abi_two_argument)

  add_app_test(qa_DeviceListing)
  add_dependencies(
    qa_DeviceListing
    device_listing_library
    device_listing_plugin
    device_listing_duplicate_library
    device_listing_stale_library
    device_listing_stale_plugin
    device_listing_foreign_scheduler_plugin)
endif()

if(GR_ENABLE_BLOCK_REGISTRY AND INTERNAL_ENABLE_BLOCK_PLUGINS)
  message(STATUS "Standard-block registry/message integration tests removed from gnuradio4-core")
endif()

# These cases look for races, load the scheduler, a pool or a buffer, or time a wake against a park. A shared runner's
# speed decides their result. CI does not build them; developers run them with ctest -L analysis.
if(GR_QA_ANALYSIS)
  set(_CORE_ANALYSIS_TESTS
      qa_SchedulerDrain_analysis
      qa_SchedulerLifecycle_analysis
      qa_SchedulerNestedProgress_analysis
      qa_SchedulerStartStop_analysis
      qa_TagStore_analysis
      qa_buffer_analysis
      qa_thread_pool_analysis)
  foreach(TEST_NAME IN LISTS _CORE_ANALYSIS_TESTS)
    add_ut_test(${TEST_NAME})
  endforeach()
  # the cases time wakes and count calls over wall-clock windows; a test running beside them skews both
  set_tests_properties(
    ${_CORE_ANALYSIS_TESTS}
    PROPERTIES LABELS
               analysis
               RUN_SERIAL
               TRUE
               TIMEOUT
               300)
  if(GR_ENABLE_BLOCK_REGISTRY AND INTERNAL_ENABLE_BLOCK_PLUGINS)
    # the cases with blocks from a shared object load that object
    add_dependencies(qa_SchedulerLifecycle_analysis cross_object_library)
    target_compile_definitions(qa_SchedulerLifecycle_analysis PRIVATE GR_TEST_WITH_BLOCK_LIBRARY)
  endif()
endif()

# Cases that do not yet pass under MSVC, listed individually so each can be re-enabled on its own.
if(MSVC)
  set_tests_properties(
    # five of its eight cases look up a registration key under a spelling MSVC does not produce:
    # gnuradio/gnuradio4-core#253
    qa_BlockRegistration
    # two cases expect the dynamic linker's reasons for files it cannot load: gnuradio/gnuradio4-core#254
    qa_PluginBlockLibrary
    # MSVC refuses these blocks with C7595 before the guard whose diagnostic the tests look for:
    # gnuradio/gnuradio4-core#251
    cf_KeepsTagOffsets_forwardtags_deduced
    cf_Resampling_forwardtags_deduced
    # gnuradio/gnuradio4-core#255: untaken-remainder cases failed under MSVC with the multithreaded and blocking
    # policies. qa_SchedulerDrain keeps one, the multithreaded arm of its block that never takes its remainder. Neither
    # file has run under MSVC since it was disabled.
    qa_SchedulerDrain
    qa_SchedulerLifecycle
    PROPERTIES DISABLED TRUE)
endif()
add_ut_test(qa_FiniteSchedulerCompletion)
set_tests_properties(qa_FiniteSchedulerCompletion PROPERTIES TIMEOUT 60)

add_ut_test(qa_SchedulerComposition)
target_compile_options(qa_SchedulerComposition PRIVATE -UNDEBUG)
set_tests_properties(qa_SchedulerComposition PROPERTIES TIMEOUT 90)
