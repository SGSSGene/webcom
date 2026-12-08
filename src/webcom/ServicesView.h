// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Services.h"
#include "View.h"

#include <fon/json.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace webcom {

struct ServicesView : View {
    struct Subscription {
        ControllerBase*       controller;
        std::unique_ptr<View> view;
    };

    Services& services;
    // guarded by services.subscriptionMutex
    std::unordered_map<size_t, Subscription> views;

    ServicesView(Services& _services)
        : services{_services}
    {
        auto g = std::lock_guard{services.subscriptionMutex};
        services.servicesViews.insert(this);
    }

    ~ServicesView() {
        auto g = std::lock_guard{services.subscriptionMutex};
        services.servicesViews.erase(this);
        views.clear();
    }

    static constexpr void reflect(auto& visitor) {
        // function that can be called by the client (webbrowser)
        visitor("subscribe",     &ServicesView::subscribe);
        visitor("unsubscribe",   &ServicesView::unsubscribe);
        visitor("msgFromClient", &ServicesView::message);
        visitor("ping",          &ServicesView::ping);
    }

    void subscribe(size_t _id, std::string _serviceName) {
        auto g = std::lock_guard{services.subscriptionMutex};
        if (views.contains(_id)) {
            throw std::runtime_error{"subscription id " + std::to_string(_id) + " is already in use"};
        }
        auto& controller = services.findController(_serviceName);
        auto view = controller.makeView([this, _id](Json::Value _node) {
            callBack("msgToClient", _id, _node);
        });
        views.emplace(_id, Subscription{&controller, std::move(view)});
    }

    void unsubscribe(size_t _id) {
        auto g = std::lock_guard{services.subscriptionMutex};
        views.erase(_id);
    }

    void message(size_t id, Json::Value data) {
        auto g = std::lock_guard{services.subscriptionMutex};
        auto& ptr = views.at(id).view;
        ptr->dispatchSignalFromClient(data);
    }

    void ping() {
        callBack("pong");
    }
};

inline void Services::removeController(std::string_view _key) {
    ControllerBase* controller{};
    {
        auto [guard, list] = *controllerList;
        auto iter = list->find(std::string{_key});
        if (iter == list->end()) {
            return;
        }
        controller = iter->second;
        list->erase(iter);
    }
    // no new subscriptions can be created now, close the existing ones
    auto g = std::lock_guard{subscriptionMutex};
    // destroyed after the loop, a closed view may itself be a ServicesView (changing servicesViews)
    auto closed = std::vector<std::unique_ptr<webcom::View>>{};
    for (auto* servicesView : servicesViews) {
        std::erase_if(servicesView->views, [&](auto& _entry) {
            if (_entry.second.controller != controller) {
                return false;
            }
            closed.push_back(std::move(_entry.second.view));
            return true;
        });
    }
    closed.clear();
}

}
