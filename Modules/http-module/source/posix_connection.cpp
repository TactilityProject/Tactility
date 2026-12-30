// SPDX-License-Identifier: Apache-2.0
#include <http/private/posix_connection.h>

#include <psa/crypto.h>

#ifdef ESP_PLATFORM
#include <esp_crt_bundle.h>
#endif

#include <tactility/log.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace {

constexpr auto* TAG = "http-connection";
constexpr size_t BUFFER_SIZE = 512;
// How often a wait for the server looks whether the request was cancelled
constexpr uint32_t CANCEL_CHECK_MS = 200;
#ifndef ESP_PLATFORM
constexpr const char* SYSTEM_CERTIFICATE_FILES[] = {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/etc/ssl/cert.pem",
};
#endif

// A write to a closed connection must fail instead of raising SIGPIPE. macOS has no MSG_NOSIGNAL, but SO_NOSIGPIPE on the socket.
#ifdef MSG_NOSIGNAL
constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#else
constexpr int SEND_FLAGS = 0;
#endif

int bio_send(void* context, const unsigned char* data, size_t size) {
    const int fd = static_cast<HttpPosixConnection*>(context)->descriptor();
    const ssize_t sent = send(fd, data, size, SEND_FLAGS);
    if (sent >= 0) {
        return static_cast<int>(sent);
    }
    if (errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

int bio_receive(void* context, unsigned char* data, size_t size) {
    auto* connection = static_cast<HttpPosixConnection*>(context);
    switch (connection->waitReadable()) {
        case HttpPosixConnection::Wait::Cancelled:
            return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
        case HttpPosixConnection::Wait::TimedOut:
            // Like a non-blocking socket without data: mbedTLS keeps its state, so the read can go on later.
            // MBEDTLS_ERR_SSL_TIMEOUT would leave the context unusable.
            return MBEDTLS_ERR_SSL_WANT_READ;
        default:
            break;
    }
    const int fd = connection->descriptor();
    const ssize_t received = recv(fd, data, size, 0);
    if (received >= 0) {
        if (received == 0) {
            connection->onStreamEnd();
        }
        return static_cast<int>(received);
    }
    if (errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    // The socket's receive timeout elapsed
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

}

HttpPosixConnection::HttpPosixConnection() {
    mbedtls_x509_crt_init(&ca);
    mbedtls_ssl_config_init(&config);
    mbedtls_ssl_init(&ssl);
}

HttpPosixConnection::~HttpPosixConnection() {
    if (handshakeDone) {
        mbedtls_ssl_close_notify(&ssl);
    }
    if (fd >= 0) {
        close(fd);
    }
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&config);
    mbedtls_x509_crt_free(&ca);
}

bool HttpPosixConnection::loadCertificate(const std::string& certPem) {
    if (psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    if (!certPem.empty()) {
        // A PEM certificate is parsed as a NUL-terminated string
        return mbedtls_x509_crt_parse(&ca, reinterpret_cast<const unsigned char*>(certPem.c_str()), certPem.size() + 1) == 0;
    }
#ifdef ESP_PLATFORM
    useCertificateBundle = true;
    return true;
#else
    for (const char* path : SYSTEM_CERTIFICATE_FILES) {
        if (mbedtls_x509_crt_parse_file(&ca, path) >= 0) {
            return true;
        }
    }
    LOG_E(TAG, "No system certificates found");
    return false;
#endif
}

HttpPosixConnection::Wait HttpPosixConnection::waitReadable() {
    const Wait result = waitFor(POLLIN, timeoutMs);
    waitTimedOut = result == Wait::TimedOut;
    return result;
}

HttpPosixConnection::Wait HttpPosixConnection::waitFor(short events, uint32_t waitMs) {
    // A deadline instead of counting the steps: a signal (the FreeRTOS simulator ticks with them) ends a poll early
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
    while (true) {
        if (isCancelled && isCancelled()) {
            return Wait::Cancelled;
        }
        int step = -1;
        if (waitMs > 0) {
            const auto left = deadline - std::chrono::steady_clock::now();
            if (left <= std::chrono::steady_clock::duration::zero()) {
                return Wait::TimedOut;
            }
            step = static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(left).count());
        }
        if (isCancelled && (step < 0 || step > static_cast<int>(CANCEL_CHECK_MS))) {
            step = static_cast<int>(CANCEL_CHECK_MS);
        }
        // Without a timeout or a cancel check: wait for as long as it takes
        pollfd watched { fd, events, 0 };
        const int result = poll(&watched, 1, step);
        if (result > 0 || (result < 0 && errno != EINTR)) {
            // Ready, or a closed or broken connection: the next socket call tells which
            return Wait::Ready;
        }
    }
}

namespace {

void set_send_timeout(int fd, uint32_t timeoutMs) {
    const timeval timeout {
        .tv_sec = static_cast<time_t>(timeoutMs / 1000),
        .tv_usec = static_cast<suseconds_t>((timeoutMs % 1000) * 1000)
    };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

}

void HttpPosixConnection::setWriteTimeout(uint32_t timeoutMs) {
    set_send_timeout(fd, timeoutMs);
}

HttpPosixConnection::Wait HttpPosixConnection::connectTo(const sockaddr* address, socklen_t length, uint32_t waitMs) {
    // connect() of lwIP has no timeout, so the wait is done here
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        return Wait::Failed;
    }
    if (::connect(fd, address, length) != 0) {
        if (errno != EINPROGRESS) {
            return Wait::Failed;
        }
        const Wait waited = waitFor(POLLOUT, waitMs);
        if (waited != Wait::Ready) {
            return waited;
        }
        int error = 0;
        socklen_t errorLength = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &errorLength) != 0 || error != 0) {
            return Wait::Failed;
        }
    }
    return fcntl(fd, F_SETFL, flags) == 0 ? Wait::Ready : Wait::Failed;
}

