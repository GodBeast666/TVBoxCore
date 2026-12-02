cmake_minimum_required(VERSION 3.15)
project(TVBoxCore VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(MSVC)
    add_compile_options(/utf-8)
endif()

option(TVBOX_BUILD_TESTS "Build C API regression probes" ON)
option(TVBOX_ENABLE_JSAPI "Build optional JS helper functions with Gumbo" OFF)
option(TVBOX_ENABLE_PYTHON "Build optional Python bridge" OFF)
set(TVBOX_TEST_JAR "" CACHE FILEPATH "DEX JAR containing the ContractSpider and LegacySearchSpider fixtures")
set(TVBOX_TEST_HOST_JAR "" CACHE FILEPATH "DEX JAR containing the HostExtensionSpider fixture")

set(TVBOX_HTTP_BACKEND "" CACHE STRING "HTTP backend (winhttp or curl)")
set_property(CACHE TVBOX_HTTP_BACKEND PROPERTY STRINGS winhttp curl)
if(TVBOX_HTTP_BACKEND STREQUAL "")
    if(WIN32)
        set(TVBOX_HTTP_BACKEND winhttp)
    else()
        set(TVBOX_HTTP_BACKEND curl)
    endif()
endif()

if(TVBOX_HTTP_BACKEND STREQUAL "winhttp" AND WIN32)
    list(APPEND tvbox_dependencies winhttp shlwapi)
elseif(TVBOX_HTTP_BACKEND STREQUAL "curl")
    find_package(CURL REQUIRED)
    list(APPEND tvbox_dependencies CURL::libcurl)
else()
    message(FATAL_ERROR "Unsupported HTTP backend: ${TVBOX_HTTP_BACKEND}")
endif()
if(WIN32)
    list(APPEND tvbox_dependencies ws2_32 crypt32 bcrypt shell32)
endif()

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
set(ZLIB_BUILD_TESTING OFF CACHE INTERNAL "Disable bundled zlib tests")
set(ZLIB_BUILD_SHARED OFF CACHE INTERNAL "Build zlib into TVBoxCore")
set(ZLIB_BUILD_STATIC ON CACHE INTERNAL "Build the zlib static library")
set(ZLIB_INSTALL OFF CACHE INTERNAL "Install TVBoxCore only")
FetchContent_Declare(zlib
    URL https://zlib.net/fossils/zlib-1.3.2.tar.gz
        https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz
    URL_HASH SHA256=bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16
)
FetchContent_MakeAvailable(zlib)
list(APPEND tvbox_dependencies ZLIB::ZLIBSTATIC)

# LibTomMath 1.3.0 (Unlicense), linked statically for java.math.BigInteger.
FetchContent_Declare(libtommath
    URL https://codeload.github.com/libtom/libtommath/tar.gz/refs/tags/v1.3.0
    URL_HASH SHA256=6d099e93ff00fa9b18346f4bcd97dcc48c3e91286f7e16c4ac5515a7171c3149
    SOURCE_SUBDIR tvbox-static-only
)
FetchContent_MakeAvailable(libtommath)
function(tvbox_add_libtommath)
    include("${libtommath_SOURCE_DIR}/sources.cmake")
    list(TRANSFORM SOURCES PREPEND "${libtommath_SOURCE_DIR}/")
    add_library(tvbox_tommath STATIC ${SOURCES})
    target_include_directories(tvbox_tommath PUBLIC "${libtommath_SOURCE_DIR}")
endfunction()
tvbox_add_libtommath()
list(APPEND tvbox_dependencies tvbox_tommath)

# Lexbor 2.6.0 provides the native HTML5 tree builder and CSS selector engine.
set(LEXBOR_BUILD_SHARED OFF CACHE BOOL "Build Lexbor shared library" FORCE)
set(LEXBOR_BUILD_STATIC ON CACHE BOOL "Build Lexbor static library" FORCE)
set(LEXBOR_BUILD_TESTS OFF CACHE BOOL "Build Lexbor tests" FORCE)
set(LEXBOR_BUILD_EXAMPLES OFF CACHE BOOL "Build Lexbor examples" FORCE)
set(LEXBOR_BUILD_UTILS OFF CACHE BOOL "Build Lexbor utilities" FORCE)
FetchContent_Declare(lexbor
    URL https://codeload.github.com/lexbor/lexbor/tar.gz/refs/tags/v2.6.0
    URL_HASH SHA256=E9BB1AA8027AB92F11D5E8E6E7DC9B7BD632248C11A288EEC95ADE97BB7951A3
)
FetchContent_MakeAvailable(lexbor)
list(APPEND tvbox_dependencies lexbor_static)
if(TVBOX_ENABLE_PYTHON)
    find_package(Python3 REQUIRED COMPONENTS Development)
    list(APPEND tvbox_dependencies Python3::Python)
endif()
if(TVBOX_ENABLE_JSAPI)
    find_path(TVBOX_GUMBO_INCLUDE_DIR NAMES gumbo.h)
    find_library(TVBOX_GUMBO_LIBRARY NAMES gumbo)
    if(NOT TVBOX_GUMBO_INCLUDE_DIR OR NOT TVBOX_GUMBO_LIBRARY)
        message(FATAL_ERROR "TVBOX_ENABLE_JSAPI requires a Gumbo header and library")
    endif()
    list(APPEND tvbox_dependencies "${TVBOX_GUMBO_LIBRARY}")
endif()

set(tvbox_components core dex interpreter html runtime spider python http json utils platform)
if(TVBOX_ENABLE_JSAPI)
    list(APPEND tvbox_components jsapi)
endif()
foreach(component IN LISTS tvbox_components)
    add_subdirectory(src/${component})
    list(APPEND tvbox_objects $<TARGET_OBJECTS:${component}_obj>)
endforeach()

if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # Also applies to the standalone native probes added below.
    add_link_options(-static)
endif()

add_library(TVBoxCore SHARED src/core/tvbox_api.cpp ${tvbox_objects})
target_compile_definitions(TVBoxCore PRIVATE TVBOX_EXPORTS)
set_target_properties(TVBoxCore PROPERTIES DEBUG_POSTFIX d)
if(WIN32)
    set_target_properties(TVBoxCore PROPERTIES PREFIX "")

endif()

add_library(TVBoxCoreStatic STATIC src/core/tvbox_api.cpp ${tvbox_objects})
target_compile_definitions(TVBoxCoreStatic PUBLIC TVBOX_STATIC)
if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT tvbox_has_ipo LANGUAGES CXX)
    if(tvbox_has_ipo)
        set_property(TARGET interpreter_obj runtime_obj TVBoxCore TVBoxCoreStatic
            PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    endif()
endif()
target_include_directories(TVBoxCoreStatic PUBLIC "${PROJECT_SOURCE_DIR}/src")

foreach(target IN ITEMS TVBoxCore TVBoxCoreStatic)
    target_include_directories(${target}
        PUBLIC "${PROJECT_SOURCE_DIR}/include"
        PRIVATE "${PROJECT_SOURCE_DIR}/src"
    )
    target_link_libraries(${target} PRIVATE ${tvbox_dependencies})
endforeach()

install(TARGETS TVBoxCore RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
install(FILES include/tvbox_core.h DESTINATION include)
if(MSVC)
    install(FILES "$<TARGET_PDB_FILE:TVBoxCore>" DESTINATION bin CONFIGURATIONS Debug OPTIONAL)
elseif(WIN32)
    install(FILES "$<TARGET_FILE_DIR:TVBoxCore>/TVBoxCored.pdb"
            DESTINATION bin CONFIGURATIONS Debug OPTIONAL)
endif()

if(TVBOX_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
