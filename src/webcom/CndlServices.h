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
#include <memory>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <variant>

namespace webcom {
namespace details {


struct WebSocketHandler : cndl::WebsocketHandler {
    using UserData = std::unique_ptr<View>;

    using Websocket = cndl::Websocket;
    using Request   = cndl::Request;
    std::unordered_map<Websocket*, UserData> cndlUserData;
    Services& services;
    std::mutex mutex;

    WebSocketHandler(Services& _services)
        : services {_services}
    {}

    void onOpen([[maybe_unused]] Request const& request, Websocket& ws) {
        auto g = std::lock_guard{mutex};
        auto view = services.subscribe("services", [&ws](Json::Value node) {
            auto msg = Json::FastWriter{}.write(node);
            ws.send(msg);
        });
        cndlUserData.try_emplace(&ws, std::move(view));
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
                if (not Json::Reader{}.parse(std::string{message}, node) or not node.isObject()) {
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
