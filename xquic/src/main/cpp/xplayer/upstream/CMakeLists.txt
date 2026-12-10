### demo client/server ###

# 公共：视频/MPD/MP4 解析等
set(VIDEO_SOURCES
        abr/xqc_abr_bandwidth_estimator.c
        abr/xqc_abr_util.c
        abr/xqc_abr_amphi.c
        abr/xqc_abr_dashlet_online.c
        abr/xqc_abr_deload.c
        abr/xqc_abr_gamora.c
        abr/xqc_abr_dashlet_mpc.c
        abr/xqc_abr_oracle.c
        abr/xqc_abr_throughput.c
        abr/xqc_abr_common.c
        video/xqc_video_buffer.c
        video/xqc_video_ctx.c
        video/xqc_video_switch_model.c
        xplayer/xplayer_init.c
        xplayer/xplayer_request.c
        xplayer/xplayer_idle_checker.c
        xplayer/xplayer_qoe.c
        xplayer/xplayer_consumer.c
        xplayer/xplayer_user_ops.c
        util/xplayer_log.c
        util/xplayer_util.c
        parser/xqc_args.c
        parser/xqc_mpd.c
        parser/xqc_mp4_box.c
        parser/xqc_mp4_common.c
        parser/xqc_mp4_frag.c
        parser/xqc_mp4_index.c
        preload/xqc_preload.c
        preload/xqc_video_amphi.c
        preload/xqc_video_dashlet.c
        preload/xqc_video_deload.c
        preload/xqc_gamora_policy.c
        preload/xqc_video_gamora.c
        preload/xqc_video_oracle.c
        allocation/xqc_smdp_abr.c
        allocation/xqc_smdp_allocation.c
        allocation/xqc_smdp_allocation_worker.c
        allocation/xqc_smdp_abr_cache.c
        allocation/xqc_smdp_candidate.c
        allocation/xqc_smdp_search.c
        allocation/xqc_smdp_eval.c
        allocation/xqc_smdp_memo.c
        allocation/xqc_smdp_opt.c
        allocation/xqc_smdp_state.c
        allocation/xqc_smdp_switch.c
        network/xqc_downloader.c
        network/xqc_request_queue.c
)

# player 公共源码
set(COMMON_SOURCES
        ${VIDEO_SOURCES}
)

# Windows 依赖（若需要 getopt）
if(${CMAKE_SYSTEM_NAME} MATCHES "Windows")
    set(GETOPT_SOURCES ${GETOPT_SOURCES})
endif()

find_package(LibXml2 REQUIRED)

include_directories(
        "${CMAKE_SOURCE_DIR}/"
        "${CMAKE_SOURCE_DIR}/player"
        "${CMAKE_SOURCE_DIR}/player/xplayer"
        "${CMAKE_SOURCE_DIR}/player/util"
        "${CMAKE_SOURCE_DIR}/player/abr"
        "${CMAKE_SOURCE_DIR}/player/video"
        "${CMAKE_SOURCE_DIR}/player/parser"
        "${CMAKE_SOURCE_DIR}/player/preload"
        "${CMAKE_SOURCE_DIR}/player/network"
        "${CMAKE_SOURCE_DIR}/player/allocation"
        "${CMAKE_SOURCE_DIR}/include"
        ${CMAKE_SOURCE_DIR}
        ${CUNIT_INCLUDE_DIRS}
        ${LIBEVENT_INCLUDE_DIR}
        ${LIBXML2_INCLUDE_DIR}
)

add_executable(player
        ${COMMON_SOURCES}
        main.c
        ${GETOPT_SOURCES}
)

target_link_libraries(player
        ${APP_DEPEND_LIBS}
        ${LIBXML2_LIBRARIES}
)

add_executable(smdp_unit_test
        ${COMMON_SOURCES}
        allocation/xqc_smdp_unit_test.c
        ${GETOPT_SOURCES}
)

target_link_libraries(smdp_unit_test
        ${APP_DEPEND_LIBS}
        ${LIBXML2_LIBRARIES}
)

add_executable(video_ctx_unit_test
        ${COMMON_SOURCES}
        video/xqc_video_ctx_unit_test.c
        ${GETOPT_SOURCES}
)

target_link_libraries(video_ctx_unit_test
        ${APP_DEPEND_LIBS}
        ${LIBXML2_LIBRARIES}
)

add_executable(user_ops_unit_test
        xplayer/xplayer_user_ops.c
        xplayer/xplayer_user_ops_unit_test.c
)

add_executable(mp4_frag_unit_test
        parser/xqc_mp4_frag_unit_test.c
        parser/xqc_mp4_frag.c
        parser/xqc_mp4_box.c
        parser/xqc_mp4_common.c
)
