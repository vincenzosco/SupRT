# deps/ - SupCore's third-party (spec §10): git submodules, nothing fetched at
# build time but the CA bundle. Built with the tree's own toolchain;
# baileys-cpp's find_package(ZLIB) / find_package(Protobuf) find the results
# through the variables preseeded here, before anything is built (the same
# arrangement as Sup's deps/ for the N9 and EchoHelper's for the phone).
include(ExternalProject)
# Every sub-build gets the same toolchain and ninja: from MSBuild, ninja need
# not be on PATH, and cmd hands paths over with backslashes.
file(TO_CMAKE_PATH "${CMAKE_TOOLCHAIN_FILE}" SUP_TOOLCHAIN)
set(SUP_MAKE_PROGRAM "C:/msys64/ucrt64/bin/ninja.exe")
# The target's libraries build Release always; in the core's Release (LTO, own
# sections: SupCore/CMakeLists.txt) with its flags too, so they join the
# link-time optimisation and the dead-code drop. The _RELEASE flags, not
# CMAKE_C_FLAGS: those would drop the toolchain's _INIT defines. CMP0069 NEW:
# protobuf's old cmake_minimum_required would ignore the IPO request.
set(SUP_EXT_FLAGS)
if(CMAKE_INTERPROCEDURAL_OPTIMIZATION)
  set(SUP_EXT_FLAGS -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON -DCMAKE_POLICY_DEFAULT_CMP0069=NEW
                    "-DCMAKE_C_FLAGS_RELEASE=${SUP_RELEASE_FLAGS}" "-DCMAKE_CXX_FLAGS_RELEASE=${SUP_RELEASE_FLAGS}")
endif()

# ---- zlib 1.3.1, static
set(ZLIB_INSTALL ${CMAKE_BINARY_DIR}/zlib-install)
set(ZLIB_A ${ZLIB_INSTALL}/lib/libzlibstatic.a)
ExternalProject_Add(zlib_build
  SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/zlib
  CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=${SUP_TOOLCHAIN} -DCMAKE_MAKE_PROGRAM=${SUP_MAKE_PROGRAM} -DCMAKE_BUILD_TYPE=Release
             -DCMAKE_INSTALL_PREFIX=${ZLIB_INSTALL} -DZLIB_BUILD_EXAMPLES=OFF ${SUP_EXT_FLAGS}
  BUILD_BYPRODUCTS ${ZLIB_A})
file(MAKE_DIRECTORY ${ZLIB_INSTALL}/include)
set(ZLIB_INCLUDE_DIR ${ZLIB_INSTALL}/include CACHE PATH "" FORCE)
set(ZLIB_LIBRARY ${ZLIB_A} CACHE FILEPATH "" FORCE)
add_library(ZLIB::ZLIB STATIC IMPORTED GLOBAL)
set_target_properties(ZLIB::ZLIB PROPERTIES IMPORTED_LOCATION ${ZLIB_A}
  INTERFACE_INCLUDE_DIRECTORIES ${ZLIB_INCLUDE_DIR})
add_dependencies(ZLIB::ZLIB zlib_build)

# ---- protobuf 21.12 (the last without abseil). Generated code must match the
# runtime exactly, so protoc comes from the same tree: built for the host by
# the x86_64 toolchain whatever this tree targets, the library by this one.
set(PROTOC_HOST ${CMAKE_BINARY_DIR}/protoc-host/bin/protoc.exe)
ExternalProject_Add(protoc_host
  SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/protobuf
  CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=${SUP_ROOT}/build/toolchain/llvm-mingw-x86_64.cmake
             -DCMAKE_MAKE_PROGRAM=${SUP_MAKE_PROGRAM} -DCMAKE_BUILD_TYPE=Release
             -DCMAKE_INSTALL_PREFIX=${CMAKE_BINARY_DIR}/protoc-host
             -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_WITH_ZLIB=OFF -Dprotobuf_BUILD_SHARED_LIBS=OFF
             -Dprotobuf_MSVC_STATIC_RUNTIME=OFF
  BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --target protoc
  INSTALL_COMMAND ${CMAKE_COMMAND} -E copy <BINARY_DIR>/protoc.exe ${PROTOC_HOST}
  BUILD_BYPRODUCTS ${PROTOC_HOST})
