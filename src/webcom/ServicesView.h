// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Services.h"
#include "View.h"

#include <algorithm>
#include <fon/json.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace webcom {

struct ServicesView : View {
    // counts a subscription towards the connection's limit for as long as it exists
    struct Slot {
        std::shared_ptr<size_t> count;
        explicit Slot(std::shared_ptr<size_t> _count) : count{std::move(_count)} { ++*count; }
        Slot(Slot&&) = default;
        auto operator=(Slot&&) -> Slot& = delete;
        ~Slot() { if (count) --*count; }
    };
    struct Subscription {
        ControllerBase*       controller;
        std::unique_ptr<View> view;
        Slot                  slot;
    };

    Services& services;
    // guarded by services.subscriptionMutex
    std::unordered_map<size_t, Subscription> views;
    // subscriptions of the whole connection, shared with nested "services" subscriptions
    // (guarded by services.subscriptionMutex)
    std::shared_ptr<size_t> subscriptionCount = std::make_shared<size_t>(0);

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

    // the reason sent to the client, only messages of ClientError are passed on
    static auto clientReason(std::exception const& _e) -> std::string {
        return dynamic_cast<ClientError const*>(&_e) ? _e.what() : "internal error";
    }

    // Reports a failure to the client, unless a nested ServicesView already reported it
    void reportFailure(char const* _action, size_t _id, std::exception const& _e) {
        if (services.reportedFailure != &_e) {
            services.reportedFailure = &_e;
            callBack(_action, _id, clientReason(_e));
        }
    }

    // Failures are reported to the client with subscribeFailed(id, reason) and rethrown (to be logged).
    void subscribe(size_t _id, std::string _serviceName) {
        auto g = std::lock_guard{services.subscriptionMutex};
        services.reportedFailure = nullptr;
        if (views.contains(_id)) {
            // not reported, it would close the existing subscription on the client
            throw ClientError{"subscription id " + std::to_string(_id) + " is already in use"};
        }
        try {
            if (*subscriptionCount >= services.maxSubscriptions) {
                throw ClientError{"too many subscriptions"};
            }
            auto& controller = services.findController(_serviceName);
            auto view = controller.makeView([this, _id](Json::Value _node) {
                callBack("msgToClient", _id, _node);
            });
            if (&controller == &services.controller) {
                // a nested "services" subscription, it counts towards the same limit
                static_cast<ServicesView&>(*view).subscriptionCount = subscriptionCount;
            }
            views.emplace(_id, Subscription{&controller, std::move(view), Slot{subscriptionCount}});
        } catch (std::exception const& e) {
            reportFailure("subscribeFailed", _id, e);
            throw;
        }
    }

    void unsubscribe(size_t _id) {
        auto g = std::lock_guard{services.subscriptionMutex};
        views.erase(_id);
    }

    // Failures are reported to the client with callFailed(id, reason) and rethrown (to be logged).
    // A failure inside a nested "services" subscription is only reported by the nested one.
    void message(size_t id, Json::Value data) {
        auto g = std::lock_guard{services.subscriptionMutex};
        services.reportedFailure = nullptr;
        try {
            auto iter = views.find(id);
            if (iter == views.end()) {
                throw ClientError{"unknown subscription " + std::to_string(id)};
            }
            auto& ptr = iter->second.view;
            // the view must not be closed while it executes (see Services::removeController)
            services.dispatching.push_back(ptr.get());
            struct Pop {
                std::vector<webcom::View const*>& stack;
                ~Pop() { stack.pop_back(); }
            } pop{services.dispatching};
            ptr->dispatchSignalFromClient(data);
        } catch (std::exception const& e) {
            reportFailure("callFailed", id, e);
            throw;
        }
    }

    void ping() {
        callBack("pong");
    }
};

inline void Services::removeController(std::string_view _key) {
    // same lock order as ServicesView::subscribe: subscriptionMutex, then controllerList
    auto g = std::lock_guard{subscriptionMutex};
    ControllerBase* controller{};
    {
        auto [guard, list] = *controllerList;
        auto iter = list->find(_key);
        if (iter == list->end()) {
            return;
        }
        controller = iter->second;
        // only this thread can be dispatching (others wait for subscriptionMutex);
        // closing a view that is executing a client call would destroy it under its own feet
        for (auto* servicesView : servicesViews) {
            for (auto const& [id, subscription] : servicesView->views) {
                if (subscription.controller == controller and std::ranges::contains(dispatching, subscription.view.get())) {
                    throw std::logic_error{fmt::format("controller \"{}\" can not be removed from within one of its views", _key)};
                }
            }
        }
        list->erase(iter);
        --controller->registrations;
    }
    // destroyed after the loop, a closed view may itself be a ServicesView (changing servicesViews)
    auto closed = std::vector<std::unique_ptr<webcom::View>>{};
    for (auto* servicesView : servicesViews) {
        std::erase_if(servicesView->views, [&](auto& _entry) {
            if (_entry.second.controller != controller) {
                return false;
            }
            closed.push_back(std::move(_entry.second.view));
            servicesView->callBack("unsubscribed", _entry.first); // the client closes its adapter
            return true;
        });
    }
    closed.clear();
}

}
