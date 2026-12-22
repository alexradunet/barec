/* HTTP over libcurl: one blocking transfer at a time, which a signal, an idle limit or the caller can cut. */
#include "barec.h"

#include <curl/curl.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    const http_request *req;
    http_result *res;
    CURL *curl;
    double last_data;
    bool idle, cancelled, too_large;
} transfer;

/* The status of an "HTTP/1.1 200 OK" line, 0 for another header. curl's buffer has no NUL at its end, so nothing here
   reads past len. */
static int status_of(const char *line, size_t len) {
    const char *at = len >= 5 && !strncasecmp(line, "HTTP/", 5) ? memchr(line, ' ', len) : NULL, *end = line + len;
    int status = 0;
    if (at)
        for (at++; at < end && *at >= '0' && *at <= '9' && status < 1000; at++) status = status * 10 + (*at - '0');
    return status;
}

static size_t on_header(char *data, size_t size, size_t n, void *ctx) {
    transfer *t = ctx;
    size_t len = size * n;
    static const struct {
        const char *name;
        size_t at;
    } wanted[] = {{"content-type:", offsetof(http_result, content_type)},
                  {"retry-after:", offsetof(http_result, retry_after)}};
    t->last_data = mono_s();
    /* "HTTP/1.1 100 Continue" is not an answer yet: only a final status means the server took the request */
    if (status_of(data, len) >= 200) t->res->started = true;
    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++) {
        size_t k = strlen(wanted[i].name);
        if (len > k && !strncasecmp(data, wanted[i].name, k)) {
            char *raw = xstrndup(data + k, len - k), **slot = (char **)((char *)t->res + wanted[i].at);
            free(*slot);
            *slot = str_strip(raw);
            free(raw);
        }
    }
    return len;
}

static size_t on_body(char *data, size_t size, size_t n, void *ctx) {
    transfer *t = ctx;
    size_t len = size * n;
    t->last_data = mono_s();
    if (!t->res->status) curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &t->res->status);
    if (t->req->on_data && t->res->status >= 200 && t->res->status < 300) {
        t->too_large = !t->req->on_data(t->req->ctx, data, len);
    } else if (t->res->body.len + len > MAX_ANSWER_BYTES) {
        t->too_large = true;
    } else {
        sb_add(&t->res->body, data, len);
    }
    if (t->too_large) return 0;           /* fewer than were given: curl stops */
    return len;
}

static int on_progress(void *ctx, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a, (void)b, (void)c, (void)d;
    transfer *t = ctx;
    if (t->req->cancellable && g_cancel) {
        t->cancelled = true;
        return 1;
    }
    if (t->req->idle_timeout_s > 0 && mono_s() - t->last_data > t->req->idle_timeout_s) {
        t->idle = true;
        return 1;
    }
    return 0;
}

/* libcurl knows the one certificate file of the system it was built on. The released binary runs on others, so when
   that file is not there, the first that is. */
static void find_certificates(CURL *curl) {
#if LIBCURL_VERSION_NUM >= 0x075400                 /* 7.84.0: CURLINFO_CAINFO */
    static const char *const files[] = {
        "/etc/ssl/certs/ca-certificates.crt",       /* Debian, Alpine, Arch */
        "/etc/pki/tls/certs/ca-bundle.crt",         /* Fedora, RHEL */
        "/etc/ssl/ca-bundle.pem",                   /* openSUSE */
        "/etc/ssl/cert.pem", NULL};
    char *built_in = NULL;
    if (curl_easy_getinfo(curl, CURLINFO_CAINFO, &built_in) != CURLE_OK || !built_in || is_file(built_in)) return;
    for (const char *const *file = files; *file; file++) {
        if (!is_file(*file)) continue;
        curl_easy_setopt(curl, CURLOPT_CAINFO, *file);
        return;
    }
#else
    (void)curl;
#endif
}

