#ifdef _DEBUG
#include "DebugEndpoint.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace debug {
namespace {

using Json = nlohmann::json;

constexpr const char* kWebSocketGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
// Longest request head and longest message the server accepts.
constexpr std::size_t kMaxHead = 8192;
constexpr std::size_t kMaxMessage = 1u << 20;

// The page-side half of the endpoint. It runs before the page's own scripts in every load.
constexpr const char* kPageShim = R"JS((function () {
  if (window.__dwShim) return;
  window.__dwShim = true;

  function post(name, message) {
    try { window.webkit.messageHandlers[name].postMessage(JSON.stringify(message)); } catch (e) {}
  }

  // Console output goes to the host as well as to the console.
  ["log", "info", "warn", "error", "debug"].forEach(function (level) {
    var original = console[level];
    console[level] = function () {
      post("dwConsole", {
        level: level,
        text: Array.prototype.map.call(arguments, function (a) {
          if (typeof a === "string") return a;
          try { return JSON.stringify(a) || String(a); } catch (e) { return String(a); }
        }).join(" ")
      });
      return original.apply(console, arguments);
    };
  });

  // Runs an expression in the global scope, as Runtime.evaluate does, and reports its value under the id given. A promise is awaited.
  window.__dwRun = function (id, expression) {
    new Promise(function (resolve) { resolve((0, eval)(expression)); }).then(function (value) {
      var text = null;
      if (value !== undefined) {
        try { text = JSON.stringify(value); } catch (e) { text = null; }
        if (text === undefined || text === null) text = JSON.stringify(String(value));
      }
      post("dwResult", { id: id, ok: true, undef: value === undefined, type: typeof value, value: text });
    }, function (error) {
      post("dwResult", { id: id, ok: false, error: String((error && error.message) || error) });
    });
  };

  // Fetch: while the host has enabled it, each fetch call waits for the host's decision.
  var nativeFetch = window.fetch;
  var fetchState = { enabled: false, next: 1, pending: {} };
  window.__dwFetch = fetchState;
  window.__dwFetchAnswer = function (id, decision) {
    var resolve = fetchState.pending[id];
    if (!resolve) return;
    delete fetchState.pending[id];
    resolve(decision);
  };
  window.fetch = function (input, init) {
    if (!fetchState.enabled) return nativeFetch.apply(this, arguments);
    var args = arguments;
    var url = typeof input === "string" ? input : (input && input.url) || String(input);
    try { url = new URL(url, location.href).href; } catch (e) {}
    var method = ((init && init.method) || (input && input.method) || "GET").toUpperCase();
    var headers = {};
    new Headers((init && init.headers) || (input && input.headers) || undefined).forEach(function (v, k) { headers[k] = v; });
    var id = fetchState.next++;
    var decided = new Promise(function (resolve) { fetchState.pending[id] = resolve; });
    post("dwFetch", { id: id, url: url, method: method, headers: headers });
    return decided.then(function (d) {
      if (d.type === "fail") throw new TypeError("Failed to fetch");
      if (d.type === "fulfill") {
        var bytes = Uint8Array.from(atob(d.body || ""), function (c) { return c.charCodeAt(0); });
        return new Response(bytes, { status: d.status || 200, headers: d.headers || {} });
      }
      if (!d.url && !d.method && !d.headers) return nativeFetch.apply(window, args);
      return nativeFetch.call(window, d.url || url, Object.assign({}, init || {}, {
        method: d.method || method,
        headers: d.headers || headers
      }));
    });
  };

