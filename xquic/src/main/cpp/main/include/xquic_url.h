#ifndef XQUIC_CLIENT_URL_H
#define XQUIC_CLIENT_URL_H

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Parse only the authority needed by the legacy JNI transport. Paths and
 * queries remain opaque request data. Both https://host/path (default 443)
 * and https://host:port/path are supported; credentials are rejected. */
static inline int
xqc_cli_parse_url_authority(const char *url, char *host, size_t host_capacity,
    uint16_t *port)
{
    if (url == NULL || host == NULL || host_capacity < 2 || port == NULL) {
        return -1;
    }

    const char *scheme_end = strstr(url, "://");
    if (scheme_end == NULL) {
        return -1;
    }
    size_t scheme_len = (size_t)(scheme_end - url);
    uint16_t default_port = 0;
    if (scheme_len == 5 && strncmp(url, "https", 5) == 0) {
        default_port = 443;
    } else if (scheme_len == 4 && strncmp(url, "http", 4) == 0) {
        default_port = 80;
    } else {
        return -1;
    }

    const char *authority = scheme_end + 3;
    const char *authority_end = strpbrk(authority, "/?#");
    if (authority_end == NULL) {
        authority_end = url + strlen(url);
    }
    if (authority == authority_end
        || memchr(authority, '@', (size_t)(authority_end - authority)) != NULL)
    {
        return -1;
    }

    const char *host_begin = authority;
    const char *host_end = authority_end;
    const char *port_begin = NULL;
    if (*authority == '[') {
        host_begin++;
        host_end = memchr(host_begin, ']', (size_t)(authority_end - host_begin));
        if (host_end == NULL || host_end == host_begin) {
            return -1;
        }
        const char *after_bracket = host_end + 1;
        if (after_bracket < authority_end) {
            if (*after_bracket != ':') {
                return -1;
            }
            port_begin = after_bracket + 1;
        }
    } else {
        const char *colon = memchr(authority, ':',
                                   (size_t)(authority_end - authority));
        if (colon != NULL) {
            /* IPv6 literals must use RFC 3986 brackets. */
            if (memchr(colon + 1, ':', (size_t)(authority_end - colon - 1)) != NULL) {
                return -1;
            }
            host_end = colon;
            port_begin = colon + 1;
        }
    }

    size_t host_len = (size_t)(host_end - host_begin);
    if (host_len == 0 || host_len >= host_capacity) {
        return -1;
    }
    memcpy(host, host_begin, host_len);
    host[host_len] = '\0';

    if (port_begin == NULL) {
        *port = default_port;
        return 0;
    }
    if (port_begin == authority_end) {
        return -1;
    }
    unsigned long parsed = 0;
    for (const char *cursor = port_begin; cursor < authority_end; cursor++) {
        if (!isdigit((unsigned char)*cursor)) {
            return -1;
        }
        parsed = parsed * 10UL + (unsigned long)(*cursor - '0');
        if (parsed > 65535UL) {
            return -1;
        }
    }
    if (parsed == 0) {
        return -1;
    }
    *port = (uint16_t)parsed;
    return 0;
}

#endif
