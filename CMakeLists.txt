# SPDX-FileCopyrightText: 2025 Simon Gene Gottlieb
# SPDX-License-Identifier: CC0-1.0
cmake_minimum_required (VERSION 3.30)

project(cndl
    LANGUAGES CXX
    DESCRIPTION "cndl -- A flask-like webserver for C++"
    HOMEPAGE_URL https://github.com/nerdmaennchen/cndl
)

find_package(OpenSSL REQUIRED COMPONENTS Crypto)

include(cmake/CPM.cmake)
CPMAddPackage("gh:SGSSGene/cpmpack@1.1.4")
loadCPMPack("${CMAKE_CURRENT_SOURCE_DIR}/cpmpack.json")
enable_testing()
