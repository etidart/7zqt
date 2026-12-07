cmake_minimum_required(VERSION 3.16)

project(7zqt VERSION 0.1.0 LANGUAGES CXX)

include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Qt6 6.9 REQUIRED COMPONENTS Widgets Concurrent)

qt_standard_project_setup()

find_program(SEVENZIP_MAKE_EXECUTABLE NAMES gmake make)
if(NOT SEVENZIP_MAKE_EXECUTABLE)
    message(FATAL_ERROR "GNU make is required to build the checked-in 7-Zip core sources.")
endif()

set(SEVENZIP_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP/7zip/Bundles/Format7zF")
set(SEVENZIP_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/7zip-core-static")
set(SEVENZIP_LIBRARY "${SEVENZIP_BUILD_DIR}/lib7z.a")

add_custom_target(sevenzip_core_build
    COMMAND "${SEVENZIP_MAKE_EXECUTABLE}" -C "${SEVENZIP_SOURCE_DIR}"
            -f makefile.gcc -f "${CMAKE_CURRENT_SOURCE_DIR}/7zip_static.mak"
            "PROG=7z" "O=${SEVENZIP_BUILD_DIR}"
            "DEF_FILE=" "LOCAL_FLAGS=" "AR_OBJS_2=" "COMPRESS_OBJS_2="
            "CFLAGS_WARN=-Wno-error=array-bounds" --jobs=2
            sevenzip_static
    BYPRODUCTS "${SEVENZIP_LIBRARY}"
    COMMENT "Building the static 7-Zip archive core from source"
    VERBATIM
)

add_library(sevenzip_core STATIC IMPORTED GLOBAL)
set_target_properties(sevenzip_core PROPERTIES
    IMPORTED_LOCATION "${SEVENZIP_LIBRARY}"
)
add_dependencies(sevenzip_core sevenzip_core_build)

set(SEVENZIP_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP")
set(SEVENZIP_CPP_DIR "${SEVENZIP_ROOT_DIR}/7zip")
add_library(sevenzip_codecs STATIC
    "${SEVENZIP_CPP_DIR}/UI/Common/LoadCodecs.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/DLL.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/ErrorMsg.cpp"
)
target_include_directories(sevenzip_codecs PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP"
    "${SEVENZIP_CPP_DIR}"
)
target_link_libraries(sevenzip_codecs PUBLIC
    "-Wl,--whole-archive"
    sevenzip_core
    "-Wl,--no-whole-archive"
)

add_library(sevenzip_backend STATIC
    src/archive/SevenZipBackend.cpp
    src/archive/SevenZipBackendArchive.cpp
    src/archive/SevenZipBackendCreate.cpp
    src/archive/SevenZipBackendExtract.cpp
    src/archive/SevenZipBackendInternal.h
    src/archive/SevenZipBackendRemove.cpp
    src/archive/SevenZipBackendStreams.cpp
    src/archive/SevenZipBackendUpdate.cpp
    src/archive/SevenZipBackend.h
)
target_include_directories(sevenzip_backend PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/archive"
)
target_link_libraries(sevenzip_backend PUBLIC Qt6::Core sevenzip_codecs)

qt_add_executable(7zqt
    src/main.cpp
    src/ui/FileManagerWindow.cpp
    src/ui/FileManagerWindow.h
    src/ui/FileManagerWindowArchiveOperations.cpp
    src/ui/FileManagerWindowFileOperations.cpp
    src/ui/FileManagerWindowNavigation.cpp
    src/ui/FileManagerWindowUtils.cpp
    src/ui/FileManagerWindowUtils.h
    src/ui/FileSystemViewModel.h
)

target_include_directories(7zqt PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ui"
)
target_link_libraries(7zqt PRIVATE Qt6::Widgets Qt6::Concurrent sevenzip_backend)

if(BUILD_TESTING)
    add_executable(7zqt_backend_tests
        tests/SevenZipBackendTests.cpp
    )
    target_link_libraries(7zqt_backend_tests PRIVATE sevenzip_backend)
    add_test(NAME sevenzip-backend COMMAND 7zqt_backend_tests)

    add_executable(7zqt_file_system_view_model_tests
        tests/FileSystemViewModelTests.cpp
    )
    target_include_directories(7zqt_file_system_view_model_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ui"
    )
    target_link_libraries(7zqt_file_system_view_model_tests PRIVATE Qt6::Widgets)
    add_test(NAME file-system-view-model COMMAND 7zqt_file_system_view_model_tests)
    set_tests_properties(file-system-view-model PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )
endif()
