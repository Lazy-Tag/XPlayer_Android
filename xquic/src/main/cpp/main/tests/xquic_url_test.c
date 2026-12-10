#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "xquic_url.h"

static void
expect_url(const char *url, const char *expected_host, uint16_t expected_port)
{
    char host[256] = {0};
    uint16_t port = 0;
    assert(xqc_cli_parse_url_authority(url, host, sizeof(host), &port) == 0);
    assert(strcmp(host, expected_host) == 0);
    assert(port == expected_port);
}

int
main(void)
{
    expect_url("https://192.0.2.10/v1/xplayer/feed", "192.0.2.10", 443);
    expect_url("https://192.0.2.10:443/v1/xplayer/feed", "192.0.2.10", 443);
    expect_url("https://media.example.test:9443/resource/a", "media.example.test", 9443);
    expect_url("http://127.0.0.1/resource", "127.0.0.1", 80);
    expect_url("https://[2001:db8::1]/resource", "2001:db8::1", 443);

    char host[256] = {0};
    uint16_t port = 0;
    assert(xqc_cli_parse_url_authority("ftp://host/file", host, sizeof(host), &port) != 0);
    assert(xqc_cli_parse_url_authority("https://user:secret@host/file", host,
                                       sizeof(host), &port) != 0);
    assert(xqc_cli_parse_url_authority("https://host:/file", host, sizeof(host), &port) != 0);
    assert(xqc_cli_parse_url_authority("https://host:65536/file", host, sizeof(host), &port) != 0);
    assert(xqc_cli_parse_url_authority("https:///file", host, sizeof(host), &port) != 0);
    return 0;
}
