// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0
#pragma once

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cndl/Route.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <simplyfile/Epoll.h>
#include <simplyfile/socket/Host.h>
#include <sstream>
#include <string>
#include <webcom/webcom.h>

// location of the html/js files, set by CMake; falls back to running from the build directory
#ifndef WEBCOM_EXAMPLE_SHARE_DIR
#define WEBCOM_EXAMPLE_SHARE_DIR "../share"
#endif
inline auto const shareDir = std::filesystem::path{WEBCOM_EXAMPLE_SHARE_DIR};

// Serves '_relative' from inside '_base'; anything resolving outside of '_base' or not being a regular file is "not found"
inline auto serveFile(std::filesystem::path const& _base, std::string_view _relative) -> cndl::OptResponse {
    auto ec   = std::error_code{};
    auto root = std::filesystem::weakly_canonical(_base, ec);
    auto file = std::filesystem::weakly_canonical(_base / std::filesystem::path{_relative}.relative_path(), ec);
    if (ec or std::ranges::mismatch(root, file).in1 != root.end() or not std::filesystem::is_regular_file(file, ec)) {
        std::cout << "not found " << (_base / _relative) << "\n";
        return std::nullopt;
    }

    auto ifs = std::ifstream(file.string(), std::ios::binary);
    std::stringstream buffer;
    buffer << ifs.rdbuf();

    // unknown types are served as plain bytes, never as html
    static auto const contentTypes = std::map<std::string, std::string, std::less<>>{
        {".html", "text/html; charset=utf-8"},
        {".css",  "text/css; charset=utf-8"},
        {".js",   "text/javascript; charset=utf-8"},
        {".json", "application/json"},
        {".svg",  "image/svg+xml"},
        {".png",  "image/png"},
        {".jpg",  "image/jpeg"},
        {".ico",  "image/x-icon"},
    };
    auto type = contentTypes.find(file.extension().string());

    auto response = cndl::Response{buffer.str()};
    response.fields.erase("Content-Type"); // cndl::Response sets text/html by default
    response.fields.emplace("Content-Type", type != contentTypes.end() ? type->second : "application/octet-stream");
    response.fields.emplace("X-Content-Type-Options", "nosniff"); // browsers must not guess another type
    return response;
};

struct Server {
    simplyfile::Epoll epoll;
    cndl::Server cndlServer{epoll};

    using Route = cndl::Route<cndl::OptResponse(cndl::Request const&, std::string_view)>;
    cndl::Route<cndl::OptResponse(cndl::Request const&)> defaultRoute;
    Route route1;
    Route route2;

    Server()
        : defaultRoute{std::regex{R"(/)"}, [](cndl::Request const&) -> cndl::OptResponse {
            return serveFile(shareDir / "exampleWebcom", "index.html");
        }, {.methods={"GET"}}}
        , route1{std::regex{"/webcom/(.*)"}, [](cndl::Request const&, std::string_view arg) -> cndl::OptResponse {
            return serveFile(shareDir / "webcom", arg);
        }, Route::Options{.methods={"GET"}}}
        , route2{std::regex{"/(.*)"}, [](cndl::Request const&, std::string_view arg) -> cndl::OptResponse {
            return serveFile(shareDir / "exampleWebcom", arg);
        }, Route::Options{.methods={"GET"}}}
    {
        cndlServer.getDispatcher().addRoute(defaultRoute);
        cndlServer.getDispatcher().addRoute(route1);
        cndlServer.getDispatcher().addRoute(route2);
    }

    // serves until _stop is set (e.g. by a signal handler)
    void run(std::sig_atomic_t volatile const& _stop) {
        for (auto const& h : simplyfile::getHosts("127.0.0.1", std::to_string(8080))) {
            cndlServer.listen(h);
        }
        while (not _stop) {
            epoll.work(1, 100); // wakes up regularly, the signal may interrupt another thread
        }
    }

    // Lets closing connections finish (until nothing happens for a moment, at most _maxDuration):
    // a connection still in the epoll when it is destroyed would crash (cndl/simplyfile).
    void drain(std::chrono::milliseconds _maxDuration) {
        auto end = std::chrono::steady_clock::now() + _maxDuration;
        while (std::chrono::steady_clock::now() < end) {
            auto events = epoll.wait(16, 200);
            if (events.empty()) {
                return;
            }
            epoll.dispatch(events);
        }
    }
};
