# Host tests (spec §13): the code the phone runs, compiled for this PC by the
# same compiler family (llvm-mingw x86_64, build/toolchain/llvm-mingw-x86_64.cmake),
# so a pass here means something for the device. googletest is baileys-cpp's
# submodule - no second copy. Run through tests/build.cmd.
cmake_minimum_required(VERSION 3.24)
project(SupTests C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
get_filename_component(SUP_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)

set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
add_subdirectory(${SUP_ROOT}/deps/baileys-cpp/third_party/googletest googletest EXCLUDE_FROM_ALL)
include(GoogleTest)
enable_testing()

set(SUP_WIRE ${SUP_ROOT}/Shared/wire/wire.cpp ${SUP_ROOT}/Shared/wire/protocol.cpp)

# Shared/wire is compiled by MSVC 2013 too: built here as C++11 as well, so
# nothing newer slips into the code both sides share.
add_library(wire_cxx11 STATIC ${SUP_WIRE})
target_include_directories(wire_cxx11 PRIVATE ${SUP_ROOT}/Shared)
set_target_properties(wire_cxx11 PROPERTIES CXX_STANDARD 11 CXX_EXTENSIONS OFF)
target_compile_options(wire_cxx11 PRIVATE -Werror=c++14-extensions -Werror=c++17-extensions)

function(sup_test name)
  add_executable(${name} ${ARGN})
  target_include_directories(${name} PRIVATE ${SUP_ROOT}/Shared)
  target_link_libraries(${name} PRIVATE GTest::gtest_main)
  gtest_discover_tests(${name} PROPERTIES TIMEOUT 60)  # a hung pipe test fails, not stalls
endfunction()

sup_test(tst_wire tst_wire.cpp ${SUP_WIRE})
add_dependencies(tst_wire wire_cxx11)

# Shared/ipc: FrameStream (plan task 2), pure C++ shared by app and daemon.
sup_test(tst_framestream tst_framestream.cpp ${SUP_ROOT}/Shared/ipc/framestream.cpp)

# Named-pipe transport, daemon side (plan task 3). The app's PipeServer is MSVC
# and verified on device; here a test server exercises PipeClient over a pipe.
sup_test(tst_pipe tst_pipe.cpp ${SUP_ROOT}/SupDaemon/pipeclient.cpp ${SUP_ROOT}/Shared/ipc/framestream.cpp)
target_include_directories(tst_pipe PRIVATE ${SUP_ROOT}/SupDaemon)

# supd service arg helpers (plan task 4). SCM code links on host (advapi32) but
# is exercised on device; the test only calls the pure parsers.
sup_test(tst_supd_args tst_supd_args.cpp ${SUP_ROOT}/SupDaemon/service.cpp)
target_include_directories(tst_supd_args PRIVATE ${SUP_ROOT}/SupDaemon)

# supd relay C ABI <-> pipe (plan task 5) over a stub of the C ABI: SUP_CORE_BUILD
# makes sup_core.h declare the stub's exports instead of SupCore.dll imports.
sup_test(tst_relay tst_relay.cpp ${SUP_ROOT}/SupDaemon/relay.cpp
  ${SUP_ROOT}/SupDaemon/pipeclient.cpp ${SUP_ROOT}/Shared/ipc/framestream.cpp ${SUP_WIRE})
target_include_directories(tst_relay PRIVATE ${SUP_ROOT}/SupDaemon)
target_compile_definitions(tst_relay PRIVATE SUP_CORE_BUILD)
target_link_libraries(tst_relay PRIVATE iphlpapi)

# Shared/logredact.h: phone numbers and message IDs masked in shared logs. C++11,
# as the app builds it with MSVC 2013.
sup_test(tst_logredact tst_logredact.cpp)
set_target_properties(tst_logredact PROPERTIES CXX_STANDARD 11 CXX_EXTENSIONS OFF)

# supd's toast text: AUMID, tag, XML (the WinRT calls are the device's).
sup_test(tst_toast tst_toast.cpp ${SUP_ROOT}/SupDaemon/toastinfo.cpp)
target_include_directories(tst_toast PRIVATE ${SUP_ROOT}/SupDaemon)

# Both ends of the daemon's channel (plan task 6): the app's Platform/NamedPipe
# (plain Win32, MSVC in the app) against supd's PipeClient.
sup_test(tst_apppipe tst_apppipe.cpp ${SUP_ROOT}/Sup/Platform/NamedPipe.cpp
  ${SUP_ROOT}/SupDaemon/pipeclient.cpp ${SUP_ROOT}/Shared/ipc/framestream.cpp)
target_include_directories(tst_apppipe PRIVATE ${SUP_ROOT}/Sup ${SUP_ROOT}/SupDaemon)

# Sup/Data: the app's plain C++ (MSVC 2013 compiles it too), built as C++11
# like wire_cxx11. Only the library: googletest's own macros are not C++11.
set(SUP_DATA ${SUP_ROOT}/Sup/Data)
add_library(app_data STATIC
  ${SUP_DATA}/chatlistmerge.cpp ${SUP_DATA}/messagewindow.cpp ${SUP_DATA}/bubblelayout.cpp ${SUP_DATA}/emoji.cpp ${SUP_DATA}/mediagroup.cpp ${SUP_DATA}/mediabutton.cpp ${SUP_DATA}/richtext.cpp ${SUP_DATA}/utf.cpp ${SUP_DATA}/chattime.cpp ${SUP_DATA}/mainstatus.cpp ${SUP_DATA}/languages.cpp ${SUP_DATA}/noisemath.cpp ${SUP_DATA}/callpalette.cpp ${SUP_DATA}/selfwindow.cpp ${SUP_DATA}/daypicker.cpp ${SUP_DATA}/phoneformat.cpp ${SUP_DATA}/phonematch.cpp ${SUP_DATA}/vcard.cpp ${SUP_DATA}/tilemath.cpp ${SUP_DATA}/tilequeue.cpp ${SUP_DATA}/plurals.cpp ${SUP_DATA}/tones.cpp ${SUP_DATA}/resample.cpp ${SUP_DATA}/callview.cpp ${SUP_DATA}/callflow.cpp ${SUP_DATA}/cameraflow.cpp ${SUP_DATA}/screenflow.cpp ${SUP_DATA}/wizardflow.cpp ${SUP_DATA}/micflow.cpp ${SUP_DATA}/selfflow.cpp ${SUP_DATA}/viewerflow.cpp ${SUP_DATA}/bannerflow.cpp ${SUP_DATA}/supdflow.cpp ${SUP_DATA}/calllog.cpp ${SUP_DATA}/typing.cpp ${SUP_DATA}/tileid.cpp ${SUP_DATA}/annexb.cpp ${SUP_DATA}/viewerclose.cpp
  ${SUP_DATA}/preview.cpp ${SUP_DATA}/qr.cpp ${SUP_DATA}/reloadgate.cpp ${SUP_DATA}/queries.cpp ${SUP_DATA}/reader.cpp ${SUP_DATA}/rows.cpp ${SUP_DATA}/setupflow.cpp ${SUP_DATA}/cmdconsole.cpp ${SUP_DATA}/supdscript.cpp
  ${SUP_ROOT}/Shared/qr/qrcodegen.c
  ${SUP_WIRE})
target_include_directories(app_data PUBLIC ${SUP_ROOT}/Sup ${SUP_ROOT}/Shared)
# The core's sqlite3 (defined below, by SupCore): one SQLite, as on the phone.
target_link_libraries(app_data PUBLIC sqlite3)
set_target_properties(app_data PROPERTIES CXX_STANDARD 11 CXX_EXTENSIONS OFF)
target_compile_options(app_data PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Werror=c++14-extensions -Werror=c++17-extensions>)

function(app_test name)
  sup_test(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE app_data)
endfunction()

app_test(tst_data tst_data.cpp)
app_test(tst_chat tst_chat.cpp)
app_test(tst_hsm tst_hsm.cpp)
app_test(tst_callflow tst_callflow.cpp)
app_test(tst_cameraflow tst_cameraflow.cpp)
app_test(tst_screenflow tst_screenflow.cpp)
app_test(tst_wizardflow tst_wizardflow.cpp)
app_test(tst_micflow tst_micflow.cpp)
app_test(tst_selfflow tst_selfflow.cpp)
app_test(tst_viewerflow tst_viewerflow.cpp)
app_test(tst_bannerflow tst_bannerflow.cpp)
app_test(tst_supdflow tst_supdflow.cpp)
app_test(tst_console tst_console.cpp)
app_test(tst_switchlink tst_switchlink.cpp)

# The core as SupCore.dll has it (supcore, with its deps built for this PC by
# the same tree): the suites ported from Sup link it.
# Its sqlite3.dll lands beside the test executables, which load it.
set(SUP_OUT ${CMAKE_BINARY_DIR} CACHE PATH "Where the core's products go" FORCE)
add_subdirectory(${SUP_ROOT}/SupCore supcore)
function(core_test name)
  sup_test(${name} ${ARGN})
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(${name} PRIVATE supcore)
endfunction()

core_test(tst_common tst_common.cpp)
core_test(tst_threads tst_threads.cpp)
core_test(tst_store tst_store.cpp)
core_test(tst_records tst_records.cpp)
core_test(tst_keystore tst_keystore.cpp)
core_test(tst_ingest tst_ingest.cpp)
core_test(tst_session tst_session.cpp)
core_test(tst_alerts tst_alerts.cpp)
core_test(tst_tiles tst_tiles.cpp)

# CoreHost through the C ABI: api.cpp compiled in, as SupCore.dll has it.
core_test(tst_corehost tst_corehost.cpp ${SUP_ROOT}/SupCore/api.cpp)

# The core's self-test, but its network checks (those run on the device).
core_test(tst_selftest tst_selftest.cpp)
core_test(tst_calls tst_calls.cpp)
core_test(tst_voicenote tst_voicenote.cpp)
target_link_libraries(tst_voicenote PRIVATE baileys::baileys-cpp)
core_test(tst_sticker tst_sticker.cpp)
target_link_libraries(tst_sticker PRIVATE webp stb)

# The app's queries of sup.db, on a database the core made.
core_test(tst_queries tst_queries.cpp)
target_link_libraries(tst_queries PRIVATE app_data)
core_test(tst_reader tst_reader.cpp)
target_link_libraries(tst_reader PRIVATE app_data)
