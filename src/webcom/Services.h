// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Controller.h"
#include "View.h"

#include <channel/value_mutex.h>
#include <fmt/format.h>
#include <mutex>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace webcom {

struct ServicesView;

class Services {
public:
    using View   = ServicesView;
    using SendCB = std::function<void(Json::Value)>;

private:
    friend ServicesView;

    // guards servicesViews and the subscriptions of every ServicesView
    // (recursive: a subscription to "services" creates a ServicesView while holding it)
    std::recursive_mutex subscriptionMutex;
    std::unordered_set<ServicesView*> servicesViews;
    // subscribed views currently executing a client call (nested subscriptions stack up)
    std::vector<webcom::View const*> dispatching;
    // the failure the innermost (nested) ServicesView already reported to the client, the outer ones
    // only rethrow it; reset by every subscribe/message (see ServicesView::reportFailure)
    std::exception const* reportedFailure{};

    Controller<Services&> controller{*this};

    // list of control objects and a function to create a new view onto them
    // transparent hash, allows lookups by std::string_view without creating a std::string
    struct StringHash {
        using is_transparent = void;
        auto operator()(std::string_view _key) const -> size_t {
            return std::hash<std::string_view>{}(_key);
        }
    };
    channel::value_mutex<std::unordered_map<std::string, ControllerBase*, StringHash, std::equal_to<>>> controllerList;

public:
    // maximum number of subscriptions of one connection (nested "services" subscriptions included);
    // read without synchronisation, set it before clients are served (see WebSocketHandler's settings)
    size_t maxSubscriptions{1000};

    // Removes the controller and closes all subscriptions onto it,
    // afterwards the controller may be destroyed.
    // Throws std::logic_error (and changes nothing) if called from a method of one of the controller's views.
    void removeController(std::string_view _key);

    // register a controller with a external lifetime
    template <typename T, typename TView>
    void registerController(std::string_view _key, webcom::Controller<T, TView>& controller) {
        auto [guard, list] = *controllerList;
        if (not list->try_emplace(std::string{_key}, &controller).second) {
            throw std::logic_error{fmt::format("controller \"{}\" registered twice", _key)};
        }
        ++controller.registrations;
    }

    Services() {
        registerController("services", controller);
    }

    // the controllers are not referenced anymore
    ~Services() {
        auto [guard, list] = *controllerList;
        for (auto const& [key, controller] : *list) {
            --controller->registrations;
        }
    }

    auto findController(std::string_view _serviceName) -> ControllerBase& {
        auto [guard, list] = *controllerList;

        auto iter = list->find(_serviceName);
        if (iter == list->end()) {
            throw ClientError{fmt::format("unknown service \"{}\"", _serviceName)};
        }
        return *iter->second;
    }

    // Creates a view onto a registered controller.
    // Holds subscriptionMutex, so a concurrent removeController can not destroy the controller meanwhile.
    // The view is not tracked by removeController, it must be destroyed before its controller is removed.
    auto subscribe(std::string_view _serviceName, SendCB _send) -> std::unique_ptr<webcom::View> {
        auto g = std::lock_guard{subscriptionMutex};
        return findController(_serviceName).makeView(std::move(_send));
    }
};

}

#include "ServicesView.h"
