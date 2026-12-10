#ifndef XPLAYER_REQUEST_H
#define XPLAYER_REQUEST_H

#include "xplayer_util.h"
#include "xplayer_types.h"
#include "xqc_downloader.h"
#include "xplayer_transfer.h"

void xqc_player_set_transfer_observer(
    xqc_player_ctx_t *xplayer,
    const xqc_player_transfer_observer_t *observer);
void xqc_player_transfer_begin_request(xqc_player_ctx_t *xplayer,
                                       xqc_downloader_request_t *request);
void xqc_player_transfer_abort_request(xqc_player_ctx_t *xplayer,
                                       xqc_downloader_request_t *request,
                                       int error_code);
int xqc_player_build_request_headers(
    const xqc_player_ctx_t *xplayer, int video_index,
    const xqc_downloader_header_t *builtin_headers, size_t builtin_count,
    xqc_downloader_header_t **out_headers, size_t *out_count);

void xqc_player_on_response_body(xqc_downloader_t *dl,
                                 xqc_downloader_request_t *req,
                                 const uint8_t *data,
                                 size_t len,
                                 void *user_ctx,
                                 uint8_t *fin);
void xqc_player_on_response_complete(xqc_downloader_t *dl,
                                     const xqc_downloader_request_t *req,
                                     int error_code,
                                     const xqc_downloader_stats_t *stats,
                                     void *user_ctx);
void xqc_player_on_response_header(xqc_downloader_t *dl,
                                   const xqc_downloader_request_t *req,
                                   const xqc_downloader_resp_headers_t *headers,
                                   void *user_ctx);
void xqc_player_qoe_update(size_t total_bandwidth,
                           const uint64_t *path_ids,
                           const uint64_t *path_bandwidth_bps,
                           size_t path_count,
                           void *user_ctx);
void xqc_player_on_allocation_updated(xqc_player_ctx_t *xplayer,
                                      void *user_data);

double xqc_player_refresh_abr_bandwidth(xqc_player_ctx_t *xplayer);
void xqc_player_update_allocation(xqc_player_ctx_t *xplayer);
void xqc_player_update_allocation_on_buffer_drop(xqc_player_ctx_t *xplayer);

int xqc_player_send_pending_chunks(xqc_player_ctx_t *xplayer);
int xqc_player_send_one_pending_chunk(xqc_player_ctx_t *xplayer);
int xqc_player_needs_request_replenish(xqc_player_ctx_t *xplayer);

#endif /* XPLAYER_REQUEST_H */
