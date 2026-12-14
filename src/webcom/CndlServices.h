// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Services.h"
#include "ServicesView.h"

#include <cndl/Server.h>
#include <cndl/Websocket.h>
#include <cndl/WSRoute.h>
#include <fmt/format.h>
#include <json/reader.h>
#include <json/writer.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace webcom {
namespace detail {

// compact single line json
inline auto toJsonString(Json::Value const& _node) -> std::string {
    auto builder = Json::StreamWriterBuilder{};
    builder["indentation"] = "";
    return Json::writeString(builder, _node);
}

inline bool parseJson(std::string_view _text, Json::Value& _node) {
    auto reader = std::unique_ptr<Json::CharReader>{Json::CharReaderBuilder{}.newCharReader()};
    return reader->parse(_text.data(), _text.data() + _text.size(), &_node, nullptr);
}

// Makes client controlled text safe to log: non printable characters (newlines, terminal escape
// sequences, ...), quotes and backslashes are escaped, long texts are truncated.
inline auto escapeForLog(std::string_view _text, size_t _maxLength = 200) -> std::string {
    auto r = std::string{};
    for (unsigned char c : _text.substr(0, _maxLength)) {
        if (c >= 0x20 and c < 0x7f and c != '"' and c != '\\') {
            r += static_cast<char>(c);
        } else {
            r += fmt::format("\\x{:02x}", c);
        }
    }
    if (_text.size() > _maxLength) {
        r += fmt::format("... ({} bytes)", _text.size());
    }
    return r;
}

// An origin ("http://host[:port]") in a comparable form: lower case, without the scheme's default port
inline auto normalizeOrigin(std::string_view _origin) -> std::string {
    auto r = std::string{_origin};
    std::ranges::transform(r, r.begin(), [](unsigned char c) { return std::tolower(c); });
    for (auto [scheme, port] : {std::pair{"http://", ":80"}, std::pair{"https://", ":443"}}) {
        if (r.starts_with(scheme) and r.ends_with(port)) {
            r.resize(r.size() - std::string_view{port}.size());
        }
    }
    return r;
}

struct WebSocketHandler : cndl::WebsocketHandler, std::enable_shared_from_this<WebSocketHandler> {
    // the view of a websocket, it handles one message at a time
    struct Connection {
        std::mutex            mutex; // held while the view executes a message
        std::unique_ptr<View> view;
    };
    using UserData = std::shared_ptr<Connection>;

    using Websocket = cndl::Websocket;
    using Request   = cndl::Request;
    std::unordered_map<Websocket*, UserData> cndlUserData;
    Services* services; // nullptr once the owning CndlServices is destroyed (see detach)
    // guards cndlUserData and services, not held while a message is dispatched (connections run concurrently);
    // recursive: detach closes the websockets while holding it, which calls onClose
    std::recursive_mutex mutex;

    // Settings (allowedOrigins, allowedHosts, pingInterval, pingTimeout, log):
    // they are read without synchronisation on the thread running the epoll loop, set them before that
    // thread starts (or from that thread); changing them while connections are handled is a data race.

    // origins (e.g. "https://example.com") that may connect besides same-origin pages
    std::vector<std::string> allowedOrigins;

    // If not empty, only requests whose 'Host' is listed are accepted, e.g. {"localhost", "127.0.0.1:8080"}
    // (an entry without port matches any port). Protects against DNS rebinding: a foreign page whose
    // domain resolves to this server has a matching 'Origin' and 'Host', but not a listed one.
    std::vector<std::string> allowedHosts;

