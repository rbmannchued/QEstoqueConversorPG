cmake_minimum_required(VERSION 3.16)

project(QEstoqueConversorPG VERSION 1.0 LANGUAGES CXX)

set(CMAKE_AUTOMOC ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets Sql)

qt_add_executable(QEstoqueConversorPG
    main.cpp
    mainwindow.h mainwindow.cpp
    conversor.h conversor.cpp
)

target_link_libraries(QEstoqueConversorPG PRIVATE Qt6::Widgets Qt6::Sql)

set_target_properties(QEstoqueConversorPG PROPERTIES
    WIN32_EXECUTABLE ON
    MACOSX_BUNDLE ON
)
