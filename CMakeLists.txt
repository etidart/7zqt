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
            # The Agent links the core and also discovers it as an external codec.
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
add_library(sevenzip_agent STATIC
    "${SEVENZIP_CPP_DIR}/UI/Agent/Agent.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Agent/AgentOut.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Agent/AgentProxy.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Agent/ArchiveFolder.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Agent/ArchiveFolderOut.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Agent/UpdateCallbackAgent.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/ArchiveExtractCallback.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/ArchiveOpenCallback.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/DefaultName.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/EnumDirItems.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/Extract.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/ExtractingFilePath.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/HashCalc.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/LoadCodecs.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/OpenArchive.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/PropIDUtils.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/SetProperties.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/SortUtils.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/TempFiles.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/Update.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/UpdateAction.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/UpdateCallback.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/UpdatePair.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/UpdateProduce.cpp"
    "${SEVENZIP_CPP_DIR}/UI/Common/WorkDir.cpp"
    "${SEVENZIP_CPP_DIR}/Common/FilePathAutoRename.cpp"
    "${SEVENZIP_ROOT_DIR}/Common/Wildcard.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/DLL.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/ErrorMsg.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/FileDir.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/FileFind.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/FileIO.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/FileLink.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/FileName.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/FileSystem.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/PropVariant.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/PropVariantConv.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/System.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/SystemInfo.cpp"
    "${SEVENZIP_ROOT_DIR}/Windows/TimeUtils.cpp"
    "${SEVENZIP_ROOT_DIR}/Common/MyWindows.cpp"
    "${SEVENZIP_CPP_DIR}/Common/FileStreams.cpp"
    "${SEVENZIP_CPP_DIR}/Common/LimitedStreams.cpp"
    "${SEVENZIP_CPP_DIR}/Common/ProgressUtils.cpp"
    "${SEVENZIP_CPP_DIR}/Common/StreamUtils.cpp"
    "${SEVENZIP_CPP_DIR}/Common/StreamObjects.cpp"
)
target_include_directories(sevenzip_agent PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP"
    "${SEVENZIP_CPP_DIR}"
)
target_compile_definitions(sevenzip_agent PUBLIC Z7_EXTERNAL_CODECS)
target_link_libraries(sevenzip_agent PUBLIC sevenzip_core)

qt_add_executable(7zqt
    main.cpp
    FileManagerWindow.cpp
    FileManagerWindow.h
    SevenZipBackend.cpp
    SevenZipBackend.h
)

target_include_directories(7zqt PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/7zip/CPP")
target_link_libraries(7zqt PRIVATE Qt6::Widgets Qt6::Concurrent sevenzip_agent)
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
    target_link_libraries(7zqt_backend_tests PRIVATE Qt6::Core sevenzip_agent)
    add_custom_command(TARGET 7zqt_backend_tests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${SEVENZIP_LIBRARY}" "$<TARGET_FILE_DIR:7zqt_backend_tests>/7z.so"
        VERBATIM
    )
    add_test(NAME sevenzip-backend COMMAND 7zqt_backend_tests)
endif()
