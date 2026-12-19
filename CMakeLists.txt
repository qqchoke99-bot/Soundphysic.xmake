cmake_minimum_required(VERSION 3.20)
project(SPZREFX LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(SPZR_VERSION "0.2.0.0" CACHE STRING "SPZR EFX version suffix")
set(SPZR_OUTPUT_NAME "SPZR-EFX-${SPZR_VERSION}-beta")

option(SPZR_BUILD_ANDROID_MOD "Build the Android mod library" ON)
option(SPZR_BUILD_TESTS "Build the host test suite" OFF)
option(SPZR_NEWER_SUPPORT
       "Build separate SPZR Newer Support (Minecraft Bedrock 1.26.60+) edition without altering OG 1.26.52"
       OFF)
option(SPZR_TARGET_2670 "Build the separate experimental Bedrock 26.70 Android edition" OFF)
if(SPZR_TARGET_2670 AND NOT SPZR_NEWER_SUPPORT)
    message(FATAL_ERROR "SPZR_TARGET_2670 requires SPZR_NEWER_SUPPORT=ON")
endif()

# ---------------------------------------------------------------------------
# Preloader link stub (soname only, never shipped)
# ---------------------------------------------------------------------------
add_library(preloader-link-stub SHARED tools/preloader_stub/preloader_link_stub.cpp)
# OUTPUT_NAME drives CMake's generated -Wl,-soname, so the soname is what the
# launcher looks for. Appending an explicit -soname here would be overwritten by
# CMake's later flag, which is how an earlier build ended up NEEDED-ing
# "libpreloader_stub.so" and failing to load.
set_target_properties(preloader-link-stub PROPERTIES OUTPUT_NAME preloader)

# ---------------------------------------------------------------------------
# OpenAL Soft (vendored, static)
# ---------------------------------------------------------------------------
set(ALSOFT_LIBTYPE STATIC CACHE STRING "" FORCE)
set(LIBTYPE STATIC CACHE STRING "" FORCE)
set(ALSOFT_ENABLE_MODULES OFF CACHE BOOL "" FORCE)
set(ALSOFT_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ALSOFT_UTILS OFF CACHE BOOL "" FORCE)
set(ALSOFT_TESTS OFF CACHE BOOL "" FORCE)
set(ALSOFT_INSTALL OFF CACHE BOOL "" FORCE)
set(ALSOFT_BACKEND_OBOE OFF CACHE BOOL "" FORCE)
set(ALSOFT_BACKEND_OPENSL OFF CACHE BOOL "" FORCE)

# Never let the vendored tree opt into `import std;`. fmt.cc guards it behind
# FMT_IMPORT_STD and OpenAL behind ALSOFT_ENABLE_MODULES; belt-and-braces here so
# a future vendor bump cannot silently enable it.
set(FMT_IMPORT_STD OFF CACHE BOOL "" FORCE)

# Belt-and-braces against CMake synthesizing a target that compiles the *host*
# libstdc++ `std` module during a cross-compile. When CXX_MODULE_STD is enabled
# CMake builds an internal `@cmake_cxx_std@` target from the build machine's own
# headers (e.g. /usr/include/c++/15/bits/std.compat.cc); under the NDK that scans
# host glibc headers, and on a runner whose glibc is older than its GCC it dies on
# `fatal error: 'stdbit.h' file not found`. Nothing we build imports std, so keep
# it off for every target.
set(CMAKE_CXX_MODULE_STD OFF CACHE BOOL "" FORCE)
add_subdirectory(vendor/openal-soft-full EXCLUDE_FROM_ALL)

# Some vendored targets (notably fmt's module function) turn scanning off with
# `set_target_properties(<t> PROPERTIES CXX_SCAN_FOR_MODULES OFF)`. CMake honours
# the target property but still scans file sets explicitly declared as
# CXX_MODULES, so make the intent explicit across the whole vendored tree.
function(spzr_disable_module_scanning _dir)
  get_property(_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_t IN LISTS _targets)
    set_target_properties(${_t}
      PROPERTIES CXX_SCAN_FOR_MODULES OFF CXX_MODULE_STD OFF)
  endforeach()
  get_property(_subdirs DIRECTORY "${_dir}" PROPERTY SUBDIRECTORIES)
  foreach(_d IN LISTS _subdirs)
    spzr_disable_module_scanning("${_d}")
  endforeach()
endfunction()
spzr_disable_module_scanning("${CMAKE_CURRENT_SOURCE_DIR}/vendor/openal-soft-full")

# ---------------------------------------------------------------------------
# Mod sources
# ---------------------------------------------------------------------------
set(SPZR_SOURCES
    src/audio/FmodMasterEfxBridge.cpp
    src/audio/FmodSourceOcclusion.cpp
    src/audio/FmodSourceTap.cpp
    src/audio/OpenAlSoftEfx.cpp
    src/audio/PushSourceRenderer.cpp
    src/audio/FmodChannelTap.cpp
    src/bedrock/BedrockBlockWorld.cpp
    src/bedrock/BedrockRuntime.cpp
    src/bedrock/FeatureModules.cpp
    src/bedrock/FeatureState.cpp
    src/bedrock/InlineHook.cpp
    src/bedrock/ModMain.cpp
    src/bedrock/SignatureResolver.cpp
    src/diag/DiagLog.cpp
    src/diag/DiagState.cpp
    src/launcher/LauncherMenu.cpp
    src/spr/AcousticEvaluator.cpp
)

if(SPZR_BUILD_ANDROID_MOD)
    add_library(SPZR SHARED ${SPZR_SOURCES})
    target_include_directories(SPZR PRIVATE src include
        vendor/openal-soft-full/include
        vendor/openal-soft-full/fmt-11.2.0/include)
    target_compile_definitions(SPZR PRIVATE AL_LIBTYPE_STATIC AL_ALEXT_PROTOTYPES)
    # The preloader headers are vendored at third_party/preloader/include so the tree
    # is self-contained. They used to be pulled from a sibling reference checkout,
    # which meant a source archive of this project could not be built outside this
    # workspace: the include path resolved to nothing and the build died on
    # 'pl/Logger.hpp' file not found. A source zip has to build on its own.
    target_include_directories(SPZR PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/preloader/include)
    target_compile_options(SPZR PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(SPZR PRIVATE
        -Wl,--no-undefined
        -Wl,--gc-sections
        -Wl,-z,max-page-size=16384
        -Wl,--exclude-libs,ALL)
    target_link_libraries(SPZR PRIVATE
        -Wl,--no-as-needed preloader-link-stub -Wl,--as-needed
        OpenAL
        dl
        log
        m
        android)
    # fmt is linked whole-archive by its target name: OpenAL Soft's static library
    # only pulls the formatting templates it instantiates, and the preloader
    # resolves the rest at run time. Referencing the target (not -lfmt) keeps the
    # link path correct for the vendored copy.
    if(TARGET alsoft::fmt)
        target_link_libraries(SPZR PRIVATE $<LINK_LIBRARY:WHOLE_ARCHIVE,alsoft::fmt>)
    endif()
    if(SPZR_NEWER_SUPPORT)
        if(SPZR_TARGET_2670)
            set(SPZR_LIB_OUTPUT_NAME SPZR)
            target_compile_definitions(SPZR PRIVATE SPZR_TARGET_2670=1)
        else()
            set(SPZR_LIB_OUTPUT_NAME SPZR_NewerSupport)
        endif()
        target_compile_definitions(SPZR PRIVATE SPZR_NEWER_SUPPORT=1)
        target_include_directories(SPZR PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/newer-support)
    else()
        set(SPZR_LIB_OUTPUT_NAME SPZR)
    endif()
    set_target_properties(SPZR PROPERTIES
        OUTPUT_NAME ${SPZR_LIB_OUTPUT_NAME}
        C_VISIBILITY_PRESET hidden
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "")
    # The NDK Release build keeps -g; the mod is shipped stripped.
    target_link_options(SPZR PRIVATE -Wl,-s)
endif()

if(SPZR_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
