# ==============================================================================
# Kube32 - Kubernetes on ESP32 Microcontrollers
# Top-Level Dual-Target CMakeLists.txt
# ==============================================================================
cmake_minimum_required(VERSION 3.16.0)

# ------------------------------------------------------------------------------
# Target Detection: ESP-IDF vs Host Simulation
# ------------------------------------------------------------------------------
# PlatformIO and idf.py build the firmware. -DKUBE32_BUILD_FIRMWARE=ON or OFF
# picks one or the other when the environment says otherwise, for example a
# simulator build from a shell with IDF_PATH set.
if(NOT DEFINED KUBE32_BUILD_FIRMWARE)
    if(DEFINED ENV{IDF_PATH} OR DEFINED ESP_PLATFORM OR DEFINED PLATFORMIO_BUILD_DIR)
        set(KUBE32_BUILD_FIRMWARE ON)
    else()
        set(KUBE32_BUILD_FIRMWARE OFF)
    endif()
endif()

if(KUBE32_BUILD_FIRMWARE)
    # ==========================================================================
    # ESP-IDF Target (Microcontroller Firmware)
    # ==========================================================================
    # PlatformIO passes its own component directories
    if(NOT DEFINED EXTRA_COMPONENT_DIRS)
        set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/src)
    endif()
    if(NOT "$ENV{IDF_TARGET}" STREQUAL "esp32s31" AND NOT "${IDF_TARGET}" STREQUAL "esp32s31")
        list(APPEND EXCLUDE_COMPONENTS
            esp-mosaico-bsp
            mosaico_module_mgr
            mosaico_module_camera
            mosaico_module_interact
            mosaico_nand_storage
            touch_button
            espressif__esp_lcd_touch_cst9220
            espressif__spi_nand_flash
            espressif__dhara
        )
    endif()
    include($ENV{IDF_PATH}/tools/cmake/project.cmake)
    project(kube32)
    message(STATUS "[Kube32] Building for Target: ${IDF_TARGET} (ESP-IDF / FreeRTOS)")

