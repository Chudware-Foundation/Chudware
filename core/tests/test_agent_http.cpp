// test_agent_http.cpp — the blocking HTTP client (core/agent/http.cpp) against a listener of the
// test's own, on 127.0.0.1 and a port the system picks. Nothing here reaches an outside network.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "agent/http.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

#ifdef _WIN32
using Socket = SOCKET;
const Socket kNoSocket = INVALID_SOCKET;
void closeSocket(Socket s) { closesocket(s); }
struct Sockets {
    Sockets() {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    }
} g_sockets;
#else
using Socket = int;
const Socket kNoSocket = -1;
void closeSocket(Socket s) { close(s); }
#endif

// A TCP socket bound to 127.0.0.1 on a free port.
Socket bindLoopback(int& port) {
    const Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(s != kNoSocket);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(s, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t size = sizeof(address);
    REQUIRE(getsockname(s, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    port = ntohs(address.sin_port);
    return s;
}

// A loopback port with no listener: bound once so the system chose it, then released.
int closedPort() {
    int port = 0;
    closeSocket(bindLoopback(port));
    return port;
}

// Answers every request with 200 and the body "ok", and keeps what each request said.
class Listener {
public:
    Listener() : socket_(bindLoopback(port_)) {
        REQUIRE(listen(socket_, 8) == 0);
        thread_ = std::thread([this] { serve(); });
    }
    ~Listener() {
        stop_ = true;
        // Wake the accept: a connection of our own, then the socket is closed.
        const Socket wake = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<unsigned short>(port_));
        connect(wake, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        closeSocket(wake);
        thread_.join();
        closeSocket(socket_);
    }
    int port() const { return port_; }
    std::vector<std::string> requests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

private:
    void serve() {
        while (!stop_) {
            const Socket client = accept(socket_, nullptr, nullptr);
            if (client == kNoSocket) continue;
#ifdef _WIN32
            DWORD wait = 5000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait),
                       sizeof(wait));
#else
            timeval wait{5, 0};
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
#endif
            std::string request;
            char buffer[2048];
            while (request.find("\r\n\r\n") == std::string::npos) {
                const auto got = recv(client, buffer, sizeof(buffer), 0);
                if (got <= 0) break;
                request.append(buffer, static_cast<size_t>(got));
            }
            // A connection that sends nothing gets no answer: the destructor's wake-up, or the
            // client finding out which loopback address accepts.
            const size_t headersEnd = request.find("\r\n\r\n");
            if (headersEnd != std::string::npos) {
                // Take the whole body before answering: closing on unread bytes resets the
                // connection under the client.
                size_t length = 0;
                const size_t field = request.find("Content-Length: ");
                if (field != std::string::npos && field < headersEnd)
                    length = static_cast<size_t>(std::stoul(request.substr(field + 16)));
                while (request.size() < headersEnd + 4 + length) {
                    const auto got = recv(client, buffer, sizeof(buffer), 0);
                    if (got <= 0) break;
                    request.append(buffer, static_cast<size_t>(got));
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    requests_.push_back(request);
                }
                const std::string reply =
                    "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
                send(client, reply.data(), static_cast<int>(reply.size()), 0);
            }
            closeSocket(client);
        }
    }

    int port_ = 0;
    Socket socket_;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    std::vector<std::string> requests_;
    std::thread thread_;
};

std::string url(const char* host, int port) {
    return std::string("http://") + host + ":" + std::to_string(port) + "/v1/models";
}

template <class Call>
double secondsFor(const Call& call) {
    const auto start = std::chrono::steady_clock::now();
    call();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

using chudware::agent::HttpResponse;
using chudware::agent::http_get;
using chudware::agent::http_post;

TEST_CASE("a GET reports the status and body the server sent") {
    Listener listener;
    const HttpResponse got = http_get(url("127.0.0.1", listener.port()), {}, 15000);
    CHECK(got.error == "");
    CHECK(got.status == 200);
    CHECK(got.body == "ok");
    const std::vector<std::string> requests = listener.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].find("GET /v1/models HTTP/1.1\r\n") == 0);
}

TEST_CASE("a POST reports the status and body the server sent, and carries its headers and body") {
    Listener listener;
    const std::string body = "{\"a\":1}";
    const HttpResponse posted = http_post(url("127.0.0.1", listener.port()),
                                          {{"Authorization", "Bearer test"}}, body, 15000);
    CHECK(posted.error == "");
    // The Windows client left this at 0 for every answered POST.
    CHECK(posted.status == 200);
    CHECK(posted.body == "ok");
    const std::vector<std::string> requests = listener.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].find("POST /v1/models HTTP/1.1\r\n") == 0);
    CHECK(requests[0].find("Authorization: Bearer test\r\n") != std::string::npos);
    CHECK(requests[0].size() >= body.size());
    CHECK(requests[0].compare(requests[0].size() - body.size(), body.size(), body) == 0);
}

TEST_CASE("a loopback port nobody listens on is refused without a long wait") {
    const int port = closedPort();
    HttpResponse byName;
    // Windows used to take 4 to 5 s here: about 2 s for each of localhost's two addresses.
    const double seconds = secondsFor([&] { byName = http_get(url("localhost", port), {}, 15000); });
    CHECK(byName.status == 0);
    CHECK_FALSE(byName.error.empty());
    CHECK(seconds < 2.5);

    const HttpResponse byAddress = http_get(url("127.0.0.1", port), {}, 15000);
    CHECK(byAddress.status == 0);
    CHECK_FALSE(byAddress.error.empty());

    const HttpResponse posted = http_post(url("localhost", port), {}, "{}", 15000);
    CHECK(posted.status == 0);
    CHECK_FALSE(posted.error.empty());
}

TEST_CASE("a listener on 127.0.0.1 answers a request addressed to localhost as fast as one "
          "addressed to 127.0.0.1") {
    Listener listener;
    HttpResponse byAddress, byName;
    const double addressSeconds =
        secondsFor([&] { byAddress = http_get(url("127.0.0.1", listener.port()), {}, 15000); });
    const double nameSeconds =
        secondsFor([&] { byName = http_get(url("localhost", listener.port()), {}, 15000); });
    CHECK(byAddress.status == 200);
    CHECK(byName.error == "");
    CHECK(byName.status == 200);
    CHECK(byName.body == "ok");
    // Windows used to wait about 2 s on localhost's IPv6 address before trying this one.
    CHECK(nameSeconds < addressSeconds + 1.5);

    // The server still sees the name the URL used.
    const std::vector<std::string> requests = listener.requests();
    REQUIRE(requests.size() == 2);
    const std::string port = std::to_string(listener.port());
    CHECK(requests[0].find("Host: 127.0.0.1:" + port + "\r\n") != std::string::npos);
    CHECK(requests[1].find("Host: localhost:" + port + "\r\n") != std::string::npos);

    const HttpResponse posted = http_post(url("localhost", listener.port()), {}, "{}", 15000);
    CHECK(posted.status == 200);
    CHECK(listener.requests().back().find("Host: localhost:" + port + "\r\n") !=
          std::string::npos);
}
