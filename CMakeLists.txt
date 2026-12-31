cmake_minimum_required(VERSION 3.24)
project(opus_cpp LANGUAGES C CXX)

include(FetchContent)
include(GNUInstallDirs)
FetchContent_Declare(opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG        v1.6.1 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # only downloads; added below, where EXCLUDE_FROM_ALL can be given
)
FetchContent_MakeAvailable(opus)

# The static library with the float API and hardening (its default). No programs or tests, no custom modes, and no DRED
# or OSCE: they need neural network data that is not in git.
# A function, so that these variables of the project around us neither reach Opus nor change.
function(add_opus)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)
    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Release) # else Opus sets it in the cache, for the whole project
    endif()
    foreach(off BUILD_SHARED_LIBRARY BUILD_TESTING BUILD_PROGRAMS CUSTOM_MODES DRED OSCE FIXED_POINT
                INSTALL_PKG_CONFIG_MODULE INSTALL_CMAKE_CONFIG_MODULE)
        set(OPUS_${off} OFF CACHE BOOL "" FORCE)
    endforeach()
    foreach(on ENABLE_FLOAT_API HARDENING)
        set(OPUS_${on} ON CACHE BOOL "" FORCE)
    endforeach()
    if(MINGW AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
        # GCC bug 54412: on Windows it does not align the stack for AVX, and the encoder crashes (seen in Debug).
        set(OPUS_X86_MAY_HAVE_AVX2 OFF CACHE BOOL "" FORCE)
    endif()
    # EXCLUDE_FROM_ALL also drops Opus's own install rules (it has no option for all of them): ours below put it where
    # it cannot overwrite a system Opus.
    add_subdirectory(${opus_SOURCE_DIR} ${opus_BINARY_DIR} EXCLUDE_FROM_ALL)
endfunction()
add_opus()
set_target_properties(opus PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
    "$<BUILD_INTERFACE:${opus_SOURCE_DIR}/include>;$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/opus_cpp>")

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(tl_expected span_lite)

add_library(opus_cpp INTERFACE)
add_library(opus_cpp::opus_cpp ALIAS opus_cpp) # same name as after find_package
target_include_directories(opus_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # opus_cpp/ first: our opus.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/opus_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(opus_cpp INTERFACE opus)
target_compile_features(opus_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(opus_cpp CONFIG) + opus_cpp::opus_cpp.
install(FILES include/opus.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# Opus's headers and library and the stand-ins in subdirectories, so they never overwrite another package's copy of
# the same files (a system Opus installs opus/opus.h and libopus.a too).
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/opus_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/opus_cpp/nonstd)
install(TARGETS opus_cpp opus EXPORT opus_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/opus_cpp
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/opus_cpp)
install(EXPORT opus_cpp-targets NAMESPACE opus_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/opus_cpp)
install(FILES cmake/opus_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/opus_cpp)

enable_testing()
add_executable(opus_test test/opus_test.cpp)
target_link_libraries(opus_test PRIVATE opus_cpp)
add_test(NAME opus_test COMMAND opus_test)
