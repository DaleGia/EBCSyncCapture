cmake_minimum_required(VERSION 3.18...4.5)

project(EBCSyncCapture VERSION 0.2.0 LANGUAGES C CXX)

include(CTest)

option(EBC_BUILD_APP "Build the camera application" ON)
option(EBC_BUILD_DESKTOP "Enable the Qt 6 Widgets desktop frontend" ON)
option(EBC_BUILD_CAMERA_TOOLS "Build headless camera diagnostics" ON)
option(EBC_BUILD_OFFLINE "Build hardware-independent processing and recording tests" ON)

set(CMAKE_CXX_EXTENSIONS OFF)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

add_library(ebc_timing INTERFACE)
target_compile_features(ebc_timing INTERFACE cxx_std_17)
target_include_directories(ebc_timing INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_library(ebc_acquisition INTERFACE)
target_compile_features(ebc_acquisition INTERFACE cxx_std_17)
target_include_directories(ebc_acquisition INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_library(ebc_json INTERFACE)
target_compile_features(ebc_json INTERFACE cxx_std_17)
find_package(nlohmann_json 3.10 QUIET CONFIG)
set(EBC_OPENEB_JSON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/openeb/utils/cpp/3rdparty/json" CACHE PATH "Fallback directory for nlohmann JSON")
if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(ebc_json INTERFACE nlohmann_json::nlohmann_json)
elseif(EXISTS "${EBC_OPENEB_JSON_DIR}/nlohmann/json.hpp")
    target_include_directories(ebc_json INTERFACE "${EBC_OPENEB_JSON_DIR}")
else()
    message(FATAL_ERROR "JSON headers are required. Install nlohmann-json3-dev or initialize the OpenEB submodule.")
endif()

find_package(Threads REQUIRED)

add_executable(ebc_replay_bias_log tools/replay_bias_log.cpp)
target_link_libraries(ebc_replay_bias_log PRIVATE ebc_acquisition ebc_json Threads::Threads)
target_compile_options(ebc_replay_bias_log PRIVATE -Wall -Wextra -Wpedantic)
install(TARGETS ebc_replay_bias_log RUNTIME DESTINATION bin)

if(BUILD_TESTING)
    add_executable(ebc_timing_test tests/timing_test.cpp)
    target_link_libraries(ebc_timing_test PRIVATE ebc_timing)
    target_compile_options(ebc_timing_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME timing_model COMMAND ebc_timing_test)

    add_executable(ebc_lifecycle_test tests/lifecycle_test.cpp)
    target_link_libraries(ebc_lifecycle_test PRIVATE ebc_acquisition)
    target_compile_options(ebc_lifecycle_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME acquisition_lifecycle COMMAND ebc_lifecycle_test)

    add_executable(ebc_event_transport_test tests/event_transport_test.cpp)
    target_link_libraries(ebc_event_transport_test PRIVATE ebc_acquisition Threads::Threads)
    target_compile_options(ebc_event_transport_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME event_transport COMMAND ebc_event_transport_test)

    add_executable(ebc_performance_monitor_test tests/performance_monitor_test.cpp)
    target_link_libraries(ebc_performance_monitor_test PRIVATE ebc_acquisition Threads::Threads)
    target_compile_options(ebc_performance_monitor_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME performance_monitor COMMAND ebc_performance_monitor_test)

    add_executable(ebc_recording_session_test tests/recording_session_test.cpp)
    target_link_libraries(ebc_recording_session_test PRIVATE ebc_acquisition Threads::Threads)
    target_compile_options(ebc_recording_session_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME recording_session COMMAND ebc_recording_session_test)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(ebc_recording_enospc_test tests/recording_enospc_test.cpp)
        target_link_libraries(ebc_recording_enospc_test PRIVATE ebc_acquisition Threads::Threads)
        target_compile_options(ebc_recording_enospc_test PRIVATE -Wall -Wextra -Wpedantic)
        add_test(NAME recording_enospc COMMAND bash
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_recording_enospc.sh"
            $<TARGET_FILE:ebc_recording_enospc_test>)
        set_tests_properties(recording_enospc PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 15)
    endif()

    add_executable(ebc_replay_test tests/replay_test.cpp)
    target_link_libraries(ebc_replay_test PRIVATE ebc_acquisition Threads::Threads)
    target_compile_options(ebc_replay_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME deterministic_replay COMMAND ebc_replay_test)

    add_executable(ebc_bias_controller_test tests/bias_controller_test.cpp)
    target_link_libraries(ebc_bias_controller_test PRIVATE ebc_acquisition ebc_json Threads::Threads)
    target_compile_options(ebc_bias_controller_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME automatic_bias_controller COMMAND ebc_bias_controller_test)

    add_executable(ebc_spatiotemporal_detector_test tests/spatiotemporal_detector_test.cpp)
    target_link_libraries(ebc_spatiotemporal_detector_test PRIVATE ebc_acquisition)
    target_compile_options(ebc_spatiotemporal_detector_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME spatiotemporal_detector COMMAND ebc_spatiotemporal_detector_test)

    add_executable(ebc_detection_profile_test tests/detection_profile_test.cpp)
    target_link_libraries(ebc_detection_profile_test PRIVATE ebc_acquisition ebc_json)
    target_compile_options(ebc_detection_profile_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME detection_profiles COMMAND ebc_detection_profile_test)

    add_executable(ebc_triggered_windows_test tests/triggered_windows_test.cpp)
    target_link_libraries(ebc_triggered_windows_test PRIVATE ebc_acquisition)
    target_compile_options(ebc_triggered_windows_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME triggered_unfiltered_windows COMMAND ebc_triggered_windows_test)

    add_executable(ebc_live_science_test tests/live_science_test.cpp)
    target_link_libraries(ebc_live_science_test PRIVATE ebc_acquisition)
    target_compile_options(ebc_live_science_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME live_science_pipeline COMMAND ebc_live_science_test)

    add_executable(ebc_lunar_flash_test tests/lunar_flash_test.cpp)
    target_link_libraries(ebc_lunar_flash_test PRIVATE ebc_acquisition)
    target_compile_options(ebc_lunar_flash_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME lunar_flash_confirmation COMMAND ebc_lunar_flash_test)

    add_executable(ebc_meteor_tracker_test tests/meteor_tracker_test.cpp)
    target_link_libraries(ebc_meteor_tracker_test PRIVATE ebc_acquisition)
    target_compile_options(ebc_meteor_tracker_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME meteor_tracking COMMAND ebc_meteor_tracker_test)

    add_executable(ebc_pps_sync_test tests/pps_sync_test.cpp PPSSync.cpp)
    target_compile_features(ebc_pps_sync_test PRIVATE cxx_std_17)
    target_compile_options(ebc_pps_sync_test PRIVATE -Wall -Wextra -Wpedantic)
    target_include_directories(ebc_pps_sync_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(ebc_pps_sync_test PRIVATE ebc_timing Threads::Threads)
    add_test(NAME pps_sync_integration COMMAND ebc_pps_sync_test)
endif()

if(EBC_BUILD_OFFLINE)
    add_subdirectory(offline)

    add_executable(ebc_detection_bench tools/detection_bench.cpp)
    target_link_libraries(ebc_detection_bench PRIVATE ebc_acquisition)
    target_compile_options(ebc_detection_bench PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(EBC_BUILD_APP)
    find_package(GPSD REQUIRED)
    find_package(OpenCV REQUIRED COMPONENTS core imgproc)
    find_package(HDF5 REQUIRED COMPONENTS C HL)

    if(EBC_BUILD_DESKTOP)
        find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets)
    endif()

    # OpenEB 4.6 generates a SamePatchVersion package configuration, so a
    # two-component request (4.6) is rejected even by 4.6.2. Keep this exact
    # version aligned with the pinned OpenEB submodule and IDS HAL ABI.
    find_package(MetavisionSDK 4.6.2 EXACT REQUIRED COMPONENTS core driver)
endif()

if(EBC_BUILD_CAMERA_TOOLS)
    find_package(MetavisionHAL 4.6.2 EXACT REQUIRED)

    add_executable(ebc_validate_raw tools/validate_raw.cpp)
    target_link_libraries(ebc_validate_raw PRIVATE ebc_acquisition ebc_json Metavision::HAL_discovery)
    target_compile_options(ebc_validate_raw PRIVATE -Wall -Wextra -Wpedantic)

    add_executable(ebc_camera_info tools/camera_info.cpp)
    target_compile_features(ebc_camera_info PRIVATE cxx_std_17)
    target_link_libraries(ebc_camera_info PRIVATE Metavision::HAL_discovery)
    target_compile_options(ebc_camera_info PRIVATE -Wall -Wextra -Wpedantic)

    add_executable(ebc_camera_recording_test tools/camera_recording_test.cpp)
    target_compile_features(ebc_camera_recording_test PRIVATE cxx_std_17)
    target_link_libraries(ebc_camera_recording_test PRIVATE Metavision::HAL_discovery ebc_acquisition)
    target_compile_options(ebc_camera_recording_test PRIVATE -Wall -Wextra -Wpedantic)

    add_executable(ebc_camera_bias_sweep tools/camera_bias_sweep.cpp)
    target_compile_features(ebc_camera_bias_sweep PRIVATE cxx_std_17)
    target_link_libraries(ebc_camera_bias_sweep PRIVATE Metavision::HAL_discovery)
    target_compile_options(ebc_camera_bias_sweep PRIVATE -Wall -Wextra -Wpedantic)

    add_executable(ebc_raw_replay tools/raw_replay.cpp)
    target_compile_features(ebc_raw_replay PRIVATE cxx_std_17)
    target_link_libraries(ebc_raw_replay PRIVATE
        ebc_acquisition Threads::Threads Metavision::HAL_discovery)
    target_compile_options(ebc_raw_replay PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(EBC_BUILD_APP)
    execute_process(
        COMMAND git rev-parse --git-path logs/HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE EBC_GIT_HEAD_LOG
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(EBC_GIT_HEAD_LOG)
        get_filename_component(EBC_GIT_HEAD_LOG "${EBC_GIT_HEAD_LOG}" ABSOLUTE
            BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
        if(EXISTS "${EBC_GIT_HEAD_LOG}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${EBC_GIT_HEAD_LOG}")
        endif()
    endif()
    execute_process(
        COMMAND git rev-parse --verify HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE EBC_GIT_COMMIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT EBC_GIT_COMMIT)
        set(EBC_GIT_COMMIT "unknown")
    endif()
    add_executable(EBCSyncCapture
        EBCSyncCapture.cpp
        PPSSync.cpp
        GNSS.cpp)
    target_compile_features(EBCSyncCapture PRIVATE cxx_std_17)
    target_compile_options(EBCSyncCapture PRIVATE -Wall -Wextra -Wpedantic)
    if(EBC_BUILD_DESKTOP)
        target_sources(EBCSyncCapture PRIVATE src/desktop/qt_observation.cpp)
        target_link_libraries(EBCSyncCapture PRIVATE Qt6::Widgets)
        target_compile_definitions(EBCSyncCapture PRIVATE EBC_BUILD_DESKTOP=1 QT_NO_KEYWORDS)
    endif()
    target_compile_definitions(EBCSyncCapture PRIVATE
        EBC_GIT_COMMIT="${EBC_GIT_COMMIT}")
    target_link_libraries(EBCSyncCapture PRIVATE
        ebc_timing
        ebc_acquisition
        ebc_json
        Threads::Threads
        GPSD::GPSD
        MetavisionSDK::core
        MetavisionSDK::driver
        opencv_core
        opencv_imgproc
        ${HDF5_HL_LIBRARIES}
        ${HDF5_LIBRARIES})
    target_include_directories(EBCSyncCapture PRIVATE ${HDF5_INCLUDE_DIRS})

    add_executable(ebc_profile_replay tools/profile_replay.cpp)
    target_link_libraries(ebc_profile_replay PRIVATE ebc_acquisition ebc_json
        Threads::Threads MetavisionSDK::driver ${HDF5_HL_LIBRARIES} ${HDF5_LIBRARIES})
    target_include_directories(ebc_profile_replay PRIVATE ${HDF5_INCLUDE_DIRS})
    target_compile_options(ebc_profile_replay PRIVATE -Wall -Wextra -Wpedantic)
    add_executable(ebc_storage_bench tools/storage_bench.cpp)
    target_link_libraries(ebc_storage_bench PRIVATE ebc_acquisition Threads::Threads
        MetavisionSDK::driver ${HDF5_HL_LIBRARIES} ${HDF5_LIBRARIES})
    target_include_directories(ebc_storage_bench PRIVATE ${HDF5_INCLUDE_DIRS})
    target_compile_options(ebc_storage_bench PRIVATE -Wall -Wextra -Wpedantic)

    if(BUILD_TESTING AND EBC_BUILD_DESKTOP AND EBC_BUILD_OFFLINE)
        find_package(Python REQUIRED COMPONENTS Interpreter)
        foreach(validation IN ITEMS modes rearm reconnect pps replay mask)
            add_test(NAME desktop_${validation} COMMAND "${Python_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/offline/validate_hdf5_rearm.py"
                $<TARGET_FILE:EBCSyncCapture> $<TARGET_FILE:ebc_storage_bench>
                --offline-source --case "${validation}" --delay 200
                --pid-replay $<TARGET_FILE:ebc_replay_bias_log>)
            set_tests_properties(desktop_${validation} PROPERTIES TIMEOUT 60
                RESOURCE_LOCK desktop_replay
                ENVIRONMENT "QT_QPA_PLATFORM=offscreen;OPENBLAS_NUM_THREADS=1")
        endforeach()
    endif()

endif()

if(EBC_BUILD_APP)
    install(TARGETS EBCSyncCapture ebc_profile_replay ebc_storage_bench RUNTIME DESTINATION bin)
endif()
if(EBC_BUILD_CAMERA_TOOLS)
    install(TARGETS ebc_camera_info ebc_camera_recording_test ebc_camera_bias_sweep ebc_raw_replay ebc_validate_raw
        RUNTIME DESTINATION bin)
endif()
