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
#include <memory>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace webcom {
namespace details {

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


struct WebSocketHandler : cndl::WebsocketHandler {
    using UserData = std::unique_ptr<View>;

    using Websocket = cndl::Websocket;
    using Request   = cndl::Request;
    std::unordered_map<Websocket*, UserData> cndlUserData;
    Services& services;
    std::mutex mutex;

    // origins (e.g. "https://example.com") that may connect besides same-origin pages
    std::vector<std::string> allowedOrigins;

    // websocket pings detect dead connections: a connection that does not answer a ping
    // within pingTimeout is closed (browsers answer automatically); an interval of 0 disables it.
    // The timeout has to be shorter than the interval, cndl restarts it with every ping
    // (it is capped to half the interval).
    std::chrono::milliseconds pingInterval{10'000};
    std::chrono::milliseconds pingTimeout{5'000};

    WebSocketHandler(Services& _services)
        : services {_services}
    {}

    // Rejects websocket upgrades from foreign web pages (cross-site websocket hijacking).
    // Browsers always send 'Origin'; a request without it comes from a non-browser client.
    bool canOpen(Request const& request) {
        auto const& fields = request.header.fields;
        auto origin = fields.find("origin");
        if (origin == fields.end()) {
            return true;
        }
        if (std::ranges::find(allowedOrigins, origin->second) != allowedOrigins.end()) {
            return true;
        }
        auto host = fields.find("host");
        if (host == fields.end()) {
            return false;
        }
        auto originHost = std::string_view{origin->second};
        for (auto scheme : {"http://", "https://"}) {
            if (originHost.starts_with(scheme)) {
                originHost.remove_prefix(std::string_view{scheme}.size());
                auto lower = [](unsigned char c) { return std::tolower(c); };
                return std::ranges::equal(originHost, host->second, {}, lower, lower);
            }
        }
        return false;
    }

    void onOpen([[maybe_unused]] Request const& request, Websocket& ws) {
        {
            auto g = std::lock_guard{mutex};
            auto view = services.subscribe("services", [&ws](Json::Value node) {
                auto msg = toJsonString(node);
                ws.send(msg);
            });
            cndlUserData.try_emplace(&ws, std::move(view));
        }
        // not under 'mutex': cndl's ping timeout holds its own lock while calling onClose (which takes 'mutex')
        if (pingInterval.count() > 0) {
            ws.setAutoPing(pingInterval, std::min(pingTimeout, pingInterval / 2));
        }
        fmt::print("new connection\n");
    }

    void onMessage([[maybe_unused]] Websocket& ws, [[maybe_unused]] AnyMessage msg) override {
        auto g = std::lock_guard{mutex};
        auto iter = cndlUserData.find(&ws);
        if (iter == cndlUserData.end()) {
            // no view for this socket (onOpen failed or connection already closed)
            return;
        }
        auto& userData = iter->second;
        if (std::holds_alternative<std::string_view>(msg)) {
            auto const& message = std::get<std::string_view>(msg);
            try {
                Json::Value node;
                if (not parseJson(message, node) or not node.isObject()) {
                    throw std::runtime_error("invalid message");
                }
                userData->dispatchSignalFromClient(node);
            } catch (std::exception const& e) {
                // a faulty client message must not take down the server, drop it
                fmt::print("exception when reading: \"{}\": {}\n", message, e.what());
            } catch (...) {
                fmt::print("exception when reading: \"{}\"\n", message);
            }
        }
    }


    void onClose(Websocket& ws) override {
        auto g = std::lock_guard{mutex};
        fmt::print("close connection\n");
        cndlUserData.erase(&ws);
    }

};


struct CndlServices : Services {
    cndl::Dispatcher& dispatcher;
    WebSocketHandler handler{*this};
    cndl::WSRoute<WebSocketHandler> wsroute;

    // _cndlServer must outlive this object
    CndlServices(cndl::Server& _cndlServer, std::string const& _resource)
        : dispatcher{_cndlServer.getDispatcher()}
        , wsroute   {std::regex{_resource}, handler}
    {
        dispatcher.addRoute(wsroute);
    }

    ~CndlServices() {
        // cndl::WSRoute does not deregister itself
        dispatcher.removeRoute(wsroute);
    }
};

}
using CndlServices = details::CndlServices;
}