bool HttpPosixConnection::connectSocket(const HttpUrl& url, uint32_t timeoutMs) {
    secure = url.secure;
    this->timeoutMs = timeoutMs;
    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    if (getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &addresses) != 0) {
        LOG_E(TAG, "Failed to resolve %s", url.host.c_str());
        return false;
    }

    const timeval timeout {
        .tv_sec = static_cast<time_t>(timeoutMs / 1000),
        .tv_usec = static_cast<suseconds_t>((timeoutMs % 1000) * 1000)
    };
    uint32_t addressesLeft = 0;
    for (auto* address = addresses; address != nullptr; address = address->ai_next) {
        addressesLeft++;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (auto* address = addresses; address != nullptr && !(isCancelled && isCancelled()); address = address->ai_next, addressesLeft--) {
        // An address that doesn't answer leaves time for the ones after it
        uint32_t waitMs = 0;
        if (timeoutMs > 0) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            waitMs = static_cast<uint32_t>(std::max<int64_t>(left / addressesLeft, 1));
        }
        fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd < 0) {
            continue;
        }
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        set_send_timeout(fd, timeoutMs);
#ifdef SO_NOSIGPIPE
        const int enabled = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
        if (connectTo(address->ai_addr, address->ai_addrlen, waitMs) == Wait::Ready) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(addresses);
    return fd >= 0;
}

bool HttpPosixConnection::handshake(const HttpUrl& url, HttpTlsVersion tlsVersion, const std::function<bool()>& isCancelled) {
    if (!secure) {
        return true;
    }
    if (mbedtls_ssl_config_defaults(&config, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        return false;
    }
    mbedtls_ssl_conf_authmode(&config, MBEDTLS_SSL_VERIFY_REQUIRED);
#ifdef ESP_PLATFORM
    if (useCertificateBundle) {
        if (esp_crt_bundle_attach(&config) != ESP_OK) {
            return false;
        }
    } else {
        mbedtls_ssl_conf_ca_chain(&config, &ca, nullptr);
    }
#else
    mbedtls_ssl_conf_ca_chain(&config, &ca, nullptr);
#endif
    if (tlsVersion == HTTP_TLS_VERSION_1_2) {
        mbedtls_ssl_conf_min_tls_version(&config, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_max_tls_version(&config, MBEDTLS_SSL_VERSION_TLS1_2);
    } else if (tlsVersion == HTTP_TLS_VERSION_1_3) {
        mbedtls_ssl_conf_min_tls_version(&config, MBEDTLS_SSL_VERSION_TLS1_3);
        mbedtls_ssl_conf_max_tls_version(&config, MBEDTLS_SSL_VERSION_TLS1_3);
    }
    if (mbedtls_ssl_setup(&ssl, &config) != 0 || mbedtls_ssl_set_hostname(&ssl, url.host.c_str()) != 0) {
        return false;
    }
    mbedtls_ssl_set_bio(&ssl, this, bio_send, bio_receive, nullptr);

    int result;
    waitTimedOut = false;
    while ((result = mbedtls_ssl_handshake(&ssl)) != 0) {
        if ((result != MBEDTLS_ERR_SSL_WANT_READ && result != MBEDTLS_ERR_SSL_WANT_WRITE) || waitTimedOut || isCancelled()) {
            certificateRejected = result == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
            LOG_E(TAG, "TLS handshake with %s failed: -0x%04x", url.host.c_str(), static_cast<unsigned>(-result));
            return false;
        }
    }
    handshakeDone = true;
    return true;
}

bool HttpPosixConnection::writeAll(const std::string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
        if (!secure) {
            const ssize_t sent = send(fd, data.data() + offset, data.size() - offset, SEND_FLAGS);
            if (sent > 0) {
                offset += static_cast<size_t>(sent);
            } else if (errno != EINTR) {
                return false;
            }
            continue;
        }
        waitTimedOut = false;
        const int written = mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char*>(data.data()) + offset, data.size() - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
        } else if ((written != MBEDTLS_ERR_SSL_WANT_READ && written != MBEDTLS_ERR_SSL_WANT_WRITE) || waitTimedOut) {
            return false;
        }
    }
    return true;
}

