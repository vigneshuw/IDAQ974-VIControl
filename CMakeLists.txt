cmake_minimum_required(VERSION 3.20)

if(CMAKE_HOST_WIN32)
    set(VCPKG_TARGET_TRIPLET "x64-windows" CACHE STRING "Target triplet for vcpkg")
endif()

project(VI_AutoAcq LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(cppzmq CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Threads REQUIRED)

add_library(vi_daq STATIC
        src/acquisition_mode.h
        src/idaq_interface.cpp
        src/idaq_interface.h
        src/zmq_data_streamer.cpp
        src/zmq_data_streamer.h)

target_compile_features(vi_daq PUBLIC cxx_std_20)
target_include_directories(vi_daq PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")

if(WIN32)
    target_compile_definitions(vi_daq PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_path(DAQNAVI_INCLUDE_DIR bdaqctrl.h HINTS /opt/advantech/inc REQUIRED)
    find_library(DAQNAVI_LIBRARY biodaq HINTS /opt/advantech/libs REQUIRED)
    target_include_directories(vi_daq SYSTEM PUBLIC "${DAQNAVI_INCLUDE_DIR}")
    target_link_libraries(vi_daq PRIVATE "${DAQNAVI_LIBRARY}")
endif()
target_link_libraries(vi_daq PRIVATE
        cppzmq
        nlohmann_json::nlohmann_json
        Threads::Threads)

add_executable(VI_AutoAcq main.cpp)
target_link_libraries(VI_AutoAcq PRIVATE vi_daq)

include(CTest)

if(BUILD_TESTING)
    add_executable(zmq_data_streamer_test tests/zmq_data_streamer_test.cpp)
    target_link_libraries(zmq_data_streamer_test PRIVATE vi_daq cppzmq nlohmann_json::nlohmann_json)
    add_test(NAME zmq_data_streamer_test COMMAND zmq_data_streamer_test)
endif()

add_custom_command(TARGET VI_AutoAcq POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:VI_AutoAcq>/profile"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/profile/VI_daq_profile.xml"
                "$<TARGET_FILE_DIR:VI_AutoAcq>/profile/VI_daq_profile.xml"
        COMMENT "Copying the DAQNavi profile beside the executable")

# Documentation is optional so a machine only used to build/run the DAQ
# application does not need Doxygen installed.
find_package(Doxygen QUIET)

if(DOXYGEN_FOUND)
    set(DOXYGEN_CONFIG_FILE "${CMAKE_CURRENT_BINARY_DIR}/Doxyfile")
    configure_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/docs/Doxyfile.in"
            "${DOXYGEN_CONFIG_FILE}"
            @ONLY)

    add_custom_target(doxygen-docs
            COMMAND "${DOXYGEN_EXECUTABLE}" "${DOXYGEN_CONFIG_FILE}"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            COMMENT "Generating VI_AutoAcq Doxygen documentation"
            VERBATIM)
else()
    message(STATUS
            "Doxygen was not found; install it and reconfigure to enable the doxygen-docs target.")
endif()
