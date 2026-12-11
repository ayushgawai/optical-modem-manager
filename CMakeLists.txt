cmake_minimum_required(VERSION 3.16)
project(optical_modem_manager C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-Wall -Wextra -Wpedantic)
find_package(Threads REQUIRED)

add_library(omcore STATIC src/ipc.c src/modem.c src/commands.c)
target_include_directories(omcore PUBLIC include)
target_link_libraries(omcore PUBLIC Threads::Threads)

add_executable(modemd src/daemon.c)
target_link_libraries(modemd omcore)
add_executable(modemctl src/cli.c)
target_link_libraries(modemctl omcore)

find_package(LibXml2)
if(LibXml2_FOUND)
  add_executable(modem-netconf src/netconf.c)
  target_link_libraries(modem-netconf omcore LibXml2::LibXml2)
else()
  message(WARNING "libxml2 not found: modem-netconf will not be built")
endif()

find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(NGHTTP2 IMPORTED_TARGET libnghttp2)
endif()
if(NGHTTP2_FOUND)
  add_executable(modem-telemetry src/telemetry.c)
  target_link_libraries(modem-telemetry omcore PkgConfig::NGHTTP2)
else()
  message(WARNING "libnghttp2 not found: modem-telemetry will not be built")
endif()

add_executable(test_core tests/test_core.c)
target_link_libraries(test_core omcore)
add_executable(test_e2e tests/test_e2e.c)
add_dependencies(test_e2e modemd modemctl)
add_executable(modem-bench tests/bench.c)
target_link_libraries(modem-bench omcore)

set(E2E $<TARGET_FILE:test_e2e> $<TARGET_FILE_DIR:modemd> ${CMAKE_SOURCE_DIR}/models)
enable_testing()
add_test(NAME core COMMAND test_core)
add_test(NAME e2e COMMAND ${E2E})
set_tests_properties(e2e PROPERTIES TIMEOUT 120)

add_custom_target(bench COMMAND modem-bench $<TARGET_FILE:modemd> DEPENDS modem-bench modemd)

find_program(VALGRIND valgrind)
if(VALGRIND)
  set(VG ${VALGRIND} --error-exitcode=1 --leak-check=full --errors-for-leak-kinds=definite,possible)
  string(REPLACE ";" " " VG_STR "${VG}")
  add_custom_target(memcheck
    COMMAND ${VG} $<TARGET_FILE:test_core>
    COMMAND ${CMAKE_COMMAND} -E env "OM_WRAP=${VG_STR}" ${E2E}
    DEPENDS test_core test_e2e
    VERBATIM)
endif()