bool HttpPosixConnection::isStale() {
    if (!pending.empty() || fd < 0) {
        return true;
    }
    if (secure && mbedtls_ssl_get_bytes_avail(&ssl) > 0) {
        return true;
    }
    // Data on an idle connection is a close or an alert, or an answer to nothing
    pollfd watched { fd, POLLIN, 0 };
    int result;
    do {
        result = poll(&watched, 1, 0);
    } while (result < 0 && errno == EINTR);
    return result != 0;
}

int HttpPosixConnection::receive(char* buffer, size_t size) {
    receiveTimedOut = false;
    while (true) {
        if (!secure) {
            const Wait waited = waitReadable();
            if (waited != Wait::Ready) {
                receiveTimedOut = waited == Wait::TimedOut;
                return -1;
            }
            const ssize_t received = recv(fd, buffer, size, 0);
            if (received >= 0) {
                return static_cast<int>(received);
            }
            if (errno != EINTR) {
                return -1;
            }
            continue;
        }
        waitTimedOut = false;
        const int result = mbedtls_ssl_read(&ssl, reinterpret_cast<unsigned char*>(buffer), size);
        if (result == 0 && streamEnded) {
            // Without a close_notify alert, anyone on the network could have ended the stream
            return -1;
        }
        if (result >= 0) {
            return result;
        }
        if (result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            return 0;
        }
        if (result == MBEDTLS_ERR_SSL_WANT_READ && waitTimedOut) {
            // The wait for the server ran out: mbedTLS keeps what it has, and the read can go on
            receiveTimedOut = true;
            return -1;
        }
        // A TLS 1.3 server can send session tickets at any time
        if (result != MBEDTLS_ERR_SSL_WANT_READ && result != MBEDTLS_ERR_SSL_WANT_WRITE && result != MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
            return -1;
        }
    }
}

int HttpPosixConnection::read(char* buffer, size_t size) {
    if (!pending.empty()) {
        const size_t count = std::min(size, pending.size());
        memcpy(buffer, pending.data(), count);
        pending.erase(0, count);
        return static_cast<int>(count);
    }
    return receive(buffer, size);
}

bool HttpPosixConnection::readLine(std::string& line) {
    constexpr size_t MAX_LINE_LENGTH = 8192;
    while (true) {
        const auto end = pending.find("\r\n");
        if (end != std::string::npos) {
            if (end > MAX_LINE_LENGTH) {
                return false;
            }
            line = pending.substr(0, end);
            pending.erase(0, end + 2);
            return true;
        }
        // A line of the maximum length can have received only the CR of its terminator
        if (pending.size() > MAX_LINE_LENGTH && !(pending.size() == MAX_LINE_LENGTH + 1 && pending.back() == '\r')) {
            return false;
        }
        char buffer[BUFFER_SIZE];
        const int result = receive(buffer, sizeof(buffer));
        if (result <= 0) {
            return false;
        }
        pending.append(buffer, static_cast<size_t>(result));
    }
}
