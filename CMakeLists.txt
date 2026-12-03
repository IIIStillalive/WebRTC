cmake_minimum_required(VERSION 3.20)
option(RTC_ENABLE_BROWSER_VIDEO "Enable the libdatachannel H.264 receiver" OFF)
if(RTC_ENABLE_BROWSER_VIDEO)
    list(APPEND VCPKG_MANIFEST_FEATURES browser-video)
    list(REMOVE_DUPLICATES VCPKG_MANIFEST_FEATURES)
endif()
project(rtc_video_engine LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(glfw3 CONFIG REQUIRED)
find_package(glad CONFIG REQUIRED)
find_package(FFMPEG REQUIRED)
find_package(OpenGL REQUIRED)
find_package(Threads REQUIRED)

# Network layer as a static library: no FFmpeg/GL dependencies, so Phase 5 unit
# tests can link RTP parsing, depacketization and the jitter buffer directly.
add_library(rtc_network STATIC
    src/network/h264_depacketizer.cpp
    src/network/jitter_buffer.cpp
    src/network/rtp_packet.cpp
    src/network/rtp_source.cpp
    src/network/rtcp_feedback.cpp
    src/network/rtcp_sender_report.cpp
    src/network/rtp_pcmu_track.cpp
    src/network/udp_receiver.cpp
)
target_include_directories(rtc_network PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
if(MSVC)
    target_compile_options(rtc_network PRIVATE /utf-8 /W4 /permissive-)
endif()
if(WIN32)
    target_link_libraries(rtc_network PUBLIC ws2_32)
endif()

add_executable(rtc_video_engine
    src/main.cpp
    src/app/rtc_client.cpp
    src/app/rtc_client_loops.cpp
    src/audio/pcm_output.cpp
    src/codec/video_decoder.cpp
    src/codec/static_frame_decoder.cpp
    src/renderer/gl_renderer.cpp
    src/renderer/shader.cpp
)

if(RTC_ENABLE_BROWSER_VIDEO)
    find_package(LibDataChannel 0.24.6 EXACT CONFIG REQUIRED)
    target_sources(rtc_video_engine PRIVATE src/network/webrtc_receiver.cpp)
    target_link_libraries(rtc_video_engine PRIVATE LibDataChannel::LibDataChannel)
    target_compile_definitions(rtc_video_engine PRIVATE RTC_BROWSER_VIDEO=1)
endif()

target_include_directories(rtc_video_engine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(rtc_video_engine SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})

target_link_libraries(rtc_video_engine PRIVATE
    rtc_network
    glfw
    glad::glad
    OpenGL::GL
    Threads::Threads
    ${FFMPEG_LIBRARIES}
)
if(WIN32)
    target_link_libraries(rtc_video_engine PRIVATE winmm dxgi)
endif()

if(MSVC)
    target_compile_options(rtc_video_engine PRIVATE /utf-8 /W4 /permissive-)
endif()

# Phase 1 verification helper: dumps decoded YUV planes to PGM files.
add_executable(dump_first_frame
    tools/dump_first_frame.cpp
    src/codec/static_frame_decoder.cpp
)
target_include_directories(dump_first_frame PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(dump_first_frame SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_libraries(dump_first_frame PRIVATE ${FFMPEG_LIBRARIES})
if(MSVC)
    target_compile_options(dump_first_frame PRIVATE /utf-8 /W4 /permissive-)
endif()

# Diagnostic helper: prints codec/size/time base of a media file.
add_executable(probe_media
    tools/probe_media.cpp
)
target_include_directories(probe_media PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(probe_media SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_libraries(probe_media PRIVATE ${FFMPEG_LIBRARIES})
if(MSVC)
    target_compile_options(probe_media PRIVATE /utf-8 /W4 /permissive-)
endif()

# Phase 3 verification helper: H.264 RTP test sender (no external ffmpeg.exe).
add_executable(rtp_sender
    tools/rtp_sender.cpp
)
target_include_directories(rtp_sender PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(rtp_sender SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_libraries(rtp_sender PRIVATE rtc_network ${FFMPEG_LIBRARIES} Threads::Threads)
if(WIN32)
    target_link_libraries(rtp_sender PRIVATE ws2_32)
endif()
if(MSVC)
    target_compile_options(rtp_sender PRIVATE /utf-8 /W4 /permissive-)
endif()

# Phase 2 verification helper: builds a clip that changes resolution mid-stream.
add_executable(make_reschange_media
    tools/make_reschange_media.cpp
)
target_include_directories(make_reschange_media PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(make_reschange_media SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_libraries(make_reschange_media PRIVATE ${FFMPEG_LIBRARIES})
if(MSVC)
    target_compile_options(make_reschange_media PRIVATE /utf-8 /W4 /permissive-)
endif()

# Runtime assets live next to the executable so it can be launched from any cwd.
# Separate ALL target: POST_BUILD would only re-copy when the executable relinks.
add_custom_target(runtime_assets ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders
            $<TARGET_FILE_DIR:rtc_video_engine>/shaders
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_CURRENT_SOURCE_DIR}/assets/test.mp4
            $<TARGET_FILE_DIR:rtc_video_engine>/test.mp4
    COMMENT "Copying shaders and test asset"
)
add_dependencies(runtime_assets rtc_video_engine)

include(CTest)
if(BUILD_TESTING)
    add_executable(rtc_unit_tests tests/rtc_unit_tests.cpp)
    target_link_libraries(rtc_unit_tests PRIVATE rtc_network Threads::Threads)
    if(MSVC)
        target_compile_options(rtc_unit_tests PRIVATE /utf-8 /W4 /permissive-)
    endif()
    foreach(test_case IN ITEMS jitter_order jitter_startup_wrap jitter_overflow rtp_restart rtcp_feedback
                               rtcp_sender_report
                               rtp_pcmu_track
                               av_sync_policy
                               h264_assembly h264_recovery queue_close)
        add_test(NAME ${test_case} COMMAND rtc_unit_tests ${test_case})
        set_tests_properties(${test_case} PROPERTIES TIMEOUT 10)
    endforeach()
    add_executable(rtc_decoder_tests tests/rtc_decoder_tests.cpp src/codec/video_decoder.cpp)
    target_include_directories(rtc_decoder_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_include_directories(rtc_decoder_tests SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(rtc_decoder_tests PRIVATE ${FFMPEG_LIBRARIES})
    if(WIN32)
        target_link_libraries(rtc_decoder_tests PRIVATE dxgi)
    endif()
    if(MSVC)
        target_compile_options(rtc_decoder_tests PRIVATE /utf-8 /W4 /permissive-)
    endif()
    add_test(NAME decoder_conversion_pts COMMAND rtc_decoder_tests)
    set_tests_properties(decoder_conversion_pts PROPERTIES TIMEOUT 10)
endif()
