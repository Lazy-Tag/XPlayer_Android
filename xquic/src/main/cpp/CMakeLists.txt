cmake_minimum_required(VERSION 3.22)

project(xplayer LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Keep build-machine paths out of diagnostics and debug records in the APK.
if(ANDROID)
    add_compile_options(
        "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=native"
        "-ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=build"
        "-ffile-prefix-map=${CMAKE_ANDROID_NDK}=ndk")
endif()

if(NOT ANDROID_ABI)
    set(ANDROID_ABI "${CMAKE_ANDROID_ARCH_ABI}")
endif()

set(XQUIC_PUBLIC_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/share_libs/include")
set(XQUIC_PREBUILT_LIBRARY
    "${CMAKE_CURRENT_SOURCE_DIR}/share_libs/${ANDROID_ABI}/libxquic.so")
if(NOT EXISTS "${XQUIC_PREBUILT_LIBRARY}")
    message(FATAL_ERROR "Missing xquic library for ABI ${ANDROID_ABI}: ${XQUIC_PREBUILT_LIBRARY}")
endif()

add_library(xquic_prebuilt SHARED IMPORTED GLOBAL)
set_target_properties(xquic_prebuilt PROPERTIES
    IMPORTED_LOCATION "${XQUIC_PREBUILT_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${XQUIC_PUBLIC_INCLUDE_DIR}")

set(XPLAYER_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/xplayer/upstream")
set(XPLAYER_INCLUDE_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}/xplayer/platform/include"
    "${XPLAYER_ROOT}"
    "${XPLAYER_ROOT}/xplayer"
    "${XPLAYER_ROOT}/util"
    "${XPLAYER_ROOT}/abr"
    "${XPLAYER_ROOT}/video"
    "${XPLAYER_ROOT}/parser"
    "${XPLAYER_ROOT}/preload"
    "${XPLAYER_ROOT}/network"
    "${XPLAYER_ROOT}/allocation"
    "${CMAKE_CURRENT_SOURCE_DIR}/xplayer_bridge"
    "${XQUIC_PUBLIC_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/share_libs/include/ev")

set(XPLAYER_CORE_SOURCES
    xplayer/upstream/abr/xqc_abr_bandwidth_estimator.c
    xplayer/upstream/abr/xqc_abr_util.c
    xplayer/upstream/abr/xqc_abr_amphi.c
    xplayer/upstream/abr/xqc_abr_dashlet_online.c
    xplayer/upstream/abr/xqc_abr_deload.c
    xplayer/upstream/abr/xqc_abr_gamora.c
    xplayer/upstream/abr/xqc_abr_dashlet_mpc.c
    xplayer/upstream/abr/xqc_abr_oracle.c
    xplayer/upstream/abr/xqc_abr_throughput.c
    xplayer/upstream/abr/xqc_abr_common.c
    xplayer/upstream/video/xqc_video_buffer.c
    xplayer/upstream/video/xqc_video_ctx.c
    xplayer/upstream/video/xqc_video_switch_model.c
    xplayer/upstream/xplayer/xplayer_init.c
    xplayer/upstream/xplayer/xplayer_request.c
    xplayer/upstream/xplayer/xplayer_idle_checker.c
    xplayer/upstream/xplayer/xplayer_qoe.c
    xplayer/upstream/xplayer/xplayer_consumer.c
    xplayer/upstream/xplayer/xplayer_user_ops.c
    xplayer/upstream/util/xplayer_log.c
    xplayer/upstream/util/xplayer_util.c
    xplayer/upstream/parser/xqc_args.c
    xplayer/upstream/parser/xqc_mpd_adapter.c
    xplayer/upstream/parser/xqc_mp4_box.c
    xplayer/upstream/parser/xqc_mp4_common.c
    xplayer/upstream/parser/xqc_mp4_frag.c
    xplayer/upstream/parser/xqc_mp4_index.c
    xplayer/upstream/preload/xqc_preload.c
    xplayer/upstream/preload/xqc_video_amphi.c
    xplayer/upstream/preload/xqc_video_dashlet.c
    xplayer/upstream/preload/xqc_video_deload.c
    xplayer/upstream/preload/xqc_gamora_policy.c
    xplayer/upstream/preload/xqc_video_gamora.c
    xplayer/upstream/preload/xqc_video_oracle.c
    xplayer/upstream/allocation/xqc_smdp_abr.c
    xplayer/upstream/allocation/xqc_smdp_allocation.c
    xplayer/upstream/allocation/xqc_smdp_allocation_worker.c
    xplayer/upstream/allocation/xqc_smdp_abr_cache.c
    xplayer/upstream/allocation/xqc_smdp_candidate.c
    xplayer/upstream/allocation/xqc_smdp_search.c
    xplayer/upstream/allocation/xqc_smdp_eval.c
    xplayer/upstream/allocation/xqc_smdp_memo.c
    xplayer/upstream/allocation/xqc_smdp_opt.c
    xplayer/upstream/allocation/xqc_smdp_state.c
    xplayer/upstream/allocation/xqc_smdp_switch.c
    xplayer/upstream/network/xqc_downloader.c
    xplayer/upstream/network/xqc_request_queue.c)

set(XPLAYER_LIBXML2_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libxml2"
    CACHE PATH "Pinned Android libxml2 artifact root")
set(XPLAYER_LIBXML2_INCLUDE_DIR "${XPLAYER_LIBXML2_ROOT}/include")
set(XPLAYER_LIBXML2_LIBRARY
    "${XPLAYER_LIBXML2_ROOT}/${ANDROID_ABI}/libxml2.a")

if(EXISTS "${XPLAYER_LIBXML2_INCLUDE_DIR}/libxml2/libxml/parser.h"
   AND EXISTS "${XPLAYER_LIBXML2_LIBRARY}")
    add_library(xplayer_libxml2 STATIC IMPORTED GLOBAL)
    set_target_properties(xplayer_libxml2 PROPERTIES
        IMPORTED_LOCATION "${XPLAYER_LIBXML2_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES
            "${XPLAYER_LIBXML2_INCLUDE_DIR};${XPLAYER_LIBXML2_INCLUDE_DIR}/libxml2")
    list(APPEND XPLAYER_CORE_SOURCES xplayer/upstream/parser/xqc_mpd.c)
    set(XPLAYER_HAS_LIBXML2 1)
else()
    add_library(xplayer_libxml2 INTERFACE)
    set(XPLAYER_HAS_LIBXML2 0)
    message(WARNING
        "Pinned libxml2 is unavailable for ${ANDROID_ABI}; xplayer_core will "
        "require xqc_mpd_set_parser_adapter() before a session starts")
endif()

add_library(xplayer_core STATIC ${XPLAYER_CORE_SOURCES})
target_include_directories(xplayer_core PUBLIC ${XPLAYER_INCLUDE_DIRS})
target_compile_definitions(xplayer_core PUBLIC
    XPLAYER_ANDROID=1
    XPLAYER_HAS_LIBXML2=${XPLAYER_HAS_LIBXML2})
target_compile_options(xplayer_core PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-unused-function)
target_link_libraries(xplayer_core PUBLIC
    xquic_prebuilt
    xplayer_libxml2
    m)

set(XNET_LEGACY_SOURCES
    native_xquic_jni.c
    main/xquic_client_long.c
    main/xquic_client_short.c
    main/src/xquic_engine_callback.c
    main/src/xquic_h3_callbacks.c
    main/src/xquic_h3_ctrl.c
    main/src/xquic_hq_callbacks.c
    main/src/xquic_hq_ctrl.c
    main/src/xquic_path.c
    main/src/xquic_socket.c
    main/src/xquic_transport_callbacks.c)

add_library(xnet-lib SHARED
    ${XNET_LEGACY_SOURCES}
    native_xplayer_jni.c
    share_libs/src/cJSON.c
    share_libs/src/ev/ev.c
    share_libs/src/ev/event.c
    xplayer_bridge/xplayer_segment_store.c
    xplayer/android/xplayer_android_provider.c)

target_include_directories(xnet-lib PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/main/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/main"
    "${CMAKE_CURRENT_SOURCE_DIR}/share_libs/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/share_libs/include/xquic"
    "${CMAKE_CURRENT_SOURCE_DIR}/share_libs/include/ev"
    "${CMAKE_CURRENT_SOURCE_DIR}/xplayer_bridge"
    ${XPLAYER_INCLUDE_DIRS})
target_compile_options(xnet-lib PRIVATE -O3)

find_library(ANDROID_LIBRARY android)
find_library(LOG_LIBRARY log)
find_library(DL_LIBRARY dl)

target_link_libraries(xnet-lib PRIVATE
    xplayer_core
    xquic_prebuilt
    ${ANDROID_LIBRARY}
    ${LOG_LIBRARY}
    ${DL_LIBRARY}
    m)

# Android 15+ devices may use a 16 KiB page size.  All native outputs use a
# compatible maximum page size; the prebuilt dependency gate verifies xquic.
target_link_options(xnet-lib PRIVATE "-Wl,-z,max-page-size=16384")
