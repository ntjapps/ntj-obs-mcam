cmake_minimum_required(VERSION 3.16)
project(ntj-obs-mcam VERSION 0.1.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(NTJ_BUILD_PLUGIN "Build the OBS plugin (needs libobs)" ON)
option(NTJ_BUILD_TESTS "Build the unit tests" ON)
option(NTJ_BUILD_HEADLESS_TEST "Build the headless libobs test (Linux)" OFF)
# For a cross build and for macOS: the libobs headers and an import library for obs.dll, and the same for obs-frontend-api.dll.
set(NTJ_OBS_INCLUDE_DIR "" CACHE PATH "Directory with obs-module.h")
set(NTJ_OBS_IMPORT_LIB "" CACHE FILEPATH "Import library for obs.dll")
set(NTJ_FRONTEND_INCLUDE_DIR "" CACHE PATH "Directory with obs-frontend-api.h")
set(NTJ_FRONTEND_IMPORT_LIB "" CACHE FILEPATH "Import library for obs-frontend-api.dll")

find_package(Threads REQUIRED)

add_library(mcam_core STATIC src/decision.cpp src/http.cpp src/poller.cpp src/mdns.cpp src/discovery.cpp
  src/doctor_section.cpp)
target_include_directories(mcam_core PUBLIC src)
target_compile_options(mcam_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  # Each plugin has its own copy of the doctor; none may be taken for another one's.
  target_compile_options(mcam_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(mcam_core PUBLIC Threads::Threads doctor_core ndi_core)
if(WIN32)
  target_link_libraries(mcam_core PUBLIC ws2_32 iphlpapi)
endif()

# The doctor (src/doctor, see docs/doctor.md). It is copied unchanged into the other NTJ plugins.
# doctor_core has no libobs calls and is unit tested on its own; doctor_obs is the part that talks to libobs.
if(APPLE)
  set(NTJ_DOCTOR_SYSINFO src/platform/doctor_sysinfo_mac.cpp)
else()
  set(NTJ_DOCTOR_SYSINFO src/doctor/sysinfo.cpp)
endif()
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
  ${NTJ_DOCTOR_SYSINFO})
target_include_directories(doctor_core PUBLIC src)
target_compile_options(doctor_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  target_compile_options(doctor_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(doctor_core PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(doctor_core PUBLIC advapi32)
endif()

# Own NDI (src/ndi). The user's NDI runtime is loaded at run time; only NDI's MIT headers are used here.
# ndi_core has no libobs calls, so its parts are unit tested on their own.
add_library(ndi_headers INTERFACE)
target_include_directories(ndi_headers SYSTEM INTERFACE third_party/ndi-headers)
add_library(ndi_core STATIC src/ndi/runtime.cpp src/ndi/clock.cpp src/ndi/output_logic.cpp)
target_include_directories(ndi_core PUBLIC src)
target_compile_options(ndi_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  target_compile_options(ndi_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(ndi_core PUBLIC ndi_headers Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
  target_link_libraries(ndi_core PUBLIC advapi32)
endif()

# "Send program by WHIP" (src/whip). whip_core has no libobs calls and is unit tested on its own.
add_library(whip_core STATIC src/whip/logic.cpp)
target_include_directories(whip_core PUBLIC src)
target_compile_options(whip_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  target_compile_options(whip_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(whip_core PUBLIC doctor_core)

# "NTJ Network Picture (transparent)" (src/netpicture). net_picture_core has no libobs calls and is unit tested on its own.
add_library(net_picture_core STATIC
  src/netpicture/client.cpp
  src/netpicture/connection.cpp
  src/netpicture/png.cpp
  src/netpicture/protocol.cpp)
target_include_directories(net_picture_core PUBLIC src)
target_compile_options(net_picture_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  target_compile_options(net_picture_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(net_picture_core PUBLIC mcam_core doctor_core)

if(NTJ_BUILD_TESTS OR NTJ_BUILD_HEADLESS_TEST)
  # A stand-in for NDI's own library, with the file name of the real one. fake_ndi_v5 plays a runtime that is too old.
  foreach(variant "" "_v5")
    add_library(fake_ndi${variant} SHARED tests/fake_ndi.cpp)
    target_include_directories(fake_ndi${variant} PUBLIC tests)
    target_compile_options(fake_ndi${variant} PRIVATE -Wall -Wextra)
    if(NOT WIN32)
      target_compile_options(fake_ndi${variant} PRIVATE -fvisibility=hidden)
    endif()
    target_link_libraries(fake_ndi${variant} PRIVATE ndi_headers Threads::Threads)
    set_target_properties(fake_ndi${variant} PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fake_ndi${variant}
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fake_ndi${variant})
    if(WIN32)
      set_target_properties(fake_ndi${variant} PROPERTIES OUTPUT_NAME Processing.NDI.Lib.x64 PREFIX "")
    elseif(APPLE)
      set_target_properties(fake_ndi${variant} PROPERTIES OUTPUT_NAME ndi)
    else()
      set_target_properties(fake_ndi${variant} PROPERTIES OUTPUT_NAME ndi SOVERSION 6)
    endif()
  endforeach()
  target_compile_definitions(fake_ndi_v5 PRIVATE FAKE_NDI_V5_ONLY)
endif()

if(NTJ_BUILD_TESTS)
  enable_testing()

  add_executable(ndi_runtime_test tests/ndi_runtime_test.cpp)
  target_compile_options(ndi_runtime_test PRIVATE -Wall -Wextra)
  target_include_directories(ndi_runtime_test PRIVATE tests)
  target_link_libraries(ndi_runtime_test PRIVATE ndi_core)
  # used when the test is started without arguments
  target_compile_definitions(ndi_runtime_test PRIVATE
    FAKE_NDI_DIR="$<TARGET_FILE_DIR:fake_ndi>" FAKE_NDI_V5_DIR="$<TARGET_FILE_DIR:fake_ndi_v5>")
  add_dependencies(ndi_runtime_test fake_ndi fake_ndi_v5)
  add_test(NAME ndi_runtime_test COMMAND ndi_runtime_test $<TARGET_FILE_DIR:fake_ndi> $<TARGET_FILE_DIR:fake_ndi_v5>)

  foreach(name ndi_clock_test ndi_output_logic_test)
    add_executable(${name} tests/${name}.cpp)
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    target_link_libraries(${name} PRIVATE ndi_core)
    add_test(NAME ${name} COMMAND ${name})
  endforeach()

  add_executable(unit_tests tests/unit_tests.cpp tests/discovery_tests.cpp)
  target_compile_options(unit_tests PRIVATE -Wall -Wextra)
  target_link_libraries(unit_tests PRIVATE mcam_core)
  add_test(NAME unit_tests COMMAND unit_tests)

  # What each system does in its own way (src/platform); the same test is in the other NTJ plugins.
  add_executable(platform_test tests/platform_test.cpp)
  target_compile_options(platform_test PRIVATE -Wall -Wextra)
  target_link_libraries(platform_test PRIVATE doctor_core)
  add_test(NAME platform_test COMMAND platform_test)

  add_executable(doctor_unit_tests tests/doctor_unit_tests.cpp)
  target_compile_options(doctor_unit_tests PRIVATE -Wall -Wextra)
  target_link_libraries(doctor_unit_tests PRIVATE doctor_core)
  add_test(NAME doctor_unit_tests COMMAND doctor_unit_tests)

  add_executable(whip_logic_test tests/whip_logic_test.cpp)
  target_compile_options(whip_logic_test PRIVATE -Wall -Wextra)
  target_link_libraries(whip_logic_test PRIVATE whip_core mcam_core)
  add_test(NAME whip_logic_test COMMAND whip_logic_test)

  add_executable(net_picture_test tests/net_picture_test.cpp)
  target_compile_options(net_picture_test PRIVATE -Wall -Wextra)
  target_link_libraries(net_picture_test PRIVATE net_picture_core)
  # Compressed pictures, made by Python's zlib; used when the test is started without arguments.
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    set(NTJ_PNG_CASES ${CMAKE_CURRENT_BINARY_DIR}/png-cases.bin)
    add_custom_command(OUTPUT ${NTJ_PNG_CASES}
      COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/make_png_cases.py ${NTJ_PNG_CASES}
      DEPENDS tests/make_png_cases.py VERBATIM)
    add_custom_target(net_picture_cases DEPENDS ${NTJ_PNG_CASES})
    add_dependencies(net_picture_test net_picture_cases)
    target_compile_definitions(net_picture_test PRIVATE NET_PICTURE_CASES="${NTJ_PNG_CASES}")
  endif()
  add_test(NAME net_picture_test COMMAND net_picture_test)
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
    src/status_json.cpp
    src/ndi/camera.cpp
    src/ndi/output.cpp
    src/netpicture/source.cpp
    src/whip/output.cpp)
  set_target_properties(ntj-obs-mcam PROPERTIES PREFIX "")
  target_include_directories(ntj-obs-mcam PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
  target_compile_options(ntj-obs-mcam PRIVATE -Wall -Wextra)
  target_link_libraries(ntj-obs-mcam PRIVATE mcam_core doctor_obs ndi_core whip_core net_picture_core obs_for_plugin)

  if(WIN32)
    target_link_options(ntj-obs-mcam PRIVATE
      -static -static-libgcc -static-libstdc++
      ${CMAKE_CURRENT_SOURCE_DIR}/src/exports.def)
  else()
    target_compile_options(ntj-obs-mcam PRIVATE -fvisibility=hidden)
  endif()

  # The licences ask that the two texts go with the program.
  if(APPLE)
    # A bundle, as OBS wants it: <name>.plugin/Contents/MacOS/<name>, without an ending. OBS's own libraries are found through
    # the OBS app that loads it. packaging/macos/build.sh signs it and makes the package.
    set_target_properties(ntj-obs-mcam PROPERTIES SUFFIX "" BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "")
    set(NTJ_BUNDLE ntj-obs-mcam.plugin/Contents)
    configure_file(packaging/macos/Info.plist.in ${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist @ONLY)
    install(TARGETS ntj-obs-mcam LIBRARY DESTINATION ${NTJ_BUNDLE}/MacOS)
    install(DIRECTORY data/ DESTINATION ${NTJ_BUNDLE}/Resources)
    install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION ${NTJ_BUNDLE}/Resources)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist DESTINATION ${NTJ_BUNDLE})
  else()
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
    install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION ntj-obs-mcam)
  endif()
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
  target_link_libraries(headless_test PRIVATE mcam_core obs_core fake_frontend fake_ndi ${X11_LIBRARY})
  target_include_directories(headless_test PRIVATE $<TARGET_PROPERTY:OBS::obs-frontend-api,INTERFACE_INCLUDE_DIRECTORIES>)

  add_executable(srt_test tests/srt_test.cpp)
  target_compile_options(srt_test PRIVATE -Wall -Wextra)
  target_link_libraries(srt_test PRIVATE mcam_core obs_core fake_frontend ${X11_LIBRARY})

  # The NDI camera and the NDI output in a real libobs, on the stand-in NDI library.
  foreach(name ndi_camera_test ndi_output_test)
    add_executable(${name} tests/${name}.cpp)
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    target_include_directories(${name} PRIVATE tests $<TARGET_PROPERTY:OBS::obs-frontend-api,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(${name} PRIVATE ndi_core doctor_core obs_core fake_frontend fake_ndi ${X11_LIBRARY})
  endforeach()
  target_sources(ndi_camera_test PRIVATE src/ndi/camera.cpp) # the test plays the output
  target_sources(ndi_output_test PRIVATE src/ndi/output.cpp)

  # "Send program by WHIP" in a real libobs, against tests/fake_whip.py, with a stand-in for OBS's WHIP output or the real one.
  add_executable(whip_output_test tests/whip_output_test.cpp src/whip/output.cpp)
  target_compile_options(whip_output_test PRIVATE -Wall -Wextra)
  target_include_directories(whip_output_test PRIVATE $<TARGET_PROPERTY:OBS::obs-frontend-api,INTERFACE_INCLUDE_DIRECTORIES>)
  target_link_libraries(whip_output_test PRIVATE mcam_core whip_core obs_core fake_frontend ${X11_LIBRARY})

  # The network picture: the built plugin in a real libobs, against a sender written for the test.
  add_executable(net_picture_headless_test tests/net_picture_headless_test.cpp)
  target_compile_options(net_picture_headless_test PRIVATE -Wall -Wextra)
  target_link_libraries(net_picture_headless_test PRIVATE net_picture_core obs_core fake_frontend ${X11_LIBRARY})

  add_executable(doctor_headless_test tests/doctor_headless_test.cpp)
  target_compile_options(doctor_headless_test PRIVATE -Wall -Wextra)
  target_link_libraries(doctor_headless_test PRIVATE doctor_obs doctor_core obs_core fake_frontend ${X11_LIBRARY})
endif()
