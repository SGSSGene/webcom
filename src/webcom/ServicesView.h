// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Services.h"
#include "View.h"

#include <algorithm>
#include <exception>
#include <fon/json.h>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
        std::mutex            callMutex{}; // held while the view executes a client call, one at a time
        size_t                calls{};     // running and waiting calls (guarded by services.subscriptionMutex)
        bool                  closing{};   // being removed, accepts no new calls (guarded by subscriptionMutex)
    };

    // views executing a client call on this thread (nested subscriptions stack up)
    static inline thread_local std::vector<View const*> dispatching;
    // the failure the innermost (nested) ServicesView already reported to the client on this thread, the outer ones
    // only rethrow it; reset by every subscribe/message (see reportFailure)
    static inline thread_local std::exception const* reportedFailure{};

    Services& services;
    // guarded by services.subscriptionMutex
    std::unordered_map<size_t, Subscription> views;
    // ids of subscriptions whose view is being constructed (guarded by services.subscriptionMutex)
    std::unordered_set<size_t> reservedIds;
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
        auto destroying = Services::DestroyingViews{};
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
        if (reportedFailure != &_e) {
            reportedFailure = &_e;
            callBack(_action, _id, clientReason(_e));
        }
    }

    // Failures are reported to the client with subscribeFailed(id, reason) and rethrown (to be logged).
    // The view is constructed without holding subscriptionMutex (see Services::constructing); its id and its slot
    // (towards maxSubscriptions) are reserved before, so nothing but the removal of the controller can reject it
    // afterwards (when it already sent its first calls to the client).
    void subscribe(size_t _id, std::string _serviceName) {
        reportedFailure = nullptr;
        // releases the reserved id and slot (under subscriptionMutex), on success the slot moved into the subscription
        struct Reservation {
            ServicesView&       servicesView;
            size_t              id;
            std::optional<Slot> slot{};
            ~Reservation() {
                auto g = std::lock_guard{servicesView.services.subscriptionMutex};
                servicesView.reservedIds.erase(id);
                slot.reset();
                servicesView.services.callFinished.notify_all(); // see unsubscribe
            }
        };
        auto construction = std::unique_ptr<Services::Construction>{};
        auto reservation  = std::optional<Reservation>{};
        {
            auto g = std::lock_guard{services.subscriptionMutex};
            if (views.contains(_id) or reservedIds.contains(_id)) {
                // not reported with subscribeFailed, it would close the existing subscription on the client
                throw ClientError{"subscription id " + std::to_string(_id) + " is already in use"};
            }
            try {
                if (*subscriptionCount >= services.maxSubscriptions) {
                    throw ClientError{"too many subscriptions"};
                }
                construction = std::make_unique<Services::Construction>(services, &services.findController(_serviceName));
            } catch (std::exception const& e) {
                reportFailure("subscribeFailed", _id, e);
                throw;
            }
            reservedIds.insert(_id);
            reservation.emplace(*this, _id, Slot{subscriptionCount});
        }
        auto controller = construction->controller;
        try {
            auto view = controller->makeView([this, _id](Json::Value _node) {
                callBack("msgToClient", _id, _node);
            });
            if (controller == &services.controller) {
                // a nested "services" subscription, it counts towards the same limit
                static_cast<ServicesView&>(*view).subscriptionCount = subscriptionCount;
            }
            auto g = std::lock_guard{services.subscriptionMutex};
            if (&services.findController(_serviceName) != controller) {
                throw ClientError{fmt::format("unknown service \"{}\"", _serviceName)}; // removed meanwhile
            }
            views.try_emplace(_id, controller, std::move(view), std::move(*reservation->slot));
            // on failure the view is destroyed before the reservation and 'construction' (not under subscriptionMutex)
        } catch (std::exception const& e) {
            reportFailure("subscribeFailed", _id, e);
            throw;
        }
    }

    void unsubscribe(size_t _id) {
        auto g = std::unique_lock{services.subscriptionMutex};
        // a running call or the construction of the view (on another thread) finishes first
        services.callFinished.wait(g, [&] {
            auto iter = views.find(_id);
            return not reservedIds.contains(_id) and (iter == views.end() or iter->second.calls == 0);
        });
        auto destroying = Services::DestroyingViews{};
        views.erase(_id);
    }

    // Failures are reported to the client with callFailed(id, reason) and rethrown (to be logged).
    // A failure inside a nested "services" subscription is only reported by the nested one.
    // Only the called view is locked: subscriptionMutex is released during the call.
    void message(size_t id, Json::Value data) {
        reportedFailure = nullptr;
        try {
            Subscription* subscription{};
            {
                auto g = std::lock_guard{services.subscriptionMutex};
                auto iter = views.find(id);
                if (iter == views.end() or iter->second.closing) {
                    throw ClientError{"unknown subscription " + std::to_string(id)};
                }
                // not closed while calls are running (see unsubscribe and Services::removeController)
                subscription = &iter->second;
                ++subscription->calls;
            }
            struct Finish {
                Services& services;
                Subscription& subscription;
                ~Finish() {
                    auto g = std::lock_guard{services.subscriptionMutex};
                    --subscription.calls;
                    services.callFinished.notify_all();
                }
            } finish{services, *subscription};

            auto g = std::lock_guard{subscription->callMutex};
            dispatching.push_back(subscription->view.get());
            struct Pop {
                ~Pop() { dispatching.pop_back(); }
            } pop;
            subscription->view->dispatchSignalFromClient(data);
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
    if (destroyingViews > 0) {
        throw std::logic_error{fmt::format("controller \"{}\" can not be removed from the destructor of a view", _key)};
    }
    auto g = std::unique_lock{subscriptionMutex};
    ControllerBase* controller{};
    {
        auto [guard, list] = *controllerList;
        auto iter = list->find(_key);
        if (iter == list->end()) {
            return;
        }
        controller = iter->second;
        if (std::ranges::contains(constructingHere, controller)) {
            throw std::logic_error{fmt::format("controller \"{}\" can not be removed from the constructor of one of its views", _key)};
        }
        // closing a view that is executing a client call on this thread would destroy it under its own feet
        // (calls on other threads are waited for below)
        for (auto* servicesView : servicesViews) {
            for (auto const& [id, subscription] : servicesView->views) {
                if (subscription.controller == controller
                    and std::ranges::contains(ServicesView::dispatching, subscription.view.get())) {
                    throw std::logic_error{fmt::format("controller \"{}\" can not be removed from within one of its views", _key)};
                }
            }
        }
        list->erase(iter);
        --controller->registrations;
    }
    // no new calls, the client closes its adapter
    for (auto* servicesView : servicesViews) {
        for (auto& [id, subscription] : servicesView->views) {
            if (subscription.controller == controller and not subscription.closing) {
                subscription.closing = true;
                servicesView->callBack("unsubscribed", id);
            }
        }
    }
    // Running calls (on other threads) finish first. The subscriptions stay in their ServicesView meanwhile:
    // a ServicesView destroyed in the meantime destroys them itself, a view never outlives the ServicesView it sends to.
    // Views being constructed (without subscriptionMutex) are done first as well.
    // Only the subscriptions marked 'closing' are closed: the controller may be registered again meanwhile (the wait
    // releases subscriptionMutex), subscriptions made after that stay open.
    callFinished.wait(g, [&] {
        return not constructing.contains(controller) and std::ranges::none_of(servicesViews, [&](auto* _servicesView) {
            return std::ranges::any_of(_servicesView->views, [&](auto const& _entry) {
                return _entry.second.controller == controller and _entry.second.closing and _entry.second.calls > 0;
            });
        });
    });
    // destroyed after the loop, a closed view may itself be a ServicesView (changing servicesViews)
    auto closed = std::vector<std::unique_ptr<webcom::View>>{};
    for (auto* servicesView : servicesViews) {
        std::erase_if(servicesView->views, [&](auto& _entry) {
            if (_entry.second.controller != controller or not _entry.second.closing) {
                return false;
            }
            closed.push_back(std::move(_entry.second.view));
            return true;
        });
    }
    auto destroying = DestroyingViews{};
    closed.clear();
}

}
