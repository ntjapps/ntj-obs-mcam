cmake_minimum_required(VERSION 3.16)
project(ntj-obs-mcam VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(NTJ_BUILD_PLUGIN "Build the OBS plugin (needs libobs)" ON)
option(NTJ_BUILD_TESTS "Build the unit tests" ON)
option(NTJ_BUILD_HEADLESS_TEST "Build the headless libobs test (Linux)" OFF)
# For a cross build: the libobs headers and an import library for obs.dll, and the same for obs-frontend-api.dll.
set(NTJ_OBS_INCLUDE_DIR "" CACHE PATH "Directory with obs-module.h")
set(NTJ_OBS_IMPORT_LIB "" CACHE FILEPATH "Import library for obs.dll")
set(NTJ_FRONTEND_INCLUDE_DIR "" CACHE PATH "Directory with obs-frontend-api.h")
set(NTJ_FRONTEND_IMPORT_LIB "" CACHE FILEPATH "Import library for obs-frontend-api.dll")

find_package(Threads REQUIRED)

add_library(mcam_core STATIC src/decision.cpp src/http.cpp src/poller.cpp src/doctor_section.cpp)
target_include_directories(mcam_core PUBLIC src)
target_compile_options(mcam_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  # Each plugin has its own copy of the doctor; none may be taken for another one's.
  target_compile_options(mcam_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(mcam_core PUBLIC Threads::Threads doctor_core)
if(WIN32)
  target_link_libraries(mcam_core PUBLIC ws2_32)
endif()

# The doctor (src/doctor, see docs/doctor.md). It is copied unchanged into the other NTJ plugins.
# doctor_core has no libobs calls and is unit tested on its own; doctor_obs is the part that talks to libobs.
add_library(doctor_core STATIC
  src/doctor/json.cpp
  src/doctor/text.cpp
  src/doctor/section.cpp
  src/doctor/owner.cpp
  src/doctor/encoders.cpp
  src/doctor/estimate.cpp
  src/doctor/verdict.cpp
  src/doctor/measure_plan.cpp
  src/doctor/measure_store.cpp
  src/doctor/view.cpp
  src/doctor/sysinfo.cpp)
target_include_directories(doctor_core PUBLIC src)
target_compile_options(doctor_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  target_compile_options(doctor_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(doctor_core PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(doctor_core PUBLIC advapi32)
endif()

if(NTJ_BUILD_TESTS)
  enable_testing()
  add_executable(unit_tests tests/unit_tests.cpp)
  target_compile_options(unit_tests PRIVATE -Wall -Wextra)
  target_link_libraries(unit_tests PRIVATE mcam_core)
  add_test(NAME unit_tests COMMAND unit_tests)

  add_executable(doctor_unit_tests tests/doctor_unit_tests.cpp)
  target_compile_options(doctor_unit_tests PRIVATE -Wall -Wextra)
  target_link_libraries(doctor_unit_tests PRIVATE doctor_core)
  add_test(NAME doctor_unit_tests COMMAND doctor_unit_tests)
endif()

if(NTJ_BUILD_PLUGIN OR NTJ_BUILD_HEADLESS_TEST)
  if(NTJ_OBS_INCLUDE_DIR AND NTJ_OBS_IMPORT_LIB AND NTJ_FRONTEND_INCLUDE_DIR AND NTJ_FRONTEND_IMPORT_LIB)
    add_library(obs_core SHARED IMPORTED)
    set_target_properties(obs_core PROPERTIES
      IMPORTED_LOCATION "${NTJ_OBS_IMPORT_LIB}"
      IMPORTED_IMPLIB "${NTJ_OBS_IMPORT_LIB}"
      INTERFACE_INCLUDE_DIRECTORIES "${NTJ_OBS_INCLUDE_DIR}")
    add_library(obs_frontend SHARED IMPORTED)
    set_target_properties(obs_frontend PROPERTIES
      IMPORTED_LOCATION "${NTJ_FRONTEND_IMPORT_LIB}"
      IMPORTED_IMPLIB "${NTJ_FRONTEND_IMPORT_LIB}"
      INTERFACE_INCLUDE_DIRECTORIES "${NTJ_FRONTEND_INCLUDE_DIR}")
  else()
    find_package(libobs REQUIRED)
    find_package(obs-frontend-api REQUIRED)
    add_library(obs_core INTERFACE)
    target_link_libraries(obs_core INTERFACE OBS::libobs)
    add_library(obs_frontend INTERFACE)
    target_link_libraries(obs_frontend INTERFACE OBS::obs-frontend-api)
  endif()
  add_library(obs_for_plugin INTERFACE)
  target_link_libraries(obs_for_plugin INTERFACE obs_core obs_frontend)

  add_library(doctor_obs STATIC src/doctor/collect.cpp src/doctor/measure.cpp src/doctor/doctor.cpp)
  target_compile_options(doctor_obs PRIVATE -Wall -Wextra)
  if(NOT WIN32)
    target_compile_options(doctor_obs PRIVATE -fvisibility=hidden)
  endif()
  # The frontend is linked by whoever uses it: the plugin links OBS's, the tests link a stand-in.
  target_link_libraries(doctor_obs PUBLIC doctor_core obs_core)
  if(NTJ_FRONTEND_INCLUDE_DIR)
    target_include_directories(doctor_obs SYSTEM PRIVATE "${NTJ_FRONTEND_INCLUDE_DIR}")
  endif()
endif()

if(NTJ_BUILD_PLUGIN)
  configure_file(src/version.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp @ONLY)

  add_library(ntj-obs-mcam MODULE
    src/plugin-main.cpp
    src/mcam-source.cpp
    src/phone_client.cpp
    src/status_json.cpp)
  set_target_properties(ntj-obs-mcam PROPERTIES PREFIX "")
  target_include_directories(ntj-obs-mcam PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
  target_compile_options(ntj-obs-mcam PRIVATE -Wall -Wextra)
  target_link_libraries(ntj-obs-mcam PRIVATE mcam_core doctor_obs obs_for_plugin)

  if(WIN32)
    target_link_options(ntj-obs-mcam PRIVATE
      -static -static-libgcc -static-libstdc++
      ${CMAKE_CURRENT_SOURCE_DIR}/src/exports.def)
  else()
    target_compile_options(ntj-obs-mcam PRIVATE -fvisibility=hidden)
  endif()

  # OBS 33 reads <name>/<name>.dll and <name>/data. It still accepts <name>/bin/64bit, the only layout
  # that older versions know, but calls it a legacy location.
  if(WIN32)
    set(NTJ_BINARY_DIR ntj-obs-mcam)
  else()
    set(NTJ_BINARY_DIR ntj-obs-mcam/bin/64bit)
  endif()
  install(TARGETS ntj-obs-mcam
    LIBRARY DESTINATION ${NTJ_BINARY_DIR}
    RUNTIME DESTINATION ${NTJ_BINARY_DIR})
  install(DIRECTORY data/ DESTINATION ntj-obs-mcam/data)
endif()

if(NTJ_BUILD_HEADLESS_TEST)
  find_library(X11_LIBRARY X11 REQUIRED)

  # The frontend of OBS is not there without its window. This library has the soname of the real one and the
  # C functions that the plugin calls; the tests link it first, so the plugin finds it. It also lets a test open
  # the "window" and click its buttons.
  add_library(fake_frontend SHARED tests/fake_frontend.cpp)
  set_target_properties(fake_frontend PROPERTIES OUTPUT_NAME obs-frontend-api VERSION 0 SOVERSION 0)
  target_include_directories(fake_frontend PRIVATE $<TARGET_PROPERTY:OBS::obs-frontend-api,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_options(fake_frontend PRIVATE -Wall -Wextra)
  target_link_libraries(fake_frontend PRIVATE obs_core)

  add_executable(headless_test tests/headless_test.cpp)
  target_compile_options(headless_test PRIVATE -Wall -Wextra)
  target_link_libraries(headless_test PRIVATE mcam_core obs_core fake_frontend ${X11_LIBRARY})

  add_executable(srt_test tests/srt_test.cpp)
  target_compile_options(srt_test PRIVATE -Wall -Wextra)
  target_link_libraries(srt_test PRIVATE mcam_core obs_core fake_frontend ${X11_LIBRARY})

  add_executable(doctor_headless_test tests/doctor_headless_test.cpp)
  target_compile_options(doctor_headless_test PRIVATE -Wall -Wextra)
  target_link_libraries(doctor_headless_test PRIVATE doctor_obs doctor_core obs_core fake_frontend ${X11_LIBRARY})
endif()
