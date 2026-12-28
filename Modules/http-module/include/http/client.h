// SPDX-License-Identifier: Apache-2.0
#pragma once

/**
 * A streaming HTTP(S) client.
 *
 * All calls block and belong on one task, except http_client_cancel().
 * HTTPS servers are verified against the trusted root certificates of the platform: the certificate bundle on ESP32,
 * the system certificates on the simulator. http_client_set_certificate() replaces them with one root certificate.
 * Redirects are not followed unless http_client_set_max_redirects() allows it. Otherwise read the "location" header and
 * send again. What is sent then is up to the caller: after 303 (and 301 or 302 after a POST) a GET without a body is
 * customary, while 307 and 308 ask for the same method and body.
 * A connection stays open once its response was read to the end, and the next request to the same server uses it
 * again (no new TCP and TLS handshake). The server may close it in the meantime: the client then connects again.
 * A POST or PATCH is not sent twice: when the server closes the connection before it answers, the request fails
 * with HTTP_CLIENT_FAILURE_CONNECT.
 * http_client_disconnect() closes it.
 */

#include <tactility/error.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Why a request failed */
enum HttpClientFailure {
    HTTP_CLIENT_FAILURE_NONE = 0,
    HTTP_CLIENT_FAILURE_URL, // not a valid http:// or https:// URL
    HTTP_CLIENT_FAILURE_CONNECT, // name lookup, connection or TLS handshake
    HTTP_CLIENT_FAILURE_CERTIFICATE, // the server's certificate could not be verified
    HTTP_CLIENT_FAILURE_PROTOCOL, // the server sent an invalid or incomplete response
    HTTP_CLIENT_FAILURE_CANCELLED,
    HTTP_CLIENT_FAILURE_MEMORY,
    HTTP_CLIENT_FAILURE_NOT_OPEN, // there is no open response to read
    HTTP_CLIENT_FAILURE_REQUEST, // not a supported method, or a body without data
    HTTP_CLIENT_FAILURE_TIMEOUT, // the server did not answer in time: the request is still open, see http_client_resume()
    HTTP_CLIENT_FAILURE_REDIRECT, // too many redirects, a redirect without a valid location, or a redirect from https to http
};

/** The TLS versions that HTTPS connections may use */
enum HttpTlsVersion {
    HTTP_TLS_VERSION_ANY = 0, // the newest version that both sides support
    HTTP_TLS_VERSION_1_2, // TLS 1.2 only
    HTTP_TLS_VERSION_1_3, // TLS 1.3 only
};

/** How an HttpClient connects. Fill it in with http_client_config_init() first, then change what is needed. */
struct HttpClientConfig {
    /** The time to wait for the server per step (connect, read, write). The lookup of the server's name comes on top of it. */
    uint32_t timeout_ms;
    /** PEM text of the one root certificate that verifies the servers, or NULL for the trusted roots of the platform */
    const char* certificate_pem;
    enum HttpTlsVersion tls_version;
};

struct HttpClient;

/** Sets the defaults: a timeout of 10 seconds, the trusted roots of the platform and any TLS version */
void http_client_config_init(struct HttpClientConfig* config);

/** @return NULL when out of memory */
struct HttpClient* http_client_alloc(void);

/**
 * Allocates a client that connects as @a config says. The config is copied.
 * @param[in] config the certificate_pem in it must stay valid while the client is used
 * @return NULL when out of memory
 */
struct HttpClient* http_client_alloc_with_config(const struct HttpClientConfig* config);

/** Closes the connection and frees the client. NULL is ignored. */
void http_client_free(struct HttpClient* client);

/**
 * Adds a header to the requests that follow, replacing one with the same name. Both strings are copied.
 * "Host", "Connection", "Content-Length" and "Transfer-Encoding" are set by the client itself.
 * A request with a body needs a "Content-Type" set here. Headers stay set until the client is freed.
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT the name or value contains characters that are not allowed in a header
 */
error_t http_client_set_header(struct HttpClient* client, const char* name, const char* value);

/**
 * Removes a header that http_client_set_header() set, so that the requests that follow don't send it. Unknown names are ignored.
 * @param[in] name case-insensitive
 */
void http_client_remove_header(struct HttpClient* client, const char* name);

/** The time to wait for the server per step, see HttpClientConfig. The default is 10 seconds. Also applies to an open response. */
void http_client_set_timeout(struct HttpClient* client, uint32_t timeout_ms);

/**
 * The time to wait for the server once connected: for the status and headers after the request was sent, and for each
 * part of the body. 0 (the default) uses the timeout of http_client_set_timeout(). A shorter time lets a caller that
 * waits for a slow server look at other things in between, and then wait on with http_client_resume() or http_client_read().
 */
void http_client_set_read_timeout(struct HttpClient* client, uint32_t timeout_ms);

