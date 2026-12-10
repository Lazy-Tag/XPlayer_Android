#ifndef XPLAYER_ANDROID_TRANSFER_POLICY_H
#define XPLAYER_ANDROID_TRANSFER_POLICY_H

/*
 * A visit may only reuse bytes that belong to that logical video.  Failed or
 * cancelled partial bodies must be downloaded again; publishing them under a
 * new epoch would make the SegmentStore expose a terminal stale generation
 * before the replacement request can begin.
 */
static inline int
xpa_transfer_should_republish(int transfer_video_index,
                              int target_video_index,
                              int terminal,
                              int cancelled,
                              int error_code)
{
    if (transfer_video_index != target_video_index) return 0;
    if (terminal && (cancelled || error_code != 0)) return 0;
    return 1;
}

#endif /* XPLAYER_ANDROID_TRANSFER_POLICY_H */
