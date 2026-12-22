cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
endif()
project(vitrina C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(TITLE_ID "VTRN00001")
set(UPDATER_ID "VTRN00002")
set(REPO "pilikan/Vitrina" CACHE STRING "GitHub repository whose releases are the updates")
set(PLUGIN_VERSION "3")                 # raise it when plugin.c changes: the settings then ask for a restart
file(STRINGS VERSION VERSION)           # 1.2: released as v1.2, APP_VER 01.02
string(REPLACE "." ";" V ${VERSION})
list(GET V 0 MAJOR)
list(GET V 1 MINOR)
math(EXPR VERSION_NUMBER "${MAJOR} * 100 + ${MINOR}")
string(REGEX REPLACE "^(.)$" "0\\1" MAJOR ${MAJOR})
string(REGEX REPLACE "^(.)$" "0\\1" MINOR ${MINOR})
set(APP_VER "${MAJOR}.${MINOR}")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -O2 -std=gnu11 -ffast-math -ffunction-sections -fdata-sections")

add_executable(vitrina src/main.c src/library.c src/art.c src/text.c src/settings.c src/panel.c src/system.c src/update.c)
target_compile_definitions(vitrina PRIVATE TITLE_ID="${TITLE_ID}" UPDATER_ID="${UPDATER_ID}" REPO="${REPO}"
  VERSION="${VERSION}" VERSION_NUMBER=${VERSION_NUMBER} PLUGIN_VERSION="${PLUGIN_VERSION}")
target_include_directories(vitrina PRIVATE ${VITASDK}/arm-vita-eabi/include/freetype2)
target_link_options(vitrina PRIVATE -Wl,--gc-sections)
target_link_libraries(vitrina vita2d freetype png16 jpeg bz2 curl ssl crypto zstd z pthread m
  SceNet_stub SceNetCtl_stub   SceAppUtil_stub SceIme_stub SceDisplay_stub SceGxm_stub SceSysmodule_stub SceCtrl_stub SceTouch_stub SceCommonDialog_stub
  SceAppMgr_stub SceRtc_stub ScePower_stub ScePromoterUtil_stub_weak ScePgf_stub ScePvf_stub)

vita_create_self(eboot.bin vitrina UNSAFE)   # UNSAFE: reads ux0:app and ur0:appmeta

add_subdirectory(updater)               # a scope of its own: the vita_ macros leave their settings behind

add_executable(vitrina_plugin plugin/plugin.c)
target_compile_definitions(vitrina_plugin PRIVATE TITLE_ID="${TITLE_ID}" UPDATER_ID="${UPDATER_ID}" PLUGIN_VERSION="${PLUGIN_VERSION}")
target_link_options(vitrina_plugin PRIVATE -nostdlib)
target_link_libraries(vitrina_plugin taihen_stub ScePower_stub SceCtrl_stub SceAppMgr_stub SceIofilemgr_stub SceLibKernel_stub SceKernelThreadMgr_stub gcc)
vita_create_self(vitrina.suprx vitrina_plugin CONFIG ${CMAKE_SOURCE_DIR}/plugin/plugin.yml UNSAFE)

set(FILES FILE ${CMAKE_BINARY_DIR}/vitrina.suprx assets/vitrina.suprx FILE ${CMAKE_BINARY_DIR}/updater/updater.vpk assets/updater.vpk)
foreach(f assets/cacert.pem assets/head.bin assets/updater-head.bin assets/kinds.txt assets/Inter-Regular.ttf assets/Inter-Bold.ttf assets/NotoSansJP-Subset.otf assets/Inter-OFL.txt assets/NotoSansJP-OFL.txt
    sce_sys/icon0.png sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/template.xml)
  list(APPEND FILES FILE ${CMAKE_SOURCE_DIR}/${f} ${f})
endforeach()
vita_create_vpk(Vitrina.vpk ${TITLE_ID} eboot.bin VERSION ${APP_VER} NAME "Vitrina" ${FILES})