  // Input: events the page cannot tell from a user's, dispatched at the element under the point or the focused element.
  function isEditable(node) {
    if (!node) return false;
    if (node.isContentEditable) return true;
    if (node.tagName === "TEXTAREA") return true;
    return node.tagName === "INPUT" && /^(text|search|email|url|tel|password|number|)$/i.test(node.type || "");
  }
  function pointerEvent(node, type, init) {
    try { node.dispatchEvent(new PointerEvent("pointer" + type, Object.assign({ pointerId: 1, pointerType: "mouse", isPrimary: true }, init))); } catch (e) {}
  }
  window.__dwInput = {
    mouse: function (e) {
      var target = document.elementFromPoint(e.x, e.y) || document.body;
      var button = e.button === "right" ? 2 : e.button === "middle" ? 1 : 0;
      var base = {
        bubbles: true, cancelable: true, composed: true, view: window,
        clientX: e.x, clientY: e.y, screenX: e.x + (window.screenX || 0), screenY: e.y + (window.screenY || 0),
        button: button, detail: e.clickCount || 1
      };
      function mouse(node, type, extra) {
        node.dispatchEvent(new MouseEvent(type, Object.assign({}, base, extra || {})));
      }
      if (e.type === "mouseMoved") {
        pointerEvent(target, "move", Object.assign({}, base, { buttons: 0 }));
        mouse(target, "mousemove", { buttons: 0 });
      } else if (e.type === "mousePressed") {
        pointerEvent(target, "down", Object.assign({}, base, { buttons: 1 << button }));
        var focusable = target.closest && target.closest(
          'input,textarea,select,button,a[href],[tabindex],[contenteditable=""],[contenteditable="true"],[role="textbox"]');
        if (focusable && focusable.focus) focusable.focus();
        else if (document.activeElement && document.activeElement.blur) document.activeElement.blur();
        mouse(target, "mousedown", { buttons: 1 << button });
      } else if (e.type === "mouseReleased") {
        pointerEvent(target, "up", Object.assign({}, base, { buttons: 0 }));
        mouse(target, "mouseup", { buttons: 0 });
        if (button === 0) {
          mouse(target, "click", { buttons: 0 });
          if ((e.clickCount || 1) >= 2) mouse(target, "dblclick", { buttons: 0 });
        }
      } else if (e.type === "mouseWheel") {
        target.dispatchEvent(new WheelEvent("wheel", Object.assign({}, base, {
          deltaX: e.deltaX || 0, deltaY: e.deltaY || 0, deltaMode: 0
        })));
      }
    },
    key: function (e) {
      var target = document.activeElement || document.body;
      var code = e.windowsVirtualKeyCode || 0;
      var init = { key: e.key || "", code: e.code || "", keyCode: code, which: code, bubbles: true, cancelable: true, composed: true };
      if (e.type === "keyUp") {
        target.dispatchEvent(new KeyboardEvent("keyup", init));
        return;
      }
      var proceed = target.dispatchEvent(new KeyboardEvent("keydown", init));
      if (!proceed || !isEditable(target)) return;
      if (e.key === "Backspace") document.execCommand("delete");
      else if (e.key === "Delete") document.execCommand("forwardDelete");
      else if (e.text) document.execCommand("insertText", false, e.text === "\r" ? "\n" : e.text);
    }
  };
})();)JS";

// Standard base64 of the bytes given.
std::string base64Encode(const std::string& bytes) {
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        std::uint32_t v = std::uint32_t(static_cast<std::uint8_t>(bytes[i])) << 16;
        if (i + 1 < bytes.size()) v |= std::uint32_t(static_cast<std::uint8_t>(bytes[i + 1])) << 8;
        if (i + 2 < bytes.size()) v |= static_cast<std::uint8_t>(bytes[i + 2]);
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        out.push_back(i + 1 < bytes.size() ? table[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < bytes.size() ? table[v & 63] : '=');
    }
    return out;
}

