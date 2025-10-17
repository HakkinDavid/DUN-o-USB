cmake_minimum_required(VERSION 3.16)

project(DUNoUSB VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(Qt6_DIR ${Qt6_root}/${Qt6_version}/${Qt6_platform}/lib/cmake/Qt6)
message("Utilizando ${Qt6_DIR}")

find_package(Qt6 REQUIRED COMPONENTS Widgets)
find_package(Qt6 REQUIRED COMPONENTS SerialPort)

qt_standard_project_setup()

qt_add_executable(DUNoUSB
    main.cpp
)

target_link_libraries(DUNoUSB PRIVATE Qt${QT_VERSION_MAJOR}::Widgets)
target_link_libraries(DUNoUSB PRIVATE Qt${QT_VERSION_MAJOR}::SerialPort)

set(DUNoUSB_ICON_PNG ${CMAKE_SOURCE_DIR}/dunousb.png)

if(WIN32)
    # Convert PNG -> ICO using ImageMagick (must be installed)
    set(DUNoUSB_ICON_ICO ${CMAKE_BINARY_DIR}/dunousb.ico)
    add_custom_command(
        OUTPUT ${DUNoUSB_ICON_ICO}
        COMMAND magick convert ${DUNoUSB_ICON_PNG} -define icon:auto-resize=64,48,32,16 ${DUNoUSB_ICON_ICO}
        DEPENDS ${DUNoUSB_ICON_PNG}
        COMMENT "Generating Windows .ico from PNG"
    )
    add_custom_target(IconWin ALL DEPENDS ${DUNoUSB_ICON_ICO})

    # Create a resource file
    set(DUNoUSB_RC ${CMAKE_BINARY_DIR}/icon.rc)
    file(WRITE ${DUNoUSB_RC} "IDI_ICON1 ICON \"${DUNoUSB_ICON_ICO}\"\n")
    target_sources(DUNoUSB PRIVATE ${DUNoUSB_RC})
    add_dependencies(DUNoUSB IconWin)

elseif(APPLE)
    # Paths
    set(DUNoUSB_ICONSET ${CMAKE_BINARY_DIR}/DUNoUSB.iconset)
    set(DUNoUSB_ICNS ${CMAKE_BINARY_DIR}/DUNoUSB.icns)

    # Generar iconset desde PNG
    add_custom_command(
        OUTPUT ${DUNoUSB_ICONSET}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${DUNoUSB_ICONSET}
        COMMAND sips -z 16 16 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_16x16.png
        COMMAND sips -z 32 32 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_16x16@2x.png
        COMMAND sips -z 32 32 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_32x32.png
        COMMAND sips -z 64 64 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_32x32@2x.png
        COMMAND sips -z 128 128 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_128x128.png
        COMMAND sips -z 256 256 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_128x128@2x.png
        COMMAND sips -z 256 256 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_256x256.png
        COMMAND sips -z 512 512 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_256x256@2x.png
        COMMAND sips -z 512 512 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_512x512.png
        COMMAND sips -z 1024 1024 ${DUNoUSB_ICON_PNG} --out ${DUNoUSB_ICONSET}/icon_512x512@2x.png
        COMMENT "Generating macOS .iconset from PNG"
        DEPENDS ${DUNoUSB_ICON_PNG}
    )

    # Convertir iconset a icns
    add_custom_command(
        OUTPUT ${DUNoUSB_ICNS}
        COMMAND iconutil -c icns ${DUNoUSB_ICONSET} -o ${DUNoUSB_ICNS}
        DEPENDS ${DUNoUSB_ICONSET}
    )

    add_custom_target(IconMac ALL DEPENDS ${DUNoUSB_ICNS})

    # Añadir icns como recurso del bundle
    set_source_files_properties(${DUNoUSB_ICNS} PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources"
    )

    target_sources(DUNoUSB PRIVATE ${DUNoUSB_ICNS})
    add_dependencies(DUNoUSB IconMac)

    # Indicar el icono al bundle
    set_target_properties(DUNoUSB PROPERTIES
        MACOSX_BUNDLE_ICON_FILE DUNoUSB
        MACOSX_BUNDLE TRUE
    )
endif()

set_target_properties(DUNoUSB PROPERTIES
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
install(TARGETS DUNoUSB
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
