// Raw Winsock: overlay HTTP server with Server-Sent Events, and a tiny HTTP client for Ollama.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>

#include "app.h"

namespace {

bool send_all(SOCKET s, const std::string& data) {
    const char* p = data.data();
    size_t left = data.size();
    while (left > 0) {
        int n = send(s, p, static_cast<int>(std::min<size_t>(left, 1 << 20)), 0);
        if (n <= 0) return false;
        p += n;
        left -= n;
    }
    return true;
}

std::string http_response(const char* status, const char* type, const std::string& body) {
    return std::string("HTTP/1.1 ") + status + "\r\nContent-Type: " + type +
           "\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\n\r\n" + body;
}

SOCKET connect_to(const std::string& host, const std::string& port, int timeout_ms) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0) throw std::runtime_error("cannot resolve " + host);
    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        throw std::runtime_error("socket failed");
    }
    DWORD tmo = timeout_ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    // Non-blocking connect with its own short deadline: Windows retries a refused SYN for ~2 s,
    // which would stall a caption every time Ollama is down.
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    freeaddrinfo(res);
    fd_set wr, ex;
    FD_ZERO(&wr); FD_SET(s, &wr);
    FD_ZERO(&ex); FD_SET(s, &ex);
    int ms = std::min(timeout_ms, 300);  // a local connect takes < 1 ms; a dead port eats the whole wait
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    if (select(0, nullptr, &wr, &ex, &tv) != 1 || FD_ISSET(s, &ex)) {
        closesocket(s);
        throw std::runtime_error("cannot connect to " + host + ":" + port);
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    return s;
}

std::string decode_chunked(const std::string& body) {
    std::string out;
    size_t pos = 0;
    while (pos < body.size()) {
        size_t eol = body.find("\r\n", pos);
        if (eol == std::string::npos) break;
        size_t len = std::stoul(body.substr(pos, eol - pos), nullptr, 16);
        if (len == 0) break;
        size_t data_pos = eol + 2;
        if (data_pos > body.size()) break;
        size_t take = std::min(len, body.size() - data_pos);
        out.append(body, data_pos, take);
        if (take < len || data_pos + take + 2 > body.size()) break;
        pos = data_pos + take + 2;
    }
    return out;
}

}  // namespace

void net_init() {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) throw std::runtime_error("WSAStartup failed");
}

std::string http_post_json(const std::string& url, const std::string& body, int timeout_ms) {
    // url: http://host:port/path
    const std::string scheme = "http://";
    if (url.rfind(scheme, 0) != 0) throw std::runtime_error("only http:// URLs are supported");
    size_t host_start = scheme.size(), path_start = url.find('/', host_start);
    std::string hostport = url.substr(host_start, path_start - host_start);
    std::string path = path_start == std::string::npos ? "/" : url.substr(path_start);
    size_t colon = hostport.find(':');
    std::string host = hostport.substr(0, colon), port = colon == std::string::npos ? "80" : hostport.substr(colon + 1);

    SOCKET s = connect_to(host, port, timeout_ms);
    std::string req = "POST " + path + " HTTP/1.1\r\nHost: " + hostport +
                      "\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\n\r\n" + body;
    if (!send_all(s, req)) { closesocket(s); throw std::runtime_error("send failed"); }
    std::string resp;
    char buf[8192];
    int n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, n);
    closesocket(s);
    if (n < 0) throw std::runtime_error("no reply from " + url + " within " + std::to_string(timeout_ms) + " ms");

    size_t hdr_end = resp.find("\r\n\r\n");
    if (hdr_end == std::string::npos) throw std::runtime_error("bad HTTP response from " + url);
    std::string headers = resp.substr(0, hdr_end), payload = resp.substr(hdr_end + 4);
    std::string lower_headers = headers;
    std::transform(lower_headers.begin(), lower_headers.end(), lower_headers.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower_headers.find("transfer-encoding: chunked") != std::string::npos) payload = decode_chunked(payload);
    std::string status_line = headers.substr(0, headers.find("\r\n"));
    if (status_line.find(" 200 ") == std::string::npos)
        throw std::runtime_error("HTTP error from " + url + ": " + status_line + " " + payload);
    return payload;
}

// ---------------------------------------------------------------- overlay server

