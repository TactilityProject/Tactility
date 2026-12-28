// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <http/client.h>
#include <http/private/http_parsing.h>

#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <functional>
#include <string>
#include <sys/socket.h>

/**
 * A connection to a server, plain or TLS. For platforms with BSD sockets.
 * The session, the socket and the certificates are released on destruction.
 */
class HttpPosixConnection {
    int fd = -1;
    bool secure = true;
    bool handshakeDone = false;
    bool certificateRejected = false;
    /** Verifies the server with the certificate bundle of the firmware (ESP32 only) */
    bool useCertificateBundle = false;
    mbedtls_x509_crt ca {};
    mbedtls_ssl_config config {};
    mbedtls_ssl_context ssl {};
    // Bytes that readLine() read beyond the line it returned
    std::string pending;
    /** The longest wait for data from the server, 0 for no limit */
    uint32_t timeoutMs = 0;
    /** Asked while waiting for the server, so that a cancellation ends the wait */
    std::function<bool()> isCancelled;

    /** Whether the last receive() ended because the server was too slow */
    bool receiveTimedOut = false;
    /** Whether the last waitReadable() ran out of time */
    bool waitTimedOut = false;
    /** Whether the TCP stream of a TLS connection ended */
    bool streamEnded = false;

    /** @return see read() */
    int receive(char* buffer, size_t size);

public:
    enum class Wait { Ready, TimedOut, Cancelled, Failed };

private:
    /**
     * Waits until the socket is ready for the poll() events, in steps that look for a cancellation (setCancelCheck)
     * @param[in] waitMs 0 for no limit
     */
    Wait waitFor(short events, uint32_t waitMs);

    /** @param[in] waitMs 0 for no limit */
    Wait connectTo(const sockaddr* address, socklen_t length, uint32_t waitMs);

public:
    HttpPosixConnection();
    ~HttpPosixConnection();
    HttpPosixConnection(const HttpPosixConnection&) = delete;
    HttpPosixConnection& operator=(const HttpPosixConnection&) = delete;

    /** Trusts the PEM certificate, or the trusted roots of the platform when it is empty: the certificate bundle on ESP32, the system certificates elsewhere */
    bool loadCertificate(const std::string& certPem);

    /**
     * Makes waits for the server end within about 200 ms once the function returns true, instead of when data
     * arrives or the timeout passes. The function is called from the task that uses the connection.
     */
    void setCancelCheck(std::function<bool()> check) { isCancelled = std::move(check); }

    /** @param[in] timeoutMs the longest wait for all addresses of the server together, 0 for no limit. The name lookup comes on top of it. */
    bool connectSocket(const HttpUrl& url, uint32_t timeoutMs);

    /** Changes the longest wait for a write of the open connection */
    void setWriteTimeout(uint32_t timeoutMs);

    bool handshake(const HttpUrl& url, HttpTlsVersion tlsVersion, const std::function<bool()>& isCancelled);

    /** True when the handshake failed because the server's certificate could not be verified */
    bool isCertificateRejected() const { return certificateRejected; }

    bool writeAll(const std::string& data);

    /**
     * @return the number of bytes read, 0 when the server closed the connection, or -1 on an error or a timeout (see timedOut()).
     * After a timeout the connection can be read again. A TLS connection that ends without a close_notify alert is an error.
     */
    int read(char* buffer, size_t size);

    /**
     * Reads a line that ends with CRLF, without the CRLF. After a timeout (see timedOut()) the bytes of the line that
     * arrived are kept, and the next call goes on with the line.
     */
    bool readLine(std::string& line);

    /** Whether bytes were received that readLine() has not returned yet */
    bool hasBufferedData() const { return !pending.empty(); }

    /** Whether the last read() or readLine() failed because the server was too slow, not because the connection broke */
    bool timedOut() const { return receiveTimedOut; }

    /** Changes the longest wait for data from the server, also while the connection is open */
    void setTimeout(uint32_t timeout) { timeoutMs = timeout; }

    /** Whether an idle connection can no longer be used: the server closed it, or sent data that nobody asked for */
    bool isStale();

    /** Waits until the socket has data */
    Wait waitReadable();
    /** Called when the TCP stream of a TLS connection ended */
    void onStreamEnd() { streamEnded = true; }
    int descriptor() const { return fd; }
};