std::array<std::uint8_t, 20> sha1(const std::string& input) {
    std::uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::string message = input;
    message.push_back(static_cast<char>(0x80));
    while (message.size() % 64 != 56) message.push_back('\0');
    const std::uint64_t bits = static_cast<std::uint64_t>(input.size()) * 8;
    for (int shift = 56; shift >= 0; shift -= 8) message.push_back(static_cast<char>((bits >> shift) & 0xff));

    auto rotate = [](std::uint32_t value, int bits) { return (value << bits) | (value >> (32 - bits)); };
    for (std::size_t chunk = 0; chunk < message.size(); chunk += 64) {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(message.data() + chunk + 4 * i);
            w[i] = (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) | (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const std::uint32_t t = rotate(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotate(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    std::array<std::uint8_t, 20> out{};
    for (int i = 0; i < 5; ++i) {
        for (int j = 0; j < 4; ++j) out[i * 4 + j] = static_cast<std::uint8_t>(h[i] >> (24 - 8 * j));
    }
    return out;
}

std::string base64(const std::array<std::uint8_t, 20>& data) {
    return base64Encode(std::string(reinterpret_cast<const char*>(data.data()), data.size()));
}

bool readExact(int fd, void* buffer, std::size_t count) {
    auto* p = static_cast<std::uint8_t*>(buffer);
    while (count > 0) {
        const ssize_t got = ::recv(fd, p, count, 0);
        if (got <= 0) return false;
        p += got;
        count -= static_cast<std::size_t>(got);
    }
    return true;
}

bool writeAll(int fd, const std::string& data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t sent = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (sent <= 0) return false;
        offset += static_cast<std::size_t>(sent);
    }
    return true;
}

// One frame from the server to the client. Server frames are never masked.
std::string frame(std::uint8_t opcode, const std::string& payload) {
    std::string out;
    out.push_back(static_cast<char>(0x80 | opcode));
    const std::size_t size = payload.size();
    if (size < 126) {
        out.push_back(static_cast<char>(size));
    } else if (size < 65536) {
        out.push_back(static_cast<char>(126));
        out.push_back(static_cast<char>(size >> 8));
        out.push_back(static_cast<char>(size & 0xff));
    } else {
        out.push_back(static_cast<char>(127));
        for (int shift = 56; shift >= 0; shift -= 8) out.push_back(static_cast<char>((std::uint64_t(size) >> shift) & 0xff));
    }
    return out + payload;
}

// One connected client. Its socket is written only while holding its mutex.
struct Client {
    explicit Client(int descriptor) : fd(descriptor) {}
    ~Client() {
        std::lock_guard lock(mutex);
        closed = true;
        ::close(fd);
    }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    const int fd;
    std::mutex mutex;
    bool closed = false;
    // Set once the WebSocket upgrade is complete. Frames go only to upgraded clients.
    std::atomic<bool> upgraded{false};
    // Target.attachToTarget was called: events carry the session id.
    std::atomic<bool> attached{false};
    std::atomic<bool> pageEnabled{false};
    std::atomic<bool> fetchEnabled{false};
};

void sendTo(const std::shared_ptr<Client>& client, const Json& message) {
    const std::string text = frame(0x1, message.dump());
    std::lock_guard lock(client->mutex);
    if (client->closed || !client->upgraded) return;
    if (!writeAll(client->fd, text)) {
        client->closed = true;
        ::shutdown(client->fd, SHUT_RDWR);
    }
}

// Replies to a request. The session id is echoed when the request had one.
void sendResult(const std::shared_ptr<Client>& client, const Json& request, const Json& result) {
    Json message{{"id", request.value("id", Json(nullptr))}, {"result", result}};
    if (request.contains("sessionId")) message["sessionId"] = request["sessionId"];
    sendTo(client, message);
}

void sendError(const std::shared_ptr<Client>& client, const Json& request, const std::string& text) {
    Json message{{"id", request.value("id", Json(nullptr))}, {"error", Json{{"code", -32000}, {"message", text}}}};
    if (request.contains("sessionId")) message["sessionId"] = request["sessionId"];
    sendTo(client, message);
}

// An event. Clients that attached to the page receive it with the session id.
void sendEvent(const std::shared_ptr<Client>& client, const std::string& pageId, const std::string& method, const Json& params) {
    Json message{{"method", method}, {"params", params}};
    if (client->attached) message["sessionId"] = pageId;
    sendTo(client, message);
}

// A 128-bit random identifier, as hex with the dashes of a UUID.
std::string randomId() {
    std::random_device device;
    std::string out;
    static const char* digits = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) out.push_back('-');
        out.push_back(digits[device() % 16]);
    }
    return out;
}

// What the request head asked for. Every request is read the same way, whatever it is for.
struct Head {
    std::string method;
    std::string path;
    std::string key;
    bool upgrade = false;
    bool webSocketVersion = false;
    bool fromPage = false;
};

// Reads the request head, up to the blank line. Returns false if it is malformed or too long.
bool readHead(int fd, Head& head) {
    std::string text;
    char c = 0;
    while (text.size() < kMaxHead) {
        if (!readExact(fd, &c, 1)) return false;
        text.push_back(c);
        if (text.size() >= 4 && text.compare(text.size() - 4, 4, "\r\n\r\n") == 0) break;
    }
    if (text.size() < 4 || text.compare(text.size() - 4, 4, "\r\n\r\n") != 0) return false;

    const std::size_t lineEnd = text.find("\r\n");
    const std::string requestLine = text.substr(0, lineEnd);
    const std::size_t firstSpace = requestLine.find(' ');
    const std::size_t secondSpace = firstSpace == std::string::npos ? std::string::npos : requestLine.find(' ', firstSpace + 1);
    if (secondSpace == std::string::npos) return false;
    head.method = requestLine.substr(0, firstSpace);
    head.path = requestLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);

    std::size_t start = lineEnd + 2;
    while (start < text.size()) {
        const std::size_t end = text.find("\r\n", start);
        const std::string line = text.substr(start, end - start);
        start = end + 2;
        if (line.empty()) break;
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = line.substr(0, colon);
        for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::string value = line.substr(colon + 1);
        const std::size_t firstChar = value.find_first_not_of(' ');
        value = firstChar == std::string::npos ? std::string() : value.substr(firstChar);
        if (name == "origin") head.fromPage = true;
        if (name == "sec-websocket-key") head.key = value;
        if (name == "sec-websocket-version" && value == "13") head.webSocketVersion = true;
        if (name == "upgrade") {
            std::string lower = value;
            for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            head.upgrade = lower == "websocket";
        }
    }
    return true;
}

