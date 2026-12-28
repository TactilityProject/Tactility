#include "doctest.h"

#include <http/client.h>
#include <http/private/client.h>
#include <http/private/http_parsing.h>
#include <http/server.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

namespace {

/** A server that runs a script for every connection it accepts: it reads a request, and writes whatever the script wants */
class ScriptedServer {
    int listener = -1;
    std::thread acceptor;
    std::atomic<bool> stopping = false;
    std::vector<std::thread> handlers;
    // Closed after the handlers end, so that a shutdown can't hit a reused descriptor
    std::vector<int> sockets;

public:
    std::atomic<int> connections = 0;
    std::string url;

    /** @param script gets the connected socket and the number of the connection (from 1) */
    explicit ScriptedServer(std::function<void(int, int)> script) {
        listener = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listener >= 0);
        const int enabled = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        REQUIRE(listen(listener, 8) == 0);
        url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
        acceptor = std::thread([this, script] {
            while (!stopping) {
                const int socketFd = accept(listener, nullptr, nullptr);
                if (socketFd < 0) {
                    break;
                }
                const int number = ++connections;
                sockets.push_back(socketFd);
                handlers.emplace_back([script, socketFd, number] {
                    script(socketFd, number);
                    shutdown(socketFd, SHUT_RDWR);
                });
            }
        });
    }

    ~ScriptedServer() {
        stopping = true;
        shutdown(listener, SHUT_RDWR);
        close(listener);
        acceptor.join();
        // A handler can wait for a request from a client that the test didn't free (e.g. after a failed REQUIRE)
        for (const int socketFd : sockets) {
            shutdown(socketFd, SHUT_RDWR);
        }
        for (auto& handler : handlers) {
            handler.join();
        }
        for (const int socketFd : sockets) {
            close(socketFd);
        }
    }
};

/** Reads one request: the head, and the body when there is a Content-Length. Empty when the client closed the connection. */
std::string read_request(int socketFd) {
    std::string request;
    char c;
    while (request.find("\r\n\r\n") == std::string::npos) {
        if (recv(socketFd, &c, 1, 0) <= 0) {
            return "";
        }
        request += c;
    }
    const auto lengthAt = request.find("Content-Length: ");
    if (lengthAt != std::string::npos) {
        size_t left = std::stoul(request.substr(lengthAt + 16));
        while (left-- > 0 && recv(socketFd, &c, 1, 0) > 0) {
            request += c;
        }
    }
    return request;
}

void send_text(int socketFd, const std::string& text) {
    send(socketFd, text.data(), text.size(), MSG_NOSIGNAL);
}

std::string ok_response(const std::string& body, const std::string& extraHeaders = "") {
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extraHeaders + "\r\n" + body;
}

}

TEST_CASE("http_client_remove_header stops sending a header") {
    std::vector<std::string> requests;
    std::mutex lock;
    ScriptedServer server([&](int socketFd, int) {
        while (true) {
            const std::string request = read_request(socketFd);
            if (request.empty()) {
                return;
            }
            {
                std::lock_guard<std::mutex> guard(lock);
                requests.push_back(request);
            }
            send_text(socketFd, ok_response("x"));
        }
    });
    HttpClient* client = http_client_alloc();
    http_client_set_header(client, "Accept-Encoding", "gzip");
    http_client_set_header(client, "X-Other", "1");
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "x");
    http_client_remove_header(client, "accept-encoding");
    http_client_remove_header(client, "Unknown");
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "x");
    http_client_free(client);
    std::lock_guard<std::mutex> guard(lock);
    REQUIRE_EQ(requests.size(), 2);
    CHECK_NE(requests[0].find("Accept-Encoding: gzip"), std::string::npos);
    CHECK_EQ(requests[1].find("Accept-Encoding"), std::string::npos);
    CHECK_NE(requests[1].find("X-Other: 1"), std::string::npos);
}

TEST_CASE("http_client reuses a connection after a response was read to the end") {
    ScriptedServer server([](int socketFd, int) {
        while (!read_request(socketFd).empty()) {
            send_text(socketFd, ok_response("hello"));
        }
    });
    HttpClient* client = http_client_alloc();
    for (int i = 0; i < 3; i++) {
        REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
        CHECK_EQ(read_all(client), "hello");
    }
    CHECK_EQ(server.connections.load(), 1);
    // A response that wasn't read to the end leaves nothing to reuse
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    http_client_close(client);
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "hello");
    CHECK_EQ(server.connections.load(), 2);
    http_client_disconnect(client);
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(server.connections.load(), 3);
    http_client_free(client);
}

