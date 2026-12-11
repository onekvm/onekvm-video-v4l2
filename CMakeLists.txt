cmake_minimum_required(VERSION 3.16)

project(onekvm_generic_v4l2 LANGUAGES C)

option(BUILD_TESTING "Build host-side unit tests" OFF)
include(CTest)
include(GNUInstallDirs)

find_package(PkgConfig REQUIRED)
pkg_check_modules(X264 REQUIRED IMPORTED_TARGET x264)
find_package(Threads REQUIRED)

function(onekvm_enable_warnings target)
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANGUAGE:C>:-Wall>
        $<$<COMPILE_LANGUAGE:C>:-Wextra>
        $<$<COMPILE_LANGUAGE:C>:-Wpedantic>)
endfunction()

add_library(v4l2 SHARED
    src/jpeg_encode.c
    src/onekvm_video_backend.c
    src/v4l2_transform.c
    src/v4l2_source.c
    src/v4l2_m2m_encoder.c
    src/x264_encoder.c)

target_include_directories(v4l2 PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(v4l2 PRIVATE c_std_11)
target_compile_definitions(v4l2 PRIVATE _GNU_SOURCE)
onekvm_enable_warnings(v4l2)
target_link_libraries(v4l2 PRIVATE PkgConfig::X264 Threads::Threads m)
target_link_options(v4l2 PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/onekvm_backend.map")
set_property(TARGET v4l2 APPEND PROPERTY
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/onekvm_backend.map")
set_target_properties(v4l2 PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS ON
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    PREFIX ""
    OUTPUT_NAME "v4l2"
    POSITION_INDEPENDENT_CODE ON)

set(ONEKVM_VIDEO_BACKEND_INSTALL_DIR
    "${CMAKE_INSTALL_LIBDIR}/onekvm/video-backends"
    CACHE STRING "Install directory for OneKVM video backend DSOs")
install(TARGETS v4l2
    LIBRARY DESTINATION "${ONEKVM_VIDEO_BACKEND_INSTALL_DIR}")
install(FILES packaging/onekvm/generic-v4l2-device-backend.json
    DESTINATION "${CMAKE_INSTALL_DATADIR}/onekvm/device-backends"
    RENAME generic-v4l2.json)
install(FILES packaging/onekvm/generic-v4l2-system-plugin.json
    DESTINATION "${CMAKE_INSTALL_DATADIR}/onekvm/system-plugins"
    RENAME generic-v4l2-device.json)
install(FILES include/onekvm/video_backend_v1.h include/onekvm/v4l2_transform.h
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/onekvm")

if(BUILD_TESTING)
    function(onekvm_add_backend_test name source)
        add_executable(${name} ${source})
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_compile_features(${name} PRIVATE c_std_11)
        target_compile_definitions(${name} PRIVATE _GNU_SOURCE)
        onekvm_enable_warnings(${name})
        target_link_libraries(${name} PRIVATE ${CMAKE_DL_LIBS})
        add_dependencies(${name} v4l2)
        add_test(NAME ${name} COMMAND ${name} $<TARGET_FILE:v4l2>)
    endfunction()

    onekvm_add_backend_test(abi-smoke tests/abi-smoke.c)
    onekvm_add_backend_test(x264-encode-test tests/x264-encode-test.c)
    onekvm_add_backend_test(mjpeg-encode-test tests/mjpeg-encode-test.c)
    onekvm_add_backend_test(vivid-capture-test tests/vivid-capture-test.c)
endif()
