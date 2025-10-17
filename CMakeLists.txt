cmake_minimum_required(VERSION 3.16)

project(DUN-o-USB VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(Qt6_DIR ${Qt6_root}/${Qt6_version}/${Qt6_platform}/lib/cmake/Qt6)
message("Utilizando ${Qt6_DIR}")

find_package(Qt6 REQUIRED COMPONENTS Widgets)
find_package(Qt6 REQUIRED COMPONENTS SerialPort)

qt_standard_project_setup()

qt_add_executable(DUN-o-USB
    main.cpp
)

target_link_libraries(DUN-o-USB PRIVATE Qt${QT_VERSION_MAJOR}::Widgets)
target_link_libraries(DUN-o-USB PRIVATE Qt${QT_VERSION_MAJOR}::SerialPort)

set_target_properties(DUN-o-USB PROPERTIES
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
    MACOSX_BUNDLE TRUE
    WIN32_EXECUTABLE TRUE
)

include(GNUInstallDirs)
include_directories(
    ${Qt6_root}/${Qt6_version}/${Qt6_platform}/include
    ${Qt6_root}/${Qt6_version}/${Qt6_platform}/lib
)
install(TARGETS DUN-o-USB
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
