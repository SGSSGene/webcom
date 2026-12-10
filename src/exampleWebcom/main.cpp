// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0
#include "Server.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <fmt/color.h>
#include <fmt/format.h>
#include <thread>
#include <webcom/widget/all.h>

/**
 * A very simple chat....it is just a list with a lock
 **/
struct Chat : channel::value_mutex<std::vector<std::string>> {

    /** This represents the View (MVC) of a single User accessing the chat
     *
     * Each user (connection via websocket) will have its own view
     */
    struct View : webcom::View {
        Chat& chat;

        View(Chat& _chat)
            : chat{_chat}
        {
            // function that can be called by the client (webbrowser)
            registerMethod("addText", &View::addText);

            auto [g, list] = *chat;
            // call 'init' of only this client
            callBack("init", *list);
        }

        void addText(std::string str) {
            // stored and sent under one lock: all clients get the messages in the stored order,
            // and a new client's 'init' contains exactly the messages sent before it
            auto [g, list] = *chat;
            list->push_back(str);
            // call 'addMsg' of all clients
            callAll("addMsg", str);
        }
    };
};

namespace {
// set by the signal handler, which may run on any thread: a lock-free atomic (sig_atomic_t is not enough)
std::atomic<bool> stopRequested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "used in a signal handler");
}

int main() {
    // Ctrl+C (or SIGTERM) shuts the server down cleanly
    for (auto sig : {SIGINT, SIGTERM}) {
        std::signal(sig, [](int) { stopRequested = true; });
    }

    Server server;

    // declared before cndlServices: destroyed after it, so their views are closed first (also on an exception)
    auto chatController              = webcom::Controller<Chat>{};
    auto readValueController         = webcom::Controller<webcom::widget::ReadValue<size_t>>{};
    auto readAndWriteValueController = webcom::Controller<webcom::widget::ReadAndWriteValue<size_t>>{};

    {
        // Some magic container providing the web server
        auto cndlServices = webcom::CndlServices{server.cndlServer, "/ws"};
        // the server only listens locally, reject pages that reach it under other names (DNS rebinding)
        cndlServices.handler.allowedHosts = {"localhost", "127.0.0.1"};

        cndlServices.registerController("chat", chatController);
        cndlServices.registerController("readValue", readValueController);
        cndlServices.registerController("readAndWriteValue", readAndWriteValueController);

        // std::jthread stops and joins on destruction (before the controllers it uses are gone)
        auto t = std::jthread{[&](std::stop_token stop) {
            size_t x = {0};

            while (not stop.stop_requested()) {
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
                readValueController->setValue(++x);
            }
        }};
        server.run(stopRequested);
        cndlServices.removeController("chat");
        cndlServices.removeController("readValue");
        cndlServices.removeController("readAndWriteValue");
    } // destroying cndlServices closes all websockets
    server.drain(std::chrono::seconds{2});
    fmt::print("server stopped\n");
}
