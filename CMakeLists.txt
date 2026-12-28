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

# Header-only HTTP library shared by the host and the native viewer. TLS is wired up per target.
set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
if(MINGW)
    # MinGW's Winsock headers do not declare GetAddrInfoExCancel.
    set(HTTPLIB_USE_NON_BLOCKING_GETADDRINFO OFF CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG v0.30.0
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(httplib)

if(NOT WIN32)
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
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
        target_link_libraries(CableScreenViewer PRIVATE PkgConfig::GIO)
    endif()
    set_property(TARGET CableScreenViewer PROPERTY SLINT_EMBED_RESOURCES embed-files)
    slint_target_sources(CableScreenViewer src/viewer.slint)
    if(APPLE)
        # Slint's static C++ archive does not propagate all of winit's macOS frameworks.
        foreach(framework AppKit Carbon CoreFoundation CoreGraphics CoreText CoreVideo QuartzCore IOKit)
            find_library(CABLESCREEN_${framework} NAMES ${framework} REQUIRED)
            target_link_libraries(CableScreenViewer PRIVATE "${CABLESCREEN_${framework}}")
        endforeach()
        set(viewer_icon "${CMAKE_CURRENT_SOURCE_DIR}/assets/cablescreen.icns")
        target_sources(CableScreenViewer PRIVATE "${viewer_icon}")
        set_source_files_properties("${viewer_icon}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
        set_target_properties(CableScreenViewer PROPERTIES MACOSX_BUNDLE TRUE
            MACOSX_BUNDLE_GUI_IDENTIFIER com.cablescreen.viewer
            MACOSX_BUNDLE_BUNDLE_NAME "CableScreen Viewer"
            MACOSX_BUNDLE_ICON_FILE cablescreen.icns
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
            MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")
    endif()
    if(NOT ANDROID)
        install(TARGETS CableScreenViewer RUNTIME DESTINATION . BUNDLE DESTINATION .)
    endif()
    return()
endif()

# Windows host: one self-contained executable. Every third-party library is linked statically,
# so CableScreen.exe depends only on DLLs that ship with Windows.
FetchContent_Declare(nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.12.0
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(nlohmann_json)

set(OPENSSL_USE_STATIC_LIBS TRUE)
find_package(OpenSSL 3.0 REQUIRED)
find_path(JPEG_INCLUDE_DIR jpeglib.h REQUIRED)
find_library(JPEG_STATIC_LIBRARY NAMES libjpeg.a jpeg-static REQUIRED)

add_library(host-dependencies INTERFACE)
target_include_directories(host-dependencies INTERFACE "${JPEG_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(host-dependencies INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT
    NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_link_libraries(host-dependencies INTERFACE httplib::httplib OpenSSL::SSL OpenSSL::Crypto
    ws2_32 crypt32 bcrypt)

# Bundle the browser viewer page and the driver script into the executable.
set(resource "${CMAKE_CURRENT_BINARY_DIR}/resources.cpp")
add_custom_command(OUTPUT "${resource}"
    COMMAND "${CMAKE_COMMAND}" -DOUTPUT=${resource}
        "-DRESOURCES=viewer_html=${CMAKE_CURRENT_SOURCE_DIR}/viewer.html$<SEMICOLON>manage_driver_script=${CMAKE_CURRENT_SOURCE_DIR}/driver/Manage-Driver.ps1"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake"
    DEPENDS cmake/embed.cmake viewer.html driver/Manage-Driver.ps1 VERBATIM)

add_library(host-server OBJECT src/server.cpp "${resource}")
target_compile_features(host-server PUBLIC cxx_std_20)
target_link_libraries(host-server PUBLIC host-dependencies)

add_library(host-objects OBJECT src/main.cpp src/desktop.cpp src/windows.cpp)
set_property(TARGET host-objects PROPERTY SLINT_EMBED_RESOURCES embed-files)
slint_target_sources(host-objects src/main.slint)
target_compile_features(host-objects PRIVATE cxx_std_20)
target_compile_definitions(host-objects PRIVATE CABLESCREEN_VERSION="${PROJECT_VERSION}")
target_link_libraries(host-objects PUBLIC host-dependencies Threads::Threads Slint::Slint)
target_link_libraries(host-objects PRIVATE nlohmann_json::nlohmann_json)
target_link_libraries(host-objects PUBLIC "${JPEG_STATIC_LIBRARY}" iphlpapi user32 gdi32 ole32
    uuid shell32 comdlg32 imm32)

add_executable(CableScreen)
target_link_libraries(CableScreen PRIVATE host-objects host-server)
# Static C++ runtime, libunwind and winpthreads: no MinGW DLLs next to the executable.
target_link_options(CableScreen PRIVATE -static)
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
set_target_properties(CableScreen PROPERTIES WIN32_EXECUTABLE TRUE)

install(TARGETS CableScreen
    RUNTIME DESTINATION . COMPONENT CableScreen
    BUNDLE DESTINATION . COMPONENT CableScreen)
include(CTest)
if(BUILD_TESTING)
    add_executable(protocol-test src/protocol-test.cpp)
    target_link_libraries(protocol-test PRIVATE host-server Threads::Threads)
    target_link_options(protocol-test PRIVATE -static)
    add_test(NAME protocol COMMAND protocol-test)
endif()
