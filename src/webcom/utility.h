// SPDX-FileCopyrightText: 2025 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "asFunction.h"

#include <fon/json.h>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

namespace webcom {

// An invalid request of a client; its message is sent back to the client
// (other exceptions are reported as "internal error", their messages stay on the server).
struct ClientError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

}

namespace webcom::detail {

// Converts the call '_methodName' with arguments '_args...' to a json object
template <typename ...Args>
auto convertToMessage(std::string_view _methodName, Args&&... _args) -> Json::Value {
    auto node = Json::Value{};
    node["action"] = std::string{_methodName};
    node["params"] = fon::json::serialize(
                        std::tuple{std::forward<Args>(_args)...}
                     );
    return node;
}

// Converts the parameters sent by a client ({"0": .., "1": .., ...}) into a tuple,
// rejecting missing or extra parameters; fon rejects values of the wrong type (also nested ones)
// and integers out of the parameter's range
template <typename Params>
auto deserializeParams(Json::Value const& _parameters) -> Params {
    constexpr auto n = std::tuple_size_v<Params>;
    auto validCount = (n == 0 and _parameters.isNull())
                   or (_parameters.isObject() and _parameters.size() == n);
    if (not validCount) {
        throw ClientError{"expected " + std::to_string(n) + " parameters"};
    }
    [&]<size_t ...I>(std::index_sequence<I...>) {
        auto valid = (true and ... and _parameters.isMember(std::to_string(I)));
        if (not valid) {
            throw ClientError{"invalid parameter"};
        }
    }(std::make_index_sequence<n>{});
    try {
        return fon::json::deserialize<Params>(_parameters);
    } catch (std::exception const&) {
        throw ClientError{"invalid parameter"};
    }
}

// Converts the parameters sent by a client into the parameters of the callable type 'F'
// (see signature_t) and calls _call with them
template <typename F>
void callMethod(Json::Value const& _parameters, auto const& _call) {
    using Params = typename signature_t<F>::params_t;
    auto paramsAsTuple = deserializeParams<Params>(_parameters);
    std::apply(_call, paramsAsTuple);
}

}
