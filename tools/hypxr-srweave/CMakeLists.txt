# hypxr-srweave: the out-of-process LeiaSR weave helper for `stereo:sr` monitors
# (docs/openxr/13-stereo-sr.md). It is the only HypXRland binary that links Leia's SDK loader,
# which loads the closed LeiaSR runtime at run time; the compositor itself never does. Built only
# when the srSDK CMake package (the LeiaSR Linux SDK, Apache-2.0) is found.
#
# hypxr-srweave-selftest is a headless client of the helper: it allocates GBM dmabufs on the
# compositor's GPU, sends an SBS test pattern through the protocol and writes the woven result as
# PNG. It does not need srSDK itself, but is only useful next to the helper.

find_package(srSDK QUIET)
find_package(Vulkan QUIET)
pkg_check_modules(srweave_deps QUIET IMPORTED_TARGET hyprutils libdrm)
pkg_check_modules(srweave_test_deps QUIET IMPORTED_TARGET gbm cairo)
# rtkit over the system bus, for realtime scheduling (src/helpers/realtime, docs/openxr/14-realtime-scheduling.md)
pkg_check_modules(srweave_rt_deps QUIET IMPORTED_TARGET gio-2.0)

# hypxr-srweave-fake speaks the protocol without LeiaSR or a GPU, for exercising the compositor's
# stereo:sr controller in a headless test compositor (docs/openxr/13-stereo-sr.md §13). Not installed.
if(srweave_deps_FOUND)
  add_executable(hypxr-srweave-fake
      fake/FakeHelper.cpp
      ${CMAKE_SOURCE_DIR}/src/output/srweave/ActControl.cpp
      ${CMAKE_SOURCE_DIR}/src/output/srweave/Protocol.cpp
      ${CMAKE_SOURCE_DIR}/src/output/srweave/Transport.cpp)
  target_include_directories(hypxr-srweave-fake PRIVATE ${CMAKE_SOURCE_DIR}/src/output/srweave)
  target_link_libraries(hypxr-srweave-fake PRIVATE PkgConfig::srweave_deps)
  set_target_properties(hypxr-srweave-fake PROPERTIES CXX_STANDARD 26 CXX_STANDARD_REQUIRED ON)
endif()

if(NOT srSDK_FOUND)
  message(STATUS "hypxr-srweave: srSDK not found, the LeiaSR weave helper is not built (stereo:sr will fall back to 2D)")
  return()
endif()
if(NOT Vulkan_FOUND OR NOT srweave_deps_FOUND OR NOT srweave_rt_deps_FOUND)
  message(STATUS "hypxr-srweave: Vulkan, hyprutils, libdrm or gio-2.0 missing, the LeiaSR weave helper is not built")
  return()
endif()
message(STATUS "hypxr-srweave: building the LeiaSR weave helper (srSDK ${srSDK_VERSION})")

set(SRWEAVE_PROTOCOL_SOURCES
    ${CMAKE_SOURCE_DIR}/src/output/srweave/Protocol.cpp
    ${CMAKE_SOURCE_DIR}/src/output/srweave/Transport.cpp)
set(SRWEAVE_REALTIME_SOURCES
    ${CMAKE_SOURCE_DIR}/src/helpers/realtime/Realtime.cpp
    ${CMAKE_SOURCE_DIR}/src/helpers/realtime/RealtimePolicy.cpp)

add_executable(hypxr-srweave
    main.cpp
    ${CMAKE_SOURCE_DIR}/src/output/srweave/ActControl.cpp
    GpuSelect.cpp
    Helper.cpp
    Log.cpp
    SrSession.cpp
    VulkanContext.cpp
    ${SRWEAVE_PROTOCOL_SOURCES}
    ${SRWEAVE_REALTIME_SOURCES})
target_include_directories(hypxr-srweave PRIVATE ${CMAKE_SOURCE_DIR}/src/output/srweave ${CMAKE_SOURCE_DIR}/src/helpers/realtime)
target_link_libraries(hypxr-srweave PRIVATE srSDK::loader Vulkan::Vulkan PkgConfig::srweave_deps PkgConfig::srweave_rt_deps ${CMAKE_DL_LIBS})
set_target_properties(hypxr-srweave PROPERTIES CXX_STANDARD 26 CXX_STANDARD_REQUIRED ON)

install(TARGETS hypxr-srweave DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/hypxrland)

if(srweave_test_deps_FOUND)
  add_executable(hypxr-srweave-selftest
      selftest/SelfTest.cpp
      GpuSelect.cpp
      Log.cpp
      ${SRWEAVE_PROTOCOL_SOURCES}
      ${SRWEAVE_REALTIME_SOURCES})
  target_include_directories(hypxr-srweave-selftest PRIVATE ${CMAKE_SOURCE_DIR}/src/output/srweave ${CMAKE_SOURCE_DIR}/src/helpers/realtime ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(hypxr-srweave-selftest PRIVATE PkgConfig::srweave_deps PkgConfig::srweave_test_deps PkgConfig::srweave_rt_deps)
  set_target_properties(hypxr-srweave-selftest PROPERTIES CXX_STANDARD 26 CXX_STANDARD_REQUIRED ON)
  add_dependencies(hypxr-srweave-selftest hypxr-srweave)
  target_compile_definitions(hypxr-srweave-selftest PRIVATE HYPXR_SRWEAVE_BUILD_PATH="$<TARGET_FILE:hypxr-srweave>")
else()
  message(STATUS "hypxr-srweave: gbm or cairo missing, hypxr-srweave-selftest is not built")
endif()