// Writes a complete HTTP response. The client is closed after it.
void respond(int fd, const std::string& status, const std::string& type, const std::string& body) {
    writeAll(fd, "HTTP/1.1 " + status + "\r\nContent-Type: " + type + "\r\nContent-Length: " + std::to_string(body.size()) +
                     "\r\nConnection: close\r\n\r\n" + body);
}

enum class Opening { Upgraded, Discovery, Rejected };

// Reads the request. A WebSocket upgrade on a known path is answered; a plain GET is left for discovery. A request from a web page
// is refused, whatever it asks for.
Opening handshake(Client& client, std::string& path, const std::vector<std::string>& upgradePaths) {
    Head head;
    if (!readHead(client.fd, head)) return Opening::Rejected;
    path = head.path;
    if (head.fromPage) {
        respond(client.fd, "403 Forbidden", "text/plain", "");
        return Opening::Rejected;
    }
    if (head.method != "GET") {
        respond(client.fd, "405 Method Not Allowed", "text/plain", "");
        return Opening::Rejected;
    }
    if (!head.upgrade) return Opening::Discovery;
    const bool knownPath = std::find(upgradePaths.begin(), upgradePaths.end(), path) != upgradePaths.end();
    if (!knownPath || !head.webSocketVersion || head.key.empty()) {
        respond(client.fd, "404 Not Found", "text/plain", "");
        return Opening::Rejected;
    }
    const auto accept = sha1(head.key + kWebSocketGuid);
    const std::string response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                                 base64(accept) + "\r\n\r\n";
    return writeAll(client.fd, response) ? Opening::Upgraded : Opening::Rejected;
}

long numberOf(const Json& value) { return value.is_number_integer() ? value.get<long>() : 0; }

}  // namespace

// The evaluations waiting for the page's reply, by id, and the requests paused for a client. All of it is touched only on the window's
// thread, through the queue the host provides.
using Done = std::function<void(bool ok, const Json& payload)>;

struct Server::Impl : std::enable_shared_from_this<Impl> {
    Host host;
    std::uint16_t port = 0;
    // Stable for this server's life: they name the browser and the page in discovery and in the socket paths.
    std::string browserId;
    std::string pageId;
    int listenFd = -1;
    std::thread acceptor;
    // Guards clients and readers, and stopping, which is set when the server is being destroyed.
    std::mutex mutex;
    std::vector<std::shared_ptr<Client>> clients;
    std::vector<std::thread> readers;
    bool stopping = false;

    // Window-thread state.
    std::map<long, Done> evaluations;
    long nextEvaluation = 1;
    std::set<long> pausedFetches;
    long nextIdentifier = 1;
    // Page.navigate requests, answered when the page has finished loading.
    std::vector<std::pair<std::shared_ptr<Client>, Json>> pendingNavigations;

    void acceptLoop(int listen);
    void serve(std::shared_ptr<Client> client);
    void handle(const std::shared_ptr<Client>& client, const std::string& text);
    void dispatch(const std::shared_ptr<Client>& client, const Json& request);
    void discover(const std::shared_ptr<Client>& client, const std::string& path);
    std::pair<std::string, std::string> pageInfo();
    std::vector<std::shared_ptr<Client>> snapshot();
    bool anyFetchEnabled();

    // Window thread only.
    void evaluate(const std::string& expression, Done done);
    void readPage(std::function<void(const std::string& url, const std::string& title)> done);
    void answerFetch(long id, const Json& decision);
    void setFetchEnabled(bool enabled, std::function<void()> then);
    void pageMessage(const std::string& name, const std::string& text);
    void pageNavigated(const std::string& url);
    void pageFinished(const std::string& url);
};

void Server::Impl::acceptLoop(int listen) {
    for (;;) {
        const int fd = ::accept(listen, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR) continue;
            return;
        }
        // A client that stops reading must not hold up the window: a send gives up after a second.
        timeval timeout{1, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        auto client = std::make_shared<Client>(fd);
        std::lock_guard lock(mutex);
        if (stopping) return;
        clients.push_back(client);
        readers.emplace_back([this, client] { serve(client); });
    }
}

std::vector<std::shared_ptr<Client>> Server::Impl::snapshot() {
    std::lock_guard lock(mutex);
    return clients;
}

bool Server::Impl::anyFetchEnabled() {
    for (const auto& client : snapshot()) {
        if (client->fetchEnabled) return true;
    }
    return false;
}

