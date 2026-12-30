#include "doctest.h"

#include <http/client.h>
#include <http/download.h>

#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

int send_to_socket(void* context, const unsigned char* data, size_t size) {
    const ssize_t sent = send(*static_cast<int*>(context), data, size, MSG_NOSIGNAL);
    return sent >= 0 ? static_cast<int>(sent) : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

int receive_from_socket(void* context, unsigned char* data, size_t size) {
    const ssize_t received = recv(*static_cast<int*>(context), data, size, 0);
    return received >= 0 ? static_cast<int>(received) : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

/**
 * An HTTPS server that sends bodies without a length. For "/cut" it closes the connection without a close_notify alert.
 * It runs in a process of its own, as mbedTLS is built without support for threads.
 */
class TlsServer {
    int listener = -1;
    pid_t process = -1;
    mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;
    mbedtls_pk_context keyContext {};

    void createCertificate() {
        REQUIRE_EQ(psa_crypto_init(), PSA_SUCCESS);
        psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
        psa_set_key_bits(&attributes, 256);
        psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE);
        psa_set_key_algorithm(&attributes, MBEDTLS_PK_ALG_ECDSA(PSA_ALG_ANY_HASH));
        REQUIRE_EQ(psa_generate_key(&attributes, &key), PSA_SUCCESS);
        mbedtls_pk_init(&keyContext);
        REQUIRE_EQ(mbedtls_pk_wrap_psa(&keyContext, key), 0);

        mbedtls_x509write_cert writer;
        mbedtls_x509write_crt_init(&writer);
        mbedtls_x509write_crt_set_version(&writer, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&writer, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_subject_key(&writer, &keyContext);
        mbedtls_x509write_crt_set_issuer_key(&writer, &keyContext);
        const unsigned char serial[] = { 1 };
        REQUIRE_EQ(mbedtls_x509write_crt_set_serial_raw(&writer, serial, sizeof(serial)), 0);
        REQUIRE_EQ(mbedtls_x509write_crt_set_subject_name(&writer, "CN=localhost"), 0);
        REQUIRE_EQ(mbedtls_x509write_crt_set_issuer_name(&writer, "CN=localhost"), 0);
        REQUIRE_EQ(mbedtls_x509write_crt_set_validity(&writer, "20200101000000", "20991231235959"), 0);
        REQUIRE_EQ(mbedtls_x509write_crt_set_basic_constraints(&writer, 1, -1), 0);
        unsigned char pem[2048];
        REQUIRE_EQ(mbedtls_x509write_crt_pem(&writer, pem, sizeof(pem)), 0);
        certificate = reinterpret_cast<const char*>(pem);
        mbedtls_x509write_crt_free(&writer);
    }

    void serve(int client, const mbedtls_ssl_config& config) const {
        mbedtls_ssl_context ssl;
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_setup(&ssl, &config);
        mbedtls_ssl_set_bio(&ssl, &client, send_to_socket, receive_from_socket, nullptr);
        unsigned char request[1024] {};
        if (mbedtls_ssl_handshake(&ssl) == 0 && mbedtls_ssl_read(&ssl, request, sizeof(request) - 1) > 0) {
            const std::string response = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nhello";
            mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char*>(response.data()), response.size());
            if (std::string(reinterpret_cast<const char*>(request)).find("GET /cut ") == std::string::npos) {
                mbedtls_ssl_close_notify(&ssl);
            }
        }
        shutdown(client, SHUT_WR);
        // Until the client closes, as closing with unread data resets the connection
        while (recv(client, request, sizeof(request), 0) > 0) {}
        close(client);
        mbedtls_ssl_free(&ssl);
    }

    [[noreturn]] void run() {
        mbedtls_x509_crt chain;
        mbedtls_x509_crt_init(&chain);
        mbedtls_ssl_config config;
        mbedtls_ssl_config_init(&config);
        if (mbedtls_x509_crt_parse(&chain, reinterpret_cast<const unsigned char*>(certificate.c_str()), certificate.size() + 1) != 0 ||
            mbedtls_ssl_config_defaults(&config, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0 ||
            mbedtls_ssl_conf_own_cert(&config, &chain, &keyContext) != 0) {
            _exit(1);
        }
        while (true) {
            const int client = accept(listener, nullptr, nullptr);
            if (client >= 0) {
                serve(client, config);
            }
        }
    }

public:
    std::string certificate;
    std::string url;

    TlsServer() {
        createCertificate();
        listener = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE_EQ(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        socklen_t length = sizeof(address);
        REQUIRE_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length), 0);
        REQUIRE_EQ(listen(listener, 8), 0);
        url = "https://localhost:" + std::to_string(ntohs(address.sin_port));
        process = fork();
        if (process == 0) {
            run();
        }
        REQUIRE(process > 0);
    }

    ~TlsServer() {
        kill(process, SIGKILL);
        while (waitpid(process, nullptr, 0) < 0 && errno == EINTR) {}
        close(listener);
        mbedtls_pk_free(&keyContext);
        psa_destroy_key(key);
    }
};

/** @return the body that arrived */
std::string fetch(const TlsServer& server, const char* path, HttpTlsVersion version, HttpClientFailure& failure) {
    HttpClientConfig config;
    http_client_config_init(&config);
    config.certificate_pem = server.certificate.c_str();
    config.tls_version = version;
    HttpClient* client = http_client_alloc_with_config(&config);
    REQUIRE_EQ(http_client_open(client, (server.url + path).c_str()), ERROR_NONE);
    CHECK_EQ(http_client_get_content_length(client), -1);
    std::string body;
    char buffer[32];
    int count;
    while ((count = http_client_read(client, buffer, sizeof(buffer))) > 0) {
        body.append(buffer, static_cast<size_t>(count));
    }
    CHECK_EQ(count, http_client_get_failure(client) == HTTP_CLIENT_FAILURE_NONE ? 0 : -1);
    failure = http_client_get_failure(client);
    http_client_free(client);
    return body;
}

HttpDownloadEventType download(const TlsServer& server, const char* path, const std::string& target) {
    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);
    HttpDownloadSubscription subscription {};
    REQUIRE_EQ(http_download_subscribe(&subscription, &eventGroup), ERROR_NONE);
    REQUIRE_EQ(http_download_start((server.url + path).c_str(), server.certificate.c_str(), target.c_str(), &subscription), ERROR_NONE);
    CHECK_EQ(task_event_group_wait(&eventGroup, subscription.bit, false, nullptr, pdMS_TO_TICKS(10000)), ERROR_NONE);
    HttpDownloadEvent event {};
    CHECK_EQ(http_download_poll(&subscription, &event), ERROR_NONE);
    http_download_unsubscribe(&subscription);
    task_event_group_destruct(&eventGroup);
    return event.type;
}

}

