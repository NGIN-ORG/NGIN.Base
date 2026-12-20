cmake_minimum_required(VERSION 3.24)
project(NGINBaseTests LANGUAGES CXX)

# Determine the top-level source/binary directories even when this subproject
# is included from an aggregate build.
set(_base_root_dir "${NGIN_BASE_ROOT_DIR}")
if(NOT _base_root_dir)
  get_filename_component(_base_root_dir "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
endif()
set(_base_binary_dir "${NGIN_BASE_BINARY_DIR}")
if(NOT _base_binary_dir)
  get_filename_component(_base_binary_dir "${CMAKE_CURRENT_BINARY_DIR}/.." ABSOLUTE)
endif()

include("${_base_root_dir}/cmake/CPM.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/NGINBaseTestHelpers.cmake")
include(CTest)

# Cache third-party sources to speed up repeated configuration runs (CI, IDE refresh).
set(CPM_SOURCE_CACHE "${PROJECT_BINARY_DIR}/cpm-cache" CACHE PATH "CPM cache")

CPMAddPackage(
  NAME Catch2
  VERSION 3.5.3
  GITHUB_REPOSITORY catchorg/Catch2
  OPTIONS
    "CATCH_ENABLE_COVERAGE OFF"
    "CATCH_ENABLE_WERROR OFF"
    "CATCH_INSTALL_DOCS OFF"
    "CATCH_INSTALL_EXTRAS OFF"
)

if(Catch2_SOURCE_DIR)
  list(APPEND CMAKE_MODULE_PATH ${Catch2_SOURCE_DIR}/extras)
endif()
if(Catch2_DIR)
  list(APPEND CMAKE_MODULE_PATH ${Catch2_DIR})
endif()
include(Catch)

if(TARGET Catch2)
  target_compile_features(Catch2 PRIVATE cxx_std_17)
endif()
if(TARGET Catch2WithMain)
  target_compile_features(Catch2WithMain PRIVATE cxx_std_17)
endif()

add_library(ngin_base_test_config INTERFACE)
if(TARGET NGIN.Base.BuildOptions)
  target_link_libraries(ngin_base_test_config INTERFACE NGIN.Base.BuildOptions)
endif()
target_compile_features(ngin_base_test_config INTERFACE cxx_std_23)

# Compile every public header in an otherwise empty translation unit. Keeping
# the units independent catches missing direct includes that aggregate include
# tests cannot detect.
set(NGIN_BASE_PUBLIC_HEADER_CHECK_SOURCES)
set(NGIN_BASE_PUBLIC_HEADER_CHECK_DIR "${CMAKE_CURRENT_BINARY_DIR}/PublicHeaderChecks")
foreach(public_header IN LISTS NGIN_BASE_PUBLIC_CONTRACT_HEADERS)
  file(RELATIVE_PATH relative_header "${_base_root_dir}/include" "${public_header}")
  string(REPLACE "\\" "/" relative_header "${relative_header}")
  string(MAKE_C_IDENTIFIER "${relative_header}" header_identifier)
  set(check_source "${NGIN_BASE_PUBLIC_HEADER_CHECK_DIR}/${header_identifier}.cpp")
  file(GENERATE OUTPUT "${check_source}" CONTENT "#include <${relative_header}>\n")
  list(APPEND NGIN_BASE_PUBLIC_HEADER_CHECK_SOURCES "${check_source}")
endforeach()

add_library(NGINBasePublicHeaderChecks OBJECT ${NGIN_BASE_PUBLIC_HEADER_CHECK_SOURCES})
target_link_libraries(NGINBasePublicHeaderChecks PRIVATE ngin_base_test_config NGIN::Base)
set_target_properties(NGINBasePublicHeaderChecks PROPERTIES
  FOLDER "Tests/Include"
  LABELS "Base.Include"
)
if(MSVC)
  target_compile_options(NGINBasePublicHeaderChecks PRIVATE /W4 /permissive-)
else()
  target_compile_options(NGINBasePublicHeaderChecks PRIVATE -Wall -Wextra -Wpedantic)
endif()

set(NGIN_BASE_DYNAMIC_LIBRARY_TEST_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/IO")

add_executable(NGINBaseProcessFixture
  ${CMAKE_CURRENT_SOURCE_DIR}/IO/fixtures/ProcessFixture.cpp
)
target_compile_features(NGINBaseProcessFixture PRIVATE cxx_std_23)
set_target_properties(NGINBaseProcessFixture PROPERTIES
  FOLDER "Tests"
  RUNTIME_OUTPUT_DIRECTORY "${NGIN_BASE_DYNAMIC_LIBRARY_TEST_OUTPUT_DIR}"
)

add_library(NGINBaseDynamicLibraryFixture SHARED
  ${CMAKE_CURRENT_SOURCE_DIR}/IO/fixtures/DynamicLibraryFixture.cpp
)
target_compile_features(NGINBaseDynamicLibraryFixture PRIVATE cxx_std_23)
set_target_properties(NGINBaseDynamicLibraryFixture PROPERTIES
  FOLDER "Tests"
  LIBRARY_OUTPUT_DIRECTORY "${NGIN_BASE_DYNAMIC_LIBRARY_TEST_OUTPUT_DIR}"
  RUNTIME_OUTPUT_DIRECTORY "${NGIN_BASE_DYNAMIC_LIBRARY_TEST_OUTPUT_DIR}"
)

option(NGIN_BASE_TESTS_ONE_EXE_PER_FILE "Split each test source into its own executable" ON)
option(NGIN_BASE_TEST_ENABLE_ASAN "Enable Address/Undefined sanitizers for test executables" ${NGIN_BASE_ENABLE_ASAN})

file(GLOB ROOT_TEST_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
set(NGIN_BASE_ALL_TEST_SRCS ${ROOT_TEST_SRCS})

file(GLOB CHILDREN CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/*")
foreach(child IN LISTS CHILDREN)
  if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${child}")
    file(GLOB SUBDIR_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${child}/*.cpp")
    list(APPEND NGIN_BASE_ALL_TEST_SRCS ${SUBDIR_SRCS})
  endif()
endforeach()

set(NGIN_BASE_TEST_TARGETS)

if(NGIN_BASE_TESTS_ONE_EXE_PER_FILE)
  foreach(test_src IN LISTS ROOT_TEST_SRCS)
    get_filename_component(test_name "${test_src}" NAME_WE)
    set(suite_name "${test_name}")
    string(REGEX REPLACE "Tests$" "" suite_name "${suite_name}")
    set(exe_name "Base_${test_name}Tests")
    ngin_base_add_test_executable(${exe_name} "${test_src}" "Base" "Base.${suite_name}." "NGIN::Base::Foundation")
  endforeach()

  foreach(child IN LISTS CHILDREN)
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${child}")
      file(GLOB SUBDIR_SRCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${child}/*.cpp")
      foreach(test_src IN LISTS SUBDIR_SRCS)
        get_filename_component(test_name "${test_src}" NAME_WE)
        set(suite_name "${test_name}")
        string(REGEX REPLACE "Tests$" "" suite_name "${suite_name}")
        string(REGEX REPLACE "[^A-Za-z0-9_]" "_" child_safe "${child}")
        set(exe_name "${child_safe}_${test_name}Tests")
        set(test_label "${child_safe}")
        if(child STREQUAL "Include")
          set(test_label "Include.${suite_name}")
        endif()
        ngin_base_resolve_test_link_target("${child_safe}" "${suite_name}" test_link_target)
        ngin_base_add_test_executable(
          ${exe_name}
          "${test_src}"
          "${test_label}"
          "Base.${child_safe}.${suite_name}."
          "${test_link_target}"
        )
      endforeach()
    endif()
  endforeach()
else()
  add_executable(Base_AllTests ${NGIN_BASE_ALL_TEST_SRCS})
  list(APPEND NGIN_BASE_TEST_TARGETS Base_AllTests)
  target_link_libraries(Base_AllTests PRIVATE Catch2::Catch2WithMain ngin_base_test_config NGIN::Base)
  set_target_properties(Base_AllTests PROPERTIES FOLDER "Tests" LABELS "Base")
  source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${NGIN_BASE_ALL_TEST_SRCS})
  catch_discover_tests(Base_AllTests
    TEST_PREFIX "Base.AllTests."
    WORKING_DIRECTORY $<TARGET_FILE_DIR:Base_AllTests>
    PROPERTIES LABELS "Base"
  )
endif()

# Exercise actual resource pressure and link-time fault injection in the
# isolated Linux executable. Sanitizers reserve their own virtual address space.
if(TARGET IO_WholeFileTests AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   NOT NGIN_BASE_BUILD_SHARED AND NOT NGIN_BASE_ENABLE_ASAN AND NOT NGIN_BASE_ENABLE_TSAN)
  target_compile_definitions(IO_WholeFileTests PRIVATE NGIN_TEST_LINUX_FILE_LIMITS=1)
  target_link_options(IO_WholeFileTests PRIVATE -Wl,--wrap=posix_memalign -Wl,--wrap=fsync)
endif()

add_executable(NGINBaseAsyncOwnership "${_base_root_dir}/examples/AsyncOwnership/main.cpp")
target_link_libraries(NGINBaseAsyncOwnership PRIVATE ngin_base_test_config NGIN::Base::Execution)
add_test(NAME Base.Async.Readme.Ownership COMMAND NGINBaseAsyncOwnership)
set_tests_properties(Base.Async.Readme.Ownership PROPERTIES LABELS "Base.Async" TIMEOUT 20)

# Compile the same loop tests against the portable poll/wakeup implementation
# on Linux as well as the normal epoll implementation. This links only Execution.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  ngin_base_add_test_executable(
    IO_RuntimeLoopPortableTests
    "${CMAKE_CURRENT_SOURCE_DIR}/IO/RuntimeLoopTests.cpp"
    "IO"
    "Base.IO.RuntimeLoopPortable."
    "NGIN::Base::Execution"
  )
  target_sources(IO_RuntimeLoopPortableTests PRIVATE
    "${_base_root_dir}/src/NGIN/IO/RuntimeLoop.cpp"
    "${_base_root_dir}/src/NGIN/IO/RuntimePoller.cpp"
  )
  target_compile_definitions(IO_RuntimeLoopPortableTests PRIVATE NGIN_RUNTIME_POLLER_PORTABLE=1)
endif()

ngin_base_configure_test_targets("${NGIN_BASE_TEST_TARGETS}")

if(TARGET SIMD_AVX512RuntimeTestsTests AND NGIN_BASE_COMPILER_HAS_MAVX512_BASELINE)
  set(_ngin_avx512_test_kernel "${CMAKE_CURRENT_SOURCE_DIR}/SIMD/fixtures/AVX512TestKernels.cpp")
  target_sources(SIMD_AVX512RuntimeTestsTests PRIVATE "${_ngin_avx512_test_kernel}")
  set_source_files_properties("${_ngin_avx512_test_kernel}"
    PROPERTIES COMPILE_OPTIONS "${NGIN_BASE_SIMD_AVX512_COMPILE_OPTIONS}")
  target_compile_definitions(SIMD_AVX512RuntimeTestsTests PRIVATE NGIN_SIMD_TEST_HAS_AVX512_KERNEL=1)
endif()

set(_ngin_base_package_matrix_root "${_base_binary_dir}/package-consumer-matrix")
set(_ngin_base_package_matrix
  "Foundation|Foundation|FALSE|NGIN/Primitives.hpp|NGIN/Async/Task.hpp"
  "Execution|Execution|FALSE|NGIN/Async/Task.hpp|NGIN/IO/Path.hpp"
  "IORuntime|IORuntime|FALSE|NGIN/IO/Runtime.hpp|NGIN/IO/LocalFileSystem.hpp"
  "IO|IO|FALSE|NGIN/IO/AsyncFileHandle.hpp|NGIN/Net.hpp"
  "Serialization|Serialization|FALSE|NGIN/Serialization.hpp|NGIN/IO/Path.hpp"
  "Crypto|Crypto|FALSE|NGIN/Crypto.hpp|NGIN/Net.hpp"
  "Net|Net|FALSE|NGIN/Net.hpp|NGIN/IO/LocalFileSystem.hpp"
  "NetTLS|NetTLS|TRUE|NGIN/NetTLS.hpp|NONE"
  "all|Complete|TRUE|NGIN/NGIN.hpp|NONE"
)
foreach(matrix_entry IN LISTS _ngin_base_package_matrix)
  string(REPLACE "|" ";" matrix_fields "${matrix_entry}")
  list(GET matrix_fields 0 package_components)
  list(GET matrix_fields 1 consumer_component)
  list(GET matrix_fields 2 expect_aggregate)
  list(GET matrix_fields 3 expected_header)
  list(GET matrix_fields 4 absent_header)
  add_test(
    NAME "Base.Package.${consumer_component}.InstalledConsumer"
    COMMAND "${CMAKE_COMMAND}"
      "-DNGIN_BASE_SOURCE_DIR=${_base_root_dir}"
      "-DNGIN_BASE_MATRIX_ROOT=${_ngin_base_package_matrix_root}"
      "-DNGIN_BASE_TEST_GENERATOR=${CMAKE_GENERATOR}"
      "-DNGIN_BASE_TEST_CONFIG=$<CONFIG>"
      "-DNGIN_BASE_TEST_STATIC=${NGIN_BASE_BUILD_STATIC}"
      "-DNGIN_BASE_TEST_SHARED=${NGIN_BASE_BUILD_SHARED}"
      "-DNGIN_BASE_TEST_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DNGIN_BASE_PACKAGE_COMPONENTS=${package_components}"
      "-DNGIN_BASE_CONSUMER_COMPONENT=${consumer_component}"
      "-DNGIN_BASE_EXPECT_AGGREGATE=${expect_aggregate}"
      "-DNGIN_BASE_EXPECTED_HEADER=${expected_header}"
      "-DNGIN_BASE_ABSENT_HEADER=${absent_header}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunInstalledConsumer.cmake"
  )
  set_tests_properties(
    "Base.Package.${consumer_component}.InstalledConsumer"
    PROPERTIES LABELS "Base.Package" TIMEOUT 900 RUN_SERIAL TRUE
  )
endforeach()

if(TARGET IO_DynamicLibraryTests)
  add_dependencies(IO_DynamicLibraryTests NGINBaseDynamicLibraryFixture)
  set_target_properties(IO_DynamicLibraryTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${NGIN_BASE_DYNAMIC_LIBRARY_TEST_OUTPUT_DIR}"
  )
  target_compile_definitions(IO_DynamicLibraryTests PRIVATE
    NGIN_BASE_TEST_DYNAMIC_LIBRARY_FILENAME="$<TARGET_FILE_NAME:NGINBaseDynamicLibraryFixture>"
  )
endif()

if(NGIN_BASE_BUILD_FUZZERS)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "NGIN_BASE_BUILD_FUZZERS requires Clang with LLVM libFuzzer support")
  endif()

  set(NGIN_BASE_CRYPTO_FUZZERS
    Crypto/Fuzz/DerFuzzer.cpp
    Crypto/Fuzz/JwtFuzzer.cpp
    Crypto/Fuzz/KeyFormatFuzzer.cpp
    Crypto/Fuzz/PasetoFuzzer.cpp
    Crypto/Fuzz/PemFuzzer.cpp
    Crypto/Fuzz/X509Fuzzer.cpp
  )

  foreach(fuzzer_src IN LISTS NGIN_BASE_CRYPTO_FUZZERS)
    get_filename_component(fuzzer_name "${fuzzer_src}" NAME_WE)
    add_executable("Crypto_${fuzzer_name}" "${CMAKE_CURRENT_SOURCE_DIR}/${fuzzer_src}")
    target_link_libraries("Crypto_${fuzzer_name}" PRIVATE ngin_base_test_config NGIN::Base::Crypto)
    target_compile_options("Crypto_${fuzzer_name}" PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options("Crypto_${fuzzer_name}" PRIVATE -fsanitize=fuzzer,address,undefined)
    set_target_properties("Crypto_${fuzzer_name}" PROPERTIES FOLDER "Fuzzers" LABELS "Crypto.Fuzz")
    string(REGEX REPLACE "Fuzzer$" "" fuzzer_case "${fuzzer_name}")
    add_test(
      NAME "Base.Crypto.Fuzz.${fuzzer_case}.Startup"
      COMMAND "Crypto_${fuzzer_name}" -runs=1
    )
    set_tests_properties(
      "Base.Crypto.Fuzz.${fuzzer_case}.Startup"
      PROPERTIES LABELS "Crypto.Fuzz"
    )
  endforeach()

  set(NGIN_BASE_SERIALIZATION_FUZZERS
    Serialization/Fuzz/JsonDomFuzzer.cpp
    Serialization/Fuzz/JsonEventFuzzer.cpp
    Serialization/Fuzz/JsonIncrementalFuzzer.cpp
    Serialization/Fuzz/XmlSemanticFuzzer.cpp
    Serialization/Fuzz/XmlSyntaxFuzzer.cpp
    Serialization/Fuzz/XmlIncrementalFuzzer.cpp
    Serialization/Fuzz/EscapeEntityFuzzer.cpp
  )

  foreach(fuzzer_src IN LISTS NGIN_BASE_SERIALIZATION_FUZZERS)
    get_filename_component(fuzzer_name "${fuzzer_src}" NAME_WE)
    add_executable("Serialization_${fuzzer_name}" "${CMAKE_CURRENT_SOURCE_DIR}/${fuzzer_src}")
    target_link_libraries("Serialization_${fuzzer_name}" PRIVATE ngin_base_test_config NGIN::Base::Serialization)
    target_compile_options("Serialization_${fuzzer_name}" PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options("Serialization_${fuzzer_name}" PRIVATE -fsanitize=fuzzer,address,undefined)
    set_target_properties(
      "Serialization_${fuzzer_name}"
      PROPERTIES FOLDER "Fuzzers" LABELS "Serialization.Fuzz")
    string(REGEX REPLACE "Fuzzer$" "" fuzzer_case "${fuzzer_name}")
    add_test(
      NAME "Base.Serialization.Fuzz.${fuzzer_case}.Startup"
      COMMAND "Serialization_${fuzzer_name}" -runs=1
    )
    set_tests_properties(
      "Base.Serialization.Fuzz.${fuzzer_case}.Startup"
      PROPERTIES LABELS "Serialization.Fuzz"
    )
  endforeach()
endif()

if(TARGET IO_ProcessTests)
  add_dependencies(IO_ProcessTests NGINBaseProcessFixture)
  set_target_properties(IO_ProcessTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${NGIN_BASE_DYNAMIC_LIBRARY_TEST_OUTPUT_DIR}"
  )
  target_compile_definitions(IO_ProcessTests PRIVATE
    NGIN_BASE_TEST_PROCESS_FIXTURE_FILENAME="$<TARGET_FILE_NAME:NGINBaseProcessFixture>"
  )
endif()

# Isolate intentional termination and verify it remains active with assertions disabled.
add_executable(NGINBaseScopeLifetimeFixture Async/fixtures/ScopeLifetime.cpp)
target_link_libraries(NGINBaseScopeLifetimeFixture PRIVATE ngin_base_test_config NGIN::Base::Execution)
target_compile_definitions(NGINBaseScopeLifetimeFixture PRIVATE NDEBUG)
add_test(NAME Base.Async.ScopeLifetime.ReleaseFailFast
  COMMAND ${CMAKE_COMMAND}
    -DFIXTURE=$<TARGET_FILE:NGINBaseScopeLifetimeFixture>
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/RunScopeLifetime.cmake)
set_tests_properties(Base.Async.ScopeLifetime.ReleaseFailFast PROPERTIES LABELS "Base;Async" TIMEOUT 45)
