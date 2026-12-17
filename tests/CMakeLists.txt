if (NOT SS4S_ENABLE_TESTS)
    return()
endif ()

enable_testing()

message(STATUS "Configuring SS4S tests")
set(TEST_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../include ${CMAKE_CURRENT_SOURCE_DIR}/../src)
set(TEST_LIBRARIES pthread)

function(ss4s_add_test NAME)
    cmake_parse_arguments(TEST "" "" "SOURCES;ARGS;LIBRARIES" ${ARGN})
    set(SS4S_TEST_CASE "ss4s_test_${NAME}")
    add_executable(${SS4S_TEST_CASE} ${TEST_SOURCES})
    add_test(${NAME} ${SS4S_TEST_CASE} ${TEST_ARGS})
    target_include_directories(${SS4S_TEST_CASE} PRIVATE ${TEST_INCLUDES})
    target_link_libraries(${SS4S_TEST_CASE} PRIVATE ss4s ${TEST_LIBRARIES})
    set_target_properties(${SS4S_TEST_CASE} PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH_USE_LINK_PATH TRUE
            INSTALL_RPATH "${SS4S_MODULE_LIBRARY_OUTPUT_DIRECTORY}")
    set_tests_properties(${NAME} PROPERTIES SKIP_RETURN_CODE 127)
    set(SS4S_TEST_CASE ${SS4S_TEST_CASE} PARENT_SCOPE)
endfunction()

configure_file(../samples/av-threaded/sample.pcm ${CMAKE_CURRENT_BINARY_DIR} COPYONLY)
configure_file(../samples/av-threaded/sample.h264 ${CMAKE_CURRENT_BINARY_DIR} COPYONLY)

ss4s_add_test(initialization SOURCES test_initialization.c)

ss4s_add_test(feed_guard SOURCES test_feed_guard.c)

add_executable(ss4s_test_feed_guard_broadcast test_feed_guard_broadcast.c ../src/feed_guard.c)
add_test(feed_guard_broadcast ss4s_test_feed_guard_broadcast)
target_include_directories(ss4s_test_feed_guard_broadcast PRIVATE ${TEST_INCLUDES})
target_link_libraries(ss4s_test_feed_guard_broadcast PRIVATE ${TEST_LIBRARIES})
set_tests_properties(feed_guard_broadcast PROPERTIES SKIP_RETURN_CODE 127)

if (TARGET ss4s-module-ndl-webos5)
    add_executable(ss4s_test_ndl_webos5_audio
            test_ndl_webos5_audio.c
            ../modules/webos/ndl/webos5/ndl_audio.c)
    add_test(ndl_webos5_audio ss4s_test_ndl_webos5_audio)
    target_include_directories(ss4s_test_ndl_webos5_audio PRIVATE
            ${TEST_INCLUDES}
            ${CMAKE_CURRENT_SOURCE_DIR}/../modules/webos/ndl/webos5
            ${CMAKE_CURRENT_SOURCE_DIR}/../modules/interface/include)
    target_include_directories(ss4s_test_ndl_webos5_audio SYSTEM PRIVATE ${NDL_DIRECTMEDIA_INCLUDE_DIRS})
    target_compile_definitions(ss4s_test_ndl_webos5_audio PRIVATE NDL_DIRECTMEDIA_API_VERSION=2 _GNU_SOURCE)
    target_link_libraries(ss4s_test_ndl_webos5_audio PRIVATE ${TEST_LIBRARIES} dl)
    set_tests_properties(ndl_webos5_audio PROPERTIES SKIP_RETURN_CODE 127)
endif ()

ss4s_add_test(video_concurrent_lifecycle_dummy SOURCES test_video_concurrent_lifecycle.c ARGS dummy)

ss4s_add_test(pcm_playback_sdl SOURCES test_pcm_playback.c ARGS sdl)
ss4s_add_test(pcm_playback_alsa SOURCES test_pcm_playback.c ARGS alsa)
ss4s_add_test(pcm_playback_pulse SOURCES test_pcm_playback.c ARGS pulse)

ss4s_add_test(pcm_playback_mmal SOURCES test_h264_playback.c ARGS mmal)

ss4s_add_test(h264_playback_lgnc SOURCES test_h264_playback.c ARGS lgnc)