TEST_CASE("http_client reuses a connection after a response without a body") {
    ScriptedServer server([](int socketFd, int) {
        while (!read_request(socketFd).empty()) {
            send_text(socketFd, "HTTP/1.1 204 No Content\r\n\r\n");
        }
    });
    HttpClient* client = http_client_alloc();
    for (int i = 0; i < 2; i++) {
        REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
        CHECK_EQ(read_all(client), "");
    }
    CHECK_EQ(server.connections.load(), 1);
    http_client_free(client);
}

TEST_CASE("http_client doesn't send a POST again when a kept connection was closed") {
    ScriptedServer server([](int socketFd, int number) {
        if (read_request(socketFd).empty()) {
            return;
        }
        send_text(socketFd, ok_response("first"));
        // Reads the second request, and closes without an answer
        if (number == 1) {
            read_request(socketFd);
        }
    });
    HttpClient* client = http_client_alloc();
    http_client_set_header(client, "Content-Type", "text/plain");
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "first");
    CHECK_EQ(http_client_send(client, "POST", (server.url + "/").c_str(), "data", 4), ERROR_RESOURCE);
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_CONNECT);
    CHECK_EQ(server.connections.load(), 1);
    http_client_free(client);
}

TEST_CASE("http_client doesn't reuse a connection that the server closes") {
    ScriptedServer server([](int socketFd, int) {
        if (!read_request(socketFd).empty()) {
            send_text(socketFd, ok_response("bye", "Connection: close\r\n"));
        }
    });
    HttpClient* client = http_client_alloc();
    for (int i = 0; i < 2; i++) {
        REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
        CHECK_EQ(read_all(client), "bye");
    }
    CHECK_EQ(server.connections.load(), 2);
    http_client_free(client);
}

TEST_CASE("http_client connects again when the server closed an idle connection") {
    ScriptedServer server([](int socketFd, int) {
        // Answers one request and closes without saying so
        if (!read_request(socketFd).empty()) {
            send_text(socketFd, ok_response("again"));
        }
    });
    HttpClient* client = http_client_alloc();
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "again");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "again");
    CHECK_EQ(server.connections.load(), 2);
    http_client_free(client);
}

