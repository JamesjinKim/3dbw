# IIS3DWB Vibration Sensor Project for ESP32-S3
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# ---- 펌웨어 버전: "<version.txt>+<커밋 7자리>[-dirty]" (예: 1.0.0+4520c49) ----
# 센서 HELLO 의 fw · 부팅 로그 'App version' · sht-gw manifest 의 app_version 이 모두 이 값이다.
# 번호(version.txt)는 사람이 올린다: 고친 것 x.y.Z · 기능 x.Y.0 · USB 로 다시 구워야 하는 변경(파티션 등) X.0.0.
# ESP-IDF 기본값(git describe --tags)을 쓰지 않는 이유: 고객 태그(vn-…, sht-gw-…-fw)가 조상에 있으면
# 'sht-gw-2026-11-10-fw-5-g1372e60' 처럼 되고 32자 칸(esp_app_desc_t.version)에서 잘린다.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/version.txt" FW_BASE_VER LIMIT_COUNT 1)
string(STRIP "${FW_BASE_VER}" FW_BASE_VER)
if(NOT FW_BASE_VER MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "version.txt 는 X.Y.Z 여야 합니다: '${FW_BASE_VER}'")
endif()
find_package(Git QUIET)
set(FW_GIT_REV "nogit")
set(FW_GIT_DIRTY "")
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/.git")
    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --short=7 HEAD
                    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
                    OUTPUT_VARIABLE FW_GIT_REV OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND ${GIT_EXECUTABLE} status --porcelain --untracked-files=no
                    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
                    OUTPUT_VARIABLE FW_GIT_STATUS OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(FW_GIT_STATUS)
        set(FW_GIT_DIRTY "-dirty")
    endif()
    # 커밋·스테이징·버전 번호가 바뀌면 다시 구성해 버전 문자열이 낡지 않게 한다.
    # .git/logs/HEAD 는 커밋·amend·체크아웃마다 바뀐다 (HEAD·index 만 보면 amend 뒤에 옛 커밋이 남았다 — 2026-12-02)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 "${CMAKE_CURRENT_LIST_DIR}/.git/HEAD" "${CMAKE_CURRENT_LIST_DIR}/.git/index")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/.git/logs/HEAD")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/.git/logs/HEAD")
    endif()
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/version.txt")
set(PROJECT_VER "${FW_BASE_VER}+${FW_GIT_REV}${FW_GIT_DIRTY}")
message(STATUS "펌웨어 버전: ${PROJECT_VER}")

# 프로젝트명이 산출물 이름을 결정한다 → build/iis3dwb.bin / .elf / .map
# (과거 이름은 tsl2591_sensor 였다. 배포 문서가 build/<이름>.bin 을 참조하므로
#  이 값을 바꾸면 그 경로들도 함께 갱신해야 한다)
project(iis3dwb)
