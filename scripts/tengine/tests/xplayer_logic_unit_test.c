#include <assert.h>
#include <stdint.h>

#include "src/transport/xqc_xplayer_logic.h"

int
main(void)
{
    /* Exact qoe_test/default deadline threshold boundaries: u=0.2, high=1.0. */
    assert(xqc_xplayer_deadline_server_decision(1.000001, 2000000)
           == XQC_XPLAYER_DEADLINE_HIGH_BUFFER_SKIP);
    assert(xqc_xplayer_deadline_server_decision(1.0, 1000000)
           == XQC_XPLAYER_DEADLINE_WAIT);
    assert(xqc_xplayer_deadline_server_decision(0.2, 200000)
           == XQC_XPLAYER_DEADLINE_WAIT);
    assert(xqc_xplayer_deadline_server_decision(0.199999, 1)
           == XQC_XPLAYER_DEADLINE_REINJECT);
    assert(xqc_xplayer_deadline_server_decision(0.5, 500001)
           == XQC_XPLAYER_DEADLINE_REINJECT);
    assert(xqc_xplayer_deadline_server_decision(0.5, 500000)
           == XQC_XPLAYER_DEADLINE_WAIT);

    /* Amphi path-ratio scheduling requires a server, negotiated M, and two
     * simultaneously positive and sendable streams. */
    assert(!xqc_xplayer_amphi_multistream_enabled(0, 1, 2, 2));
    assert(!xqc_xplayer_amphi_multistream_enabled(1, 0, 2, 2));
    assert(!xqc_xplayer_amphi_multistream_enabled(1, 1, 1, 2));
    assert(!xqc_xplayer_amphi_multistream_enabled(1, 1, 2, 1));
    assert(xqc_xplayer_amphi_multistream_enabled(1, 1, 2, 2));
    assert(xqc_xplayer_amphi_multistream_enabled(1, 1, 3, 3));
    return 0;
}