TEST_CASE("http_client follows redirects when allowed") {
    std::string lastRequest;
    std::mutex lock;
    ScriptedServer server([&](int socketFd, int) {
        while (true) {
            const std::string request = read_request(socketFd);
            if (request.empty()) {
                return;
            }
            if (request.compare(0, 6, "GET /a") == 0) {
                send_text(socketFd, "HTTP/1.1 302 Found\r\nLocation: /dir/b\r\nContent-Length: 0\r\n\r\n");
            } else if (request.compare(0, 12, "POST /post-a") == 0) {
                send_text(socketFd, "HTTP/1.1 307 Temporary Redirect\r\nLocation: /post-b\r\nContent-Length: 0\r\n\r\n");
            } else if (request.compare(0, 13, "POST /post303") == 0) {
                send_text(socketFd, "HTTP/1.1 303 See Other\r\nLocation: /dir/b\r\nContent-Length: 0\r\n\r\n");
            } else if (request.compare(0, 13, "REPORT /rep-a") == 0 || request.compare(0, 11, "POST /pos-a") == 0) {
                send_text(socketFd, "HTTP/1.1 302 Found\r\nLocation: /rep-b\r\nContent-Length: 0\r\n\r\n");
            } else if (request.compare(0, 8, "GET /bad") == 0) {
                send_text(socketFd, "HTTP/1.1 302 Found\r\nLocation: ftp://example.org/\r\nContent-Length: 0\r\n\r\n");
            } else if (request.compare(0, 9, "GET /loop") == 0) {
                send_text(socketFd, "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n");
            } else if (request.compare(0, 12, "GET /nowhere") == 0) {
                send_text(socketFd, "HTTP/1.1 302 Found\r\nContent-Length: 0\r\n\r\n");
            } else {
                {
                    std::lock_guard<std::mutex> guard(lock);
                    lastRequest = request;
                }
                send_text(socketFd, ok_response("final"));
            }
        }
    });
    HttpClient* client = http_client_alloc();
    http_client_set_header(client, "Content-Type", "text/plain");

    // Not followed by default
    REQUIRE_EQ(http_client_open(client, (server.url + "/a").c_str()), ERROR_NONE);
    CHECK_EQ(http_client_get_status_code(client), 302);
    CHECK_EQ(std::string(http_client_get_header(client, "location")), "/dir/b");

    http_client_set_max_redirects(client, 3);
    REQUIRE_EQ(http_client_open(client, (server.url + "/a").c_str()), ERROR_NONE);
    CHECK_EQ(http_client_get_status_code(client), 200);
    CHECK_EQ(read_all(client), "final");
    CHECK_EQ(std::string(http_client_get_url(client)), server.url + "/dir/b");

    // 307 repeats the method and the body
    REQUIRE_EQ(http_client_send(client, "POST", (server.url + "/post-a").c_str(), "data", 4), ERROR_NONE);
    CHECK_EQ(read_all(client), "final");
    {
        std::lock_guard<std::mutex> guard(lock);
        CHECK_EQ(lastRequest.compare(0, 15, "POST /post-b HT"), 0);
        CHECK_EQ(lastRequest.substr(lastRequest.size() - 4), "data");
    }
    // 303 asks for a page with a GET, without the body
    REQUIRE_EQ(http_client_send(client, "POST", (server.url + "/post303").c_str(), "data", 4), ERROR_NONE);
    CHECK_EQ(read_all(client), "final");
    {
        std::lock_guard<std::mutex> guard(lock);
        CHECK_EQ(lastRequest.compare(0, 11, "GET /dir/b "), 0);
        CHECK_EQ(lastRequest.find("Content-Length"), std::string::npos);
    }

    // 302 repeats a REPORT with its body, and turns a POST into a GET
    REQUIRE_EQ(http_client_send(client, "REPORT", (server.url + "/rep-a").c_str(), "query", 5), ERROR_NONE);
    CHECK_EQ(read_all(client), "final");
    {
        std::lock_guard<std::mutex> guard(lock);
        CHECK_EQ(lastRequest.compare(0, 15, "REPORT /rep-b H"), 0);
        CHECK_EQ(lastRequest.substr(lastRequest.size() - 5), "query");
    }
    REQUIRE_EQ(http_client_send(client, "POST", (server.url + "/pos-a").c_str(), "data", 4), ERROR_NONE);
    CHECK_EQ(read_all(client), "final");
    {
        std::lock_guard<std::mutex> guard(lock);
        CHECK_EQ(lastRequest.compare(0, 12, "GET /rep-b H"), 0);
        CHECK_EQ(lastRequest.find("Content-Length"), std::string::npos);
    }

    // A location that isn't http or https, and a loop
    CHECK_EQ(http_client_open(client, (server.url + "/bad").c_str()), ERROR_RESOURCE);
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_REDIRECT);
    CHECK_EQ(http_client_open(client, (server.url + "/loop").c_str()), ERROR_RESOURCE);
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_REDIRECT);
    // A redirect without a location
    CHECK_EQ(http_client_open(client, (server.url + "/nowhere").c_str()), ERROR_RESOURCE);
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_REDIRECT);
    http_client_free(client);
}

TEST_CASE("http_client doesn't send credentials to another server after a redirect") {
    std::string received;
    std::mutex lock;
    ScriptedServer target([&](int socketFd, int) {
        const std::string request = read_request(socketFd);
        {
            std::lock_guard<std::mutex> guard(lock);
            received = request;
        }
        send_text(socketFd, ok_response("target"));
    });
    // "localhost" is another server than 127.0.0.1 for the client, whatever it resolves to
    const std::string targetUrl = "http://localhost:" + target.url.substr(target.url.rfind(':') + 1) + "/";
    ScriptedServer origin([&](int socketFd, int) {
        read_request(socketFd);
        send_text(socketFd, "HTTP/1.1 302 Found\r\nLocation: " + targetUrl + "\r\nContent-Length: 0\r\n\r\n");
    });
    HttpClient* client = http_client_alloc();
    http_client_set_max_redirects(client, 2);
    http_client_set_header(client, "Authorization", "Bearer secret");
    http_client_set_header(client, "X-Keep", "yes");
    REQUIRE_EQ(http_client_open(client, (origin.url + "/").c_str()), ERROR_NONE);
    CHECK_EQ(read_all(client), "target");
    http_client_free(client);
    std::lock_guard<std::mutex> guard(lock);
    CHECK_EQ(received.find("Authorization"), std::string::npos);
    CHECK_NE(received.find("X-Keep: yes"), std::string::npos);
}