else()
    # ==========================================================================
    # Host Target (macOS Apple Clang / Linux GCC Simulation)
    # ==========================================================================
    message(STATUS "[Kube32] Building for Target: Host Simulation (macOS / Linux)")
    
    project(kube32 LANGUAGES C CXX)

    # Enforce C++17 Standard
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

    # Compiler Warning & Optimization Flags
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
        add_compile_options(
            -Wall
            -Wextra
            -Wpedantic
            -Werror=return-type
            -Wno-unused-parameter
            -Wno-c99-extensions
            -Wno-nested-anon-types
            -pthread
        )
    endif()

    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose Release or Debug" FORCE)
    endif()

    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        add_compile_options(-g -O0 -DDEBUG)
    else()
        add_compile_options(-O2 -UNDEBUG)
    endif()

    # Preprocessor Target Flags
    add_compile_definitions(KUBE32_TARGET_HOST=1 KUBE32_HOST_SIM=1)

    # Core Include Directories
    include_directories(
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/wasm3/source
    )

    # Wasm3 Embedded WebAssembly Runtime Engine
    # Omit unused optional TUs (m3_api_libc, m3_api_tracer, m3_deterministic,
    # m3_exec [empty], m3_snapshot, m3_xxh64); keep m3_info only in Debug builds
    # where m3_compile.c calls dump_type_stack / log_opcode / log_emit.
    set(WASM3_SRCS
        third_party/wasm3/source/m3_bind.c
        third_party/wasm3/source/m3_code.c
        third_party/wasm3/source/m3_compile.c
        third_party/wasm3/source/m3_core.c
        third_party/wasm3/source/m3_env.c
        third_party/wasm3/source/m3_function.c
        third_party/wasm3/source/m3_module.c
        third_party/wasm3/source/m3_parse.c
        third_party/wasm3/source/m3_validate.c
    )
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        list(APPEND WASM3_SRCS third_party/wasm3/source/m3_info.c)
    endif()
    add_library(wasm3 STATIC ${WASM3_SRCS})
    target_include_directories(wasm3 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/wasm3/source)
    target_compile_definitions(wasm3 PUBLIC d_m3CodePageAlignSize=4096 d_m3MaxFunctionStackHeight=1024 d_m3HasExceptionHandling=0 d_m3HasTypedRefs=0 d_m3HasStackSwitching=0 d_m3HasSnapshots=0 d_m3HasYield=0 d_m3RecordBacktraces=0 d_m3ParseNameSection=0 d_m3MaxDuplicateFunctionImpl=1)
    if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        set_source_files_properties(third_party/wasm3/source/m3_compile.c PROPERTIES COMPILE_OPTIONS "-O3")
    endif()

    # The interpreter as the boards' Xtensa compiler builds it, without tail
    # calls (an operation keeps its native frame until its function returns)
    # and without preloading the next operation, with the boards' constant
    # table and its operation frames counted: what a pod's call stands on a
    # board's native stack (tests/test_driver_frames.cpp), and how many
    # operations it runs (tools/bench_ops.cpp)
    add_library(wasm3_opframes STATIC ${WASM3_SRCS})
    target_include_directories(wasm3_opframes PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/wasm3/source)
    target_compile_definitions(wasm3_opframes PUBLIC d_m3CodePageAlignSize=4096 d_m3MaxFunctionStackHeight=1024 d_m3HasExceptionHandling=0 d_m3HasTypedRefs=0 d_m3HasStackSwitching=0 d_m3HasSnapshots=0 d_m3HasYield=0 d_m3RecordBacktraces=0 d_m3ParseNameSection=0 d_m3MaxDuplicateFunctionImpl=1
                               d_m3MaxConstantTableSize=64 d_m3HasMultiMemory=0 d_m3HasMemory64=0 d_m3HasAtomics=0 d_m3VerboseErrorMessages=0
                               M3_HAS_TAIL_CALL=0 d_m3CountOpFrames=1 d_m3PreloadNextOp=0)

    # Core Library: OSAL, Memory Architecture, Storage Engine, API Server, Scheduler, HAL, Runtime, Kubelet
    set(KUBE32_CORE_SRCS
        src/osal/thread_posix.cpp
        src/osal/mutex_posix.cpp
        src/osal/condition_variable_posix.cpp
        src/osal/timer_posix.cpp
        src/osal/socket_posix.cpp
        src/osal/tls_mbedtls.cpp
        src/osal/tls_openssl.cpp
        src/osal/system_posix.cpp
        src/osal/sha256.cpp
        src/mem/memory_tier.cpp
        src/mem/monotonic_arena.cpp
        src/storage/radix_tree.cpp
        src/storage/littlefs_journal.cpp
        src/storage/flash_log.cpp
        src/storage/blob_store.cpp
        src/storage/persist_policy.cpp
        src/storage/store.cpp
        src/models/kube_models.cpp
        src/models/rbac.cpp
        src/models/availability.cpp
        src/models/service.cpp
        src/models/deployment.cpp
        src/models/daemonset.cpp
        src/models/autoscaler.cpp
        src/models/statefulset.cpp
        src/models/job.cpp
        src/models/finalizers.cpp
        src/models/image.cpp
        src/models/cronjob.cpp
        src/models/probe.cpp
        src/models/volume.cpp
        src/models/json_patch.cpp
        src/models/managed_fields.cpp
        src/models/kube_lease.cpp
        src/models/label_selector.cpp
        src/models/peripherals.cpp
        src/models/placement.cpp
        src/models/firmware.cpp
        src/models/resources.cpp
        src/models/tolerations.cpp
        src/models/device.cpp
        src/models/migration.cpp
        src/net/network_manager.cpp
        src/net/esp_emac_network_manager.cpp
        src/net/mdns_discovery.cpp
        src/net/network_policy.cpp
        src/net/api_follow.cpp
        src/cluster/link.cpp
        src/cluster/quorum.cpp
        src/net/kubelet_endpoint.cpp
        src/controller/node_lifecycle_controller.cpp
        src/controller/deployment_controller.cpp
        src/controller/replica_set.cpp
        src/controller/deployment_history.cpp
        src/controller/controller_revision.cpp
        src/controller/statefulset_controller.cpp
        src/controller/autoscaler.cpp
        src/controller/workload_controller.cpp
        src/controller/namespace_controller.cpp
        src/controller/finalization.cpp
        src/controller/resource_quota.cpp
        src/controller/limit_range.cpp
        src/controller/job_controller.cpp
        src/controller/cronjob_controller.cpp
        src/controller/local_volume.cpp
        src/controller/disruption_budget.cpp
        src/controller/firmware_rollout_controller.cpp
        src/controller/device_controller.cpp
        src/controller/checkpoint_controller.cpp
        src/controller/reconcile_trigger.cpp
        src/ipc/channel.cpp
        src/api/table_serializer.cpp
        src/api/selectors.cpp
        src/api/watch_hub.cpp
        src/api/event_recorder.cpp
        src/api/metrics_registry.cpp
        src/api/route_handler.cpp
        src/api/access_control.cpp
        src/api/worker_credentials.cpp
        src/api/worker_access.cpp
        src/api/discovery.cpp
        src/api/diagnostics.cpp
        src/api/http_server.cpp
        src/api/version_info.cpp
        src/api/timestamp_backfill.cpp
        src/api/node_proxy.cpp
        src/api/protobuf_body.cpp
        src/api/firmware_api.cpp
        src/api/checkpoint_api.cpp
        src/api/inline_images.cpp
        src/scheduler/scheduler.cpp
        src/scheduler/peripheral_placement.cpp
        src/scheduler/topology.cpp
        src/hal/capability_firewall.cpp
        src/hal/sd_card.cpp
        src/hal/node_storage.cpp
        src/hal/pod_buses.cpp
        src/hal/i2c_discovery.cpp
        src/hal/chip_temp.cpp
        src/hal/pod_rmt.cpp
        src/hal/spi_st7789.cpp
        src/hal/mock_hal.cpp
        src/hal/mosaico_modules.cpp
        src/hal/firmware_slots.cpp
        src/hal/linux/linux_board.cpp
        src/hal/linux/linux_display.cpp
        src/hal/linux/linux_i2c.cpp
        src/hal/linux/linux_ir.cpp
        src/hal/linux/linux_keyboard.cpp
        src/runtime/host_functions.cpp
        src/runtime/container_lifecycle.cpp
        src/runtime/wasm_runtime.cpp
        src/runtime/app_pod.cpp
        src/runtime/pod_linalg.cpp
        src/runtime/pod_raster.cpp
        src/runtime/pod_blobs.cpp
        src/runtime/pod_log.cpp
        src/runtime/image_registry.cpp
        src/runtime/pod_fs.cpp
        src/runtime/pod_memory_pool.cpp
        src/runtime/pod_assets.cpp
        src/runtime/pod_snapshot.cpp
        src/runtime/app_pod_migration.cpp
        src/app/ingress_controller.cpp
        src/app/ingress_routes.cpp
        src/app/pod_server.cpp
        src/app/service_client.cpp
        src/app/egress_policy.cpp
        src/app/egress_gateway.cpp
        src/app/node_storage_api.cpp
        src/app/node_blobs_api.cpp
        src/app/node_mosaico_api.cpp
        src/app/pod_checkpoint_api.cpp
        src/app/console_relay.cpp
        src/app/improv_serial.cpp
        src/kubelet/node_status_reporter.cpp
        src/kubelet/metrics_provider.cpp
        src/kubelet/kube_api_client.cpp
        src/kubelet/kubelet.cpp
        src/kubelet/probes.cpp
        src/kubelet/pod_env.cpp
        src/kubelet/firmware_agent.cpp
        ${CMAKE_BINARY_DIR}/generated/embedded_blobs.cpp
    )

    # A Linux board's speaker and microphone, through the kernel's ALSA devices
    # (the portable part builds on every host, as the board layer's does)
    set(KUBE32_LINUX_AUDIO_SRCS src/hal/linux/linux_audio.cpp)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND KUBE32_LINUX_AUDIO_SRCS src/hal/linux/linux_audio_alsa.cpp)
    endif()
    list(APPEND KUBE32_CORE_SRCS ${KUBE32_LINUX_AUDIO_SRCS})
    if(APPLE)
        list(APPEND KUBE32_CORE_SRCS src/hal/mac_audio.cpp)
    endif()

    # Embedded images (images/*.wasm) and static bundles (images/web/<bundle>/)
    # are turned into a generated source so the host simulator serves the same
    # bytes as the firmware.
    include(cmake/kube32_images.cmake)
    kube32_images("${CMAKE_CURRENT_SOURCE_DIR}" python3)

    # Build identity for GET /version (commit, tree state, build time). The
    # header is regenerated when a source file or the git checkout changes.
    set(KUBE32_BUILD_INFO_H ${CMAKE_BINARY_DIR}/generated/kube32_build_info.h)
    file(GLOB_RECURSE KUBE32_BUILD_INFO_INPUTS CONFIGURE_DEPENDS
         ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c
         ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp ${CMAKE_CURRENT_SOURCE_DIR}/include/*.h)
    foreach(git_file HEAD index logs/HEAD)
        if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/.git/${git_file})
            list(APPEND KUBE32_BUILD_INFO_INPUTS ${CMAKE_CURRENT_SOURCE_DIR}/.git/${git_file})
        endif()
    endforeach()
    add_custom_command(
        OUTPUT ${KUBE32_BUILD_INFO_H}
        COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR} -DOUTPUT=${KUBE32_BUILD_INFO_H}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/kube32_build_info.cmake
        DEPENDS ${KUBE32_BUILD_INFO_INPUTS} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/kube32_build_info.cmake
        COMMENT "Recording build info"
    )

    add_library(kube32_core STATIC
        ${KUBE32_CORE_SRCS}
        ${KUBE32_BUILD_INFO_H}
    )
    # The pods' linear algebra computes the bits a board computes: no fused
    # multiply-adds (src/runtime/pod_linalg.cpp)
    set_source_files_properties(src/runtime/pod_linalg.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
    target_include_directories(kube32_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/wasm3/source
    )
    target_include_directories(kube32_core PRIVATE ${CMAKE_BINARY_DIR}/generated)
    target_link_libraries(kube32_core PUBLIC wasm3 pthread)
    if(APPLE)
        target_link_libraries(kube32_core PUBLIC "-framework AudioToolbox")
    endif()

    # TLS on the simulator's API port (--tls): OpenSSL when the host has it
    # (Homebrew keeps it outside the default search path)
    if(APPLE AND NOT OPENSSL_ROOT_DIR)
        foreach(prefix /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3)
            if(EXISTS ${prefix}/include/openssl/ssl.h)
                set(OPENSSL_ROOT_DIR ${prefix})
            endif()
        endforeach()
    endif()
    find_package(OpenSSL 3 QUIET)
    if(OpenSSL_FOUND)
        target_compile_definitions(kube32_core PUBLIC KUBE32_HAS_OPENSSL=1)
        target_link_libraries(kube32_core PUBLIC OpenSSL::SSL OpenSSL::Crypto)
        message(STATUS "[Kube32] Simulator TLS: OpenSSL ${OPENSSL_VERSION}")
    else()
        message(STATUS "[Kube32] Simulator TLS: off (OpenSSL 3 not found)")
    endif()

    # Simulation Binary (kube32-sim)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main_host.cpp")
        add_executable(kube32-sim
            src/main_host.cpp
        )
        target_link_libraries(kube32-sim PRIVATE kube32_core)
        # What a module takes of a node, by the API server's estimate (tools/podsize.cpp)
        add_executable(kube32-podsize tools/podsize.cpp)
        target_link_libraries(kube32-podsize PRIVATE kube32_core)
    endif()

    # ==========================================================================
    # Unit Test Targets & CTest Registration
    # ==========================================================================
    enable_testing()
    add_executable(test_quorum tests/test_quorum.cpp)
    target_link_libraries(test_quorum PRIVATE kube32_core)
    add_test(NAME test_quorum COMMAND test_quorum)
    set_tests_properties(test_quorum PROPERTIES TIMEOUT 30)
    if(OpenSSL_FOUND AND TARGET kube32-sim)
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME test_cluster_failover COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/cluster_failover.py $<TARGET_FILE:kube32-sim>)
            set_tests_properties(test_cluster_failover PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
        endif()
    endif()

    # 1. OSAL Unit & Concurrency Tests
    add_executable(test_osal
        tests/test_osal.cpp
    )
    target_link_libraries(test_osal PRIVATE kube32_core)
    add_test(NAME test_osal COMMAND test_osal)

    # 2. Memory Architecture Baseline Tests
    add_executable(test_memory
        tests/test_memory.cpp
    )
    target_link_libraries(test_memory PRIVATE kube32_core)
    add_test(NAME test_memory COMMAND test_memory)

    # 3. Memory architecture edge cases, concurrency and overflow defenses
    add_executable(test_memory_edge_cases
        tests/test_memory_edge_cases.cpp
    )
    target_link_libraries(test_memory_edge_cases PRIVATE kube32_core)
    add_test(NAME test_memory_edge_cases COMMAND test_memory_edge_cases)

    # 4. Storage Engine Baseline Tests
    add_executable(test_storage
        tests/test_storage.cpp
    )
    target_link_libraries(test_storage PRIVATE kube32_core)
    add_test(NAME test_storage COMMAND test_storage)

    # 5. Storage engine edge cases, CAS conflicts and crash recovery
    add_executable(test_storage_edge_cases
        tests/test_storage_edge_cases.cpp
    )
    target_link_libraries(test_storage_edge_cases PRIVATE kube32_core)
    add_test(NAME test_storage_edge_cases COMMAND test_storage_edge_cases)

    # 5b. Object store on raw flash: log-structured journal, power cuts, reclamation, write coalescing
    add_executable(test_store_flash_journal
        tests/test_store_flash_journal.cpp
    )
    target_link_libraries(test_store_flash_journal PRIVATE kube32_core)
    add_test(NAME test_store_flash_journal COMMAND test_store_flash_journal)

    # 6. Kubernetes API server and route handler
    add_executable(test_api_server
        tests/test_api_server.cpp
    )
    target_link_libraries(test_api_server PRIVATE kube32_core)
    add_test(NAME test_api_server COMMAND test_api_server)

    # 6b. Watch streams, pod log rings, events and metrics.k8s.io
    add_executable(test_api_streams
        tests/test_api_streams.cpp
    )
    target_link_libraries(test_api_streams PRIVATE kube32_core)
    add_test(NAME test_api_streams COMMAND test_api_streams)

    # 6c. Authentication, dry run, pagination, patch types, Endpoints, generation, Deployment conditions
    add_executable(test_api_control_plane
        tests/test_api_control_plane.cpp
    )
    target_link_libraries(test_api_control_plane PRIVATE kube32_core)
    add_test(NAME test_api_control_plane COMMAND test_api_control_plane)
    add_executable(test_access_control tests/test_access_control.cpp)
    target_link_libraries(test_access_control PRIVATE kube32_core)
    add_test(NAME test_access_control COMMAND test_access_control)
    add_executable(test_worker_access tests/test_worker_access.cpp)
    target_link_libraries(test_worker_access PRIVATE kube32_core)
    add_test(NAME test_worker_access COMMAND test_worker_access)

    add_executable(test_discovery tests/test_discovery.cpp)
    target_link_libraries(test_discovery PRIVATE kube32_core)
    add_test(NAME test_discovery COMMAND test_discovery)

    # 7. Scheduler and predicates
    add_executable(test_scheduler
        tests/test_scheduler.cpp
    )
    target_link_libraries(test_scheduler PRIVATE kube32_core)
    add_test(NAME test_scheduler COMMAND test_scheduler)

    add_executable(test_image_placement tests/test_image_placement.cpp)
    target_link_libraries(test_image_placement PRIVATE kube32_core)
    add_test(NAME test_image_placement COMMAND test_image_placement)

    add_executable(test_deployment_history tests/test_deployment_history.cpp)
    target_link_libraries(test_deployment_history PRIVATE kube32_core)
    add_test(NAME test_deployment_history COMMAND test_deployment_history)

    add_executable(test_replica_set tests/test_replica_set.cpp)
    target_link_libraries(test_replica_set PRIVATE kube32_core)
    add_test(NAME test_replica_set COMMAND test_replica_set)

    add_executable(test_topology tests/test_topology.cpp)
    target_link_libraries(test_topology PRIVATE kube32_core)
    add_test(NAME test_topology COMMAND test_topology)

    add_executable(test_peripheral_placement tests/test_peripheral_placement.cpp)
    target_link_libraries(test_peripheral_placement PRIVATE kube32_core)
    add_test(NAME test_peripheral_placement COMMAND test_peripheral_placement)

    add_executable(test_disruption_budget tests/test_disruption_budget.cpp)
    target_link_libraries(test_disruption_budget PRIVATE kube32_core)
    add_test(NAME test_disruption_budget COMMAND test_disruption_budget)

    add_executable(test_job tests/test_job.cpp)
    target_link_libraries(test_job PRIVATE kube32_core)
    add_test(NAME test_job COMMAND test_job)

    add_executable(test_namespace tests/test_namespace.cpp)
    target_link_libraries(test_namespace PRIVATE kube32_core)
    add_test(NAME test_namespace COMMAND test_namespace)

    add_executable(test_finalizers tests/test_finalizers.cpp)
    target_link_libraries(test_finalizers PRIVATE kube32_core)
    add_test(NAME test_finalizers COMMAND test_finalizers)

    add_executable(test_resource_quota tests/test_resource_quota.cpp)
    target_link_libraries(test_resource_quota PRIVATE kube32_core)
    add_test(NAME test_resource_quota COMMAND test_resource_quota)

    add_executable(test_limit_range tests/test_limit_range.cpp)
    target_link_libraries(test_limit_range PRIVATE kube32_core)
    add_test(NAME test_limit_range COMMAND test_limit_range)

    add_executable(test_cronjob tests/test_cronjob.cpp)
    target_link_libraries(test_cronjob PRIVATE kube32_core)
    add_test(NAME test_cronjob COMMAND test_cronjob)

    add_executable(test_daemonset tests/test_daemonset.cpp)
    target_link_libraries(test_daemonset PRIVATE kube32_core)
    add_test(NAME test_daemonset COMMAND test_daemonset)
    add_executable(test_statefulset tests/test_statefulset.cpp)
    target_link_libraries(test_statefulset PRIVATE kube32_core)
    add_test(NAME test_statefulset COMMAND test_statefulset)

    add_executable(test_autoscaler tests/test_autoscaler.cpp)
    target_link_libraries(test_autoscaler PRIVATE kube32_core)
    add_test(NAME test_autoscaler COMMAND test_autoscaler)

    add_executable(test_volume_claim tests/test_volume_claim.cpp)
    target_link_libraries(test_volume_claim PRIVATE kube32_core)
    add_test(NAME test_volume_claim COMMAND test_volume_claim)

    add_executable(test_probes tests/test_probes.cpp)
    target_link_libraries(test_probes PRIVATE kube32_core)
    add_test(NAME test_probes COMMAND test_probes)

    # 8. Scheduler quantity parsing, capacity boundaries and OCC binding
    add_executable(test_scheduler_edge_cases
        tests/test_scheduler_edge_cases.cpp
    )
    target_link_libraries(test_scheduler_edge_cases PRIVATE kube32_core)
    add_test(NAME test_scheduler_edge_cases COMMAND test_scheduler_edge_cases)

    # 9. Hardware abstraction layer and capability firewall
    add_executable(test_capability_firewall
        tests/test_capability_firewall.cpp
    )
    target_link_libraries(test_capability_firewall PRIVATE kube32_core)
    add_test(NAME test_capability_firewall COMMAND test_capability_firewall)

    # 10. Wasm3 sandboxed runtime and trap containment
    add_executable(test_wasm_runtime
        tests/test_wasm_runtime.cpp
    )
    target_link_libraries(test_wasm_runtime PRIVATE kube32_core)
    add_test(NAME test_wasm_runtime COMMAND test_wasm_runtime)

    # 10b. Native linear algebra imports (k32_matvec_*): results, bounds, gas
    add_executable(test_pod_linalg tests/test_pod_linalg.cpp)
    target_link_libraries(test_pod_linalg PRIVATE kube32_core)
    target_compile_options(test_pod_linalg PRIVATE -ffp-contract=off)   # its reference loops round as the kernels do
    add_test(NAME test_pod_linalg COMMAND test_pod_linalg)

    # 10b'. Native software-rasterizer imports (k32_raster_*) and the display blits
    add_executable(test_pod_raster tests/test_pod_raster.cpp)
    target_link_libraries(test_pod_raster PRIVATE kube32_core)
    add_test(NAME test_pod_raster COMMAND test_pod_raster)

    # 10b''. Camera raw YUV422 -> int8 YCbCr tensor downsampler and host stub
    add_executable(test_camera_tensor tests/test_camera_tensor.cpp)
    target_link_libraries(test_camera_tensor PRIVATE kube32_core)
    add_test(NAME test_camera_tensor COMMAND test_camera_tensor)

    # 10c'. Blob images (wasm://blob/<name>): modules parsed in place from the flash blob store
    add_executable(test_blob_images tests/test_blob_images.cpp)
    target_link_libraries(test_blob_images PRIVATE kube32_core)
    add_test(NAME test_blob_images COMMAND test_blob_images)

    # 10c. Blobs: the flash and card stores, a pod's handles, /blobs over HTTP
    add_executable(test_blob_store tests/test_blob_store.cpp)
    target_link_libraries(test_blob_store PRIVATE kube32_core)
    target_compile_definitions(test_blob_store PRIVATE KUBE32_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME test_blob_store COMMAND test_blob_store)

    # 11. Kubelet node agent and reconciler
    add_executable(test_kubelet
        tests/test_kubelet.cpp
    )
    target_link_libraries(test_kubelet PRIVATE kube32_core)
    add_test(NAME test_kubelet COMMAND test_kubelet)

    # Typed-client protobuf request bodies
    add_executable(test_protobuf_body tests/test_protobuf_body.cpp)
    target_link_libraries(test_protobuf_body PRIVATE kube32_core)
    add_test(NAME test_protobuf_body COMMAND test_protobuf_body)

    # NetworkPolicy egress: URL resolution, policy evaluation, the API
    # resource and a worker's view kept by its kubelet
    add_executable(test_network_policy tests/test_network_policy.cpp)
    target_link_libraries(test_network_policy PRIVATE kube32_core)
    add_test(NAME test_network_policy COMMAND test_network_policy)

    # A worker that loses its API server: the local address toward a host,
    # following the control plane's announced API address (HELLO frames), and
    # the clients that are pointed at the new address
    add_executable(test_api_follow tests/test_api_follow.cpp)
    target_link_libraries(test_api_follow PRIVATE kube32_core)
    add_test(NAME test_api_follow COMMAND test_api_follow)

    # Service calls, https calls and the egress gateway, the webhook example,
    # bundle files, sub-page memory limits, what a pod takes of the pod pool,
    # the kubelet's streamed API reads, node storage over HTTP, the device
    # drivers and the room-monitor example (pods: apps/svcprobe, apps/webhook,
    # apps/drivers, apps/room-monitor), and pod workers, the board API, hardware-following
    # pods (tests/data/boardinfo.c) and a logging pod on a node out of memory (tests/data/corespin.c)
    foreach(t test_service_calls test_https_egress test_webhook_app test_pod_assets test_pod_memory_caps test_pod_pool_fit test_kubelet_api_stream test_node_storage
              test_drivers test_api_memory test_inline_images test_pod_workers test_pod_log_oom test_pod_log_disk
              test_board_api test_console_ring test_hardware_need)
        add_executable(${t} tests/${t}.cpp)
        target_link_libraries(${t} PRIVATE kube32_core)
        target_compile_definitions(${t} PRIVATE KUBE32_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME ${t} COMMAND ${t})
    endforeach()

    # 12. Container fault containment, memory quotas and restart back-off
    add_executable(test_container_faults
        tests/test_container_faults.cpp
    )
    target_link_libraries(test_container_faults PRIVATE kube32_core)
    add_test(NAME test_container_faults COMMAND test_container_faults)

    # 13. HAL peripheral access control, collisions and sensor emulation from wasm
    add_executable(test_hal_peripherals
        tests/test_hal_peripherals.cpp
    )
    target_link_libraries(test_hal_peripherals PRIVATE kube32_core)
    add_test(NAME test_hal_peripherals COMMAND test_hal_peripherals)

    # Linux boards: drawing and clipping, key translation, the kernel's I2C
    # addresses in sysfs, what such a board offers pods and the Node advertises
    add_executable(test_linux_board
        tests/test_linux_board.cpp
    )
    target_link_libraries(test_linux_board PRIVATE kube32_core)
    add_test(NAME test_linux_board COMMAND test_linux_board)

    # 14. Container termination of non-yielding guests and pin rollback
    add_executable(test_container_termination
        tests/test_container_termination.cpp
    )
    target_link_libraries(test_container_termination PRIVATE kube32_core)
    add_test(NAME test_container_termination COMMAND test_container_termination)

    # 15. Container stop grace periods, destruction and pin rollback contention
    add_executable(test_container_grace_period
        tests/test_container_grace_period.cpp
    )
    target_link_libraries(test_container_grace_period PRIVATE kube32_core)
    add_test(NAME test_container_grace_period COMMAND test_container_grace_period)

    # 16. HTTP chunked-body decoder fuzzing
    add_executable(test_chunked_decoder
        tests/test_chunked_decoder.cpp
    )
    target_link_libraries(test_chunked_decoder PRIVATE kube32_core)
    add_test(NAME test_chunked_decoder COMMAND test_chunked_decoder)

    # 17. Thread name lengths and concurrency
    add_executable(test_thread_names
        tests/test_thread_names.cpp
    )
    target_link_libraries(test_thread_names PRIVATE kube32_core)
    add_test(NAME test_thread_names COMMAND test_thread_names)

    # 18. Virtual channel IPC
    add_executable(test_channel_ipc
        tests/test_channel_ipc.cpp
    )
    target_link_libraries(test_channel_ipc PRIVATE kube32_core)
    add_test(NAME test_channel_ipc COMMAND test_channel_ipc)

    # 19. Node lease API and node lifecycle controller
    add_executable(test_lease_controller
        tests/test_lease_controller.cpp
    )
    target_link_libraries(test_lease_controller PRIVATE kube32_core)
    add_test(NAME test_lease_controller COMMAND test_lease_controller)
    # macOS libc fills freed blocks, so reads through stale JSON pointers fail
    set_tests_properties(test_lease_controller PROPERTIES ENVIRONMENT "MallocScribble=1")

    # 20. mDNS service discovery
    add_executable(test_mdns_discovery
        tests/test_mdns_discovery.cpp
    )
    target_link_libraries(test_mdns_discovery PRIVATE kube32_core)
    add_test(NAME test_mdns_discovery COMMAND test_mdns_discovery)

    # 21. Channel IPC concurrency, wire packet corruption and wasm sandbox boundaries
    add_executable(test_channel_ipc_stress
        tests/test_channel_ipc_stress.cpp
    )
    target_link_libraries(test_channel_ipc_stress PRIVATE kube32_core)
    add_test(NAME test_channel_ipc_stress COMMAND test_channel_ipc_stress)

    # 21b. Large channel messages: fragmentation, reassembly, loss, fan-out
    add_executable(test_channel_ipc_large
        tests/test_channel_ipc_large.cpp
    )
    target_link_libraries(test_channel_ipc_large PRIVATE kube32_core)
    add_test(NAME test_channel_ipc_large COMMAND test_channel_ipc_large)

    # 22. microSD card: HAL over KUBE32_SD_ROOT, pod storage ABI, images pulled from the card
    add_executable(test_sd_card
        tests/test_sd_card.cpp
    )
    target_link_libraries(test_sd_card PRIVATE kube32_core)
    target_compile_definitions(test_sd_card PRIVATE KUBE32_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME test_sd_card COMMAND test_sd_card)

    # 23. Ingress controller: networking.k8s.io/v1 routing, service resolution, static bundles, event streams
    add_executable(test_event_stream tests/test_event_stream.cpp)
    target_link_libraries(test_event_stream PRIVATE kube32_core)
    add_test(NAME test_event_stream COMMAND test_event_stream)

    add_executable(test_ingress
        tests/test_ingress.cpp
    )
    target_link_libraries(test_ingress PRIVATE kube32_core)
    add_test(NAME test_ingress COMMAND test_ingress)

    # 24. Kubelet node status: hardware pin admission, trap exit codes, node telemetry
    add_executable(test_kubelet_node_status
        tests/test_kubelet_node_status.cpp
    )
    target_link_libraries(test_kubelet_node_status PRIVATE kube32_core)
    add_test(NAME test_kubelet_node_status COMMAND test_kubelet_node_status)

    # When the controllers run a pass: store changes, timers, the resync
    add_executable(test_reconcile_loops tests/test_reconcile_loops.cpp)
    target_link_libraries(test_reconcile_loops PRIVATE kube32_core)
    add_test(NAME test_reconcile_loops COMMAND test_reconcile_loops)

    # Node memory as the kubelet admits pods: a board with PSRAM and one
    # without (one pod pool per process)
    add_executable(test_node_memory tests/test_node_memory.cpp)
    target_link_libraries(test_node_memory PRIVATE kube32_core)
    add_test(NAME test_node_memory_psram COMMAND test_node_memory psram)
    add_test(NAME test_node_memory_internal COMMAND test_node_memory internal)
    add_test(NAME test_node_memory_reserved COMMAND test_node_memory reserved)

    # 25. Pipeline memory pooling, K32C wire fuzzing, watchdog and yield behaviour
    add_executable(test_ipc_pipeline
        tests/test_ipc_pipeline.cpp
    )
    target_link_libraries(test_ipc_pipeline PRIVATE kube32_core)
    add_test(NAME test_ipc_pipeline COMMAND test_ipc_pipeline)

    # Container environment: service links, ConfigMap/Secret references, CreateContainerConfigError
    add_executable(test_container_env
        tests/test_container_env.cpp
    )
    target_link_libraries(test_container_env PRIVATE kube32_core)
    add_test(NAME test_container_env COMMAND test_container_env)

    # I2C and UART for pods: admission, driver lifecycle, node capacity, the i2cscan example
    add_executable(test_pod_buses
        tests/test_pod_buses.cpp
    )
    target_link_libraries(test_pod_buses PRIVATE kube32_core)
    add_test(NAME test_pod_buses COMMAND test_pod_buses)

    # I2C device discovery: bus lending, node labels, label patches
    add_executable(test_i2c_discovery
        tests/test_i2c_discovery.cpp
    )
    target_link_libraries(test_i2c_discovery PRIVATE kube32_core)
    add_test(NAME test_i2c_discovery COMMAND test_i2c_discovery)

    # Shared I2C buses: device grants, multiplexer channels, whole-bus claims against grants
    add_executable(test_i2c_sharing
        tests/test_i2c_sharing.cpp
    )
    target_link_libraries(test_i2c_sharing PRIVATE kube32_core)
    add_test(NAME test_i2c_sharing COMMAND test_i2c_sharing)

    # Devices: the API resource, the driver catalog, the Device controller
    add_executable(test_devices
        tests/test_devices.cpp
    )
    target_link_libraries(test_devices PRIVATE kube32_core)
    add_test(NAME test_devices COMMAND test_devices)

    # Checkpoints and moves: the Checkpoint controller, the eviction API, the policies
    add_executable(test_checkpoint_controller tests/test_checkpoint_controller.cpp)
    target_link_libraries(test_checkpoint_controller PRIVATE kube32_core)
    add_test(NAME test_checkpoint_controller COMMAND test_checkpoint_controller)

    # The wasm3 operations each bench kernel executes (docs/benchmarks.md):
    # bench_ops <apps/bench/build/ops.wasm>
    add_executable(bench_ops tools/bench_ops.cpp src/runtime/pod_memory_pool.cpp src/osal/system_posix.cpp)
    target_link_libraries(bench_ops PRIVATE wasm3_opframes)

    # The native stack the device drivers' calls take on a board without tail calls
    add_executable(test_driver_frames tests/test_driver_frames.cpp src/runtime/pod_memory_pool.cpp src/osal/system_posix.cpp)
    target_link_libraries(test_driver_frames PRIVATE wasm3_opframes)
    target_compile_definitions(test_driver_frames PRIVATE KUBE32_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME test_driver_frames COMMAND test_driver_frames)

    # The wasm3 operations of the interpreter speed kernel (kube32.io/interp-mops)
    add_executable(test_interp_kernel tests/test_interp_kernel.cpp src/runtime/pod_memory_pool.cpp src/osal/system_posix.cpp)
    target_link_libraries(test_interp_kernel PRIVATE wasm3_opframes)
    add_test(NAME test_interp_kernel COMMAND test_interp_kernel)

    # Pod snapshots: freeze, snapshot, restore, blockers, the kubelet
    # endpoints, Checkpoint data on the API server, a snapshot from a board
    add_executable(test_pod_snapshot
        tests/test_pod_snapshot.cpp
    )
    target_link_libraries(test_pod_snapshot PRIVATE kube32_core)
    target_compile_definitions(test_pod_snapshot PRIVATE KUBE32_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME test_pod_snapshot COMMAND test_pod_snapshot)

    # The clusterview example against an API server, drawing into memory
    add_executable(test_clusterview_app tests/test_clusterview_app.cpp)
    target_link_libraries(test_clusterview_app PRIVATE kube32_core)
    target_compile_definitions(test_clusterview_app PRIVATE KUBE32_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME test_clusterview_app COMMAND test_clusterview_app)

    # The rfid example against a simulated MFRC522; pod tick intervals
    add_executable(test_rfid_app
        tests/test_rfid_app.cpp
    )
    target_link_libraries(test_rfid_app PRIVATE kube32_core)
    add_test(NAME test_rfid_app COMMAND test_rfid_app)

    # RMT (IR) for pods: admission, channel lifecycle, receive queue, node capacity, the irremote example
    add_executable(test_pod_rmt
        tests/test_pod_rmt.cpp
    )
    target_link_libraries(test_pod_rmt PRIVATE kube32_core)
    add_test(NAME test_pod_rmt COMMAND test_pod_rmt)

    # JSON merge patch and strategic merge patch
    add_executable(test_patch
        tests/test_patch.cpp
    )
    target_link_libraries(test_patch PRIVATE kube32_core)
    add_test(NAME test_patch COMMAND test_patch)
    add_executable(test_server_side_apply tests/test_server_side_apply.cpp)
    target_link_libraries(test_server_side_apply PRIVATE kube32_core)
    add_test(NAME test_server_side_apply COMMAND test_server_side_apply)

    # HTTP streams over the serial console
    add_executable(test_console_relay
        tests/test_console_relay.cpp
    )
    target_link_libraries(test_console_relay PRIVATE kube32_core)
    add_test(NAME test_console_relay COMMAND test_console_relay)

    # Improv Wi-Fi packets on the serial console (browser installers)
    add_executable(test_improv_serial tests/test_improv_serial.cpp)
    target_link_libraries(test_improv_serial PRIVATE kube32_core)
    add_test(NAME test_improv_serial COMMAND test_improv_serial)

    # Firmware rollouts: staging over HTTP, the rollout controller, the
    # kubelet's update agent and the slots' rollback state machine
    add_executable(test_firmware_rollout
        tests/test_firmware_rollout.cpp
    )
    target_link_libraries(test_firmware_rollout PRIVATE kube32_core)
    add_test(NAME test_firmware_rollout COMMAND test_firmware_rollout)

    # A Linux board's speaker and microphone on a simulated sound card: the
    # conversions, the mixer values and the Cardputer's audio semantics
    add_executable(test_linux_audio tests/test_linux_audio.cpp ${KUBE32_LINUX_AUDIO_SRCS})
    target_link_libraries(test_linux_audio PRIVATE pthread)
    add_test(NAME test_linux_audio COMMAND test_linux_audio)

    # Chip capabilities, HardwareMaturity, parameterized drivers, and Linux SBC presets
    add_executable(test_chip_caps tests/test_chip_caps.cpp)
    target_link_libraries(test_chip_caps PRIVATE kube32_core)
    add_test(NAME test_chip_caps COMMAND test_chip_caps)

endif()



