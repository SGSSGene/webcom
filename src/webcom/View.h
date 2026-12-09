// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "utility.h"

#include <algorithm>
#include <channel/value_mutex.h>
#include <fon/json.h>
#include <fon/std/all.h>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef WEBCOM_USE_REFLECTION
#include <format>
#include <meta>
#endif

namespace webcom {

struct View {
    using SendData = std::function<void(Json::Value)>;
    using ViewList = std::unordered_set<View*>;

    // By passing constructor function for easier implementation
    struct CTor {
        SendData sendData;
        channel::value_mutex<ViewList>* activeViews;

    };
    thread_local static inline CTor gCTor;

    // Takes the list of active views out of gCTor, it is only set by Controller::makeView
    static auto takeActiveViews() -> channel::value_mutex<ViewList>& {
        auto ptr = std::exchange(gCTor.activeViews, nullptr);
        if (ptr == nullptr) {
            throw std::logic_error{"webcom::View must be created via Controller::makeView"};
        }
        return *ptr;
    }

    // function to send data to client
    SendData sendData{std::exchange(gCTor.sendData, {})};

    // list of views to controller/model
    channel::value_mutex<ViewList>& activeViews{takeActiveViews()};

    using Callable = std::function<void(Json::Value)>;
    std::unordered_map<std::string, Callable> callablesFromClient;

    // set once the list of methods was sent to the client (see init), it can not change anymore
    bool methodsSent{false};

    void requireMethodsNotSent(std::string const& _methodName) const {
        if (methodsSent) {
            throw std::logic_error{"method \"" + _methodName + "\" can only be (un)registered in the constructor of the view,"
                                   " the client already got the list of methods"};
        }
    }

    // register right away, so the derived view's snapshot of the model can not miss updates
    View() {
        activeViews->insert(this);
    }
    View(View const&) = delete;
    View(View&&) = delete;

    virtual ~View() {
        activeViews->erase(this);
    }

    auto operator=(View const&) -> View& = delete;
    auto operator=(View&&) -> View& = delete;

    void init() {
        methodsSent = true;
        auto names = std::vector<std::string_view>{};
        for (auto const& [key, cb] : callablesFromClient) {
            names.push_back(key);
        }
        // deterministic order, independent of the hash map
        std::ranges::sort(names);
        callBack("__ctor", names);
    }

    // Makes func callable by the client under _methodName.
    // A return value of func is ignored (it is not sent to the client), answer with callBack instead.
    void registerMethod(std::string const& _methodName, auto func)
        requires (not std::is_member_function_pointer_v<decltype(func)>) {
        requireMethodsNotSent(_methodName);
        auto [iter, inserted] = callablesFromClient.try_emplace(_methodName, [func](Json::Value _parameters) {
            using Params = typename signature_t<std::decay_t<decltype(func)>>::params_t;
            auto paramsAsTuple = detail::deserializeParams<Params>(_parameters);
            std::apply([&](auto&&... params) {
                func(std::forward<decltype(params)>(params)...);
            }, paramsAsTuple);
        });
        if (not inserted) {
            throw std::logic_error{"method \"" + _methodName + "\" registered twice"};
        }
    }
    template <typename Self, typename F>
        requires std::is_member_function_pointer_v<F>
    void registerMethod(this Self& self, std::string const& _methodName, F func) {
        self.requireMethodsNotSent(_methodName);
        auto [iter, inserted] = self.callablesFromClient.try_emplace(_methodName, [&self, func](Json::Value _parameters) {
            using Params = typename signature_t<F>::params_t;
            auto paramsAsTuple = detail::deserializeParams<Params>(_parameters);
            std::apply([&](auto&&... params) {
                std::invoke(func, self, std::forward<decltype(params)>(params)...);
            }, paramsAsTuple);
        });
        if (not inserted) {
            throw std::logic_error{"method \"" + _methodName + "\" registered twice"};
        }
    }
    #ifdef WEBCOM_USE_REFLECTION
    template <typename T>
    void registerAllMethods(this T&& self) {
        using S = std::decay_t<T>;
        // only plain named non-static member functions are callable by the client
        static constexpr auto exposable = [](std::meta::info m) consteval {
            return is_function(m) && has_identifier(m) && !is_static_member(m) && !is_special_member_function(m)
                && !is_operator_function(m) && !is_conversion_function(m) && !is_deleted(m);
        };
        static constexpr auto members = define_static_array(std::meta::members_of(^^S, std::meta::access_context::current()));
        template for (constexpr auto x : members) {
            if constexpr (exposable(x)) {
                constexpr auto sameName = std::ranges::count_if(members, [](std::meta::info m) consteval {
                    return exposable(m) && identifier_of(m) == identifier_of(x);
                });
                static_assert(sameName == 1, "registerAllMethods: overloaded methods can not be exposed to the client");
                self.registerMethod(std::format("{}", identifier_of(x)), &[: x :]);
            }
        }
    }
    #endif
    // e.g. to hide a method registered by registerAllMethods; only in the constructor of the view
    void removeMethod(std::string const& _methodName) {
        requireMethodsNotSent(_methodName);
        callablesFromClient.erase(_methodName);
    }

    // sendAll/sendOthers call the views' sendData while holding the controller's list of views:
    // it keeps the views alive while they are used (a copy of the list could contain views that are
    // closed meanwhile). Therefore sendData must not call (directly or indirectly) callAll/callOthers
    // on a view of the same controller, it would deadlock. The sendData of webcom (CndlServices,
    // ServicesView) only hand the message over to the websocket, which does not block.
    struct BulkCall {
        View const& view;
        Json::Value node{};
        template <typename ...Args>
        auto add(std::string_view _methodName, Args&&... _args) -> BulkCall& {
            node.append(detail::convertToMessage(_methodName, std::forward<Args>(_args)...));
            return *this;
        }
        void sendAll() {
            auto [guard, views] = *view.activeViews;
            for (auto& _view : *views) {
                _view->sendData(node);
            }
        }
        void sendBack() {
            view.sendData(node);
        }
        void sendOthers() {
            auto [guard, views] = *view.activeViews;
            for (auto& _view : *views) {
                if (_view != &view) {
                    _view->sendData(node);
                }
            }
        }
    };
    auto bulkCall() const -> BulkCall {
        return {*this};
    };

    /**
     * Call function _methodName on all remote peers
     */
    template <typename ...Args>
    void callAll(std::string_view _methodName, Args&&... _args) const {
        bulkCall().add(_methodName, std::forward<Args>(_args)...).sendAll();
    }

    /**
     * Call function _methodName on the client associated with this View
     */
    template <typename ...Args>
    void callBack(std::string_view _methodName, Args&&... _args) const {
        bulkCall().add(_methodName, std::forward<Args>(_args)...).sendBack();
    }

    /**
     * Call function _methodName on all remote peers, but excluding the client
     * associated with this View
     */
    template <typename ...Args>
    void callOthers(std::string_view _methodName, Args&&... _args) const {
        bulkCall().add(_methodName, std::forward<Args>(_args)...).sendOthers();
    }

    /**
     * Dispatches the signal given by msg to the correct method from the view
     */
    void dispatchSignalFromClient(Json::Value msg) {
        if (not msg.isObject() or not msg["action"].isString()) {
            throw ClientError{"invalid message"};
        }
        auto action = msg["action"].as<std::string>();
        if (auto iter = callablesFromClient.find(action); iter != callablesFromClient.end()) {
            iter->second(msg["params"]);
        } else {
            throw ClientError{"client called invalid function"};
        }
    }
};

}