TEST_CASE("http_client_resume waits on for a slow response head") {
    ScriptedServer server([](int socketFd, int) {
        read_request(socketFd);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        send_text(socketFd, "HTTP/1.1 200 OK\r\nContent-Le");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        send_text(socketFd, "ngth: 5\r\n\r\nhello");
    });
    HttpClient* client = http_client_alloc();
    http_client_set_read_timeout(client, 100);
    CHECK_EQ(http_client_resume(client), ERROR_INVALID_STATE);
    error_t result = http_client_open(client, (server.url + "/").c_str());
    INFO("first result ", result, " failure ", http_client_get_failure(client), " status ", http_client_get_status_code(client));
    CHECK_EQ(result, ERROR_TIMEOUT);
    int waits = 0;
    while (result == ERROR_TIMEOUT && waits < 50) {
        CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_TIMEOUT);
        waits++;
        result = http_client_resume(client);
    }
    CHECK_GT(waits, 2);
    REQUIRE_EQ(result, ERROR_NONE);
    CHECK_EQ(http_client_get_status_code(client), 200);
    CHECK_EQ(read_all(client), "hello");
    http_client_free(client);
}

TEST_CASE("http_client_read goes on after a timeout") {
    ScriptedServer server([](int socketFd, int) {
        read_request(socketFd);
        // A chunked body that arrives in pieces, with the chunk size line split too
        send_text(socketFd, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        send_text(socketFd, "\r");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        send_text(socketFd, "\n");
        send_text(socketFd, "2\r\nde\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        send_text(socketFd, "0\r\n\r\n");
    });
    HttpClient* client = http_client_alloc();
    http_client_set_read_timeout(client, 100);
    REQUIRE_EQ(http_client_open(client, (server.url + "/").c_str()), ERROR_NONE);
    std::string body;
    int timeouts = 0;
    char buffer[16];
    while (true) {
        const int count = http_client_read(client, buffer, sizeof(buffer));
        if (count > 0) {
            body.append(buffer, static_cast<size_t>(count));
        } else if (count == 0) {
            break;
        } else {
            REQUIRE_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_TIMEOUT);
            REQUIRE_LT(++timeouts, 100);
        }
    }
    CHECK_EQ(body, "abcde");
    CHECK_GT(timeouts, 2);
    http_client_free(client);
}

namespace {

/** A port that accepts no connection: Linux ignores new ones once the backlog is full */
class SilentPort {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    std::vector<int> fillers;

public:
    std::string url;

    SilentPort() {
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE_EQ(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        socklen_t length = sizeof(address);
        REQUIRE_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length), 0);
        REQUIRE_EQ(listen(listener, 0), 0);
        for (int i = 0; i < 4; i++) {
            fillers.push_back(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0));
            connect(fillers.back(), reinterpret_cast<sockaddr*>(&address), sizeof(address));
        }
        url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/";
    }

    ~SilentPort() {
        for (const int filler : fillers) {
            close(filler);
        }
        close(listener);
    }
};

}

TEST_CASE("http_client_cancel ends a connection attempt") {
    SilentPort port;
    HttpClient* client = http_client_alloc();
    http_client_set_timeout(client, 5000);
    std::thread canceller([client] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        http_client_cancel(client);
    });
    const auto start = std::chrono::steady_clock::now();
    CHECK_EQ(http_client_open(client, port.url.c_str()), ERROR_RESOURCE);
    const auto waited = std::chrono::steady_clock::now() - start;
    canceller.join();
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_CANCELLED);
    CHECK(waited >= std::chrono::milliseconds(250));
    CHECK(waited < std::chrono::milliseconds(2000));
    http_client_free(client);
}

TEST_CASE("the timeout ends a connection attempt") {
    SilentPort port;
    HttpClient* client = http_client_alloc();
    http_client_set_timeout(client, 500);
    const auto start = std::chrono::steady_clock::now();
    CHECK_EQ(http_client_open(client, port.url.c_str()), ERROR_RESOURCE);
    const auto waited = std::chrono::steady_clock::now() - start;
    CHECK_EQ(http_client_get_failure(client), HTTP_CLIENT_FAILURE_CONNECT);
    CHECK(waited >= std::chrono::milliseconds(450));
    CHECK(waited < std::chrono::milliseconds(2000));
    http_client_free(client);
}
