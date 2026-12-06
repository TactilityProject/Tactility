// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <http/client.h>

#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

/** What to send. The method is one that http_client_send() allows. */
struct HttpClientRequest {
    std::string_view method;
    const std::string& url;
    const char* body;
    size_t bodySize;

    /** Whether the length is sent even when there is nothing */
    bool needsLength() const { return bodySize > 0 || method == "POST" || method == "PUT" || method == "PATCH"; }
};

/** What a backend says about a response that it can't give yet */
constexpr int HTTP_CLIENT_READ_TIMEOUT = -2;

/**
 * The platform's part of an HttpClient: a connection, and the request and response on it.
 * A backend can serve one request after the other (keep-alive) when reusable() is true after a response.
 */
class HttpClientBackend {
public:
    virtual ~HttpClientBackend() = default;

    /**
     * Sends the request and waits for the status and headers (fills in the status code, content length and response headers).
     * @param reuse the backend served a request before and the connection is meant to be used again: no connect and no handshake.
     * HTTP_CLIENT_FAILURE_TIMEOUT: the request is sent but the head is not complete, continue with resume().
     * HTTP_CLIENT_FAILURE_CONNECT with reused set to true and nothing received: the server closed the idle connection.
     */
    virtual HttpClientFailure open(struct HttpClient& client, const HttpClientRequest& request, bool reuse) = 0;

    /** Waits on for the head of a response after open() returned HTTP_CLIENT_FAILURE_TIMEOUT */
    virtual HttpClientFailure resume(struct HttpClient& client) = 0;

    /**
     * See http_client_read(). Returns HTTP_CLIENT_READ_TIMEOUT when the server was too slow: the state is kept, and read() can be called again.
     */
    virtual int read(struct HttpClient& client, void* buffer, size_t size) = 0;

    /** Whether the response was read to the end and the server keeps the connection open, so that another request can use it */
    virtual bool reusable() const = 0;

    /** Whether the server has closed the connection (or sent data nobody asked for) while it was idle */
    virtual bool isStale() = 0;
};

using HttpHeaders = tt::std::vector<std::pair<tt::std::string, tt::std::string>>;

struct HttpClient {
    std::unique_ptr<HttpClientBackend> backend;
    HttpHeaders requestHeaders;
    /** Names in lower case */
    HttpHeaders responseHeaders;
    size_t responseHeaderBytes = 0;
    size_t framingHeaderBytes = 0;
    /** A header that frames the body didn't fit, so the response can't be read */
    bool framingHeaderDropped = false;
    int statusCode = 0;
    int64_t contentLength = -1;
    uint32_t timeoutMs = 10000;
    /** The wait for the server once connected, 0 for timeoutMs */
    uint32_t readTimeoutMs = 0;
    uint32_t maxRedirects = 0;
    /** The URL of the last request */
    std::string currentUrl;
    /** A backend whose response was read to the end, with the scheme, host and port that it is connected to ("https://host:443") */
    std::unique_ptr<HttpClientBackend> idleBackend;
    std::string idleOrigin;
    /** The certificate changed after the connection of backend was verified, so it is not kept */
    bool backendCertificateChanged = false;
    /** The scheme, host and port of the connection of the last request */
    std::string currentOrigin;
    /** The request is sent and its head is not complete: http_client_resume() waits on */
    bool waitingForHead = false;
    /** The request that redirects repeat: the method and, for 307 and 308, the body (copied, as the caller's copy is only valid during the call) */
    std::string redirectMethod;
    std::string redirectBody;
    uint32_t redirectsLeft = 0;
    /** The request goes to another server than the one that the caller chose: no headers that identify the user */
    bool crossOrigin = false;
    /** NULL for the trusted roots of the platform */
    const char* certificatePem = nullptr;
    HttpTlsVersion tlsVersion = HTTP_TLS_VERSION_ANY;
    HttpClientFailure failure = HTTP_CLIENT_FAILURE_NONE;
    std::atomic<bool> cancelled = false;

    /** Keeps a response header, up to a total size limit. The headers that frame the body have a limit of their own. Repeated headers are joined with ", ". */
    void addResponseHeader(const std::string& name, const std::string& value);

    void clearResponseHeaders();

    /** The wait for the server once connected */
    uint32_t effectiveReadTimeoutMs() const { return readTimeoutMs != 0 ? readTimeoutMs : timeoutMs; }
};

/** Implemented per platform */
std::unique_ptr<HttpClientBackend> http_client_create_backend();
