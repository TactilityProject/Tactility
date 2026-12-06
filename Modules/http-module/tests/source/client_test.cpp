#include "doctest.h"

#include <http/client.h>
#include <http/private/client.h>
#include <http/private/http_parsing.h>
#include <http/server.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <iterator>
#include <string>
#include <thread>

TEST_CASE("http_parse_url accepts http and https") {
    HttpUrl url;
    REQUIRE(http_parse_url("http://example.org/a?b", url));
    CHECK_FALSE(url.secure);
    CHECK_EQ(url.port, "80");
    CHECK_EQ(url.path, "/a?b");
    REQUIRE(http_parse_url("https://example.org", url));
    CHECK(url.secure);
    CHECK_EQ(url.port, "443");
}

TEST_CASE("http_host_header adds the port when it isn't the default") {
    HttpUrl url;
    REQUIRE(http_parse_url("https://repo.example:8443/catalog.json", url));
    CHECK_EQ(http_host_header(url), "repo.example:8443");
    REQUIRE(http_parse_url("https://repo.example/catalog.json", url));
    CHECK_EQ(http_host_header(url), "repo.example");
    REQUIRE(http_parse_url("http://[::1]:8080/", url));
    CHECK_EQ(http_host_header(url), "[::1]:8080");
}

TEST_CASE("http_parse_url rejects characters that would split the request") {
    HttpUrl url;
    CHECK_FALSE(http_parse_url("http://example.org/a b", url));
    CHECK_FALSE(http_parse_url("http://example.org/a\r\nHost: x", url));
    CHECK_FALSE(http_parse_url("ftp://example.org/", url));
}

TEST_CASE("http_client_config_init sets the defaults") {
    HttpClientConfig config;
    http_client_config_init(&config);
    CHECK_EQ(config.timeout_ms, 10000);
    CHECK_EQ(config.certificate_pem, nullptr);
    CHECK_EQ(config.tls_version, HTTP_TLS_VERSION_ANY);
}

TEST_CASE("http_client_alloc_with_config uses the config") {
    HttpClientConfig config;
    http_client_config_init(&config);
    config.timeout_ms = 1234;
    config.certificate_pem = "certificate";
    config.tls_version = HTTP_TLS_VERSION_1_3;
    HttpClient* client = http_client_alloc_with_config(&config);
    REQUIRE(client != nullptr);
    CHECK_EQ(client->timeoutMs, 1234);
    CHECK_EQ(client->certificatePem, config.certificate_pem);
    CHECK_EQ(client->tlsVersion, HTTP_TLS_VERSION_1_3);
    http_client_free(client);
}

TEST_CASE("http_client rejects bad headers and URLs") {
    HttpClient* client = http_client_alloc();
    REQUIRE(client != nullptr);
    CHECK_EQ(http_client_set_header(client, "Accept", "text/html"), ERROR_NONE);
    CHECK_EQ(http_client_set_header(client, "X", "a\r\nb"), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_set_header(client, "Host", "x"), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_open(client, "file:///etc/passwd"), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_URL);
    char buffer[4];
    CHECK_EQ(http_client_read(client, buffer, sizeof(buffer)), -1);
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_NOT_OPEN);
    http_client_free(client);
}

namespace {

/** Answers with the method, content type and body of the request */
error_t handle_echo(struct HttpServerRequest* request, void*) {
    char type[64] {};
    http_server_request_get_header(request, "Content-Type", type, sizeof(type));
    std::string answer = std::string(http_method_to_string(http_server_request_get_method(request))) + " " + type + " ";
    uint64_t left = http_server_request_get_content_length(request);
    char buffer[64];
    while (left > 0) {
        const int received = http_server_request_receive(request, buffer, sizeof(buffer));
        if (received <= 0) {
            break;
        }
        answer.append(buffer, static_cast<size_t>(received));
        left -= static_cast<uint64_t>(received);
    }
    return http_server_request_send(request, answer.data(), answer.size());
}

std::string read_all(HttpClient* client) {
    std::string result;
    char buffer[32];
    int count;
    while ((count = http_client_read(client, buffer, sizeof(buffer))) > 0) {
        result.append(buffer, static_cast<size_t>(count));
    }
    CHECK_EQ(count, 0);
    return result;
}

}

