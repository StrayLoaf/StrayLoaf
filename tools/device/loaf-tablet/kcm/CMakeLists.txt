cmake_minimum_required(VERSION 3.16)

project(loaf-tablet-kcm VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(BUILD_SHARED_LIBS ON)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

find_package(ECM 6.0 REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH} ${CMAKE_MODULE_PATH})

include(KDEInstallDirs)

find_package(Qt6 REQUIRED COMPONENTS Core Qml)
find_package(KF6 REQUIRED COMPONENTS CoreAddons KCMUtils)

kcmutils_add_qml_kcm(kcm_loaf_tablet SOURCES kcm_loaf_tablet.cpp)

set_target_properties(kcm_loaf_tablet PROPERTIES PREFIX "")

target_link_libraries(kcm_loaf_tablet PRIVATE
    Qt6::Core
    Qt6::Qml
    KF6::CoreAddons
    KF6::KCMUtilsCore
    KF6::KCMUtilsQuick
)