set(PROTOBUF_INSTALL ${CMAKE_BINARY_DIR}/protobuf-install)
set(PROTOBUF_A ${PROTOBUF_INSTALL}/lib/libprotobuf.a)
ExternalProject_Add(protobuf_build
  SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/protobuf
  CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=${SUP_TOOLCHAIN} -DCMAKE_MAKE_PROGRAM=${SUP_MAKE_PROGRAM} -DCMAKE_BUILD_TYPE=Release
             -DCMAKE_INSTALL_PREFIX=${PROTOBUF_INSTALL} -DCMAKE_INSTALL_LIBDIR=lib ${SUP_EXT_FLAGS}
             -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_BUILD_PROTOC_BINARIES=OFF
             -Dprotobuf_BUILD_LIBPROTOC=OFF -Dprotobuf_WITH_ZLIB=OFF -Dprotobuf_BUILD_SHARED_LIBS=OFF
  BUILD_BYPRODUCTS ${PROTOBUF_A})
# Headers from the source tree: FindProtobuf reads the version out of them at
# configure time, before anything is installed.
set(Protobuf_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/protobuf/src CACHE PATH "" FORCE)
set(Protobuf_LIBRARY ${PROTOBUF_A} CACHE FILEPATH "" FORCE)
set(Protobuf_LIBRARY_RELEASE ${PROTOBUF_A} CACHE FILEPATH "" FORCE)
set(Protobuf_PROTOC_EXECUTABLE ${PROTOC_HOST} CACHE FILEPATH "" FORCE)
add_executable(protobuf::protoc IMPORTED GLOBAL)
set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION ${PROTOC_HOST})
add_dependencies(protobuf::protoc protoc_host)
add_library(protobuf::libprotobuf STATIC IMPORTED GLOBAL)
set_target_properties(protobuf::libprotobuf PROPERTIES IMPORTED_LOCATION ${PROTOBUF_A}
  INTERFACE_INCLUDE_DIRECTORIES ${Protobuf_INCLUDE_DIR})
add_dependencies(protobuf::libprotobuf protobuf_build)

# ---- Mozilla's CA bundle (curl.se), sha256-checked, as Sup fetches it: mbedTLS
# cannot read the OS trust store. The app packages it as Assets\cacert.pem.
set(SUP_CACERT_PEM ${CMAKE_BINARY_DIR}/cacert.pem CACHE INTERNAL "")
if(NOT EXISTS ${SUP_CACERT_PEM})
  file(DOWNLOAD https://curl.se/ca/cacert.pem.sha256 ${CMAKE_BINARY_DIR}/cacert.pem.sha256 TLS_VERIFY ON STATUS _st)
  list(GET _st 0 _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "cannot download cacert.pem.sha256: ${_st}")
  endif()
  file(READ ${CMAKE_BINARY_DIR}/cacert.pem.sha256 _txt)
  string(REGEX MATCH "[0-9a-fA-F]+" _sha "${_txt}")
  file(DOWNLOAD https://curl.se/ca/cacert.pem ${SUP_CACERT_PEM} TLS_VERIFY ON EXPECTED_HASH SHA256=${_sha})
endif()

# ---- MLow's table generator for the build machine (mlow-host/): baileys-cpp
# runs it while building, and a phone tree cannot run its own. Built like
# protoc_host; the host tests' tree (x86_64) builds and runs baileys' own.
if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
  set(SUP_MAKE_PROGRAM "C:/msys64/ucrt64/bin/ninja.exe")
endif()

# ---- baileys-cpp (voip): the WhatsApp Web protocol, with its own
# third_party (mbedTLS, yyjson, monocypher, stb, opus, qrcodegen). Socket
# backend win32 (Winsock + mbedTLS) - its default on Windows.
set(BAILEYS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BAILEYS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BAILEYS_INSTALL OFF CACHE BOOL "" FORCE)
set(BAILEYS_WARNINGS OFF CACHE BOOL "" FORCE)
set(BAILEYS_WITH_OPUS ON CACHE BOOL "" FORCE)
add_subdirectory(baileys-cpp)
add_dependencies(wa_proto protobuf_build)
add_dependencies(baileys-cpp zlib_build protobuf_build)