void Server::Impl::serve(std::shared_ptr<Client> client) {
    std::string path;
    const std::vector<std::string> upgradePaths{"/devtools/browser/" + browserId, "/devtools/page/" + pageId};
    const Opening opening = handshake(*client, path, upgradePaths);
    if (opening == Opening::Discovery) {
        discover(client, path);
    } else if (opening == Opening::Upgraded) {
        client->upgraded = true;
        for (;;) {
            std::uint8_t head[2];
            if (!readExact(client->fd, head, 2)) break;
            const bool fin = head[0] & 0x80;
            const std::uint8_t opcode = head[0] & 0x0f;
            const bool masked = head[1] & 0x80;
            std::uint64_t length = head[1] & 0x7f;
            if (length == 126) {
                std::uint8_t extended[2];
                if (!readExact(client->fd, extended, 2)) break;
                length = (std::uint64_t(extended[0]) << 8) | extended[1];
            } else if (length == 127) {
                std::uint8_t extended[8];
                if (!readExact(client->fd, extended, 8)) break;
                length = 0;
                for (std::uint8_t byte : extended) length = (length << 8) | byte;
            }
            if (length > kMaxMessage) break;
            std::uint8_t mask[4] = {0, 0, 0, 0};
            if (masked && !readExact(client->fd, mask, 4)) break;
            std::string payload(static_cast<std::size_t>(length), '\0');
            if (length > 0 && !readExact(client->fd, payload.data(), payload.size())) break;
            if (masked) {
                for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
            }
            if (opcode == 0x8) break;
            if (opcode == 0x9) {
                const std::string pong = frame(0xA, payload);
                std::lock_guard lock(client->mutex);
                if (!client->closed && !writeAll(client->fd, pong)) client->closed = true;
                continue;
            }
            // Only whole text messages are read: a client that splits a message is disconnected.
            if (opcode != 0x1 || !fin) break;
            handle(client, payload);
        }
    }
    {
        std::lock_guard lock(client->mutex);
        client->closed = true;
    }
    ::shutdown(client->fd, SHUT_RDWR);
}

// On the client's thread: parses the request, then queues it for the window's thread.
void Server::Impl::handle(const std::shared_ptr<Client>& client, const std::string& text) {
    Json request = Json::parse(text, nullptr, false);
    if (request.is_discarded() || !request.is_object() || !request.contains("method")) return;
    host.runOnThread([self = shared_from_this(), client, request] { self->dispatch(client, request); });
}

// Reads the page's address and title on the window's thread. The title is empty if the page has none or can't answer.
void Server::Impl::readPage(std::function<void(const std::string& url, const std::string& title)> done) {
    const std::string url = host.url();
    evaluate("document.title", [url, done](bool ok, const Json& payload) {
        std::string title;
        if (ok && payload.contains("value") && payload["value"].is_string()) title = payload["value"].get<std::string>();
        done(url, title);
    });
}

// On the client's thread: the address and title for a discovery document, read on the window's thread. Waits at most two seconds.
std::pair<std::string, std::string> Server::Impl::pageInfo() {
    auto url = std::make_shared<std::promise<std::string>>();
    auto title = std::make_shared<std::promise<std::string>>();
    std::future<std::string> urlFuture = url->get_future();
    std::future<std::string> titleFuture = title->get_future();
    host.runOnThread([self = shared_from_this(), url, title] {
        self->readPage([url, title](const std::string& u, const std::string& t) {
            url->set_value(u);
            title->set_value(t);
        });
    });
    std::string pageUrl;
    std::string pageTitle;
    try {
        if (urlFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready) pageUrl = urlFuture.get();
        if (titleFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready) pageTitle = titleFuture.get();
    } catch (const std::future_error&) {
        // The window went before answering: the entry keeps what it has.
    }
    return {pageUrl, pageTitle};
}

// Answers a plain HTTP request with the discovery documents: /json/version and /json/list.
void Server::Impl::discover(const std::shared_ptr<Client>& client, const std::string& path) {
    const std::string base = "ws://127.0.0.1:" + std::to_string(port);
    if (path == "/json/version" || path == "/json/version/") {
        const Json version{
            {"Browser", "gtkOverCDP/0.1"},
            {"Protocol-Version", "1.3"},
            {"User-Agent", ""},
            {"webSocketDebuggerUrl", base + "/devtools/browser/" + browserId},
        };
        respond(client->fd, "200 OK", "application/json; charset=UTF-8", version.dump());
    } else if (path == "/json" || path == "/json/" || path == "/json/list" || path == "/json/list/") {
        const auto [url, title] = pageInfo();
        const Json list = Json::array({Json{
            {"description", ""},
            {"devtoolsFrontendUrl", ""},
            {"id", pageId},
            {"title", title},
            {"type", "page"},
            {"url", url},
            {"webSocketDebuggerUrl", base + "/devtools/page/" + pageId},
        }});
        respond(client->fd, "200 OK", "application/json; charset=UTF-8", list.dump());
    } else {
        respond(client->fd, "404 Not Found", "text/plain", "");
    }
}

