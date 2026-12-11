// SPDX-License-Identifier: Apache-2.0
#include <http/private/client.h>
#include <http/private/http_parsing.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <iterator>
#include <new>
#include <string_view>

namespace {

constexpr size_t MAX_RESPONSE_HEADER_BYTES = 8192;
constexpr size_t MAX_FRAMING_HEADER_BYTES = 256;
constexpr std::string_view METHODS[] = { "GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS", "REPORT" };

tt::std::string to_lower(std::string_view input) {
    tt::std::string text(input);
    for (auto& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

}

void HttpClient::addResponseHeader(const std::string& name, const std::string& value) {
    const auto lowerName = to_lower(name);
    const bool framing = lowerName == "content-length" || lowerName == "transfer-encoding";
    size_t& usedBytes = framing ? framingHeaderBytes : responseHeaderBytes;
    if (usedBytes + name.size() + value.size() > (framing ? MAX_FRAMING_HEADER_BYTES : MAX_RESPONSE_HEADER_BYTES)) {
        framingHeaderDropped = framingHeaderDropped || framing;
        return;
    }
    usedBytes += name.size() + value.size();
    for (auto& header : responseHeaders) {
        if (header.first == lowerName) {
            header.second.append(", ").append(value);
            return;
        }
    }
    responseHeaders.emplace_back(lowerName, tt::std::string(value));
}

void HttpClient::clearResponseHeaders() {
    responseHeaders.clear();
    responseHeaderBytes = 0;
    framingHeaderBytes = 0;
    framingHeaderDropped = false;
}

extern "C" {

void http_client_config_init(HttpClientConfig* config) {
    *config = {
        .timeout_ms = 10000,
        .certificate_pem = nullptr,
        .tls_version = HTTP_TLS_VERSION_ANY,
    };
}

HttpClient* http_client_alloc() {
    return new (std::nothrow) HttpClient();
}

HttpClient* http_client_alloc_with_config(const HttpClientConfig* config) {
    auto* client = new (std::nothrow) HttpClient();
    if (client != nullptr) {
        client->timeoutMs = config->timeout_ms;
        client->certificatePem = config->certificate_pem;
        client->tlsVersion = config->tls_version;
    }
    return client;
}

void http_client_free(HttpClient* client) {
    delete client;
}

error_t http_client_set_header(HttpClient* client, const char* name, const char* value) {
    if (!http_is_valid_header_name(name) || !http_is_valid_header_value(value)) {
        return ERROR_INVALID_ARGUMENT;
    }
    const auto lowerName = to_lower(name);
    if (lowerName == "host" || lowerName == "connection" || lowerName == "content-length" || lowerName == "transfer-encoding") {
        return ERROR_INVALID_ARGUMENT;
    }
    for (auto& header : client->requestHeaders) {
        if (to_lower(header.first) == lowerName) {
            header.second = value;
            return ERROR_NONE;
        }
    }
    client->requestHeaders.emplace_back(name, value);
    return ERROR_NONE;
}

void http_client_remove_header(HttpClient* client, const char* name) {
    if (name == nullptr) {
        return;
    }
    const auto lowerName = to_lower(name);
    auto& headers = client->requestHeaders;
    headers.erase(std::remove_if(headers.begin(), headers.end(), [&lowerName](const auto& header) { return to_lower(header.first) == lowerName; }), headers.end());
}

void http_client_set_timeout(HttpClient* client, uint32_t timeout_ms) {
    client->timeoutMs = timeout_ms;
}

void http_client_set_read_timeout(HttpClient* client, uint32_t timeout_ms) {
    client->readTimeoutMs = timeout_ms;
}

void http_client_set_max_redirects(HttpClient* client, uint32_t count) {
    client->maxRedirects = count;
}

const char* http_client_get_url(HttpClient* client) {
    return client->currentUrl.c_str();
}

void http_client_set_certificate(HttpClient* client, const char* certificate_pem) {
    client->certificatePem = certificate_pem;
    // A kept connection, and the one of the open response, were verified with the old certificate
    client->idleBackend = nullptr;
    client->backendCertificateChanged = true;
}

void http_client_close(HttpClient* client) {
    // A response that was read to the end leaves a connection that the next request to the same server can use
    if (client->backend != nullptr && !client->cancelled && !client->backendCertificateChanged && client->backend->reusable()) {
        client->idleBackend = std::move(client->backend);
        client->idleOrigin = client->currentOrigin;
    }
    client->backend = nullptr;
    client->waitingForHead = false;
    client->clearResponseHeaders();
    client->statusCode = 0;
    client->contentLength = -1;
}

void http_client_disconnect(HttpClient* client) {
    client->backend = nullptr;
    client->idleBackend = nullptr;
    http_client_close(client);
}

namespace {

bool is_idempotent(std::string_view method) {
    return method != "POST" && method != "PATCH";
}

/** Sends a request on a kept connection to the server when there is one, otherwise on a new connection */
HttpClientFailure start_request(HttpClient* client, std::string_view method, const std::string& url, const char* body, size_t bodySize) {
    HttpUrl parsed;
    if (!http_parse_url(url, parsed)) {
        return HTTP_CLIENT_FAILURE_URL;
    }
    const std::string origin = std::string(parsed.secure ? "https://" : "http://") + http_host_header(parsed);
    client->currentUrl = url;
    client->currentOrigin = origin;
    const HttpClientRequest request { method, url, body, bodySize };

    std::unique_ptr<HttpClientBackend> kept = std::move(client->idleBackend);
    if (kept != nullptr && client->idleOrigin == origin && !kept->isStale()) {
        client->backend = std::move(kept);
        const HttpClientFailure failure = client->backend->open(*client, request, true);
        // The server closed the connection while it was idle, or just now: a new one. The server may have
        // received the request, so only a request that can be repeated without harm is sent again.
        if (failure != HTTP_CLIENT_FAILURE_CONNECT || client->cancelled || !is_idempotent(method)) {
            return failure;
        }
        client->backend = nullptr;
        client->clearResponseHeaders();
        client->statusCode = 0;
        client->contentLength = -1;
    }
    client->backend = http_client_create_backend();
    if (client->backend == nullptr) {
        return HTTP_CLIENT_FAILURE_MEMORY;
    }
    client->backendCertificateChanged = false;
    return client->backend->open(*client, request, false);
}

bool is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/** Turns what open() or resume() reported into the result of a call, and follows the redirects that are allowed */
error_t complete_request(HttpClient* client, HttpClientFailure failure) {
    while (true) {
        if (failure == HTTP_CLIENT_FAILURE_TIMEOUT && !client->cancelled) {
            client->waitingForHead = true;
            client->failure = HTTP_CLIENT_FAILURE_TIMEOUT;
            return ERROR_TIMEOUT;
        }
        if (failure == HTTP_CLIENT_FAILURE_NONE) {
            if (client->cancelled) {
                failure = HTTP_CLIENT_FAILURE_CANCELLED;
            } else if (client->framingHeaderDropped) {
                failure = HTTP_CLIENT_FAILURE_PROTOCOL;
            }
        }
        if (failure != HTTP_CLIENT_FAILURE_NONE) {
            http_client_disconnect(client);
            client->failure = client->cancelled ? HTTP_CLIENT_FAILURE_CANCELLED : failure;
            return ERROR_RESOURCE;
        }
        client->waitingForHead = false;

        if (client->maxRedirects == 0 || !is_redirect(client->statusCode)) {
            return ERROR_NONE;
        }
        const char* location = http_client_get_header(client, "location");
        HttpUrl current;
        http_parse_url(client->currentUrl, current);
        std::string target;
        HttpUrl next;
        if (client->redirectsLeft == 0 || location == nullptr || !http_resolve_url(current, location, target) || !http_parse_url(target, next) || (current.secure && !next.secure)) {
            http_client_disconnect(client);
            client->failure = HTTP_CLIENT_FAILURE_REDIRECT;
            return ERROR_RESOURCE;
        }
        client->redirectsLeft--;
        // 307 and 308 repeat the request. After 301 and 302 only a POST becomes a GET, like browsers and curl do it, and
        // 303 asks for the page with a GET whatever the method was.
        const bool repeat = client->statusCode == 307 || client->statusCode == 308 ||
            ((client->statusCode == 301 || client->statusCode == 302) && client->redirectMethod != "POST");
        if (!repeat && client->redirectMethod != "HEAD") {
            client->redirectMethod = "GET";
            client->redirectBody.clear();
        }
        client->crossOrigin = client->crossOrigin || current.host != next.host || current.port != next.port || current.secure != next.secure;
        // The body of the redirect is not read, so its connection can't be reused
        http_client_disconnect(client);
        failure = start_request(client, client->redirectMethod, target, client->redirectBody.data(), client->redirectBody.size());
    }
}

}

error_t http_client_send(HttpClient* client, const char* method, const char* url, const void* body, size_t body_size) {
    http_client_close(client);
    client->failure = HTTP_CLIENT_FAILURE_NONE;

    const std::string_view verb = method != nullptr ? method : "";
    const bool known = std::find(std::begin(METHODS), std::end(METHODS), verb) != std::end(METHODS);
    const bool bodyless = verb == "GET" || verb == "HEAD";
    if (!known || (body_size > 0 && (body == nullptr || bodyless || body_size > INT32_MAX))) {
        client->failure = HTTP_CLIENT_FAILURE_REQUEST;
        return ERROR_INVALID_ARGUMENT;
    }

    HttpUrl parsed;
    if (url == nullptr || !http_parse_url(url, parsed)) {
        client->failure = HTTP_CLIENT_FAILURE_URL;
        return ERROR_INVALID_ARGUMENT;
    }
    if (client->cancelled) {
        client->failure = HTTP_CLIENT_FAILURE_CANCELLED;
        return ERROR_RESOURCE;
    }

    client->redirectsLeft = client->maxRedirects;
    client->crossOrigin = false;
    client->redirectMethod = std::string(verb);
    client->redirectBody.clear();
    if (client->maxRedirects > 0 && body_size > 0) {
        // The caller's copy is only valid during this call, and a timeout can be followed by a redirect in http_client_resume()
        client->redirectBody.assign(static_cast<const char*>(body), body_size);
    }
    const std::string urlText = url;
    const HttpClientFailure failure = start_request(client, verb, urlText, static_cast<const char*>(body), body_size);
    return complete_request(client, failure);
}

error_t http_client_open(HttpClient* client, const char* url) {
    return http_client_send(client, "GET", url, nullptr, 0);
}

error_t http_client_resume(HttpClient* client) {
    if (!client->waitingForHead || client->backend == nullptr) {
        return ERROR_INVALID_STATE;
    }
    client->failure = HTTP_CLIENT_FAILURE_NONE;
    if (client->cancelled) {
        return complete_request(client, HTTP_CLIENT_FAILURE_CANCELLED);
    }
    return complete_request(client, client->backend->resume(*client));
}

int http_client_get_status_code(HttpClient* client) {
    return client->statusCode;
}

int64_t http_client_get_content_length(HttpClient* client) {
    return client->contentLength;
}

const char* http_client_get_header(HttpClient* client, const char* name) {
    const auto lowerName = to_lower(name);
    for (const auto& header : client->responseHeaders) {
        if (header.first == lowerName) {
            return header.second.c_str();
        }
    }
    return nullptr;
}

int http_client_read(HttpClient* client, void* buffer, size_t size) {
    if (client->cancelled) {
        client->failure = HTTP_CLIENT_FAILURE_CANCELLED;
        return -1;
    }
    if (client->backend == nullptr) {
        client->failure = HTTP_CLIENT_FAILURE_NOT_OPEN;
        return -1;
    }
    if (client->waitingForHead) {
        client->failure = HTTP_CLIENT_FAILURE_NOT_OPEN;
        return -1;
    }
    const int result = client->backend->read(*client, buffer, std::min<size_t>(size, INT32_MAX));
    if (client->cancelled) {
        // The bytes that were consumed are lost, so the response can't be read any further
        client->backend = nullptr;
        client->failure = HTTP_CLIENT_FAILURE_CANCELLED;
        return -1;
    }
    if (result == HTTP_CLIENT_READ_TIMEOUT) {
        // Nothing is lost: the response is still open
        client->failure = HTTP_CLIENT_FAILURE_TIMEOUT;
        return -1;
    }
    if (result < 0) {
        client->failure = HTTP_CLIENT_FAILURE_PROTOCOL;
    }
    return result;
}

HttpClientFailure http_client_get_failure(HttpClient* client) {
    return client->failure;
}

void http_client_cancel(HttpClient* client) {
    client->cancelled = true;
}

void http_client_reset(HttpClient* client) {
    client->cancelled = false;
}

}