TEST_CASE("a body without a length is complete when the server ends the TLS session") {
    TlsServer server;
    for (const HttpTlsVersion version : { HTTP_TLS_VERSION_1_2, HTTP_TLS_VERSION_1_3 }) {
        HttpClientFailure failure = HTTP_CLIENT_FAILURE_NONE;
        CHECK_EQ(fetch(server, "/", version, failure), "hello");
        CHECK_EQ(failure, HTTP_CLIENT_FAILURE_NONE);
    }
}

TEST_CASE("a body without a length fails when the connection is cut off") {
    TlsServer server;
    for (const HttpTlsVersion version : { HTTP_TLS_VERSION_1_2, HTTP_TLS_VERSION_1_3 }) {
        HttpClientFailure failure = HTTP_CLIENT_FAILURE_NONE;
        CHECK_EQ(fetch(server, "/cut", version, failure), "hello");
        CHECK_EQ(failure, HTTP_CLIENT_FAILURE_PROTOCOL);
    }
}

TEST_CASE("a download without a length only succeeds when the server ends the TLS session") {
    char pattern[] = "/tmp/http_tls_test_XXXXXX";
    const std::string directory = mkdtemp(pattern);
    const std::string target = directory + "/file";
    TlsServer server;
    CHECK_EQ(download(server, "/cut", target), HTTP_DOWNLOAD_EVENT_ERROR);
    CHECK_NE(access(target.c_str(), F_OK), 0);
    CHECK_EQ(download(server, "/", target), HTTP_DOWNLOAD_EVENT_SUCCESS);
    CHECK_EQ(access(target.c_str(), F_OK), 0);
    remove(target.c_str());
    rmdir(directory.c_str());
}