OverlayServer::OverlayServer(const std::string& host, int port, std::string html, std::string style_json)
    : html_(std::move(html)), style_(std::move(style_json)) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) throw std::runtime_error("socket failed");
    BOOL excl = TRUE;  // fail loudly if another instance already owns the port
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    const std::string& bind_host = host == "localhost" ? std::string("127.0.0.1") : host;
    if (inet_pton(AF_INET, bind_host.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        throw std::runtime_error("invalid overlay host: " + host);
    }
    // Right after a restart the old instance may still be letting go of the port: wait up to 15 s.
    int rc = bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    for (int i = 0; rc != 0 && WSAGetLastError() == WSAEADDRINUSE && i < 30; ++i) {
        if (i == 0) log_line("overlay: port %d busy, waiting for it", port);
        Sleep(500);
        rc = bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    }
    if (rc != 0 || listen(s, 16) != 0) {
        closesocket(s);
        throw std::runtime_error("cannot listen on " + host + ":" + std::to_string(port) + " (already running?)");
    }
    listener_ = s;
    accept_thread_ = std::thread([this] { accept_loop(); });
    ping_thread_ = std::thread([this] { ping_loop(); });
}

OverlayServer::~OverlayServer() {
    stop_ = true;
    closesocket(static_cast<SOCKET>(listener_));
    accept_thread_.join();
    ping_thread_.join();
    std::unique_lock lk(mu_);
    handlers_cv_.wait(lk, [this] { return active_handlers_ == 0; });
    for (auto c : clients_) closesocket(static_cast<SOCKET>(c));
    clients_.clear();
}

void OverlayServer::accept_loop() {
    while (!stop_) {
        SOCKET c = accept(static_cast<SOCKET>(listener_), nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        // Bound blocking sends so a stalled browser/OBS SSE client cannot freeze publish().
        DWORD snd_tmo = 1500;
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd_tmo), sizeof(snd_tmo));
        {
            std::lock_guard lk(mu_);
            if (stop_) { closesocket(c); break; }
            ++active_handlers_;
        }
        std::thread([this, c] { handle(c); }).detach();
    }
}

void OverlayServer::handle(uintptr_t sock) {
    struct Guard {
        OverlayServer* self;
        ~Guard() {
            { std::lock_guard lk(self->mu_); --self->active_handlers_; }
            self->handlers_cv_.notify_all();
        }
    } guard{this};

    SOCKET c = static_cast<SOCKET>(sock);
    std::string req;
    char buf[2048];
    // Poll with short select() slices so shutdown never waits on an idle client socket.
    for (int ticks = 0; !stop_ && req.find("\r\n\r\n") == std::string::npos && ticks < 10; ++ticks) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(c, &rd);
        timeval tv{0, 200000};
        int ready = select(0, &rd, nullptr, nullptr, &tv);
        if (ready == 0) continue;
        if (ready < 0) break;
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, n);
        if (req.size() > 16384) break;
    }
    if (stop_ || req.empty()) { closesocket(c); return; }

    size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
    std::string path = sp1 == std::string::npos ? "" : req.substr(sp1 + 1, sp2 - sp1 - 1);
    path = path.substr(0, path.find('?'));

    if (path == "/events") {
        if (send_all(c, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                        "Connection: keep-alive\r\n\r\n")) {
            std::lock_guard lk(mu_);
            if (!stop_) {
                clients_.push_back(c);  // the socket now belongs to publish()/ping_loop()
                return;
            }
        }
        closesocket(c);
        return;
    }
    if (path == "/") send_all(c, http_response("200 OK", "text/html; charset=utf-8", html_));
    else if (path == "/style.json") send_all(c, http_response("200 OK", "application/json", style_));
    else send_all(c, http_response("404 Not Found", "text/plain", "not found"));
    shutdown(c, SD_SEND);
    closesocket(c);
}

void OverlayServer::publish(const json& event) {
    std::string msg = "data: " + event.dump() + "\n\n";
    std::lock_guard lk(mu_);
    std::erase_if(clients_, [&](uintptr_t c) {
        if (send_all(static_cast<SOCKET>(c), msg)) return false;
        closesocket(static_cast<SOCKET>(c));
        return true;
    });
}

void OverlayServer::ping_loop() {
    for (int tick = 0; !stop_; ++tick) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        if (tick % 60 != 59) continue;  // every 15 s, keeps OBS from dropping an idle stream
        std::lock_guard lk(mu_);
        std::erase_if(clients_, [&](uintptr_t c) {
            if (send_all(static_cast<SOCKET>(c), ": ping\n\n")) return false;
            closesocket(static_cast<SOCKET>(c));
            return true;
        });
    }
}
