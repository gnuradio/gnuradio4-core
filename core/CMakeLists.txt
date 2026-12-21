add_library(
  gnuradio-core STATIC
  src/Value.cpp
  src/ValueHelper.cpp
  src/Block.cpp
  src/BlockModel.cpp
  src/Port.cpp
  src/Settings.cpp
  src/CompositeSettings.cpp
  src/SettingDeclaration.cpp
  src/SettingNotification.cpp
  src/SettingValue.cpp
  src/Graph.cpp
  src/PluginLoader.cpp
  src/PmtTypeHelpers.cpp)

# the shipped schedulers, registered under the keys a graph names them by, and the runtime that builds a graph by name;
# both need a registry to look the names up in
if(GR_ENABLE_BLOCK_REGISTRY)
  target_sources(gnuradio-core PRIVATE src/ShippedSchedulers.cpp src/Runtime.cpp)
endif()

add_library(gnuradio4::gnuradio-core ALIAS gnuradio-core)
# gr::installedPluginDirectory() returns the plugin directory of this installation, and the process's plugin loader
# searches it when GNURADIO4_PLUGIN_DIRECTORIES is not set
set_property(
  SOURCE src/PluginLoader.cpp
  APPEND
  PROPERTY COMPILE_DEFINITIONS GR_INSTALLED_PLUGIN_DIRECTORY="${GR_INSTALLED_PLUGIN_DIRECTORY}")
target_include_directories(
  gnuradio-core
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/>
         $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/src>
         $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
         $<INSTALL_INTERFACE:include/>)

target_link_libraries(
  gnuradio-core
  PUBLIC gnuradio-options
         gnuradio-meta
         gnuradio-shared-state
         magic_enum::magic_enum
         vir-simd::vir-simd)

# two libraries hold what a program and every shared object it loads must share one copy of. Each compiles the core
# headers it needs and links no compiled core library. gnuradio-core links both PUBLIC: the link goes from the core
# archive to them, so a program that links gnuradio-core alone links.
#
# gnuradio-shared-state holds the values that gnuradio-4.0/SharedState.hpp declares and the type information of
# DynamicPort's port interfaces, of gr::exception, of gr::settings::RefusedSettings and of gr::MirroredMemoryResource.
# On Windows it also makes the Win32 calls of the public headers.
#
# gnuradio-blocklib-core holds the global block, scheduler and device listing registries. PluginLoader.cpp in the core
# archive reads them, so a program that builds a gr::Graph needs the library. The library names no core library, so the
# link line of a consumer places it after the archive that calls it. GNU ld with --as-needed keeps a shared library only
# when an earlier object uses it.
if(EMSCRIPTEN)
  add_library(gnuradio-shared-state STATIC src/SharedState.cpp src/DynamicPort.cpp src/Exception.cpp)
else()
  add_library(gnuradio-shared-state SHARED src/SharedState.cpp src/DynamicPort.cpp src/Exception.cpp)
endif()
add_library(gnuradio4::gnuradio-shared-state ALIAS gnuradio-shared-state)
target_include_directories(gnuradio-shared-state PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include/)
target_link_libraries(gnuradio-shared-state PRIVATE gnuradio-options gnuradio-meta magic_enum::magic_enum)
if(WIN32)
  target_compile_definitions(gnuradio-shared-state PRIVATE BUILDING_MYPLUGIN)
  # the Win32 calls of the public headers, which therefore do not include windows.h: gnuradio-4.0/detail/Win32.hpp
  target_sources(gnuradio-shared-state PRIVATE src/Win32.cpp)
endif()

if(EMSCRIPTEN)
  add_library(gnuradio-blocklib-core STATIC src/BlockRegistry.cpp)
else()
  add_library(gnuradio-blocklib-core SHARED src/BlockRegistry.cpp)
endif()
add_library(gnuradio4::gnuradio-blocklib-core ALIAS gnuradio-blocklib-core)
message(INFO "PATH include " $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/>)
target_include_directories(gnuradio-blocklib-core PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/>
                                                         $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(gnuradio-blocklib-core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include/
                                                          ${CMAKE_CURRENT_BINARY_DIR}/include)
# BlockRegistry.cpp uses gr::exception and DynamicPort, which gnuradio-shared-state defines. An ELF shared library may
# leave them unresolved for the program to supply; a DLL has to name the library that does.
target_link_libraries(
  gnuradio-blocklib-core
  PRIVATE gnuradio-options
          gnuradio-meta
          gnuradio-shared-state
          magic_enum::magic_enum)
if(WIN32)
  target_compile_definitions(gnuradio-blocklib-core PRIVATE BUILDING_MYPLUGIN)
  target_compile_definitions(gnuradio-core PUBLIC BUILDING_MYPLUGIN)
endif()
target_link_libraries(gnuradio-core PUBLIC gnuradio-blocklib-core)

# configure a header file to pass the CMake settings to the source code
configure_file("${PROJECT_SOURCE_DIR}/cmake/config.hpp.in"
               "${CMAKE_CURRENT_BINARY_DIR}/include/gnuradio-4.0/config.hpp" @ONLY)
# TODO: install configure file... but not really meaningful for header only library, since compile flags are defined by
# the user...
gr_install_artifact(
  FILES "${CMAKE_CURRENT_BINARY_DIR}/include/gnuradio-4.0/config.hpp"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/gnuradio-4.0"
  COMPONENT DEVELOP)

# the shared libraries are the runtime; the core archive and the import libraries are only needed to build against GR
gr_install_artifact(
  TARGETS gnuradio-core gnuradio-blocklib-core gnuradio-shared-state
  EXPORT gnuradio4Targets
  COMPONENT CORE
  ARCHIVE_COMPONENT DEVELOP)

# the whole include directory is the public surface, and it is installed as it is laid out: a PUBLIC_HEADER list would
# flatten the subdirectories into a second copy beside the first
if(GR_ENABLE_BLOCK_REGISTRY)
  gr_install_artifact(
    DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    COMPONENT DEVELOP)
else()
  gr_install_artifact(
    DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    COMPONENT DEVELOP
    PATTERN "Runtime.hpp"
    EXCLUDE)
endif()

add_subdirectory(src)

if(ENABLE_TESTING)
  add_subdirectory(test)
  add_subdirectory(benchmarks)
endif()
