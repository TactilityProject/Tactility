// SPDX-License-Identifier: Apache-2.0
#include <http/private/client.h>
#include <http/private/http_parsing.h>
#include <http/private/posix_connection.h>

#include <algorithm>
#include <cctype>
#include <new>
#include <string_view>

namespace {

bool equals_ignore_case(std::string_view a, std::string_view b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}

bool contains_token(const char* list, const char* token) {
    const std::string text = list;
    const std::string wanted = token;
    for (size_t i = 0; i + wanted.size() <= text.size(); i++) {
        size_t j = 0;
        while (j < wanted.size() && std::tolower(static_cast<unsigned char>(text[i + j])) == wanted[j]) {
            j++;
        }
        if (j == wanted.size()) {
            return true;
        }
    }
    return false;
}

class PosixBackend final : public HttpClientBackend {
    HttpPosixConnection connection;
    bool chunked = false;
    bool done = false;
    bool head = false;
    // Bytes left of the current chunk, or of the body when it isn't chunked. -1 means until the server closes.
    long long remaining = -1;
    // The empty line after the data of a chunk is still to be read
    bool needChunkEnd = false;
    // The last chunk was read, and the trailers (up to an empty line) are being read
    bool inTrailers = false;
    size_t trailerBytes = 0;
    // Whether the server allows another request on this connection (HTTP/1.1 without "Connection: close")
    bool keepAlive = false;
    // The head of the response: the status line, then the header lines
    enum class Stage { StatusLine, Headers, Done };
    Stage stage = Stage::StatusLine;
    size_t headerBytes = 0;
    bool http10 = false;
    bool reused = false;

    /** What a failed read of the head means: a slow server, a connection that was closed while idle, or a broken answer */
    HttpClientFailure headReadFailure() {
        if (connection.timedOut()) {
            return HTTP_CLIENT_FAILURE_TIMEOUT;
        }
        // Nothing came back on a connection that was idle for a while: the server had closed it
        if (reused && stage == Stage::StatusLine && !connection.hasBufferedData()) {
            return HTTP_CLIENT_FAILURE_CONNECT;
        }
        return HTTP_CLIENT_FAILURE_PROTOCOL;
    }

    HttpClientFailure readHead(HttpClient& client) {
        std::string line;
        std::string name;
        std::string value;
        while (stage != Stage::Done) {
            if (stage == Stage::StatusLine) {
                // Interim responses (1xx) come before the real one
                if (!connection.readLine(line)) {
                    return headReadFailure();
                }
                if (!http_parse_status_line(line, client.statusCode)) {
                    return HTTP_CLIENT_FAILURE_PROTOCOL;
                }
                http10 = line.compare(0, 8, "HTTP/1.0") == 0;
                headerBytes = 0;
                stage = Stage::Headers;
                continue;
            }
            if (!connection.readLine(line)) {
                return client.cancelled ? HTTP_CLIENT_FAILURE_PROTOCOL : headReadFailure();
            }
            if (client.cancelled) {
                return HTTP_CLIENT_FAILURE_PROTOCOL;
            }
            if (line.empty()) {
                stage = client.statusCode < 200 ? Stage::StatusLine : Stage::Done;
                continue;
            }
            // Stops a server that never ends its headers
            headerBytes += line.size();
            if (headerBytes > 65536) {
                return HTTP_CLIENT_FAILURE_PROTOCOL;
            }
            if (client.statusCode >= 200 && http_parse_header_line(line, name, value)) {
                client.addResponseHeader(name, value);
            }
        }
        return finishHead(client);
    }

    /** Works out how the body is framed, once the headers are complete */
    HttpClientFailure finishHead(HttpClient& client) {
        const char* encoding = http_client_get_header(&client, "transfer-encoding");
        chunked = encoding != nullptr && http_is_chunked(encoding);
        const char* length = http_client_get_header(&client, "content-length");
        // A chunked body ignores the Content-Length
        if (!chunked && length != nullptr) {
            long parsedLength = 0;
            if (!http_parse_content_length(length, parsedLength)) {
                return HTTP_CLIENT_FAILURE_PROTOCOL;
            }
            client.contentLength = parsedLength;
        }
        remaining = chunked ? 0 : client.contentLength;
        needChunkEnd = false;
        inTrailers = false;
        done = head || client.statusCode == 204 || client.statusCode == 304 || client.contentLength == 0;
        if (done) {
            // No body, so the connection doesn't end with it
            remaining = 0;
        }
        const char* connectionHeader = http_client_get_header(&client, "connection");
        keepAlive = !http10 && !(connectionHeader != nullptr && contains_token(connectionHeader, "close"));
        return HTTP_CLIENT_FAILURE_NONE;
    }