    // websocket pings detect dead connections: a connection that does not answer a ping
    // within pingTimeout is closed (browsers answer automatically); an interval of 0 disables it.
    // The timeout is extended as long as the peer keeps taking output (the pong waits behind it, e.g. a large
    // message), it is not a hard limit.
    // The timeout has to be shorter than the interval, cndl restarts it with every ping
    // (it is capped to half the interval).
    std::chrono::milliseconds pingInterval{10'000};
    std::chrono::milliseconds pingTimeout{5'000};

    // receives connection events and dropped client messages (client controlled text is escaped), possibly from
    // several threads at once; set to an empty function to disable logging
    std::function<void(std::string_view)> log = [](std::string_view _msg) {
        fmt::print(stderr, "webcom: {}\n", _msg);
    };

    void logLine(std::string_view _msg) const {
        if (log) {
            log(_msg);
        }
    }

    WebSocketHandler(Services& _services)
        : services {&_services}
    {}

    // destroys the view of a connection, after a running message is done
    static void closeConnection(UserData const& _connection) {
        auto g = std::lock_guard{_connection->mutex};
        _connection->view.reset();
    }

    // Called when the owning CndlServices is destroyed: closes all websockets and destroys their views.
    // The websockets own this handler (see onOpen), it stays alive until the last one is gone.
    void detach() {
        auto connections = decltype(cndlUserData){};
        {
            auto g = std::lock_guard{mutex};
            services = nullptr;
            // also the views whose onClose is still pending on another thread (it finds nothing anymore)
            connections = std::exchange(cndlUserData, {});
            for (auto const& [ws, connection] : connections) {
                // still alive: its onClose (which needs 'mutex') has not returned yet
                ws->close(Websocket::CloseCode::going_away, "server shutting down");
            }
        }
        // not under 'mutex', waits for running messages
        for (auto const& [ws, connection] : connections) {
            closeConnection(connection);
        }
    }

    // Rejects websocket upgrades from foreign web pages (cross-site websocket hijacking).
    // Browsers always send 'Origin'; a request without it comes from a non-browser client.
    bool canOpen(Request const& request) {
        auto const& fields = request.header.fields;
        auto lower = [](unsigned char c) { return std::tolower(c); };
        auto equalNoCase = [&](std::string_view a, std::string_view b) {
            return std::ranges::equal(a, b, {}, lower, lower);
        };
        if (not allowedHosts.empty()) {
            auto host = fields.find("host");
            if (host == fields.end()) {
                return false;
            }
            auto name = std::string_view{host->second};
            // without ":port" (an ipv6 address is enclosed in [], e.g. "[::1]:8080")
            if (auto colon = name.rfind(':'); colon != name.npos and name.find(']', colon) == name.npos
                and (name.starts_with('[') or name.find(':') == colon)) {
                name = name.substr(0, colon);
            }
            auto listed = std::ranges::any_of(allowedHosts, [&](std::string_view entry) {
                return equalNoCase(entry, host->second) or equalNoCase(entry, name);
            });
            if (not listed) {
                return false;
            }
        }
        auto origin = fields.find("origin");
        if (origin == fields.end()) {
            return true;
        }
        auto normalized = normalizeOrigin(origin->second);
        if (std::ranges::any_of(allowedOrigins, [&](auto const& entry) { return normalizeOrigin(entry) == normalized; })) {
            return true;
        }
        auto host = fields.find("host");
        if (host == fields.end()) {
            return false;
        }
        for (std::string scheme : {"http://", "https://"}) {
            if (normalized.starts_with(scheme)) {
                return normalized == normalizeOrigin(scheme + host->second);
            }
        }
        return false;
    }

    void onOpen([[maybe_unused]] Request const& request, Websocket& ws) {
        // the websocket keeps this handler alive, also after the CndlServices is gone
        ws.setHandler(std::shared_ptr<cndl::WebsocketHandler>{shared_from_this()});
        {
            auto g = std::unique_lock{mutex};
            if (not services) {
                // the upgrade raced with the destruction of the CndlServices
                g.unlock();
                ws.close(Websocket::CloseCode::going_away, "server shutting down");
                return;
            }
            try {
                auto view = services->subscribe("services", [&ws](Json::Value node) {
                    auto msg = toJsonString(node);
                    ws.send(msg);
                });
                auto connection = std::make_shared<Connection>();
                connection->view = std::move(view);
                cndlUserData.try_emplace(&ws, std::move(connection));
            } catch (std::exception const& e) {
                // e.g. "services" was removed; cndl would answer with http after the upgrade, close properly instead
                logLine(fmt::format("could not open connection: {}", escapeForLog(e.what())));
                g.unlock(); // close calls onClose, which takes 'mutex'
                ws.close(Websocket::CloseCode::unexpected_error, "internal server error");
                return;
            }
        }
        // not under 'mutex': cndl's ping timeout holds its own lock while calling onClose (which takes 'mutex')
        if (pingInterval.count() > 0) {
            ws.setAutoPing(pingInterval, std::min(pingTimeout, pingInterval / 2));
        }
        logLine("new connection");
    }

    // Only this connection is locked, messages of different connections are handled concurrently.
    void onMessage([[maybe_unused]] Websocket& ws, [[maybe_unused]] AnyMessage msg) override {
        auto connection = UserData{};
        {
            auto g = std::lock_guard{mutex};
            auto iter = cndlUserData.find(&ws);
            if (iter == cndlUserData.end()) {
                // no view for this socket (onOpen failed or connection already closed)
                return;
            }
            connection = iter->second;
        }
        auto g = std::lock_guard{connection->mutex};
        auto& userData = connection->view;
        if (not userData) {
            return; // closed meanwhile
        }
        if (not std::holds_alternative<std::string_view>(msg)) {
            // the protocol is JSON text only
            logLine("dropped binary message");
            userData->callBack("error", std::string{"invalid message"});
        } else {
            auto const& message = std::get<std::string_view>(msg);
            ServicesView::reportedFailure = nullptr;
            try {
                Json::Value node;
                if (not parseJson(message, node) or not node.isObject()) {
                    throw ClientError("invalid message");
                }
                userData->dispatchSignalFromClient(node);
            } catch (std::exception const& e) {
                // a faulty client message must not take down the server, drop it
                logLine(fmt::format("dropped message \"{}\": {}", escapeForLog(message), escapeForLog(e.what())));
                // the client is told, unless a subscription already reported it (subscribeFailed/callFailed)
                if (ServicesView::reportedFailure != &e) {
                    userData->callBack("error", ServicesView::clientReason(e));
                }
            } catch (...) {
                logLine(fmt::format("dropped message \"{}\"", escapeForLog(message)));
                userData->callBack("error", std::string{"internal error"});
            }
        }
    }


    void onClose(Websocket& ws) override {
        auto connection = UserData{};
        {
            auto g = std::lock_guard{mutex};
            if (auto node = cndlUserData.extract(&ws)) {
                connection = std::move(node.mapped());
            }
        }
        logLine("close connection");
        if (connection) {
            closeConnection(connection); // not under 'mutex', waits for a running message
        }
    }

};


struct CndlServices : Services {
    cndl::Dispatcher& dispatcher;
    // shared with the open websockets, which may still call it after this object is gone
    std::shared_ptr<WebSocketHandler> handlerOwner = std::make_shared<WebSocketHandler>(*this);
    WebSocketHandler& handler{*handlerOwner};
    cndl::WSRoute<WebSocketHandler> wsroute;

    // _cndlServer must outlive this object.
    // _resource is a regular expression (like every cndl route) that has to match the whole path:
    // "/api.v1/ws" also matches "/apixv1/ws", escape special characters ("/api\\.v1/ws").
    CndlServices(cndl::Server& _cndlServer, std::string const& _resource)
        : dispatcher{_cndlServer.getDispatcher()}
        , wsroute   {std::regex{_resource}, handler}
    {
        dispatcher.addRoute(wsroute);
    }

    ~CndlServices() {
        // cndl::WSRoute does not deregister itself
        dispatcher.removeRoute(wsroute);
        handler.detach();
    }
};

}
using CndlServices = detail::CndlServices;
}
