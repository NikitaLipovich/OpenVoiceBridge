# Board (variant D step 1, lyrat_resend/docs/U1_STEP1.md): idf.py -B build_u1 -D SDKCONFIG=sdkconfig.u1 -D LYRAT_BOARD=u1
# builds the same headset firmware for U1 (MEMS microphone, PCM5102A, pins of platform/.../plat_pins.h).
set(board_srcs "")
set(board_incs "")
if(DEFINED LYRAT_BOARD AND LYRAT_BOARD STREQUAL "u1")
    set(board_srcs "u1_audio.c" "u1_pcm.c" "hp_path.c" "hp_path_ctl.c" "ul_gain.c" "ul_gain_ctl.c" "echo_howl.c" "echo_howl_ctl.c")
    set(board_incs "../../platform/components/plat_core/include")
endif()
idf_component_register(SRCS ${board_srcs} "voice_ns.c" "main.c" "aec.c" "spectral_ns.c" "msbc_codec.c" "plc.c" "link_power.c" "voice_ns.c"
                         "ota_link.c" "ota_sha256.c" "dbg_log.c" "lyrat_ota.c" "lyrat_dbglog.c" "upd_mode.c" "esco_ctl.c" "hf_mode.c" "mic_mute.c" "call_agc.c" "panic_rec.c" "psram_guard.c"
                         "tune_params.c" "tune_params_nvs.c"
                    INCLUDE_DIRS "."
                    PRIV_INCLUDE_DIRS ${board_incs}
                    REQUIRES
                        nvs_flash
                        bt
                        driver
                        esp_timer
                        heap
                        esp_psram
                        spi_flash
                        app_update
                        esp_app_format
                        log
)

# The SBC code is compiled inside the bt component as long as A2DP keeps its internal codec. Its headers are private
# there, and the encoder's structure depends on the stack's configuration, so they come from the same place.
idf_component_get_property(bt_dir bt COMPONENT_DIR)
set_source_files_properties(msbc_codec.c PROPERTIES INCLUDE_DIRECTORIES
    "${bt_dir}/host/bluedroid/external/sbc/decoder/include;${bt_dir}/host/bluedroid/external/sbc/encoder/include;${bt_dir}/host/bluedroid/common/include;${bt_dir}/host/bluedroid/stack/include;${bt_dir}/common/include;${bt_dir}/common/osi/include;${bt_dir}/include/esp32/include")

# Goal 100: the eSCO answer of the board and the settled link parameters, without changing ESP-IDF (esco_ctl.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=BTM_EScoConnRsp" "-Wl,--wrap=btm_sco_connected"
                      "-Wl,--wrap=btm_esco_proc_conn_chg")
# Goal u1-panic/001: the panic handler saves a record in RTC slow memory before its print and restart (panic_rec.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler" "-Wl,--wrap=_esp_error_check_failed")
# Plan u1-stand-fix goal 003: the PSRAM start guard (psram_guard.c) wraps the PSRAM init of the IDF start-up; built
# only where the start may go on without PSRAM (CONFIG_SPIRAM_IGNORE_NOTFOUND, sdkconfig.defaults.u1).
if(CONFIG_SPIRAM AND CONFIG_SPIRAM_IGNORE_NOTFOUND)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_psram_impl_enable")
endif()
# Goal 102: the build "pc" starts in the PC mode while NVS holds no mode (idf.py -D LYRAT_DEFAULT_MODE=pc); the
# default build starts in the phone mode. fw.py --variant pc does the same through bench_variant.h.
if(DEFINED LYRAT_DEFAULT_MODE AND LYRAT_DEFAULT_MODE STREQUAL "pc")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BENCH_DEFAULT_MODE_PC=1)
endif()
if(DEFINED LYRAT_BOARD AND LYRAT_BOARD STREQUAL "u1")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BOARD_U1=1)
endif()
