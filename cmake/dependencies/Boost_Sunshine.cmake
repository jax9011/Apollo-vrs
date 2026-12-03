#
# Loads the boost library giving the priority to the system package first, with a fallback to FetchContent.
#
include_guard(GLOBAL)

set(BOOST_VERSION "1.92.0")
set(BOOST_COMPONENTS
        filesystem
        locale
        log
        program_options
        system
)
# system is not used by Sunshine, but by Simple-Web-Server, added here for convenience

# algorithm, preprocessor, scope, and uuid are not used by Sunshine, but by libdisplaydevice, added here for convenience
if(WIN32)
    list(APPEND BOOST_COMPONENTS
            algorithm
            headers
            preprocessor
            scope
            uuid
    )
endif()

if(BOOST_USE_STATIC)
    set(Boost_USE_STATIC_LIBS ON)  # cmake-lint: disable=C0103
endif()

if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.30")
    cmake_policy(SET CMP0167 NEW)  # Get BoostConfig.cmake from upstream
endif()
find_package(Boost CONFIG ${BOOST_VERSION} EXACT COMPONENTS ${BOOST_COMPONENTS})
if(NOT Boost_FOUND)
    message(STATUS "Boost v${BOOST_VERSION} package not found in the system. Falling back to FetchContent.")
    include(FetchContent)

    if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
        cmake_policy(SET CMP0135 NEW)  # Avoid warning about DOWNLOAD_EXTRACT_TIMESTAMP in CMake 3.24
    endif()
    if (CMAKE_VERSION VERSION_GREATER_EQUAL "3.31.0")
        cmake_policy(SET CMP0174 NEW)  # Handle empty variables
    endif()

    # more components required for compiling boost targets
    list(APPEND BOOST_COMPONENTS
            asio
            crc
            format
            process
            property_tree)

    set(BOOST_ENABLE_CMAKE ON)

    # Limit boost to the required libraries only
    set(BOOST_INCLUDE_LIBRARIES ${BOOST_COMPONENTS})
    set(BOOST_URL "https://github.com/boostorg/boost/releases/download/boost-${BOOST_VERSION}/boost-${BOOST_VERSION}-cmake.tar.xz")  # cmake-lint: disable=C0301
    set(BOOST_HASH "SHA256=9bed76128d4e46755dbe818487788c6fceb6f72b378f4daa49b7e1e600d9088d")

    if(CMAKE_VERSION VERSION_LESS "3.24.0")
        FetchContent_Declare(
                Boost
                URL ${BOOST_URL}
                URL_HASH ${BOOST_HASH}
        )
    elseif(APPLE AND CMAKE_VERSION VERSION_GREATER_EQUAL "3.25.0")
        # add SYSTEM to FetchContent_Declare, this fails on debian bookworm
        FetchContent_Declare(
                Boost
                URL ${BOOST_URL}
                URL_HASH ${BOOST_HASH}
                SYSTEM  # requires CMake 3.25+
                OVERRIDE_FIND_PACKAGE  # requires CMake 3.24+, but we have a macro to handle it for other versions
        )
    elseif(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24.0")
        FetchContent_Declare(
                Boost
                URL ${BOOST_URL}
                URL_HASH ${BOOST_HASH}
                OVERRIDE_FIND_PACKAGE  # requires CMake 3.24+, but we have a macro to handle it for other versions
        )
    endif()

    FetchContent_GetProperties(Boost)
    if(NOT boost_POPULATED)
        cmake_policy(PUSH)
        if(POLICY CMP0169)
            cmake_policy(SET CMP0169 OLD)
        endif()
        FetchContent_Populate(Boost)
        cmake_policy(POP)
    endif()

    set(BOOST_LOCALE_CMAKE_FILE "${boost_SOURCE_DIR}/libs/locale/CMakeLists.txt")
    file(READ "${BOOST_LOCALE_CMAKE_FILE}" BOOST_LOCALE_CMAKE_CONTENT)
    set(BOOST_LOCALE_SOURCE_GROUP [=[source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/include/boost/locale" PREFIX "headers" FILES ${sources_inc})]=])
    set(BOOST_LOCALE_FIXED_SOURCE_GROUP [=[source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/include" PREFIX "headers" FILES ${sources_inc})]=])
    string(FIND "${BOOST_LOCALE_CMAKE_CONTENT}" "${BOOST_LOCALE_SOURCE_GROUP}" BOOST_LOCALE_SOURCE_GROUP_INDEX)
    if(NOT BOOST_LOCALE_SOURCE_GROUP_INDEX EQUAL -1)
        string(REPLACE "${BOOST_LOCALE_SOURCE_GROUP}" "${BOOST_LOCALE_FIXED_SOURCE_GROUP}"
                BOOST_LOCALE_CMAKE_CONTENT "${BOOST_LOCALE_CMAKE_CONTENT}")
        file(WRITE "${BOOST_LOCALE_CMAKE_FILE}" "${BOOST_LOCALE_CMAKE_CONTENT}")
    else()
        string(FIND "${BOOST_LOCALE_CMAKE_CONTENT}" "${BOOST_LOCALE_FIXED_SOURCE_GROUP}"
                BOOST_LOCALE_FIXED_SOURCE_GROUP_INDEX)
        if(BOOST_LOCALE_FIXED_SOURCE_GROUP_INDEX EQUAL -1)
            message(FATAL_ERROR "Could not apply the Boost.Locale CMake 4.5 source_group workaround.")
        endif()
    endif()

    add_subdirectory("${boost_SOURCE_DIR}" "${boost_BINARY_DIR}")
    if(DEFINED CMAKE_FIND_PACKAGE_REDIRECTS_DIR)
        set(BOOST_PACKAGE_REDIRECT [=[
set(Boost_FOUND TRUE)
set(Boost_VERSION "@BOOST_VERSION@")
foreach(_boost_component IN LISTS Boost_FIND_COMPONENTS)
    set(Boost_${_boost_component}_FOUND TRUE)
endforeach()
]=])
        string(CONFIGURE "${BOOST_PACKAGE_REDIRECT}" BOOST_PACKAGE_REDIRECT @ONLY)
        file(WRITE "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/boost-config.cmake"
                "${BOOST_PACKAGE_REDIRECT}")
        include(CMakePackageConfigHelpers)
        write_basic_package_version_file(
                "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/boost-config-version.cmake"
                VERSION "${BOOST_VERSION}"
                COMPATIBILITY AnyNewerVersion
        )
    endif()
    if(WIN32 AND NOT TARGET Boost::headers)
        add_library(Boost::headers INTERFACE IMPORTED GLOBAL)
        set_property(TARGET Boost::headers PROPERTY INTERFACE_INCLUDE_DIRECTORIES
                "${boost_SOURCE_DIR}/libs/headers/include")
    endif()
    set(FETCH_CONTENT_BOOST_USED TRUE)

    set(Boost_FOUND TRUE)  # cmake-lint: disable=C0103
    set(Boost_INCLUDE_DIRS  # cmake-lint: disable=C0103
            "$<BUILD_INTERFACE:${boost_SOURCE_DIR}/libs/headers/include>")

    if(WIN32)
        # Windows build is failing to create .h file in this directory
        file(MAKE_DIRECTORY ${boost_BINARY_DIR}/libs/log/src/windows)
    endif()

    set(Boost_LIBRARIES "")  # cmake-lint: disable=C0103
    foreach(component ${BOOST_COMPONENTS})
        list(APPEND Boost_LIBRARIES "Boost::${component}")
    endforeach()
endif()

message(STATUS "Boost include dirs: ${Boost_INCLUDE_DIRS}")
message(STATUS "Boost libraries: ${Boost_LIBRARIES}")
