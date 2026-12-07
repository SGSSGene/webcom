// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cndl/Route.h>
#include <filesystem>
#include <fstream>
#include <iostream>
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

    auto response = cndl::Response{buffer.str()};
    if (file.extension() == ".css") {
        response.fields.emplace("Content-Type", "text/css; charset=utf-8");
        return response;
    } else if (file.extension() == ".js") {
        response.fields.emplace("Content-Type", "text/javascript; charset=utf-8");
        return response;
    } else if (file.extension() == ".png") {
        response.fields.emplace("Content-Type", "image/png");
        return response;
    } else {
        response.fields.emplace("Content-Type", "text/html; charset=utf-8");
        return response;
    }
};

struct Server {
    simplyfile::Epoll epoll;
    cndl::Server cndlServer{epoll};

    using Route = cndl::Route<cndl::OptResponse(cndl::Request const&, std::string_view)>;
    Route route1;
    Route route2;

    cndl::Route<cndl::OptResponse(cndl::Request const&)> defaultRoute;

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

    void run() {
        for (auto const& h : simplyfile::getHosts("127.0.0.1", std::to_string(8080))) {
            cndlServer.listen(h);
        }
        while(true) {
            epoll.work();
        }
    }
};