/**
 * Follows redirects (301, 302, 303, 307 and 308) up to this many times within http_client_send(). The default is 0:
 * the response with the redirect is returned as it is.
 * After 303 the request is sent again as a GET without a body (HEAD stays HEAD). After 301 and 302 a POST becomes a GET
 * without a body and other methods are repeated, as 307 and 308 do for every method.
 * Headers that identify the user (Authorization, Cookie, Proxy-Authorization) are not sent to another server.
 * A redirect from https to http, one without a valid location, and one past the limit fail with HTTP_CLIENT_FAILURE_REDIRECT.
 */
void http_client_set_max_redirects(struct HttpClient* client, uint32_t count);

/** @return the URL of the open response: the one of the last request, after the redirects that were followed. Valid until the next send, close or free. */
const char* http_client_get_url(struct HttpClient* client);

/**
 * Verifies the servers of the requests that follow with one root certificate instead of the trusted roots of the platform.
 * @param[in] certificate_pem PEM text that must stay valid while the client is used, or NULL for the trusted roots of the platform
 */
void http_client_set_certificate(struct HttpClient* client, const char* certificate_pem);

/**
 * Sends a request and waits for the status and headers of the response. Closes any response that was open.
 * Any status code counts as success. A response to HEAD has no body: http_client_read() returns 0.
 * @param[in] method "GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS" or "REPORT"
 * @param[in] body what to send along, or NULL. Only used during the call. Not for GET and HEAD.
 * @param[in] body_size the length of the body in bytes
 * @retval ERROR_NONE a response arrived
 * @retval ERROR_INVALID_ARGUMENT the method, URL or body is not valid
 * @retval ERROR_RESOURCE the request failed, see http_client_get_failure()
 * @retval ERROR_TIMEOUT the request was sent, but the status and headers did not arrive in time. The request is
 * still open (http_client_get_failure() is HTTP_CLIENT_FAILURE_TIMEOUT): http_client_resume() waits on, http_client_close() gives up.
 */
error_t http_client_send(struct HttpClient* client, const char* method, const char* url, const void* body, size_t body_size);

/**
 * Sends a GET request and waits for the status and headers of the response. Closes any response that was open.
 * Any status code counts as success.
 * @retval ERROR_NONE a response arrived
 * @retval ERROR_INVALID_ARGUMENT the URL is not valid
 * @retval ERROR_RESOURCE the request failed, see http_client_get_failure()
 * @retval ERROR_TIMEOUT see http_client_send()
 */
error_t http_client_open(struct HttpClient* client, const char* url);

/**
 * Waits on for the status and headers of a request that http_client_send() answered with ERROR_TIMEOUT, for another read timeout.
 * @retval ERROR_NONE a response arrived
 * @retval ERROR_TIMEOUT it did not arrive yet, the request is still open
 * @retval ERROR_RESOURCE the request failed, see http_client_get_failure()
 * @retval ERROR_INVALID_STATE no request is waiting for its response
 */
error_t http_client_resume(struct HttpClient* client);

/** @return the status code of the open response, or 0 */
int http_client_get_status_code(struct HttpClient* client);

/** @return the length of the body, or -1 when the server didn't say */
int64_t http_client_get_content_length(struct HttpClient* client);

/**
 * @param[in] name case-insensitive
 * @return the value of a response header, or NULL. Valid until the next open, close or free.
 */
const char* http_client_get_header(struct HttpClient* client, const char* name);

/**
 * Reads the next part of the body, without any chunked transfer encoding.
 * @return the number of bytes read, 0 at the end of the body, or -1 on failure (including a body that ended early).
 * A body without a length ends when the server closes the connection. With HTTPS, a connection that isn't closed as TLS
 * requires is a failure. With HTTP, such a body can be incomplete without a failure.
 * With the failure HTTP_CLIENT_FAILURE_TIMEOUT the server was too slow, and the response is still open: call again to wait on.
 */
int http_client_read(struct HttpClient* client, void* buffer, size_t size);

/** Why the last open or read failed */
enum HttpClientFailure http_client_get_failure(struct HttpClient* client);

/**
 * Makes the current and following calls fail with HTTP_CLIENT_FAILURE_CANCELLED. Safe to call from any task.
 * A call that is waiting for the server returns within about 200 ms. The lookup of the server's name can't be cancelled:
 * it can take about 7 seconds for each DNS server that doesn't answer.
 * The client stays cancelled until http_client_reset().
 */
void http_client_cancel(struct HttpClient* client);

/** Clears a cancellation, so that the client can be used again */
void http_client_reset(struct HttpClient* client);

/**
 * Ends the open response. A connection whose response was read to the end stays open for the next request,
 * otherwise it is closed. Request headers are kept.
 */
void http_client_close(struct HttpClient* client);

/** Ends the open response and closes the connection, also one that was kept for the next request. Request headers are kept. */
void http_client_disconnect(struct HttpClient* client);

#ifdef __cplusplus
}
#endif
