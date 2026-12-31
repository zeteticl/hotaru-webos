/* Application-owned PSN requests. Inspired by the bounded replies and
 * no-redirect credential policy in joinacki/hotaru-webos (91332b8). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PSN_REPLY_LIMIT (64u * 1024u)

struct http_buf {
    char *data;
    size_t len;
};

static inline void psn_clear_bytes(void *bytes, size_t length) {
    volatile unsigned char *p = bytes;
    while (length--) *p++ = 0;
}

/* Allocate once on first use. A resize must not leave a second copy of a
 * partially received token in freed storage. Reserve the trailing NUL. */
static inline size_t http_write_cb(char *ptr, size_t size, size_t count, void *user) {
    struct http_buf *reply = user;
    if (!reply || !ptr || !size || !count || reply->len > PSN_REPLY_LIMIT ||
        count > (PSN_REPLY_LIMIT - reply->len) / size)
        return 0;
    if (!reply->data) {
        reply->data = malloc(PSN_REPLY_LIMIT + 1);
        if (!reply->data) return 0;
    }
    size_t bytes = size * count;
    memcpy(reply->data + reply->len, ptr, bytes);
    reply->len += bytes;
    reply->data[reply->len] = '\0';
    return bytes;
}

static inline void http_buf_free(struct http_buf *reply) {
    if (reply->data) psn_clear_bytes(reply->data, reply->len);
    free(reply->data);
    *reply = (struct http_buf){ 0 };
}

/* The legacy profile endpoint is returned by an API. Only pass the bearer
 * header to a PlayStation service, never to an arbitrary avatar image host. */
static inline bool psn_profile_origin(const char *url) {
    if (!url || strncmp(url, "https://", 8) != 0) return false;
    const char *name = url + 8;
    size_t len = strcspn(name, "/?#");
    if (len == 0 || len > 253 || name[0] == '.' || name[len - 1] == '.') return false;
    for (size_t i = 0; i < len; ++i) {
        char c = name[i];
        if (c == '.' && i && name[i - 1] == '.') return false;
        if (!(c == '.' || c == '-' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'))) return false;
    }
    const char *suffix = ".playstation.net";
    size_t n = strlen(suffix);
    return len > n && (!memcmp(name + len - n, suffix, n) || !memcmp(name + len - n, ".playstation.com", n));
}

#ifdef HOTARU_HAVE_LIBCHIAKI
#include <curl/curl.h>
/* No redirect for signed requests. An unauthenticated image may move to
 * another HTTPS CDN. Never fall back to an unverified connection. */
static inline bool psn_transport(CURL *h, const char *url, bool public_image) {
    if (!url || strncmp(url, "https://", 8) != 0) return false;
    return curl_easy_setopt(h, CURLOPT_URL, url) == CURLE_OK &&
           curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "https") == CURLE_OK &&
           curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "https") == CURLE_OK &&
           curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, public_image ? 1L : 0L) == CURLE_OK &&
           curl_easy_setopt(h, CURLOPT_MAXREDIRS, 3L) == CURLE_OK &&
           curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
           curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L) == CURLE_OK &&
           curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L) == CURLE_OK;
}
#endif