void http_perform(const http_request *req, http_result *res) {
    static bool ready;
    if (!ready) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        ready = true;
    }
    memset(res, 0, sizeof *res);
    sb_init(&res->body);
    CURL *curl = curl_easy_init();
    if (!curl) {
        res->net = NET_OTHER;
        res->error = xstrdup("libcurl could not start");
        return;
    }
    transfer t = {req, res, curl, mono_s(), false, false, false};
    struct curl_slist *headers = NULL;
    for (const char **h = req->headers; h && *h; h++) headers = curl_slist_append(headers, *h);
    /* curl would wait for a "100 Continue" before sending a larger body; not every server sends one */
    if (req->body) headers = curl_slist_append(headers, "Expect:");
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_URL, req->url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "barec/" BAREC_VERSION);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    find_certificates(curl);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &t);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &t);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &t);
    /* A redirect would carry the configured headers (a key) to whatever address it names. */
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    if (req->timeout_s > 0) curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)(req->timeout_s * 1000));
    if (req->body) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req->body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(req->body));
    }
    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res->status);
    long os_errno = 0;
    curl_easy_getinfo(curl, CURLINFO_OS_ERRNO, &os_errno);
    if (rc == CURLE_OK) res->net = NET_OK;
    else if (t.cancelled) res->net = NET_CANCELLED;
    else if (t.too_large) res->net = NET_TOO_LARGE;
    else if (t.idle || rc == CURLE_OPERATION_TIMEDOUT) res->net = NET_TIMEOUT;
    else if (rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_RESOLVE_PROXY) res->net = NET_DNS;
    else if (rc == CURLE_COULDNT_CONNECT) res->net = os_errno == ECONNREFUSED ? NET_REFUSED : NET_CONNECT;
    else if (rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CACERT_BADFILE) res->net = NET_TLS;
    else if (rc == CURLE_PARTIAL_FILE || rc == CURLE_RECV_ERROR || rc == CURLE_GOT_NOTHING || rc == CURLE_SEND_ERROR
             || rc == CURLE_HTTP2 || rc == CURLE_HTTP2_STREAM)
        res->net = NET_CUT;
    else res->net = NET_OTHER;
    if (t.too_large) res->error = fmt("the answer is larger than %d MiB, the most barec reads", MAX_ANSWER_BYTES >> 20);
    else if (res->net != NET_OK) res->error = xstrdup(errbuf[0] ? errbuf : curl_easy_strerror(rc));
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
}

void http_result_free(http_result *res) {
    sb_free(&res->body);
    free(res->content_type);
    free(res->retry_after);
    free(res->error);
    memset(res, 0, sizeof *res);
}

cJSON *http_get_json(const char *url, const char *bearer, double timeout_s, char **error) {
    char *auth = bearer && *bearer ? fmt("Authorization: Bearer %s", bearer) : NULL;
    const char *headers[] = {"Accept: application/json", auth, NULL};
    http_request req = {.url = url, .headers = headers, .timeout_s = timeout_s};
    http_result res;
    http_perform(&req, &res);
    cJSON *out = NULL;
    if (res.net != NET_OK) {
        if (error) *error = fmt("could not reach %s (%s)", url, res.error ? res.error : "no answer");
    } else if (res.status < 200 || res.status >= 300) {
        char *detail = error_detail(res.body.s);
        if (error) *error = fmt("%s answered HTTP %ld: %s", url, res.status, detail);
        free(detail);
    } else {
        out = cJSON_Parse(res.body.s);
        if (!out && error) *error = fmt("%s did not answer with JSON", url);
    }
    free(auth);
    http_result_free(&res);
    return out;
}

/* The seconds form only: servers rarely send dates, and the caller caps the wait anyway. */
double parse_retry_after(const char *value) {
    if (!value || !*value) return -1;
    char *end;
    double seconds = strtod(value, &end);
    if (end == value || *end || !isfinite(seconds)) return -1;
    return seconds < 0 ? 0 : seconds;
}
