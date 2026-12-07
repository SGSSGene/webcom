# SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
# SPDX-License-Identifier: CC0-1.0
cmake_minimum_required (VERSION 3.31)

project(webcom LANGUAGES CXX C
               DESCRIPTION "webcom -- helper classes to easily build mvc c++ <-> html/js systems")

include(cmake/CPM.cmake)
CPMAddPackage("gh:SGSSGene/cpmpack@1.1.2")
loadCPMPack("${CMAKE_CURRENT_SOURCE_DIR}/cpmpack.json")

if (WEBCOM_USE_REFLECTION)
    target_compile_options(webcom INTERFACE -freflection)
    target_compile_definitions(webcom INTERFACE WEBCOM_USE_REFLECTION)
endif()

if (TARGET exampleWebcom)
    target_compile_definitions(exampleWebcom PRIVATE WEBCOM_EXAMPLE_SHARE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/share")
endif()

enable_testing()
