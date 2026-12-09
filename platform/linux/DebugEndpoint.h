#pragma once

#ifdef _DEBUG
// gtkOverCDP for a GTK window's page: a localhost server that speaks the Chrome DevTools Protocol subset that pwnative's connectOverCDP
// uses. It serves the /json discovery documents and one WebSocket per target. It refuses any request that comes from a web page (one
// with an Origin header), and binds to 127.0.0.1 only. Only Debug builds contain it; see the anythingOverCDP repository for the protocol.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace debug {

// What the server needs from its window. runOnThread queues work on the window's thread. Every other function is called only on that
// thread, and must tolerate being called after the window has gone (the page is then absent).
struct Host {
    std::function<void(std::function<void()>)> runOnThread;
    // Runs a script in the page without waiting for a result. The server's own scripts report back through page messages.
    std::function<void(const std::string& script)> runScript;
    // The page's address.
    std::function<std::string()> url;
    // Loads a page.
    std::function<void(const std::string& url)> navigate;
    // Adds a script that runs at the start of every load of the page.
    std::function<void(const std::string& source)> addInitScript;
    // The visible page as a PNG. The callback gets whether it worked, and the PNG bytes.
    std::function<void(std::function<void(bool ok, const std::string& png)>)> snapshot;
    // Sets the size of the window the page is in.
    std::function<void(int width, int height)> resize;
};

class Server {
public:
    // Starts listening on 127.0.0.1:port. Check listening() afterwards: the port may be in use.
    Server(std::uint16_t port, Host host);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    bool listening() const;

    // A message the page's shim posted: the handler name and the text it sent. Call from the window's thread.
    void pageMessage(const std::string& name, const std::string& text);
    // The page committed a load of this address. Call from the window's thread.
    void pageNavigated(const std::string& url);
    // The page finished loading this address. Call from the window's thread.
    void pageFinished(const std::string& url);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

// The script that runs first in every load of the page: console capture, the evaluation bridge, the fetch shim and the input helpers.
const char* pageShim();

}  // namespace debug

#endif  // _DEBUG
