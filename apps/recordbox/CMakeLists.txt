cmake_minimum_required(VERSION 3.19)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Board-specific config (applied after the SDK board overlay.conf).
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${BOARD}.conf)
    list(APPEND CONFIG_FILES ${BOARD}.conf)
    message(STATUS "Added app board config: ${BOARD}.conf")
endif()

find_package(listenai-cmake REQUIRED HINTS $ENV{ARCS_BASE})

project(recordbox)

listenai_add_executable(${PROJECT_NAME})

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/index.html)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/index.html" PAGE HEX)
string(REGEX REPLACE "(..)" "0x\\1," PAGE "${PAGE}")
file(WRITE "${CMAKE_BINARY_DIR}/page.h" "static const char page_html[] = {${PAGE}0};")
target_include_directories(${PROJECT_NAME} PRIVATE ${CMAKE_BINARY_DIR})

target_sources(${PROJECT_NAME} PRIVATE
    src/main.c
    src/app_usb.c
    src/usb_descriptors.c
    src/sys_ctrl.c
    src/recorder.c
    src/ui.c
    ../../apps-ui/assets/fonts/lv_font_notosans_cs_medium_14.c
    ../../apps-ui/assets/fonts/lv_font_rubik_bold_64_ascii.c
    src/portal.c
    src/cloud.c
    src/video.c
    ../arcs-mini/services/service_camera.c
    ../../src/utils/img_jpeg.c
    ../../src/middleware/button/lisa_btn.c
    ../../src/middleware/button/FlexibleButton/flexible_button.c
)

listenai_include_directories(
    src
    ../arcs-mini/services
    ../../src/utils
    ../../src/middleware/button
    ../../src/middleware/button/FlexibleButton
)

listenai_link_libraries(lsfs)
listenai_link_libraries(disk)
listenai_link_libraries(elmfat)
listenai_link_libraries(m)

# The stock Mini3 partition table flashes ${BUILD_DIR}/arcs-mini.bin for the
# app partition, so keep a copy under that name for adb_download.ps1.
# NOTE: mkhdr (boot header patcher) is a separate target that runs after the
# executable's POST_BUILD steps, so the copy must hook on mkhdr's POST_BUILD.
add_custom_command(TARGET mkhdr POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
        ${CMAKE_BINARY_DIR}/${PROJECT_NAME}.bin
        ${CMAKE_BINARY_DIR}/arcs-mini.bin
)
