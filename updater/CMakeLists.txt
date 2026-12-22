# No --gc-sections here: vita-elf-create crashes on the result.
add_executable(updater main.c)
target_compile_definitions(updater PRIVATE TITLE_ID="${TITLE_ID}")
target_link_libraries(updater vita2d png16 jpeg z m SceDisplay_stub SceGxm_stub SceSysmodule_stub SceCommonDialog_stub
  SceShellSvc_stub SceAppMgr_stub SceCtrl_stub ScePromoterUtil_stub_weak)
vita_create_self(updater.bin updater UNSAFE)
vita_create_vpk(updater.vpk ${UPDATER_ID} updater.bin VERSION ${APP_VER} NAME "Vitrina Updater"
  FILE ${CMAKE_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/working.png working.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/failed.png failed.png)
