cmake_minimum_required(VERSION 3.20)

set(APPNAME echoc)
project(${APPNAME})

set(LIBNAME ${APPNAME}_lib)
set(CORENAME ${APPNAME}_core)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ASan and the GCC-style debug flags are a Unix host's. MSVC (and clang-cl) reject
# `-fsanitize=address` / `-O0 -g` as unknown options, and a Debug configure on
# Windows would otherwise fail before compiling a single file. clang++ with the
# GNU driver still takes them; it is `MSVC` that is the split, not `WIN32`.
if(NOT MSVC)
    set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g -fsanitize=address")
    set(CMAKE_LINKER_FLAGS_DEBUG "${CMAKE_LINKER_FLAGS_DEBUG} -fsanitize=address")
endif()
# MSVC otherwise reads this tree as the system ANSI code page, so a UTF-8 box-drawing literal in
# CommandLineHelp.cpp is three CP1252 characters rather than one glyph. clang defaults to UTF-8;
# this is the flag that makes cl.exe match. directory-wide so a target added later cannot forget it
if(MSVC)
    add_compile_options(/utf-8)
endif()
# set(CMAKE_BUILD_TYPE Debug)

set(VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/")

message(STATUS "Using compiler: ${CMAKE_CXX_COMPILER}")

# LLVM
find_package(LLVM REQUIRED CONFIG)

message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
if(LLVM_VERSION VERSION_LESS 20)
    message(FATAL_ERROR
        "LLVM >= 20 is required, found LLVM ${LLVM_VERSION}"
    )
endif()

message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")
add_definitions(${LLVM_DEFINITIONS})
include_directories(${LLVM_INCLUDE_DIRS})

# Official LLVM Windows packages record the DIA SDK from the machine that built
# them - VS Enterprise on the release builders. That path is a file-level Ninja
# input, so a Community/Professional install fails at build time with "missing
# and no known rule" rather than a link error. Rewrite it onto whichever 2022
# edition actually has diaguids.lib here.
if(WIN32)
    unset(ECO_DIA_GUIDS)
    foreach(ECO_VS_EDITION Enterprise Professional Community BuildTools)
        set(ECO_DIA_CANDIDATE "C:/Program Files/Microsoft Visual Studio/2022/${ECO_VS_EDITION}/DIA SDK/lib/amd64/diaguids.lib")
        if(EXISTS "${ECO_DIA_CANDIDATE}")
            set(ECO_DIA_GUIDS "${ECO_DIA_CANDIDATE}")
            break()
        endif()
    endforeach()

    if(ECO_DIA_GUIDS)
        foreach(ECO_LLVM_LIB IN LISTS LLVM_AVAILABLE_LIBS)
            if(NOT TARGET ${ECO_LLVM_LIB})
                continue()
            endif()

            get_target_property(ECO_LLVM_LIB_DEPS ${ECO_LLVM_LIB} INTERFACE_LINK_LIBRARIES)
            if(NOT ECO_LLVM_LIB_DEPS)
                continue()
            endif()

            set(ECO_LLVM_LIB_NEW_DEPS "")
            set(ECO_LLVM_LIB_REPLACED FALSE)
            foreach(ECO_DEP IN LISTS ECO_LLVM_LIB_DEPS)
                if(ECO_DEP MATCHES "DIA SDK/.*/diaguids\\.lib")
                    list(APPEND ECO_LLVM_LIB_NEW_DEPS "${ECO_DIA_GUIDS}")
                    set(ECO_LLVM_LIB_REPLACED TRUE)
                else()
                    list(APPEND ECO_LLVM_LIB_NEW_DEPS "${ECO_DEP}")
                endif()
            endforeach()

            if(ECO_LLVM_LIB_REPLACED)
                set_property(TARGET ${ECO_LLVM_LIB} PROPERTY INTERFACE_LINK_LIBRARIES "${ECO_LLVM_LIB_NEW_DEPS}")
            endif()
        endforeach()
    endif()
endif()

# DO NOT INCLUDE! THIS CAUSED AN ERROR THAT TOOK ME 3 FULL DAYS TO PIN DOWN
# I leave this here as a warning to future me and as a totem to ward off evil spirits
# honestly I do not even rember why I added this in the first place, it in combination 
# with some other stupid mistakes of mine caused a segfault / bad access in the libunwind on ARM64 Mac's 
# on Intel Mac's it worked fine which making this an absolute nightmare to debug
# link_directories(${LLVM_LIBRARY_DIRS}) 

# Echo 
file(GLOB_RECURSE SOURCES "src/*.cpp")
if(NOT MSVC)
    set_source_files_properties(${SOURCES} PROPERTIES COMPILE_FLAGS "-Wall -Wextra -pedantic -Wno-unused-parameter -Werror=unused-result")
endif()

# the library is what the tests link. `main.cpp` is the driver, and two `main`s in one
# image is lld picking the compiler's: Catch2 never runs and `--list-tests` is refused
# as an echoc flag. the executable still compiles the driver in
set(LIB_SOURCES ${SOURCES})
list(FILTER LIB_SOURCES EXCLUDE REGEX "[\\/]main\\.cpp$")
set(MAIN_SOURCES ${SOURCES})
list(FILTER MAIN_SOURCES INCLUDE REGEX "[\\/]main\\.cpp$")

add_library(${CORENAME} OBJECT ${LIB_SOURCES})
add_executable(${APPNAME} ${MAIN_SOURCES} $<TARGET_OBJECTS:${CORENAME}>)
add_library(${LIBNAME} STATIC $<TARGET_OBJECTS:${CORENAME}>)

if(WIN32)
    set(ECO_UTF8_MANIFEST "${CMAKE_SOURCE_DIR}/tools/windows/utf8.manifest")
    target_link_options(${APPNAME} PRIVATE "LINKER:/manifest:embed" "LINKER:/manifestinput:${ECO_UTF8_MANIFEST}")
endif()

# where the stdlib sources live. PRIVATE on each target that needs it rather than PUBLIC on the
# library, because a consumer of echoc_lib is not thereby a consumer of the source tree - so the three
# targets that do need it name it, and this variable is the one place the path is spelled
set(ECO_STDLIB_DEFINITION "STDLIB_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}/stdlib\"")

target_compile_definitions(${CORENAME} PRIVATE ${ECO_STDLIB_DEFINITION})
target_compile_definitions(${APPNAME} PRIVATE ${ECO_STDLIB_DEFINITION})
# Catch2 drives the fork path of eco_spawn.c directly. user programs compile that
# file without this, so they do not grow a test-only symbol
target_compile_definitions(${LIBNAME} PRIVATE ECO_SPAWN_TESTING)

# the clang that compiled this binary. `echoc build` / `echoc test` must not
# pick a GNU-ABI clang that happens to sit first on PATH (llvm-mingw cannot
# link the MSVC objects we emit)
set(ECO_HOST_CLANG "${CMAKE_C_COMPILER}")
if(ECO_HOST_CLANG MATCHES "clang\\+\\+")
    get_filename_component(ECO_HOST_CLANG_DIR "${ECO_HOST_CLANG}" DIRECTORY)
    if(WIN32)
        set(ECO_HOST_CLANG_CANDIDATE "${ECO_HOST_CLANG_DIR}/clang.exe")
    else()
        set(ECO_HOST_CLANG_CANDIDATE "${ECO_HOST_CLANG_DIR}/clang")
    endif()
    if(EXISTS "${ECO_HOST_CLANG_CANDIDATE}")
        set(ECO_HOST_CLANG "${ECO_HOST_CLANG_CANDIDATE}")
    endif()
endif()
file(TO_CMAKE_PATH "${ECO_HOST_CLANG}" ECO_HOST_CLANG_DEF)
target_compile_definitions(${CORENAME} PRIVATE "ECO_HOST_CLANG=\"${ECO_HOST_CLANG_DEF}\"")
target_compile_definitions(${APPNAME} PRIVATE "ECO_HOST_CLANG=\"${ECO_HOST_CLANG_DEF}\"")

# what a *released* binary is built with. the path above is the build machine's, so a binary someone
# downloaded can only find the standard library if it carries it - see the comment on
# ECO_USE_EMBEDDED_STDLIB in include/eco.h. Off by default: a local build wants the stdlib it can edit,
# and stdlib/build/stdlib_embedded.h is only as fresh as the last `--emit-stdlib-header`
option(ECO_EMBED_STDLIB "Embed the standard library into the echoc binary" OFF)

if(ECO_EMBED_STDLIB)
    target_compile_definitions(${CORENAME} PRIVATE ECO_USE_EMBEDDED_STDLIB=1)
    target_compile_definitions(${APPNAME} PRIVATE ECO_USE_EMBEDDED_STDLIB=1)
endif()

# the same idea one layer down: a released binary carries its libraries the way it carries the
# standard library. LLVM's export set names zstd::libzstd_shared, which on a build machine with
# Homebrew resolves to an absolute /opt/homebrew path - a path that means nothing on the machine that
# downloaded the binary, where dyld then refuses to start the process at all rather than degrading. So
# a release built the ordinary way is not a slower compiler there, it is no compiler.
#
# off by default for ECO_EMBED_STDLIB's reason: a local build wants what the machine already has, and
# the static archive is not installed everywhere the shared library is
option(ECO_STATIC_ZSTD "Link zstd statically, so the binary carries it rather than naming a path" OFF)

if(ECO_STATIC_ZSTD)
    # rewritten where the dependency is *stated* - in the interface of whichever LLVM library names it
    # - rather than by adding the archive to our own link line, which would leave the dylib on the line
    # as well and change nothing. LLVM ships its own Findzstd.cmake and LLVMConfig resolves
    # find_package(zstd) through it, so the dependency is always a target name and never a path, and
    # the same module defines the static target whenever a libzstd.a is installed
    set(ECO_ZSTD_IS_LINKED FALSE)

    foreach(ECO_LLVM_LIB IN LISTS LLVM_AVAILABLE_LIBS)
        if(NOT TARGET ${ECO_LLVM_LIB})
            continue()
        endif()

        get_target_property(ECO_LLVM_LIB_DEPS ${ECO_LLVM_LIB} INTERFACE_LINK_LIBRARIES)

        if(NOT ECO_LLVM_LIB_DEPS OR NOT "zstd::libzstd_shared" IN_LIST ECO_LLVM_LIB_DEPS)
            continue()
        endif()

        set(ECO_ZSTD_IS_LINKED TRUE)

        if(TARGET zstd::libzstd_static)
            list(TRANSFORM ECO_LLVM_LIB_DEPS REPLACE "^zstd::libzstd_shared$" "zstd::libzstd_static")
            set_property(TARGET ${ECO_LLVM_LIB} PROPERTY INTERFACE_LINK_LIBRARIES "${ECO_LLVM_LIB_DEPS}")
        endif()
    endforeach()

    # an LLVM built without zstd names it nowhere and owes us nothing, so only a dependency we found
    # and could not answer is a failure. It is a hard one: the alternative is a release that carries a
    # dependency on the build machine's filesystem, which is the bug this option exists for
    if(ECO_ZSTD_IS_LINKED AND NOT TARGET zstd::libzstd_static)
        message(FATAL_ERROR
            "ECO_STATIC_ZSTD is on, but LLVM links zstd dynamically and there is no static zstd to "
            "put in its place (zstd_STATIC_LIBRARY is unset). Install one - libzstd-dev on Debian, "
            "brew install zstd on macOS - or configure without ECO_STATIC_ZSTD and accept a binary "
            "that only starts on a machine which already has the shared library.")
    endif()
endif()

# echo-checker, the program that decides whether a law is proven: a checker proven sound in kernel/,
# built by lake into a binary of its own and placed beside echoc. the SAT solver its builder asks is
# linked into it. without it echoc compiles laws but proves none. off for a plain Debug configure;
# the test preset, CI and the release scripts turn it on
option(ECO_LAW_CHECKER "Build echo-checker from kernel/ beside echoc (needs elan)" OFF)

if(ECO_LAW_CHECKER)
    find_program(ECO_LAKE lake HINTS "$ENV{HOME}/.elan/bin")

    if(NOT ECO_LAKE)
        message(FATAL_ERROR
            "ECO_LAW_CHECKER needs lake (https://github.com/leanprover/elan). Install elan, or configure "
            "with -DECO_LAW_CHECKER=OFF to build an echoc that proves no law")
    endif()

    set(ECO_KERNEL_DIR "${CMAKE_SOURCE_DIR}/kernel")

    # the toolchain kernel/lean-toolchain pins, whose licenses ship with the checker
    execute_process(
        COMMAND "${ECO_LAKE}" env lean --print-prefix
        WORKING_DIRECTORY "${ECO_KERNEL_DIR}"
        OUTPUT_VARIABLE ECO_LEAN_PREFIX
        OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY)

    # lakefile.lean included
    file(GLOB_RECURSE ECO_KERNEL_SOURCES CONFIGURE_DEPENDS "${ECO_KERNEL_DIR}/*.lean" "${ECO_KERNEL_DIR}/native/*.c")
    list(FILTER ECO_KERNEL_SOURCES EXCLUDE REGEX "[\\/]\\.lake[\\/]")

    set(ECO_CHECKER_BIN "${CMAKE_BINARY_DIR}/echo-checker${CMAKE_EXECUTABLE_SUFFIX}")

    # what a release ships beside it: echo-checker carries Lean's runtime and CaDiCaL
    set(ECO_KERNEL_LICENSES "${CMAKE_BINARY_DIR}/licenses")

    add_custom_command(
        OUTPUT "${ECO_CHECKER_BIN}"
        COMMAND "${ECO_LAKE}" build echo-checker
        # no theorem of the kernel may rest on an axiom beyond the three standard ones, nor on sorry
        COMMAND "${CMAKE_COMMAND}" -DLAKE=${ECO_LAKE} -P "${ECO_KERNEL_DIR}/audit.cmake"
        # removed first: macOS kills a signed binary that was overwritten in place
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${ECO_CHECKER_BIN}"
        COMMAND "${CMAKE_COMMAND}" -E copy
            "${ECO_KERNEL_DIR}/.lake/build/bin/echo-checker${CMAKE_EXECUTABLE_SUFFIX}" "${ECO_CHECKER_BIN}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${ECO_KERNEL_LICENSES}"
        COMMAND "${CMAKE_COMMAND}" -E copy "${ECO_LEAN_PREFIX}/LICENSE" "${ECO_KERNEL_LICENSES}/lean.LICENSE"
        COMMAND "${CMAKE_COMMAND}" -E copy "${ECO_LEAN_PREFIX}/LICENSES" "${ECO_KERNEL_LICENSES}/lean-bundled.LICENSES"
        COMMAND "${CMAKE_COMMAND}" -E copy "${ECO_KERNEL_DIR}/licenses/cadical.LICENSE" "${ECO_KERNEL_LICENSES}/cadical.LICENSE"
        WORKING_DIRECTORY "${ECO_KERNEL_DIR}"
        DEPENDS ${ECO_KERNEL_SOURCES} "${ECO_KERNEL_DIR}/lean-toolchain" "${ECO_KERNEL_DIR}/licenses/cadical.LICENSE"
            "${ECO_KERNEL_DIR}/audit.cmake"
        COMMENT "Checking the law kernel's proofs and building echo-checker")
    add_custom_target(echo_checker ALL DEPENDS "${ECO_CHECKER_BIN}")
    add_dependencies(${APPNAME} echo_checker)
endif()

# the patch number and the version suffix are CI's to supply, because the patch is a fact about the
# release history rather than about this tree. Both are added only when non-empty, so a plain configure
# leaves include/eco.h's own values alone rather than overriding them with a blank
set(ECO_VERSION_PATCH "" CACHE STRING "Patch version to stamp into the binary. Empty: use include/eco.h's.")
set(ECO_VERSION_SUFFIX "" CACHE STRING "Appended to the version verbatim, e.g. '-dev+abc1234'. Empty for a release.")

set(ECO_VERSION_DEFINITIONS)
if(NOT ECO_VERSION_PATCH STREQUAL "")
    list(APPEND ECO_VERSION_DEFINITIONS ECO_VERSION_PATCH=${ECO_VERSION_PATCH})
endif()

if(NOT ECO_VERSION_SUFFIX STREQUAL "")
    list(APPEND ECO_VERSION_DEFINITIONS "ECO_VERSION_SUFFIX=\"${ECO_VERSION_SUFFIX}\"")
endif()

set_source_files_properties("${CMAKE_SOURCE_DIR}/src/Compiler/Version.cpp"
    PROPERTIES COMPILE_DEFINITIONS "${ECO_VERSION_DEFINITIONS}")

# create an install target
install(TARGETS ${APPNAME} DESTINATION bin)

message(STATUS "AVAIL COMPONENETS: ${LLVM_AVAILABLE_LIBS}")
message(STATUS "LLVM_TARGETS_TO_BUILD: ${LLVM_TARGETS_TO_BUILD}")
set(LLVM_COMPONENTS
    #AArch64
    # ARM
    Core
    ExecutionEngine
    IRReader
    BitWriter
    TransformUtils
    MCJIT
    Support
    Target
    Analysis
    Passes
    Object
    DebugInfoDWARF
)

# add the native architecture to the list of components
#
# Windows reports AMD64 where Unix says x86_64. compared case-insensitively so
# a generator that spells `AMD64` and one that spells `amd64` are the same row
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" ECO_PROCESSOR)
if (ECO_PROCESSOR MATCHES "x86_64|amd64")
    set(NATIVE_ARCH "X86")
elseif (ECO_PROCESSOR MATCHES "arm64|aarch64")
    # Darwin says arm64, Linux says aarch64. both are AArch64 to LLVM
    set(NATIVE_ARCH "AArch64")
elseif (ECO_PROCESSOR MATCHES "arm")
    set(NATIVE_ARCH "ARM")
elseif (ECO_PROCESSOR MATCHES "riscv64")
    set(NATIVE_ARCH "RISCV")
else()
    message(FATAL_ERROR "Unknown architecture: ${CMAKE_SYSTEM_PROCESSOR}")
endif()

message(STATUS "NATIVE_ARCH: ${NATIVE_ARCH}")
list(APPEND LLVM_COMPONENTS ${NATIVE_ARCH})

# Darwin `echoc build --target-os ios` names AArch64 (device) or X86 (Intel simulator)
# triples. native is one of those; the other must be linked or lookupTarget refuses a
# triple CodegenTarget can name
if(APPLE)
    if(NOT NATIVE_ARCH STREQUAL "AArch64")
        list(APPEND LLVM_COMPONENTS AArch64)
    endif()
    if(NOT NATIVE_ARCH STREQUAL "X86")
        list(APPEND LLVM_COMPONENTS X86)
    endif()
endif()

# `echoc build --target-os wasi` names wasm32-unknown-wasip1 on every host.
# the WebAssembly component has to be linked even when a host compile never
# initializes it — lookupTarget still has to resolve the triple
if(NOT "WebAssembly" IN_LIST LLVM_TARGETS_TO_BUILD)
    message(FATAL_ERROR
        "LLVM was built without WebAssembly; echoc build --target-os wasi needs it"
    )
endif()
list(APPEND LLVM_COMPONENTS WebAssembly)

# the lld inside echoc, so a linux cross build needs no ELF linker on the machine. static: echoc links
# LLVM statically, and a packaged liblldELF.dylib loads libLLVM.dylib. two LLVMs in one process abort
# on the first option both register. off for a plain Debug configure; the test preset, CI and the
# release scripts turn it on
option(ECO_LLD "Link a static lld into echoc for linux cross builds (tools/build_static_lld.sh)" OFF)
set(ECO_LLD_DIR "${CMAKE_SOURCE_DIR}/.deps/lld" CACHE PATH "the prefix tools/build_static_lld.sh wrote")
set(ECO_LLD_LIBS)

if(ECO_LLD)
    if(NOT EXISTS "${ECO_LLD_DIR}/lib/liblldELF.a" OR NOT EXISTS "${ECO_LLD_DIR}/lld-version")
        message(FATAL_ERROR
            "ECO_LLD needs a static lld in ${ECO_LLD_DIR}. Run\n"
            "  tools/build_static_lld.sh ${ECO_LLD_DIR} ${LLVM_DIR}\n"
            "or configure with -DECO_LLD=OFF to build an echoc that cannot cross-link for linux")
    endif()

    file(READ "${ECO_LLD_DIR}/lld-version" ECO_LLD_VERSION)
    string(STRIP "${ECO_LLD_VERSION}" ECO_LLD_VERSION)

    if(NOT ECO_LLD_VERSION STREQUAL LLVM_PACKAGE_VERSION)
        message(FATAL_ERROR
            "the lld in ${ECO_LLD_DIR} is ${ECO_LLD_VERSION} and LLVM is ${LLVM_PACKAGE_VERSION}; lld is built "
            "against LLVM's C++ API, so rebuild it with tools/build_static_lld.sh")
    endif()

    message(STATUS "lld ${ECO_LLD_VERSION}: ${ECO_LLD_DIR}")

    # what lldELF links, less ${LLVM_TARGETS_TO_BUILD}: tools/lld/patches drops the LTO target init
    list(APPEND LLVM_COMPONENTS BinaryFormat BitWriter Core DebugInfoDWARF Demangle LTO MC Object Option
        Passes Support TargetParser TransformUtils)
    set(ECO_LLD_LIBS "${ECO_LLD_DIR}/lib/liblldELF.a" "${ECO_LLD_DIR}/lib/liblldCommon.a")

    foreach(ECO_TARGET ${CORENAME} ${APPNAME} ${LIBNAME})
        target_compile_definitions(${ECO_TARGET} PRIVATE ECO_HAVE_LLD=1)
        target_include_directories(${ECO_TARGET} PRIVATE "${ECO_LLD_DIR}/include")
    endforeach()
endif()

llvm_map_components_to_libnames(LLVM_LIBS ${LLVM_COMPONENTS})
# archives before the LLVM libraries they reach
set(LLVM_LIBS ${ECO_LLD_LIBS} ${LLVM_LIBS})
# llvm_map_components_to_libnames(LLVM_LIBS support core irreader mcjit native)
# llvm_map_components_to_libnames(LLVM_LIBS ${LLVM_TARGETS_TO_BUILD} mcjit)
target_link_libraries(${APPNAME} ${LLVM_LIBS})

function(echo_embed_runtime)
    cmake_parse_arguments(EMBED "" "OUTPUT;GUARD;DELIM;DIR" "FILES" ${ARGN})
    set(EMBED_INPUTS)
    set(EMBED_BODY "#ifndef ${EMBED_GUARD}\n#define ${EMBED_GUARD}\n#pragma once\n")
    list(LENGTH EMBED_FILES EMBED_N)
    set(EMBED_I 0)
    while(EMBED_I LESS EMBED_N)
        list(GET EMBED_FILES ${EMBED_I} EMBED_SYM)
        math(EXPR EMBED_J "${EMBED_I} + 1")
        list(GET EMBED_FILES ${EMBED_J} EMBED_FILE)
        set(EMBED_PATH "${EMBED_DIR}/${EMBED_FILE}")
        list(APPEND EMBED_INPUTS "${EMBED_PATH}")
        file(READ "${EMBED_PATH}" EMBED_TEXT)
        string(APPEND EMBED_BODY
            "static constexpr const char ${EMBED_SYM}[] = R\"${EMBED_DELIM}(${EMBED_TEXT})${EMBED_DELIM}\";\n")
        math(EXPR EMBED_I "${EMBED_I} + 2")
    endwhile()
    string(APPEND EMBED_BODY "#endif\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${EMBED_INPUTS})
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
    file(WRITE "${EMBED_OUTPUT}" "${EMBED_BODY}")
endfunction()

set(ECO_PROFILE_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/runtime/profile")
set(ECO_PROFILE_EMBEDDED "${CMAKE_BINARY_DIR}/generated/profile_runtime_embedded.h")
echo_embed_runtime(
    OUTPUT "${ECO_PROFILE_EMBEDDED}"
    GUARD PROFILE_RUNTIME_EMBEDDED_H
    DELIM echo_profile
    DIR "${ECO_PROFILE_RUNTIME_DIR}"
    FILES
        k_profile_runtime_header eco_profile.h
        k_profile_runtime_internal eco_profile_internal.h
        k_profile_runtime_c eco_profile.c
        k_profile_runtime_intern eco_profile_intern.c
        k_profile_runtime_sample eco_profile_sample.c
        k_profile_runtime_alloc eco_profile_alloc.c
        k_profile_runtime_write eco_profile_write.c
)

set(ECO_ALLOC_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/runtime/alloc")
set(ECO_ALLOC_EMBEDDED "${CMAKE_BINARY_DIR}/generated/alloc_runtime_embedded.h")
echo_embed_runtime(
    OUTPUT "${ECO_ALLOC_EMBEDDED}"
    GUARD ALLOC_RUNTIME_EMBEDDED_H
    DELIM echo_alloc
    DIR "${ECO_ALLOC_RUNTIME_DIR}"
    FILES
        k_alloc_runtime_header eco_cache.h
        k_alloc_runtime_c eco_cache.c
)

set(ECO_COVERAGE_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/runtime/coverage")
set(ECO_COVERAGE_EMBEDDED "${CMAKE_BINARY_DIR}/generated/coverage_runtime_embedded.h")
echo_embed_runtime(
    OUTPUT "${ECO_COVERAGE_EMBEDDED}"
    GUARD COVERAGE_RUNTIME_EMBEDDED_H
    DELIM echo_coverage
    DIR "${ECO_COVERAGE_RUNTIME_DIR}"
    FILES
        k_coverage_runtime_header eco_coverage.h
        k_coverage_runtime_c eco_coverage.c
)

set(ECO_SPAWN_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/runtime/process")
set(ECO_SPAWN_EMBEDDED "${CMAKE_BINARY_DIR}/generated/spawn_runtime_embedded.h")
echo_embed_runtime(
    OUTPUT "${ECO_SPAWN_EMBEDDED}"
    GUARD SPAWN_RUNTIME_EMBEDDED_H
    DELIM echo_spawn
    DIR "${ECO_SPAWN_RUNTIME_DIR}"
    FILES
        k_spawn_runtime_header eco_spawn.h
        k_spawn_runtime_c eco_spawn.c
)

include_directories(${CMAKE_SOURCE_DIR}/include)
include_directories(${CMAKE_SOURCE_DIR}/stdlib/build)
target_include_directories(${LIBNAME} PUBLIC ${CMAKE_SOURCE_DIR}/include)
foreach(ECO_TARGET ${CORENAME} ${APPNAME} ${LIBNAME})
    target_include_directories(${ECO_TARGET} PRIVATE ${CMAKE_SOURCE_DIR}/runtime/profile)
    target_include_directories(${ECO_TARGET} PRIVATE ${CMAKE_SOURCE_DIR}/runtime/alloc)
    target_include_directories(${ECO_TARGET} PRIVATE ${CMAKE_SOURCE_DIR}/runtime/process)
    target_include_directories(${ECO_TARGET} PRIVATE ${CMAKE_SOURCE_DIR}/runtime/coverage)
    target_include_directories(${ECO_TARGET} PRIVATE ${CMAKE_BINARY_DIR}/generated)
endforeach()
target_sources(${CORENAME} PRIVATE "${ECO_ALLOC_RUNTIME_DIR}/eco_cache.c")
target_sources(${LIBNAME} PRIVATE "${ECO_SPAWN_RUNTIME_DIR}/eco_spawn.c")
target_sources(${APPNAME} PRIVATE "${ECO_SPAWN_RUNTIME_DIR}/eco_spawn.c")

# vendor
add_subdirectory(vendor)

# Unit tests
Include(FetchContent)

FetchContent_Declare(
  Catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG        v3.6.0
)

FetchContent_MakeAvailable(Catch2)

file(GLOB TEST_SOURCES "tests/*.cpp")

add_executable(tests ${TEST_SOURCES})
if(WIN32)
    target_link_options(tests PRIVATE "LINKER:/manifest:embed" "LINKER:/manifestinput:${ECO_UTF8_MANIFEST}")
endif()
# Catch2, not Catch2WithMain: tests/test_main.cpp owns main so it can add `--dev`
target_link_libraries(tests PRIVATE Catch2::Catch2)
target_link_libraries(tests PRIVATE ${LIBNAME})
target_include_directories(tests PRIVATE ${CMAKE_SOURCE_DIR}/runtime/profile)
target_include_directories(tests PRIVATE ${CMAKE_SOURCE_DIR}/runtime/alloc)
target_include_directories(tests PRIVATE ${CMAKE_SOURCE_DIR}/runtime/process)
target_include_directories(tests PRIVATE ${CMAKE_BINARY_DIR}/generated)

# the same LLVM components the compiler links, because the tests link the whole compiler library and any
# archive member they pull in may reach LLVM. This was latent until Compiler::TargetFacts - it reads the
# host triple, and ModuleParser's constructor resolves the host's facts, so every test that builds a parser
# now extracts that member. Deliberately `${LLVM_LIBS}` rather than the one component that happens to be
# missing today: a test binary linking a subset of what the library needs is a link error waiting for the
# next member to become reachable
#
# note this is target_link_libraries and *not* link_directories - see the loud comment at the top of this
# file for why the latter must never be added
target_link_libraries(tests PRIVATE ${LLVM_LIBS})

# the laws corpus and the differential run echo-checker beside the tests binary
if(ECO_LAW_CHECKER)
    add_dependencies(tests echo_checker)
endif()

# the e2e corpus spawns its ~1000 echoc subprocesses from a worker pool - the assertions that judge
# them stay on the main thread, but the spawns do not. ECO_E2E_JOBS overrides the width; --dev on the
# tests binary skips dump sections and mode:build (CI must not pass it)
find_package(Threads REQUIRED)
target_link_libraries(tests PRIVATE Threads::Threads)

# e2e (tests_eco): always run against a freshly built compiler and tell the runner
# where the binary and the corpus live
add_dependencies(tests ${APPNAME})
#
# ECHO_TESTS_* are compile-time defaults. `ECHOC_BINARY` / `ECO_E2E_TESTS_DIR` / `ECO_E2E_TMP_DIR`
# in the environment win, so a tests binary moved off this machine (CI artifacts) still finds
# the compiler, the corpus, and scratch. names differ from the env keys on purpose: a `#define
# ECHOC_BINARY "..."` would turn getenv("ECHOC_BINARY") into getenv("/that/path")
#
# scratch is one directory per case under it, holding that case's binary, the objects emitted
# beside it and its module cache. the default is inside the build tree and absolute, because the
# tests binary's working directory is not fixed (ctest and CI run it from `build/`, a developer
# runs `./build/tests` from the repo root)
#
# the stdlib definition is PRIVATE on the other two targets, so linking the library does not carry it
# here. The tests need it to assert that nothing is written into the compiler's own source tree
target_compile_definitions(tests PRIVATE
    "ECHO_TESTS_ECHOC_BINARY=\"$<TARGET_FILE:${APPNAME}>\""
    "ECHO_TESTS_E2E_DIR=\"${CMAKE_SOURCE_DIR}/tests_eco\""
    "ECHO_TESTS_TMP_DIR=\"${CMAKE_BINARY_DIR}/e2e_tmp\""
    ${ECO_STDLIB_DEFINITION}
    ECO_SPAWN_TESTING)

# ctest integration
enable_testing()
list(APPEND CMAKE_MODULE_PATH ${Catch2_SOURCE_DIR}/extras)
include(Catch)
# put the LLVM we built against first on PATH for each ctest invocation. Catch2
# passes TEST_CASE names as argv, so a name starting with `-` is a Catch2 flag
# (`-o` writes a reporter file and then runs the *entire* suite, `--help` prints
# usage). those cases are named with backticks instead, e.g. `` `-o` overrides ``
get_filename_component(ECO_LLVM_BIN "${ECO_HOST_CLANG}" DIRECTORY)
catch_discover_tests(tests DL_PATHS "${ECO_LLVM_BIN}")