    int readFailure() const {
        return connection.timedOut() ? HTTP_CLIENT_READ_TIMEOUT : -1;
    }

public:
    HttpClientFailure open(HttpClient& client, const HttpClientRequest& wanted, bool reuse) override {
        head = wanted.method == "HEAD";
        reused = reuse;
        HttpUrl parsed;
        if (!http_parse_url(wanted.url, parsed)) {
            return HTTP_CLIENT_FAILURE_URL;
        }
        // A cancellation also ends a wait for the server (the backend is the client's, the client outlives it)
        connection.setCancelCheck([&client] { return client.cancelled.load(); });
        if (!reuse) {
            if (parsed.secure && !connection.loadCertificate(client.certificatePem != nullptr ? client.certificatePem : "")) {
                return HTTP_CLIENT_FAILURE_CERTIFICATE;
            }
            if (!connection.connectSocket(parsed, client.timeoutMs)) {
                return HTTP_CLIENT_FAILURE_CONNECT;
            }
            if (!connection.handshake(parsed, client.tlsVersion, [&client] { return client.cancelled.load(); })) {
                return connection.isCertificateRejected() ? HTTP_CLIENT_FAILURE_CERTIFICATE : HTTP_CLIENT_FAILURE_CONNECT;
            }
        } else {
            connection.setWriteTimeout(client.timeoutMs);
        }
        // Once connected the server gets its own time to answer
        connection.setTimeout(client.effectiveReadTimeoutMs());

        // HTTP/1.1 keeps the connection open unless one side says "Connection: close"
        std::string request = std::string(wanted.method) + " " + parsed.path + " HTTP/1.1\r\nHost: " + http_host_header(parsed) + "\r\n";
        for (const auto& header : client.requestHeaders) {
            if (client.crossOrigin && (equals_ignore_case(std::string_view(header.first.data(), header.first.size()), "authorization") || equals_ignore_case(std::string_view(header.first.data(), header.first.size()), "cookie") ||
                    equals_ignore_case(std::string_view(header.first.data(), header.first.size()), "proxy-authorization"))) {
                continue;
            }
            request.append(header.first).append(": ").append(header.second).append("\r\n");
        }
        if (wanted.needsLength()) {
            request.append("Content-Length: ").append(std::to_string(wanted.bodySize)).append("\r\n");
        }
        request += "\r\n";
        if (!connection.writeAll(request) || (wanted.bodySize > 0 && !connection.writeAll(std::string(wanted.body, wanted.bodySize)))) {
            return HTTP_CLIENT_FAILURE_CONNECT;
        }

        stage = Stage::StatusLine;
        return readHead(client);
    }

    HttpClientFailure resume(HttpClient& client) override {
        connection.setTimeout(client.effectiveReadTimeoutMs());
        return readHead(client);
    }

    int read(HttpClient& client, void* buffer, size_t size) override {
        if (done || size == 0) {
            return 0;
        }
        connection.setTimeout(client.effectiveReadTimeoutMs());
        if (inTrailers) {
            if (!readTrailers()) {
                return readFailure();
            }
            return 0;
        }
        if (chunked && remaining == 0 && !done) {
            std::string line;
            // A chunk's data is followed by an empty line
            if (needChunkEnd) {
                if (!connection.readLine(line) || !line.empty()) {
                    return readFailure();
                }
                needChunkEnd = false;
            }
            size_t chunkSize = 0;
            if (!connection.readLine(line)) {
                return readFailure();
            }
            if (!http_parse_chunk_size(line, chunkSize)) {
                return -1;
            }
            if (chunkSize == 0) {
                inTrailers = true;
                trailerBytes = 0;
                if (!readTrailers()) {
                    return readFailure();
                }
                return 0;
            }
            remaining = static_cast<long long>(chunkSize);
            needChunkEnd = true;
        }

        const size_t wanted = remaining < 0 ? size : static_cast<size_t>(std::min<unsigned long long>(size, remaining));
        const int received = connection.read(static_cast<char*>(buffer), wanted);
        if (received < 0) {
            return readFailure();
        }
        if (received == 0) {
            done = remaining < 0;
            keepAlive = false;
            return done ? 0 : -1;
        }
        if (remaining > 0) {
            remaining -= received;
            done = !chunked && remaining == 0;
        }
        return received;
    }

    bool reusable() const override {
        // A body that ends when the server closes (remaining < 0) leaves no connection
        return done && keepAlive && remaining >= 0;
    }

    bool isStale() override {
        return connection.isStale();
    }

private:
    // The optional trailers after the last chunk end with an empty line. A timeout leaves it to the next call.
    bool readTrailers() {
        std::string line;
        while (connection.readLine(line)) {
            if (line.empty()) {
                inTrailers = false;
                done = true;
                return true;
            }
            trailerBytes += line.size();
            if (trailerBytes > 8192) {
                return false;
            }
        }
        return false;
    }
};

}

std::unique_ptr<HttpClientBackend> http_client_create_backend() {
    return std::unique_ptr<HttpClientBackend>(new (std::nothrow) PosixBackend());
}
