# hypxr-rtcheck: proves the realtime-scheduling safety net (docs/openxr/14-realtime-scheduling.md)
# on a real machine, in a throwaway process: promotion via rtkit or RLIMIT_RTPRIO,
# SCHED_RESET_ON_FORK for children and new threads, and a SIGXCPU demotion before the RLIMIT_RTTIME
# hard limit's SIGKILL. Not installed.

pkg_check_modules(rtcheck_deps QUIET IMPORTED_TARGET hyprutils gio-2.0)
if(NOT rtcheck_deps_FOUND)
  message(STATUS "hypxr-rtcheck: hyprutils or gio-2.0 missing, not built")
  return()
endif()

add_executable(hypxr-rtcheck
    RtCheck.cpp
    ${CMAKE_SOURCE_DIR}/src/helpers/realtime/Realtime.cpp
    ${CMAKE_SOURCE_DIR}/src/helpers/realtime/RealtimePolicy.cpp)
target_include_directories(hypxr-rtcheck PRIVATE ${CMAKE_SOURCE_DIR}/src/helpers/realtime)
target_link_libraries(hypxr-rtcheck PRIVATE PkgConfig::rtcheck_deps)
set_target_properties(hypxr-rtcheck PROPERTIES CXX_STANDARD 26 CXX_STANDARD_REQUIRED ON)
