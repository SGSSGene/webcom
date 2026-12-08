# SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
# SPDX-License-Identifier: CC0-1.0
cmake_minimum_required (VERSION 3.31)

project(webcom LANGUAGES CXX
               DESCRIPTION "webcom -- helper classes to easily build mvc c++ <-> html/js systems")

include(cmake/CPM.cmake)
CPMAddPackage("gh:SGSSGene/cpmpack@1.1.4")
loadCPMPack("${CMAKE_CURRENT_SOURCE_DIR}/cpmpack.json")

if (WEBCOM_USE_REFLECTION)
    target_compile_options(webcom INTERFACE -freflection)
    target_compile_definitions(webcom INTERFACE WEBCOM_USE_REFLECTION)
endif()

if (TARGET exampleWebcom)
    target_compile_definitions(exampleWebcom PRIVATE WEBCOM_EXAMPLE_SHARE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/share")
endif()

enable_testing()

# tests of the browser client share/webcom/webcom.js, if node is available
if (WEBCOM_BUILD_TEST)
    find_program(WEBCOM_NODE_EXECUTABLE node)
    if (WEBCOM_NODE_EXECUTABLE)
        add_test(NAME webcomJs COMMAND ${WEBCOM_NODE_EXECUTABLE} --test ${CMAKE_CURRENT_SOURCE_DIR}/src/testWebcom/webcom.test.js)
    endif()
endif()

# the tests are additionally built in the other reflection mode, so both code paths stay tested
if (WEBCOM_BUILD_TEST)
    if (NOT WEBCOM_USE_REFLECTION)
        include(CheckCXXSourceCompiles)
        set(CMAKE_REQUIRED_FLAGS "-std=c++26 -freflection")
        check_cxx_source_compiles("static_assert(^^int != ^^char); int main() {}" WEBCOM_COMPILER_HAS_REFLECTION)
        unset(CMAKE_REQUIRED_FLAGS)
        if (WEBCOM_COMPILER_HAS_REFLECTION)
            add_executable(testWebcomReflection src/testWebcom/main.cpp)
            target_link_libraries(testWebcomReflection PRIVATE Catch2::Catch2WithMain webcom::webcom)
            target_compile_options(testWebcomReflection PRIVATE -freflection)
            target_compile_definitions(testWebcomReflection PRIVATE WEBCOM_USE_REFLECTION)
            add_test(NAME testWebcomReflection COMMAND testWebcomReflection)
        endif()
    else()
        # webcom::webcom forces reflection onto its users, use its parts without the compile options
        get_target_property(webcomIncludes webcom INTERFACE_INCLUDE_DIRECTORIES)
        get_target_property(webcomDeps     webcom INTERFACE_LINK_LIBRARIES)
        get_target_property(webcomFeatures webcom INTERFACE_COMPILE_FEATURES)
        add_executable(testWebcomNoReflection src/testWebcom/main.cpp)
        target_include_directories(testWebcomNoReflection PRIVATE ${webcomIncludes})
        target_link_libraries(testWebcomNoReflection PRIVATE Catch2::Catch2WithMain ${webcomDeps})
        target_compile_features(testWebcomNoReflection PRIVATE ${webcomFeatures})
        add_test(NAME testWebcomNoReflection COMMAND testWebcomNoReflection)
    endif()
endif()