// Runs an expression in the page. The shim reports the result under the id, and pageMessage calls done with it. On the window's thread.
void Server::Impl::evaluate(const std::string& expression, Done done) {
    const long id = nextEvaluation++;
    evaluations.emplace(id, std::move(done));
    const std::string idText = std::to_string(id);
    host.runScript("if (window.__dwRun) window.__dwRun(" + idText + "," + Json(expression).dump() +
                   "); else window.webkit.messageHandlers.dwResult.postMessage(JSON.stringify({id:" + idText +
                   ",ok:false,error:'The page has no debug shim.'}));");
}

// Hands the page the decision for a paused fetch. Unknown ids are ignored. On the window's thread.
void Server::Impl::answerFetch(long id, const Json& decision) {
    if (pausedFetches.erase(id) == 0) return;
    host.runScript("window.__dwFetchAnswer && window.__dwFetchAnswer(" + std::to_string(id) + "," + decision.dump() + ");");
}

// Turns the page's fetch shim on or off, then runs `then`. On the window's thread.
void Server::Impl::setFetchEnabled(bool enabled, std::function<void()> then) {
    evaluate(std::string("window.__dwFetch && (window.__dwFetch.enabled = ") + (enabled ? "true" : "false") + ")",
             [then](bool, const Json&) { then(); });
}

// Messages from the page's shim. On the window's thread.
void Server::Impl::pageMessage(const std::string& name, const std::string& text) {
    const Json message = Json::parse(text, nullptr, false);
    if (message.is_discarded() || !message.is_object()) return;

    if (name == "dwConsole") {
        const Json params{{"level", message.value("level", std::string("log"))}, {"text", message.value("text", std::string())}};
        for (const auto& client : snapshot()) {
            if (client->upgraded) sendEvent(client, pageId, "Console.message", params);
        }
    } else if (name == "dwResult") {
        const long id = numberOf(message.value("id", Json(0)));
        auto found = evaluations.find(id);
        if (found == evaluations.end()) return;
        Done done = std::move(found->second);
        evaluations.erase(found);
        if (!message.value("ok", false)) {
            done(false, Json{{"message", message.value("error", std::string("The evaluation failed."))}});
            return;
        }
        // The value comes as JSON text, or null when there is none.
        const Json raw = message.value("value", Json(nullptr));
        Json value(nullptr);
        if (raw.is_string()) {
            value = Json::parse(raw.get<std::string>(), nullptr, false);
            if (value.is_discarded()) value = Json(nullptr);
        }
        done(true, Json{{"type", message.value("type", std::string("object"))},
                        {"undef", message.value("undef", false)},
                        {"value", value}});
    } else if (name == "dwFetch") {
        const long id = numberOf(message.value("id", Json(0)));
        if (!anyFetchEnabled()) {
            // Nobody is listening, so the request goes on untouched.
            host.runScript("window.__dwFetchAnswer && window.__dwFetchAnswer(" + std::to_string(id) + ",{\"type\":\"continue\"});");
            return;
        }
        pausedFetches.insert(id);
        const Json request{
            {"url", message.value("url", std::string())},
            {"method", message.value("method", std::string("GET"))},
            {"headers", message.value("headers", Json::object())},
        };
        for (const auto& client : snapshot()) {
            if (!client->fetchEnabled) continue;
            sendEvent(client, pageId, "Fetch.requestPaused",
                      Json{{"requestId", std::to_string(id)}, {"request", request}, {"frameId", pageId}, {"resourceType", "Fetch"}});
        }
    }
}

// The page committed a load. Evaluations still waiting belong to the old page, so they fail.
void Server::Impl::pageNavigated(const std::string& url) {
    auto dropped = std::move(evaluations);
    evaluations.clear();
    for (auto& [id, done] : dropped) done(false, Json{{"message", "The page navigated before the evaluation finished."}});
    pausedFetches.clear();
    for (const auto& client : snapshot()) {
        if (!client->pageEnabled) continue;
        sendEvent(client, pageId, "Page.frameNavigated",
                  Json{{"frame", Json{{"id", pageId}, {"url", url}, {"mimeType", "text/html"}, {"securityOrigin", ""}, {"loaderId", ""}}}});
    }
}

// The page finished loading: the navigations waiting for it are answered, and clients that enabled Page hear about the load.
void Server::Impl::pageFinished(const std::string& url) {
    auto waiting = std::move(pendingNavigations);
    pendingNavigations.clear();
    for (const auto& [client, request] : waiting) {
        sendResult(client, request, Json{{"frameId", pageId}, {"loaderId", ""}});
    }
    for (const auto& client : snapshot()) {
        if (!client->pageEnabled) continue;
        sendEvent(client, pageId, "Page.loadEventFired", Json{{"timestamp", 0}});
    }
    (void)url;
}

