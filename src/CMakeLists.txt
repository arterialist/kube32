# ==============================================================================
# Kube32 - ESP-IDF Component CMakeLists.txt
# ==============================================================================

set(WASM3_SRCS
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_bind.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_code.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_compile.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_core.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_env.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_function.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_module.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_parse.c
    ${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source/m3_validate.c
)

# The embedded image and bundle tables are generated at configure time, and
# again whenever an image changes (PlatformIO also refreshes them before each
# build, in tools/pio_embed.py).
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_build_get_property(kube32_python PYTHON)
    set(kube32_root ${CMAKE_CURRENT_LIST_DIR}/..)
    include(${kube32_root}/cmake/kube32_images.cmake)
    kube32_images("${kube32_root}" "${kube32_python}")
endif()

set(KUBE32_APP_SRCS
    bench/bench_kernels.c
    api/http_server.cpp
    api/route_handler.cpp
    api/access_control.cpp
    api/worker_credentials.cpp
    api/worker_access.cpp
    api/discovery.cpp
    api/diagnostics.cpp
    api/table_serializer.cpp
    api/selectors.cpp
    api/watch_hub.cpp
    api/event_recorder.cpp
    api/metrics_registry.cpp
    api/version_info.cpp
    api/timestamp_backfill.cpp
    api/node_proxy.cpp
    api/protobuf_body.cpp
    api/firmware_api.cpp
    api/checkpoint_api.cpp
    api/inline_images.cpp
    controller/node_lifecycle_controller.cpp
    controller/deployment_controller.cpp
    controller/replica_set.cpp
    controller/deployment_history.cpp
    controller/controller_revision.cpp
    controller/statefulset_controller.cpp
    controller/autoscaler.cpp
    controller/workload_controller.cpp
    controller/namespace_controller.cpp
    controller/finalization.cpp
    controller/resource_quota.cpp
    controller/limit_range.cpp
    controller/job_controller.cpp
    controller/cronjob_controller.cpp
    controller/local_volume.cpp
    controller/disruption_budget.cpp
    controller/firmware_rollout_controller.cpp
    controller/device_controller.cpp
    controller/checkpoint_controller.cpp
    controller/reconcile_trigger.cpp
    hal/capability_firewall.cpp
    hal/sd_card.cpp
    hal/node_storage.cpp
    hal/pod_buses.cpp
    hal/i2c_discovery.cpp
    hal/chip_temp.cpp
    hal/pod_rmt.cpp
    hal/spi_st7789.cpp
    hal/tft_keyboard_hardware.cpp
    hal/board.cpp
    hal/atoms3r_cam_qr.cpp
    hal/board_kit.cpp
    hal/mosaico_modules.cpp
    hal/es8311_audio.cpp
    hal/addressable_led.cpp
    hal/usb_otg_console.cpp
    hal/firmware_slots.cpp
    ipc/channel.cpp
    kubelet/kube_api_client.cpp
    kubelet/kubelet.cpp
    kubelet/probes.cpp
    kubelet/pod_env.cpp
    kubelet/metrics_provider.cpp
    kubelet/node_status_reporter.cpp
    kubelet/firmware_agent.cpp
    mem/large_blocks.cpp
    mem/memory_tier.cpp
    mem/monotonic_arena.cpp
    models/kube_lease.cpp
    models/kube_models.cpp
    models/rbac.cpp
    models/availability.cpp
    models/service.cpp
    models/deployment.cpp
    models/daemonset.cpp
    models/autoscaler.cpp
    models/statefulset.cpp
    models/job.cpp
    models/finalizers.cpp
    models/image.cpp
    models/cronjob.cpp
    models/probe.cpp
    models/volume.cpp
    models/json_patch.cpp
    models/managed_fields.cpp
    models/label_selector.cpp
    models/peripherals.cpp
    models/placement.cpp
    models/firmware.cpp
    models/resources.cpp
    models/tolerations.cpp
    models/device.cpp
    models/migration.cpp
    net/mdns_discovery.cpp
    net/network_manager.cpp
    net/wifi_tx_lock.cpp
    net/openeth_network_manager.cpp
    net/esp_emac_network_manager.cpp
    net/network_policy.cpp
    net/api_follow.cpp
    cluster/link.cpp
    cluster/quorum.cpp
    net/kubelet_endpoint.cpp
    osal/condition_variable_posix.cpp
    osal/mutex_posix.cpp
    osal/socket_posix.cpp
    osal/tls_mbedtls.cpp
    osal/system_posix.cpp
    osal/sha256.cpp
    osal/thread_posix.cpp
    osal/timer_posix.cpp
    runtime/container_lifecycle.cpp
    runtime/host_functions.cpp
    runtime/wasm_runtime.cpp
    runtime/app_pod.cpp
    runtime/pod_linalg.cpp
    runtime/pod_raster.cpp
    runtime/pod_blobs.cpp
    runtime/pod_log.cpp
    runtime/image_registry.cpp
    runtime/pod_fs.cpp
    runtime/pod_memory_pool.cpp
    runtime/pod_assets.cpp
    runtime/pod_snapshot.cpp
    runtime/app_pod_migration.cpp
    app/ingress_controller.cpp
    app/ingress_routes.cpp
    app/pod_server.cpp
    app/service_client.cpp
    app/egress_policy.cpp
    app/egress_gateway.cpp
    app/node_storage_api.cpp
    app/node_blobs_api.cpp
    app/node_mosaico_api.cpp
    app/pod_checkpoint_api.cpp
    app/console_relay.cpp
    app/improv_serial.cpp
    ${CMAKE_BINARY_DIR}/generated/embedded_blobs.cpp
    scheduler/scheduler.cpp
    scheduler/peripheral_placement.cpp
    scheduler/topology.cpp
    storage/littlefs_journal.cpp
    storage/flash_log.cpp
    storage/blob_store.cpp
    storage/persist_policy.cpp
    storage/radix_tree.cpp
    storage/store.cpp
    main_esp32.cpp
)

# The vendor BSP builds on this one target
idf_build_get_property(kube32_target IDF_TARGET)
set(KUBE32_BOARD_REQUIRES)
if(kube32_target STREQUAL "esp32s31")
    list(APPEND KUBE32_BOARD_REQUIRES
        esp-mosaico-bsp
        mosaico_module_mgr
        mosaico_module_camera
        mosaico_module_interact
        mosaico_nand_storage
        esp_driver_cam
        esp_driver_jpeg
        esp_driver_ppa
        esp_lcd
        esp_driver_i2s
        espressif__esp_lcd_touch
        espressif__esp_codec_dev
    )
endif()

set(QUIRC_SRCS)
set(QUIRC_INC_DIRS)
if(CONFIG_KUBE32_BOARD_ATOMS3R_CAM)
    set(QUIRC_SRCS
        ${CMAKE_CURRENT_LIST_DIR}/../third_party/quirc/decode.c
        ${CMAKE_CURRENT_LIST_DIR}/../third_party/quirc/identify.c
        ${CMAKE_CURRENT_LIST_DIR}/../third_party/quirc/quirc.c
        ${CMAKE_CURRENT_LIST_DIR}/../third_party/quirc/version_db.c
    )
    set(QUIRC_INC_DIRS "${CMAKE_CURRENT_LIST_DIR}/../third_party/quirc")
endif()

if(KUBE32_QEMU_TESTS)
    list(APPEND KUBE32_APP_SRCS "${CMAKE_CURRENT_LIST_DIR}/../tests/test_osal_esp32.cpp")
    set_property(SOURCE main_esp32.cpp APPEND PROPERTY COMPILE_DEFINITIONS KUBE32_QEMU_TESTS=1)
endif()

# Optional ESP-IDF peripheral components gated by target hardware capabilities
set(KUBE32_OPTIONAL_REQUIRES)
if(NOT kube32_target STREQUAL "esp32p4" AND NOT kube32_target STREQUAL "esp32h2" AND NOT kube32_target STREQUAL "esp32h4")
    list(APPEND KUBE32_OPTIONAL_REQUIRES esp_wifi)
endif()
if(NOT kube32_target STREQUAL "esp32c2" AND NOT kube32_target STREQUAL "esp32c61")
    list(APPEND KUBE32_OPTIONAL_REQUIRES esp_driver_rmt)
endif()
if(NOT kube32_target STREQUAL "esp32")
    list(APPEND KUBE32_OPTIONAL_REQUIRES esp_driver_tsens)
endif()
if(NOT kube32_target STREQUAL "esp32c2")
    list(APPEND KUBE32_OPTIONAL_REQUIRES esp_driver_i2s)
endif()
if(NOT kube32_target STREQUAL "esp32" AND NOT kube32_target STREQUAL "esp32s2" AND NOT kube32_target STREQUAL "esp32c2")
    list(APPEND KUBE32_OPTIONAL_REQUIRES esp_driver_usb_serial_jtag)
endif()

idf_component_register(
    SRCS ${KUBE32_APP_SRCS} ${WASM3_SRCS} ${QUIRC_SRCS}
    INCLUDE_DIRS 
        "${CMAKE_CURRENT_LIST_DIR}/../include"
        "${CMAKE_CURRENT_LIST_DIR}/../third_party/wasm3/source"
        ${QUIRC_INC_DIRS}
    REQUIRES
        freertos
        esp_timer
        nvs_flash
        esp_event
        esp_netif
        esp_eth
        esp_hw_support
        lwip
        vfs
        driver
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_ledc
        esp_driver_uart
        esp_lcd
        esp_adc
        esp_driver_spi
        esp_driver_sdspi
        sdmmc
        fatfs
        esp_partition
        mbedtls
        app_update
        bootloader_support
        ${KUBE32_OPTIONAL_REQUIRES}
        ${KUBE32_BOARD_REQUIRES}
)

# ESP-NOW's insert into the Wi-Fi driver's TX queue runs under the driver's lock
# (src/net/wifi_tx_lock.cpp). Only the driver's libraries, later on the link
# line, refer to the wrapper, so -u pulls it out of this component's archive.
if(CONFIG_SOC_WIFI_SUPPORTED)
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=ieee80211_post_hmac_tx" "-Wl,-u,__wrap_ieee80211_post_hmac_tx")
endif()

# The USB OTG console needs TinyUSB, fetched only when it is on (idf_component.yml)
idf_component_optional_requires(PRIVATE espressif__esp_tinyusb)
# ATOMS3R-CAM GC0308 camera driver, fetched only when CONFIG_KUBE32_BOARD_ATOMS3R_CAM is on
idf_component_optional_requires(PRIVATE espressif__esp32-camera)

# What the firmware needs from every build system: PlatformIO adds the same
# from platformio.ini, a plain idf.py build gets them from here.
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    KUBE32_TARGET_ESP32=1
    d_m3CodePageAlignSize=4096
    d_m3HasExceptionHandling=0
    d_m3HasTypedRefs=0
    d_m3HasStackSwitching=0
    d_m3HasSnapshots=0
    d_m3HasYield=0
    d_m3HasWideArithmetic=0
    d_m3HasGasMetering=1
    d_m3MaxFunctionStackHeight=1024
    d_m3RecordBacktraces=0
    d_m3ParseNameSection=0
    d_m3MaxDuplicateFunctionImpl=1
    d_m3MaxNativeStack=98304
    d_m3NativeStackMargin=6144
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

# Keep control-plane code small even on targets built with -O2.
set(KUBE32_SIZE_SRCS ${KUBE32_APP_SRCS})
list(FILTER KUBE32_SIZE_SRCS INCLUDE REGEX "^(api|controller|scheduler|storage|kubelet|models)/|^main_esp32\\.cpp$")
# Keep the socket loop and streaming responses on the default optimization level.
list(FILTER KUBE32_SIZE_SRCS EXCLUDE REGEX "^api/http_server\\.cpp$")
set_source_files_properties(${KUBE32_SIZE_SRCS} PROPERTIES COMPILE_OPTIONS "-Os")
# The cores load and store at any address in hardware: a Wasm memory access
# is one instruction instead of a byte-wise copy
set_source_files_properties(${WASM3_SRCS} PROPERTIES COMPILE_OPTIONS "-mno-strict-align")
# The S3 uses -Os to fit the OTA layout. Keep instruction dispatch and
# arithmetic kernels optimized for speed on the small boards too.
# (m3_exec.h ops use `#pragma GCC optimize("O2")` directly under __OPTIMIZE_SIZE__
# so interpreter dispatch compiles at -O2 while the 6.6k-line compiler in
# m3_compile.c stays compact at -Os.)
if(kube32_target STREQUAL "esp32s3")
    set_property(SOURCE runtime/pod_raster.cpp APPEND PROPERTY COMPILE_OPTIONS "-O2")
endif()
# The pods' linear algebra computes the bits kube32-sim computes: no fused
# multiply-adds (the FPUs have fmadd)
set_source_files_properties(runtime/pod_linalg.cpp PROPERTIES COMPILE_OPTIONS "-O2;-ffp-contract=off")

# Build identity for GET /version (commit, tree state, build time); see
# cmake/kube32_build_info.cmake. Regenerated when a source file or the git
# checkout changes.
set(KUBE32_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)
set(KUBE32_BUILD_INFO_H ${CMAKE_CURRENT_BINARY_DIR}/kube32_build_info.h)
file(GLOB_RECURSE KUBE32_BUILD_INFO_INPUTS CONFIGURE_DEPENDS
     ${KUBE32_ROOT}/src/*.cpp ${KUBE32_ROOT}/src/*.c ${KUBE32_ROOT}/include/*.hpp ${KUBE32_ROOT}/include/*.h)
foreach(git_file HEAD index logs/HEAD)
    if(EXISTS ${KUBE32_ROOT}/.git/${git_file})
        list(APPEND KUBE32_BUILD_INFO_INPUTS ${KUBE32_ROOT}/.git/${git_file})
    endif()
endforeach()
add_custom_command(
    OUTPUT ${KUBE32_BUILD_INFO_H}
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${KUBE32_ROOT} -DOUTPUT=${KUBE32_BUILD_INFO_H}
            -P ${KUBE32_ROOT}/cmake/kube32_build_info.cmake
    DEPENDS ${KUBE32_BUILD_INFO_INPUTS} ${KUBE32_ROOT}/cmake/kube32_build_info.cmake
    COMMENT "Recording build info"
)
add_custom_target(kube32_build_info DEPENDS ${KUBE32_BUILD_INFO_H})
add_dependencies(${COMPONENT_LIB} kube32_build_info)
target_include_directories(${COMPONENT_LIB} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/api/version_info.cpp PROPERTIES OBJECT_DEPENDS ${KUBE32_BUILD_INFO_H})

# Container environment, log persistence, bus setup and IR channels run once
# per container start, every few seconds or once per IR frame, firmware
# rollouts once per update, the Device controller and I2C discovery every
# few seconds, the kubelet's passes and the module loader once a second or
# once per container start, a module's bytes once per container start,
# snapshots and Checkpoint data once per move,
# Improv packets during a browser install:
# built for size, they take half the flash -O2 gives them.
set_source_files_properties(
    ${CMAKE_CURRENT_LIST_DIR}/kubelet/pod_env.cpp
    ${CMAKE_CURRENT_LIST_DIR}/runtime/pod_log.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/pod_buses.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/pod_rmt.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/node_storage_api.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/node_blobs_api.cpp
    ${CMAKE_CURRENT_LIST_DIR}/storage/blob_store.cpp
    ${CMAKE_CURRENT_LIST_DIR}/api/node_proxy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/api/protobuf_body.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/service_client.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/egress_policy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/network_policy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/api_follow.cpp
    ${CMAKE_CURRENT_LIST_DIR}/cluster/link.cpp
    ${CMAKE_CURRENT_LIST_DIR}/cluster/quorum.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/kubelet_endpoint.cpp
    ${CMAKE_CURRENT_LIST_DIR}/runtime/pod_assets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/api/firmware_api.cpp
    ${CMAKE_CURRENT_LIST_DIR}/controller/firmware_rollout_controller.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/firmware_slots.cpp
    ${CMAKE_CURRENT_LIST_DIR}/kubelet/firmware_agent.cpp
    ${CMAKE_CURRENT_LIST_DIR}/controller/device_controller.cpp
    ${CMAKE_CURRENT_LIST_DIR}/controller/checkpoint_controller.cpp
    ${CMAKE_CURRENT_LIST_DIR}/models/migration.cpp
    ${CMAKE_CURRENT_LIST_DIR}/models/device.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/i2c_discovery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/runtime/pod_snapshot.cpp
    ${CMAKE_CURRENT_LIST_DIR}/runtime/app_pod_migration.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/pod_checkpoint_api.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/improv_serial.cpp
    ${CMAKE_CURRENT_LIST_DIR}/api/checkpoint_api.cpp
    ${CMAKE_CURRENT_LIST_DIR}/kubelet/kubelet.cpp
    ${CMAKE_CURRENT_LIST_DIR}/runtime/wasm_runtime.cpp
    ${CMAKE_CURRENT_LIST_DIR}/runtime/image_registry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/node_mosaico_api.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/egress_gateway.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/mosaico_modules.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/atoms3r_cam_qr.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/board_kit.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/board.cpp
    ${CMAKE_CURRENT_LIST_DIR}/hal/es8311_audio.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/mdns_discovery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/network_manager.cpp
    PROPERTIES COMPILE_OPTIONS "-Os")
