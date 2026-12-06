idf_component_register(
    SRCS "main.c"
         "doa/gcc_phat.c"
         "doa/noise_calibration.c"
         "doa/noise_cal_service.c"
         "doa/doa_display_gate.c"
         "doa/doa_led_scene.c"
         "doa/doa_event.c"
         "doa/doa_tracker.c"
         "doa/direction_mapping.c"
         "bird_ai/bird_decision.c"
         "bird_ai/ei_inference.cpp"
         "wifi/wifi_server.c"
         "led/led_indicator.c"
         "led/led_effects.c"
         "led/led_ws2812_v6.c"
         "board_test/board_test.c"
         "storage/sd_recorder.c"
         "examples/example_i2c_scan.c"
         "examples/example_adc.c"
         "examples/example_uart.c"
         "examples/example_rgb.c"
         "examples/example_es7210.c"
         "examples/example_usb.c"
         "examples/example_ble.c"
    INCLUDE_DIRS "."
                 "storage"
                 "doa"
                 "bird_ai"
                 "wifi"
                 "led"
                 "board_test"
                 "examples"
                 "led"
    PRIV_REQUIRES esp_driver_i2s esp_driver_gpio esp_driver_i2c
                  esp_driver_ledc esp_driver_rmt esp_driver_uart
                  esp_driver_usb_serial_jtag
                  esp_wifi esp_http_server esp_http_client nvs_flash esp_netif
                  esp_event esp_adc edge_impulse led_strip bt
                  fatfs esp_driver_sdmmc esp_ringbuf esp_timer heap
    EMBED_TXTFILES "wifi/web_page.html"
)

# Edge Impulse third-party headers may trigger -Werror diagnostics under newer GCC.
# Keep strict checks for the rest of the component, but allow this translation unit.
# Use COMPILE_OPTIONS (appended last on the command line) with per-diagnostic
# suppression: bare -Wno-error does not override IDF's global -Werror=all in
# GCC 14, but -Wno-error=<class> (like the -Wno-error=unused-* flags below) does.
set_source_files_properties(bird_ai/ei_inference.cpp PROPERTIES
    COMPILE_OPTIONS "-Wno-error=uninitialized;-Wno-error=maybe-uninitialized")
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=format
    -Wno-error=unused-but-set-parameter
    -Wno-error=deprecated-declarations
    -Wno-error=missing-field-initializers
    -Wno-error=unused-variable
    -Wno-error=unused-function
    # sqrtf 改用硬件指令 (结果仍是 IEEE 正确舍入, 不改变数值语义)
    -fno-math-errno
)

# Optimize the hot steering/correlation loops without changing IEEE math or
# turning on fast-math. Keep enough processing headroom for a 21.3ms frame.
set_source_files_properties("doa/gcc_phat.c" PROPERTIES COMPILE_OPTIONS "-O3")

# Use the already bundled ESP-DSP S3 FFT kernel for real-time DOA. Only this
# source enables the DSP backend; the classifier keeps its existing backend.
set(DOA_FFT_KERNEL "${CMAKE_CURRENT_LIST_DIR}/../bird-sound-cpp-mcu-v2/edge-impulse-sdk/porting/espressif/esp-dsp/modules/fft/float/dsps_fft2r_fc32_aes3_.S")
target_sources(${COMPONENT_LIB} PRIVATE "${DOA_FFT_KERNEL}")
set_source_files_properties("${DOA_FFT_KERNEL}" PROPERTIES
    COMPILE_OPTIONS "-UEIDSP_USE_ESP_DSP;-DEIDSP_USE_ESP_DSP=1")

if(DOA_PCM_DUMP)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DOA_PCM_DUMP=1)
endif()

if(DOA_PCM_STREAM)
    target_sources(${COMPONENT_LIB} PRIVATE "doa/doa_pcm_stream.c")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DOA_PCM_STREAM=1)
endif()

# SD 卡录音：idf.py -DREC_TO_SD=ON build
# 与 DOA_PCM_STREAM 互斥（一个写卡、一个往 USB 推），同时开会抢 I2S 读任务
if(REC_TO_SD)
    if(DOA_PCM_STREAM)
        message(FATAL_ERROR "REC_TO_SD 与 DOA_PCM_STREAM 不能同时开启")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE REC_TO_SD=1)
    message(STATUS "SD 录音已启用：CLK=GPIO41 CMD=GPIO42 D0=GPIO40")
endif()
