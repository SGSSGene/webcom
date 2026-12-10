// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Controller.h"
#include "View.h"

#include <channel/value_mutex.h>
#include <condition_variable>
#include <fmt/format.h>
#include <mutex>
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

    // guards servicesViews and the subscriptions of every ServicesView; it is not held while a view executes a
    // client call, calls onto different views run concurrently (each view handles one call at a time)
    // (recursive: a subscription to "services" creates a ServicesView while holding it)
    std::recursive_mutex subscriptionMutex;
    // notified (under subscriptionMutex) when a subscribed view finished a client call or a view was constructed
    std::condition_variable_any callFinished;
    // views being constructed per controller (guarded by subscriptionMutex): a view is constructed without holding
    // subscriptionMutex (its constructor may lock the model, which a view method may hold while calling
    // removeController or subscribe), removeController waits for them instead
    std::unordered_map<ControllerBase*, size_t> constructing;

    // Waiting (in removeController) would deadlock on a thread that constructs a view of the controller (it waits for
    // itself), or that destroys views (it holds subscriptionMutex, the wait would only release one level of it).
    // Such calls (from a view's constructor or destructor) throw std::logic_error instead.
    static inline thread_local std::vector<ControllerBase*> constructingHere; // views constructed on this thread
    static inline thread_local size_t destroyingViews{};                     // views destroyed on this thread

    // marks the views destroyed in its scope (under subscriptionMutex)
    struct DestroyingViews {
        DestroyingViews() { ++destroyingViews; }
        DestroyingViews(DestroyingViews const&) = delete;
        ~DestroyingViews() { --destroyingViews; }
    };

    // counts a view of _controller as being constructed for as long as it exists; created under subscriptionMutex
    struct Construction {
        Services&       services;
        ControllerBase* controller;
        Construction(Services& _services, ControllerBase* _controller)
            : services{_services}
            , controller{_controller}
        {
            ++services.constructing[controller];
            constructingHere.push_back(controller);
        }
        Construction(Construction const&) = delete;
        ~Construction() {
            constructingHere.pop_back();
            auto g = std::lock_guard{services.subscriptionMutex};
            if (--services.constructing[controller] == 0) {
                services.constructing.erase(controller);
            }
            services.callFinished.notify_all();
        }
    };
    std::unordered_set<ServicesView*> servicesViews;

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

    // Removes the controller and closes all subscriptions onto it, afterwards the controller may be destroyed.
    // Waits for client calls that are running on its views (on other threads).
    // Throws std::logic_error (and changes nothing) if called from a method or the constructor of one of the
    // controller's views, or from the destructor of any view.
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
    // A concurrent removeController waits until the view is constructed (it is not constructed under
    // subscriptionMutex). The view is not tracked by removeController, it must be destroyed before its controller is
    // removed.
    auto subscribe(std::string_view _serviceName, SendCB _send) -> std::unique_ptr<webcom::View> {
        auto construction = [&] {
            auto g = std::lock_guard{subscriptionMutex};
            return std::make_unique<Construction>(*this, &findController(_serviceName));
        }();
        return construction->controller->makeView(std::move(_send));
    }
};

}

#include "ServicesView.h"
