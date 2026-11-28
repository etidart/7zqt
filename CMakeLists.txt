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
set(SEVENZIP_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/7zip-core")
set(SEVENZIP_LIBRARY "${SEVENZIP_BUILD_DIR}/7z.so")

add_custom_target(sevenzip_core_build
    COMMAND "${SEVENZIP_MAKE_EXECUTABLE}" -C "${SEVENZIP_SOURCE_DIR}"
            -f makefile.gcc "PROG=7z" "O=${SEVENZIP_BUILD_DIR}"
            # The in-process backend links the core and loads it as an external codec.
            "LDFLAGS=-shared -fPIC -Wl,-Bsymbolic -Wl,-soname,7z.so"
            "CFLAGS_WARN=-Wno-error=array-bounds" --jobs=2
    BYPRODUCTS "${SEVENZIP_LIBRARY}"
    COMMENT "Building the linked 7-Zip archive core from source"
    VERBATIM
)

add_library(sevenzip_core SHARED IMPORTED GLOBAL)
set_target_properties(sevenzip_core PROPERTIES
    IMPORTED_LOCATION "${SEVENZIP_LIBRARY}"
    IMPORTED_SONAME "7z.so"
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
target_compile_definitions(sevenzip_codecs PUBLIC Z7_EXTERNAL_CODECS)
target_link_libraries(sevenzip_codecs PUBLIC sevenzip_core)

qt_add_executable(7zqt
    main.cpp
    FileManagerWindow.cpp
    FileManagerWindow.h
    SevenZipBackend.cpp
    SevenZipBackend.h
)

target_include_directories(7zqt PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP")
target_link_libraries(7zqt PRIVATE Qt6::Widgets Qt6::Concurrent sevenzip_codecs)
add_custom_command(TARGET 7zqt POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${SEVENZIP_LIBRARY}" "$<TARGET_FILE_DIR:7zqt>/7z.so"
    VERBATIM
)

if(BUILD_TESTING)
    add_executable(7zqt_backend_tests
        tests/SevenZipBackendTests.cpp
        SevenZipBackend.cpp
        SevenZipBackend.h
    )
    target_include_directories(7zqt_backend_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP"
    )
    target_link_libraries(7zqt_backend_tests PRIVATE Qt6::Core sevenzip_codecs)
    add_custom_command(TARGET 7zqt_backend_tests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${SEVENZIP_LIBRARY}" "$<TARGET_FILE_DIR:7zqt_backend_tests>/7z.so"
        VERBATIM
    )
    add_test(NAME sevenzip-backend COMMAND 7zqt_backend_tests)
endif()
