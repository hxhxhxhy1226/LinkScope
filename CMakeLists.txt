cmake_minimum_required(VERSION 3.20)
project(EmbeddedDebugTerminal VERSION 0.9.3 LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "EmbeddedDebugTerminal targets Windows 10/11 only.")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "EmbeddedDebugTerminal and cpp-httplib require a 64-bit Windows toolchain.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# This build never looks for Qt and never downloads anything: all dependencies
# are vendored under third_party/ with their licenses.

set(EDT_GENERATED_DIR ${CMAKE_BINARY_DIR}/generated)
configure_file(${CMAKE_SOURCE_DIR}/src/native/core/version.h.in
               ${EDT_GENERATED_DIR}/edt_version.h @ONLY)

# Fixed static-file whitelist, generated from web/ at configure time.
file(GLOB EDT_WEB_FILES RELATIVE ${CMAKE_SOURCE_DIR}/web CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/web/*.html ${CMAKE_SOURCE_DIR}/web/*.css
  ${CMAKE_SOURCE_DIR}/web/*.js ${CMAKE_SOURCE_DIR}/web/*.svg
  ${CMAKE_SOURCE_DIR}/web/*.ico)
list(SORT EDT_WEB_FILES)
set(EDT_WEB_MANIFEST "")
foreach(f IN LISTS EDT_WEB_FILES)
  string(APPEND EDT_WEB_MANIFEST "    \"${f}\",\n")
endforeach()
configure_file(${CMAKE_SOURCE_DIR}/src/native/webserver/web_manifest.h.in
               ${EDT_GENERATED_DIR}/web_manifest.h @ONLY)

file(GLOB_RECURSE EDT_LIB_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/src/native/core/*.cpp
  ${CMAKE_SOURCE_DIR}/src/native/hal/*.cpp
  ${CMAKE_SOURCE_DIR}/src/native/protocol/*.cpp
  ${CMAKE_SOURCE_DIR}/src/native/project/*.cpp
  ${CMAKE_SOURCE_DIR}/src/native/webserver/*.cpp)

add_library(edt_lib STATIC ${EDT_LIB_SOURCES})
target_include_directories(edt_lib PUBLIC
  ${CMAKE_SOURCE_DIR}/src/native
  ${CMAKE_SOURCE_DIR}/third_party
  ${CMAKE_SOURCE_DIR}/third_party/cpp-httplib
  ${EDT_GENERATED_DIR})
target_compile_definitions(edt_lib PUBLIC
  _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN
  UNICODE _UNICODE)
target_link_libraries(edt_lib PUBLIC
  ws2_32 iphlpapi setupapi advapi32 bcrypt ole32 oleaut32 uuid shell32 user32)

set(EDT_STATIC_FLAGS "")
if(MINGW)
  # C++ only: these options must not reach the resource compiler.
  target_compile_options(edt_lib PUBLIC
    "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wno-unused-parameter>")
  set(EDT_STATIC_FLAGS -static -static-libgcc -static-libstdc++)
elseif(MSVC)
  target_compile_options(edt_lib PUBLIC "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W3;/EHsc>")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  target_compile_options(edt_lib PUBLIC
    "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wno-unused-parameter>")
endif()

# Program entry, notification-area icon and file dialogs. app.rc embeds app.manifest
# (common controls 6, per-monitor DPI awareness, Windows 10/11).
file(GLOB EDT_APP_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/native/app/*.cpp)
if(EDT_APP_SOURCES)
  enable_language(RC)
  set_source_files_properties(${CMAKE_SOURCE_DIR}/src/native/app/app.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/native/app/app.ico;${CMAKE_SOURCE_DIR}/src/native/app/app.manifest")
  add_executable(EmbeddedDebugTerminal WIN32 ${EDT_APP_SOURCES}
                 ${CMAKE_SOURCE_DIR}/src/native/app/app.rc)
  target_include_directories(EmbeddedDebugTerminal PRIVATE ${CMAKE_SOURCE_DIR}/src/native/app)
  target_link_libraries(EmbeddedDebugTerminal PRIVATE edt_lib)
  target_link_options(EmbeddedDebugTerminal PRIVATE ${EDT_STATIC_FLAGS})
  if(MINGW)
    target_link_options(EmbeddedDebugTerminal PRIVATE -municode)  # wWinMain
  elseif(MSVC)
    # app.rc already embeds app.manifest as resource ID 1; disable linker manifest to avoid CVT1100.
    target_link_options(EmbeddedDebugTerminal PRIVATE /MANIFEST:NO)
  elseif(CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    target_link_options(EmbeddedDebugTerminal PRIVATE -Wl,/MANIFEST:NO)
  endif()

  # The page is located next to the executable (GetModuleFileNameW), so copy it
  # there together with the third-party licenses on every build.
  add_custom_target(edt_web_assets ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/web
            $<TARGET_FILE_DIR:EmbeddedDebugTerminal>/web
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:EmbeddedDebugTerminal>/licenses
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/third_party/cpp-httplib/LICENSE
            $<TARGET_FILE_DIR:EmbeddedDebugTerminal>/licenses/cpp-httplib-LICENSE.txt
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/third_party/nlohmann/LICENSE.MIT
            $<TARGET_FILE_DIR:EmbeddedDebugTerminal>/licenses/nlohmann-json-LICENSE.txt
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:EmbeddedDebugTerminal>/drivers
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/third_party/zqwl/x64/zlgcan.dll
            $<TARGET_FILE_DIR:EmbeddedDebugTerminal>/drivers/zlgcan.dll
    VERBATIM)
  add_dependencies(edt_web_assets EmbeddedDebugTerminal)

  # A portable installation is a complete directory: the executable, the exact
  # whitelisted offline resources and both licenses. No development server or
  # test binaries are part of the installed product.
  install(TARGETS EmbeddedDebugTerminal RUNTIME DESTINATION .)
  foreach(f IN LISTS EDT_WEB_FILES)
    install(FILES "${CMAKE_SOURCE_DIR}/web/${f}" DESTINATION web)
  endforeach()
  install(FILES ${CMAKE_SOURCE_DIR}/third_party/cpp-httplib/LICENSE
          DESTINATION licenses RENAME cpp-httplib-LICENSE.txt)
  install(FILES ${CMAKE_SOURCE_DIR}/third_party/nlohmann/LICENSE.MIT
          DESTINATION licenses RENAME nlohmann-json-LICENSE.txt)
  install(FILES ${CMAKE_SOURCE_DIR}/third_party/zqwl/x64/zlgcan.dll
          DESTINATION drivers)
  install(FILES ${CMAKE_SOURCE_DIR}/README.md DESTINATION .)
  if(EXISTS ${CMAKE_SOURCE_DIR}/LICENSE)
    install(FILES ${CMAKE_SOURCE_DIR}/LICENSE DESTINATION .)
  endif()
  install(FILES ${CMAKE_SOURCE_DIR}/docs/GETTING_STARTED.md
                ${CMAKE_SOURCE_DIR}/docs/ARCHITECTURE.md
                ${CMAKE_SOURCE_DIR}/docs/API.md
                ${CMAKE_SOURCE_DIR}/docs/DEVELOPMENT_PROCESS.md
                ${CMAKE_SOURCE_DIR}/docs/VERIFICATION.md
                ${CMAKE_SOURCE_DIR}/docs/DEPENDENCY_VERIFICATION.md
          DESTINATION docs)
endif()

# Development only, never built by default: serves the page from a console window and
# prints the launch URL there (the shipped program never shows it).
if(EXISTS ${CMAKE_SOURCE_DIR}/tools/dev_server.cpp)
  add_executable(edt_dev_server EXCLUDE_FROM_ALL ${CMAKE_SOURCE_DIR}/tools/dev_server.cpp
                 ${CMAKE_SOURCE_DIR}/src/native/app/file_dialog.cpp)
  target_link_libraries(edt_dev_server PRIVATE edt_lib)
  target_link_options(edt_dev_server PRIVATE ${EDT_STATIC_FLAGS})
  if(MINGW)
    target_link_options(edt_dev_server PRIVATE -municode)  # wmain
  endif()
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tools/canfd_probe.cpp)
  add_executable(edt_canfd_probe EXCLUDE_FROM_ALL ${CMAKE_SOURCE_DIR}/tools/canfd_probe.cpp)
  target_link_libraries(edt_canfd_probe PRIVATE edt_lib)
  target_link_options(edt_canfd_probe PRIVATE ${EDT_STATIC_FLAGS})
endif()

enable_testing()
file(GLOB EDT_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/test_*.cpp)
foreach(src IN LISTS EDT_TEST_SOURCES)
  get_filename_component(name ${src} NAME_WE)
  add_executable(${name} ${src})
  target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/tests)
  target_link_libraries(${name} PRIVATE edt_lib)
  target_link_options(${name} PRIVATE ${EDT_STATIC_FLAGS})
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 240
    ENVIRONMENT "EDT_SOURCE_DIR=${CMAKE_SOURCE_DIR};EDT_WEB_ROOT=${CMAKE_SOURCE_DIR}/web;EDT_TEST_TMP_DIR=${CMAKE_BINARY_DIR}/test-tmp")
endforeach()

# A separate process serves the RTT socket for USB lifecycle tests. The child
# is test-only and deliberately has no install rule.
add_executable(edt_mock_commander tests/rtt_commander_stub.cpp)
target_link_libraries(edt_mock_commander PRIVATE edt_lib)
target_link_options(edt_mock_commander PRIVATE ${EDT_STATIC_FLAGS})
add_dependencies(test_net edt_mock_commander)

# ZIP packaging is entirely local and uses the same install rules as cmake
# --install. Extract the whole directory before running the application.
if(TARGET EmbeddedDebugTerminal)
  set(CPACK_GENERATOR ZIP)
  set(CPACK_PACKAGE_NAME EmbeddedDebugTerminal)
  set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
  set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${PROJECT_VERSION}-win64")
  set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
  include(CPack)
endif()
