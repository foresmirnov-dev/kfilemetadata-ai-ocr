# SPDX-FileCopyrightText: 2026 kfilemetadata-ai-ocr contributors
# SPDX-License-Identifier: BSD-3-Clause

cmake_minimum_required(VERSION 3.22)
project(kfilemetadata-ai-ocr VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus)
find_package(KF6FileMetaData REQUIRED)
find_package(KdeInference REQUIRED)
find_package(OpenCV REQUIRED COMPONENTS core imgproc)

find_package(PkgConfig QUIET)
set(HAVE_POPPLER_QT6 OFF)
if(PkgConfig_FOUND)
    pkg_check_modules(POPPLER_QT6 IMPORTED_TARGET poppler-qt6)
    if(POPPLER_QT6_FOUND)
        set(HAVE_POPPLER_QT6 ON)
    endif()
endif()

set(KFILEMETADATA_PLUGIN_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/qt6/plugins/kf6/kfilemetadata"
    CACHE PATH "Install directory for KFileMetaData extractor plugins")

add_library(kfilemetadata_aiocrextractor MODULE
    src/aiocrextractor.h
    src/aiocrextractor.cpp
    src/ocr_pipeline.h
    src/ocr_pipeline.cpp
)

set_target_properties(kfilemetadata_aiocrextractor PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/kf6/kfilemetadata"
    INSTALL_RPATH "\$ORIGIN/../../../..;${CMAKE_INSTALL_FULL_LIBDIR}"
    BUILD_WITH_INSTALL_RPATH FALSE
)

target_link_libraries(kfilemetadata_aiocrextractor PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::DBus
    KF6::FileMetaData
    KdeInference::KdeInference
    opencv_core
    opencv_imgproc
)

if(HAVE_POPPLER_QT6)
    target_compile_definitions(kfilemetadata_aiocrextractor PRIVATE HAVE_POPPLER_QT6=1)
    target_link_libraries(kfilemetadata_aiocrextractor PRIVATE PkgConfig::POPPLER_QT6)
endif()

install(TARGETS kfilemetadata_aiocrextractor
    LIBRARY DESTINATION "${KFILEMETADATA_PLUGIN_INSTALL_DIR}"
)

if(BUILD_TESTING)
    add_executable(kfilemetadata_ai_ocr_test
        tests/test_extractor.cpp
    )
    add_dependencies(kfilemetadata_ai_ocr_test kfilemetadata_aiocrextractor)
    target_link_libraries(kfilemetadata_ai_ocr_test PRIVATE
        Qt6::Core
        Qt6::Gui
        KF6::FileMetaData
        KdeInference::KdeInference
    )
    target_compile_definitions(kfilemetadata_ai_ocr_test PRIVATE
        PLUGIN_BUILD_DIR="${CMAKE_BINARY_DIR}/bin"
    )
    add_test(NAME kfilemetadata_ai_ocr_test COMMAND kfilemetadata_ai_ocr_test)
endif()