TEST_CASE("http_client_send rejects unsupported methods and bodies") {
    HttpClient* client = http_client_alloc();
    REQUIRE(client != nullptr);
    const char* url = "http://127.0.0.1:1/";
    CHECK_EQ(http_client_send(client, "TRACE", url, nullptr, 0), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_REQUEST);
    CHECK_EQ(http_client_send(client, "GET / HTTP/1.1\r\n", url, nullptr, 0), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_send(client, nullptr, url, nullptr, 0), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_send(client, "GET", url, "x", 1), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_send(client, "POST", url, nullptr, 1), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_set_header(client, "Content-Length", "5"), ERROR_INVALID_ARGUMENT);
    CHECK_EQ(http_client_set_header(client, "transfer-encoding", "chunked"), ERROR_INVALID_ARGUMENT);
    http_client_free(client);
}

TEST_CASE("http_client_send sends the method and body") {
    const enum HttpMethod methods[] = { HTTP_METHOD_GET, HTTP_METHOD_HEAD, HTTP_METHOD_POST, HTTP_METHOD_PUT,
        HTTP_METHOD_PATCH, HTTP_METHOD_DELETE, HTTP_METHOD_OPTIONS };
    HttpServerRequestHandler handlers[std::size(methods)];
    for (size_t i = 0; i < std::size(methods); i++) {
        handlers[i] = { .uri = "/echo", .method = methods[i], .callback = handle_echo, .user_ctx = nullptr };
    }
    HttpServerConfig config { .port = 0, .address = "127.0.0.1", .stack_size = 0, .handlers = handlers, .handler_count = std::size(methods) };
    HttpServer* server = http_server_alloc(&config);
    REQUIRE(server != nullptr);
    REQUIRE_EQ(http_server_start(server), ERROR_NONE);
    const std::string url = "http://127.0.0.1:" + std::to_string(http_server_get_port(server)) + "/echo";

    HttpClient* client = http_client_alloc();
    REQUIRE(client != nullptr);
    CHECK_EQ(http_client_set_header(client, "Content-Type", "text/plain"), ERROR_NONE);
    for (const char* method : { "POST", "PUT", "PATCH", "DELETE", "OPTIONS" }) {
        const std::string body = "a=1&b=\r\n\r\n2";
        REQUIRE_EQ(http_client_send(client, method, url.c_str(), body.data(), body.size()), ERROR_NONE);
        CHECK_EQ(http_client_get_status_code(client), 200);
        CHECK_EQ(read_all(client), std::string(method) + " text/plain " + body);
    }
    REQUIRE_EQ(http_client_open(client, url.c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "GET text/plain ");
    REQUIRE_EQ(http_client_send(client, "HEAD", url.c_str(), nullptr, 0), ERROR_NONE);
    CHECK_EQ(read_all(client), "");

    http_client_free(client);
    http_server_stop(server);
    http_server_free(server);
}

TEST_CASE("http_client_cancel ends a wait for a server that doesn't answer") {
    // A server that accepts the connection and never sends anything
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0);
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t length = sizeof(address);
    REQUIRE(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    REQUIRE(listen(listener, 1) == 0);
    const std::string url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/";

    HttpClient* client = http_client_alloc();
    http_client_set_timeout(client, 10000);
    std::thread canceller([client] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        http_client_cancel(client);
    });
    const auto start = std::chrono::steady_clock::now();
    CHECK_EQ(http_client_send(client, "GET", url.c_str(), nullptr, 0), ERROR_RESOURCE);
    const auto waited = std::chrono::steady_clock::now() - start;
    canceller.join();
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_CANCELLED);
    // Well before the 10 s timeout
    CHECK(waited < std::chrono::milliseconds(2000));
    http_client_free(client);
    close(listener);
}
