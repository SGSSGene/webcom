// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <functional>
#include <tuple>
#include <type_traits>

namespace webcom {

template <typename R, typename ...Args, typename C, bool NE>
auto signature_impl(R (C::*)(Args...) noexcept(NE)) -> std::function<R(Args...)>;

template <typename R, typename ...Args, typename C, bool NE>
auto signature_impl(R (C::*)(Args...) const noexcept(NE)) -> std::function<R(Args...)>;

// ref-qualified call operators of function objects (they are called as lvalues, && is not supported)
template <typename R, typename ...Args, typename C, bool NE>
auto signature_impl(R (C::*)(Args...) & noexcept(NE)) -> std::function<R(Args...)>;

template <typename R, typename ...Args, typename C, bool NE>
auto signature_impl(R (C::*)(Args...) const& noexcept(NE)) -> std::function<R(Args...)>;


template <typename L, typename ...Args>
auto as_function_impl() {
    if constexpr (sizeof...(Args) == 0) {
        return &L::operator();
    } else {
        return &L::template operator()<Args...>;
    }
}
template <typename L, typename ...Args>
using asFunction = decltype(signature_impl(as_function_impl<L, Args...>()));

template <typename ...Args>
struct signature;

template <typename R, typename ...Args>
struct signature<std::function<R(Args...)>> {
    using return_t = typename std::decay_t<R>;
    using params_t = typename std::tuple<std::decay_t<Args>...>;
};

template <typename L, typename ...Args>
struct signature<L, Args...> : signature<asFunction<L, Args...>> {
    using Base = signature<asFunction<L, Args...> >;
    using return_t = typename Base::return_t;
    using params_t = typename Base::params_t;
};

template <typename R, typename ...Args, bool NE>
struct signature<R (*)(Args...) noexcept(NE)> : signature<std::function<R(Args...)>> {};

// member functions with any cv/ref qualifier and noexcept
#define WEBCOM_SIGNATURE_MEMBER(QUALIFIER) \
template <typename R, typename ...Args, typename C, bool NE> \
struct signature<R (C::*)(Args...) QUALIFIER noexcept(NE)> : signature<std::function<R(Args...)>> {};

WEBCOM_SIGNATURE_MEMBER()
WEBCOM_SIGNATURE_MEMBER(const)
WEBCOM_SIGNATURE_MEMBER(&)
WEBCOM_SIGNATURE_MEMBER(const&)
#undef WEBCOM_SIGNATURE_MEMBER


template <typename L, typename ...Args>
using signature_t = signature<L, Args...>;

}
