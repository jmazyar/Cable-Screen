cmake_minimum_required(VERSION 3.22)
project(CableScreen VERSION 1.0.0 LANGUAGES CXX)

include(FetchContent)
find_package(Threads REQUIRED)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(SLINT_FEATURE_BACKEND_QT OFF CACHE BOOL "" FORCE)
set(SLINT_FEATURE_INTERPRETER OFF CACHE BOOL "" FORCE)
set(SLINT_FEATURE_RENDERER_FEMTOVG OFF CACHE BOOL "" FORCE)
set(SLINT_FEATURE_RENDERER_SOFTWARE ON CACHE BOOL "" FORCE)
find_package(Slint 1.19 QUIET CONFIG)
if(NOT TARGET Slint::Slint)
    FetchContent_Declare(Slint
        GIT_REPOSITORY https://github.com/slint-ui/slint.git
        GIT_TAG v1.19.0
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR api/cpp)
    FetchContent_MakeAvailable(Slint)
endif()

if(NOT WIN32)
    set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(httplib
        GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
        GIT_TAG v0.30.0
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(httplib)
    FetchContent_Declare(miniaudio
        GIT_REPOSITORY https://github.com/mackron/miniaudio.git
        GIT_TAG 0.11.23
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR unused)
    FetchContent_MakeAvailable(miniaudio)
    if(ANDROID)
        add_library(CableScreenViewer SHARED src/viewer.cpp)
    else()
        add_executable(CableScreenViewer src/viewer.cpp)
    endif()
    target_compile_features(CableScreenViewer PRIVATE cxx_std_20)
    target_include_directories(CableScreenViewer PRIVATE "${miniaudio_SOURCE_DIR}")
    target_link_libraries(CableScreenViewer PRIVATE Slint::Slint httplib::httplib Threads::Threads ${CMAKE_DL_LIBS})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Slint 1.19's static C++ target does not propagate Fontconfig.
        find_package(Fontconfig REQUIRED)
        target_link_libraries(CableScreenViewer PRIVATE
            -Wl,--push-state,--no-as-needed Fontconfig::Fontconfig -Wl,--pop-state)
    endif()
    set_property(TARGET CableScreenViewer PROPERTY SLINT_EMBED_RESOURCES embed-files)
    slint_target_sources(CableScreenViewer src/viewer.slint)
    if(APPLE)
        # Slint's static C++ archive does not propagate all of winit's macOS frameworks.
        foreach(framework AppKit Carbon CoreGraphics CoreText CoreVideo QuartzCore IOKit)
            find_library(CABLESCREEN_${framework} NAMES ${framework} REQUIRED)
            target_link_libraries(CableScreenViewer PRIVATE "${CABLESCREEN_${framework}}")
        endforeach()
        set_target_properties(CableScreenViewer PROPERTIES MACOSX_BUNDLE TRUE
            MACOSX_BUNDLE_GUI_IDENTIFIER com.cablescreen.viewer)
    endif()
    if(NOT ANDROID)
        install(TARGETS CableScreenViewer RUNTIME DESTINATION . BUNDLE DESTINATION .)
    endif()
    return()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(HOST_LIBS REQUIRED glib-2.0 gio-2.0 gdk-pixbuf-2.0
    libsoup-3.0>=3.2 libjpeg)
FetchContent_Declare(nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.12.0
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(nlohmann_json)
add_library(host-dependencies INTERFACE)
target_include_directories(host-dependencies INTERFACE ${HOST_LIBS_STATIC_INCLUDE_DIRS})
target_compile_options(host-dependencies INTERFACE ${HOST_LIBS_STATIC_CFLAGS_OTHER})
target_compile_definitions(host-dependencies INTERFACE GLIB_STATIC_COMPILATION
    GOBJECT_STATIC_COMPILATION GIO_STATIC_COMPILATION GMODULE_STATIC_COMPILATION
    GDK_PIXBUF_STATIC_COMPILATION)
target_link_options(host-dependencies INTERFACE -static)
target_link_libraries(host-dependencies INTERFACE ${HOST_LIBS_STATIC_LDFLAGS})
target_link_libraries(host-dependencies INTERFACE ws2_32)
find_program(GLIB_COMPILE_RESOURCES glib-compile-resources REQUIRED)

set(resource "${CMAKE_CURRENT_BINARY_DIR}/viewer-resource.cpp")
add_custom_command(OUTPUT "${resource}"
    COMMAND "${GLIB_COMPILE_RESOURCES}" --generate-source --target "${resource}"
        --sourcedir "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src/resources.xml"
    DEPENDS src/resources.xml viewer.html driver/Manage-Driver.ps1 VERBATIM)

add_library(viewer-resource OBJECT "${resource}")
target_link_libraries(viewer-resource PRIVATE host-dependencies)
add_library(host-objects OBJECT src/main.cpp src/server.cpp src/desktop.cpp)
set_property(TARGET host-objects PROPERTY SLINT_EMBED_RESOURCES embed-files)
slint_target_sources(host-objects src/main.slint)
target_compile_features(host-objects PRIVATE cxx_std_20)
target_compile_definitions(host-objects PRIVATE CABLESCREEN_VERSION="${PROJECT_VERSION}")
target_link_libraries(host-objects PUBLIC host-dependencies Threads::Threads Slint::Slint)
target_link_libraries(host-objects PRIVATE nlohmann_json::nlohmann_json)
add_executable(CableScreen $<TARGET_OBJECTS:viewer-resource>)
target_link_libraries(CableScreen PRIVATE host-objects)
find_program(CMAKE_RC_COMPILER NAMES windres llvm-windres REQUIRED)
enable_language(RC)
configure_file(packaging/windows-icon.rc.in windows-icon.rc @ONLY)
target_sources(CableScreen PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/windows-icon.rc")
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/windows-icon.rc" PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/cablescreen.ico")
if(CMAKE_RC_COMPILER MATCHES "llvm-windres" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
    set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/windows-icon.rc" PROPERTIES
        COMPILE_OPTIONS "--target=aarch64-w64-mingw32")
endif()
target_sources(host-objects PRIVATE src/windows.cpp)
target_compile_definitions(host-objects PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_link_libraries(host-objects PUBLIC ws2_32 iphlpapi user32 gdi32 ole32
    uuid bcrypt shell32 comdlg32 imm32)
set_target_properties(CableScreen PROPERTIES WIN32_EXECUTABLE TRUE)

install(TARGETS CableScreen
    RUNTIME DESTINATION . COMPONENT CableScreen
    BUNDLE DESTINATION . COMPONENT CableScreen)
include(CTest)
if(BUILD_TESTING)
    add_executable(protocol-test src/protocol-test.cpp src/server.cpp $<TARGET_OBJECTS:viewer-resource>)
    target_compile_features(protocol-test PRIVATE cxx_std_20)
    target_link_libraries(protocol-test PRIVATE host-dependencies Threads::Threads)
    add_test(NAME protocol COMMAND protocol-test)
endif()