// Metrics of the page for Page.getLayoutMetrics.
namespace {
constexpr const char* kLayoutMetrics =
    "(function () { var d = document.documentElement; return {"
    " w: Math.max(d.scrollWidth, innerWidth), h: Math.max(d.scrollHeight, innerHeight),"
    " cw: innerWidth, ch: innerHeight, x: scrollX, y: scrollY }; })()";
}

// Runs one request, on the window's thread. Each request gets exactly one reply, sent from here when the page has answered.
void Server::Impl::dispatch(const std::shared_ptr<Client>& client, const Json& request) {
    const std::string method = request.value("method", std::string());
    const Json params = request.contains("params") && request["params"].is_object() ? request["params"] : Json::object();
    auto self = shared_from_this();
    const std::string sessionPage = pageId;

    // Requests with no effect here, which are acknowledged.
    static const std::set<std::string> acknowledged{
        "Log.enable", "Log.disable", "Runtime.enable", "Runtime.disable", "Runtime.runIfWaitingForDebugger",
        "Page.setLifecycleEventsEnabled", "Target.setAutoAttach", "Target.setDiscoverTargets", "Page.disable",
    };
    if (acknowledged.count(method)) {
        sendResult(client, request, Json::object());
        return;
    }

    if (method == "Target.attachToTarget") {
        client->attached = true;
        sendResult(client, request, Json{{"sessionId", pageId}});
    } else if (method == "Target.getTargets") {
        readPage([client, request, sessionPage](const std::string& url, const std::string& title) {
            sendResult(client, request,
                       Json{{"targetInfos", Json::array({Json{{"targetId", sessionPage}, {"type", "page"}, {"title", title},
                                                               {"url", url}, {"attached", true}, {"browserContextId", "default"}}})}});
        });
    } else if (method == "Browser.getVersion") {
        sendResult(client, request, Json{{"product", "gtkOverCDP/0.1"}, {"protocolVersion", "1.3"}, {"userAgent", ""}});
    } else if (method == "Page.enable") {
        client->pageEnabled = true;
        sendResult(client, request, Json::object());
    } else if (method == "Page.url") {
        sendResult(client, request, Json{{"url", host.url()}});
    } else if (method == "Page.navigate") {
        const std::string url = params.value("url", std::string());
        if (url.empty()) {
            sendError(client, request, "Page.navigate needs a url.");
            return;
        }
        // Like Chrome, the reply comes when the page has loaded, so the next command sees the new document.
        pendingNavigations.emplace_back(client, request);
        host.navigate(url);
    } else if (method == "Page.addScriptToEvaluateOnNewDocument") {
        host.addInitScript(params.value("source", std::string()));
        sendResult(client, request, Json{{"identifier", std::to_string(nextIdentifier++)}});
    } else if (method == "Page.captureScreenshot") {
        // The visible part of the page only: a clip is not applied, and the full page is not captured.
        host.snapshot([client, request](bool ok, const std::string& png) {
            if (!ok) sendError(client, request, "The page couldn't be captured.");
            else sendResult(client, request, Json{{"data", base64Encode(png)}});
        });
    } else if (method == "Emulation.setDeviceMetricsOverride") {
        host.resize(params.value("width", 0), params.value("height", 0));
        sendResult(client, request, Json::object());
    } else if (method == "Emulation.clearDeviceMetricsOverride") {
        sendResult(client, request, Json::object());
    } else if (method == "Page.getLayoutMetrics") {
        evaluate(kLayoutMetrics, [self, client, request](bool ok, const Json& payload) {
            if (!ok) {
                sendError(client, request, payload.value("message", std::string()));
                return;
            }
            const Json v = payload.value("value", Json::object());
            const Json size{{"x", 0}, {"y", 0}, {"width", v.value("w", 0)}, {"height", v.value("h", 0)}};
            const Json viewport{{"clientWidth", v.value("cw", 0)}, {"clientHeight", v.value("ch", 0)},
                                {"pageX", v.value("x", 0)}, {"pageY", v.value("y", 0)}};
            sendResult(client, request, Json{{"contentSize", size}, {"cssContentSize", size},
                                             {"layoutViewport", viewport}, {"cssLayoutViewport", viewport}});
        });
    } else if (method == "Runtime.evaluate") {
        const std::string expression = params.value("expression", std::string());
        evaluate(expression, [self, client, request](bool ok, const Json& payload) {
            if (!ok) {
                const std::string text = payload.value("message", std::string("The evaluation failed."));
                sendResult(client, request,
                           Json{{"result", Json{{"type", "object"}, {"subtype", "error"}, {"description", text}}},
                                {"exceptionDetails", Json{{"text", text}, {"exception", Json{{"type", "object"}, {"description", text}}}}}});
                return;
            }
            Json result;
            if (payload.value("undef", false)) {
                result = Json{{"type", "undefined"}};
            } else {
                result = Json{{"type", payload.value("type", std::string("object"))}, {"value", payload.value("value", Json(nullptr))}};
            }
            sendResult(client, request, Json{{"result", result}});
        });
    } else if (method == "Input.dispatchMouseEvent" || method == "Input.dispatchKeyEvent") {
        const std::string target = method == "Input.dispatchMouseEvent" ? "mouse" : "key";
        evaluate("window.__dwInput." + target + "(" + params.dump() + ")", [self, client, request](bool ok, const Json& payload) {
            if (ok) sendResult(client, request, Json::object());
            else sendError(client, request, payload.value("message", std::string("The input failed.")));
        });
    } else if (method == "Fetch.enable") {
        client->fetchEnabled = true;
        setFetchEnabled(true, [self, client, request] { sendResult(client, request, Json::object()); });
    } else if (method == "Fetch.disable") {
        client->fetchEnabled = false;
        if (!anyFetchEnabled()) {
            // Nothing is listening any more, so the paused requests go on as they were.
            const std::set<long> paused = pausedFetches;
            for (long id : paused) answerFetch(id, Json{{"type", "continue"}});
            setFetchEnabled(false, [self, client, request] { sendResult(client, request, Json::object()); });
        } else {
            sendResult(client, request, Json::object());
        }
    } else if (method == "Fetch.continueRequest" || method == "Fetch.failRequest" || method == "Fetch.fulfillRequest") {
        const std::string requestId = params.value("requestId", std::string());
        if (requestId.empty() || !std::all_of(requestId.begin(), requestId.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
            sendError(client, request, "Fetch needs the requestId of a paused request.");
            return;
        }
        const long id = std::stol(requestId);
        Json decision;
        if (method == "Fetch.failRequest") {
            decision = Json{{"type", "fail"}};
        } else if (method == "Fetch.continueRequest") {
            decision = Json{{"type", "continue"}};
            if (params.contains("url")) decision["url"] = params["url"];
            if (params.contains("method")) decision["method"] = params["method"];
            if (params.contains("headers")) {
                Json headers = Json::object();
                for (const auto& h : params["headers"]) headers[h.value("name", std::string())] = h.value("value", std::string());
                decision["headers"] = headers;
            }
        } else {
            Json headers = Json::object();
            if (params.contains("responseHeaders")) {
                for (const auto& h : params["responseHeaders"]) headers[h.value("name", std::string())] = h.value("value", std::string());
            }
            decision = Json{{"type", "fulfill"},
                            {"status", params.value("responseCode", 200)},
                            {"headers", headers},
                            {"body", params.value("body", std::string())}};
        }
        answerFetch(id, decision);
        sendResult(client, request, Json::object());
    } else {
        sendError(client, request, "'" + method + "' wasn't found");
    }
}

Server::Server(std::uint16_t port, Host host) : impl_(std::make_shared<Impl>()) {
    impl_->host = std::move(host);
    impl_->port = port;
    impl_->browserId = randomId();
    impl_->pageId = randomId();
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 || ::listen(fd, 8) != 0) {
        ::close(fd);
        return;
    }
    impl_->listenFd = fd;
    Impl* impl = impl_.get();
    impl_->acceptor = std::thread([impl, fd] { impl->acceptLoop(fd); });
}

Server::~Server() {
    if (!impl_) return;
    if (impl_->listenFd >= 0) ::shutdown(impl_->listenFd, SHUT_RDWR);
    if (impl_->acceptor.joinable()) impl_->acceptor.join();
    if (impl_->listenFd >= 0) ::close(impl_->listenFd);
    std::vector<std::thread> readers;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
        for (const auto& client : impl_->clients) ::shutdown(client->fd, SHUT_RDWR);
        readers.swap(impl_->readers);
    }
    for (auto& reader : readers) {
        if (reader.joinable()) reader.join();
    }
    std::lock_guard lock(impl_->mutex);
    impl_->clients.clear();
}

bool Server::listening() const { return impl_ && impl_->listenFd >= 0; }

void Server::pageMessage(const std::string& name, const std::string& text) {
    if (impl_) impl_->pageMessage(name, text);
}

void Server::pageNavigated(const std::string& url) {
    if (impl_) impl_->pageNavigated(url);
}

void Server::pageFinished(const std::string& url) {
    if (impl_) impl_->pageFinished(url);
}

const char* pageShim() { return kPageShim; }

}  // namespace debug

#endif  // _DEBUG
