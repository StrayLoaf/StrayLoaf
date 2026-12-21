cmake_minimum_required(VERSION 3.16)
project(kwin_ambient_color LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_INCLUDE_CURRENT_DIR ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus Quick)

add_library(ambientcolor MODULE
    ambientcolor.cpp
    ambientcolor.h
    resources.qrc
)

set_target_properties(ambientcolor PROPERTIES PREFIX "")

target_include_directories(ambientcolor PRIVATE
    /usr/include/kwin
    /usr/include/KF6/KCoreAddons
    /usr/include/KF6/KConfigCore
    /usr/include/KF6/KConfig
)

target_link_libraries(ambientcolor PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::DBus
    Qt6::Quick
    kwin
)

install(TARGETS ambientcolor
    DESTINATION /usr/lib/qt6/plugins/kwin/effects/plugins
)
