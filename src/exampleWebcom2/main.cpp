// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

// webcom without a websocket: a client connection is driven by hand, everything sent between the client
// and the server is printed. Shows the protocol (see README) and how to connect webcom to another transport.

#include <fmt/format.h>
#include <string_view>
#include <webcom/webcom.h>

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
            auto [g, list] = *chat;
            // call 'init' of only this client
            callBack("init", *list);
        }

        static constexpr void reflect(auto& visitor) {
            // function that can be called by the client (webbrowser)
            visitor("addText", &View::addText);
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

int main() {
    auto services = webcom::Services{};
    auto chat     = webcom::Controller<Chat>{};
    services.registerController("chat", chat);

    // the connection of one client, its messages are printed instead of being sent over a websocket
    auto connection = services.subscribe("services", [](Json::Value _msg) {
        fmt::print("server -> client: {}\n", webcom::details::toJsonString(_msg));
    });
    // a message arriving from the client
    auto receive = [&](std::string_view _json) {
        fmt::print("client -> server: {}\n", _json);
        auto msg = Json::Value{};
        webcom::details::parseJson(_json, msg);
        connection->dispatchSignalFromClient(msg);
    };

    receive(R"({"action": "subscribe", "params": {"0": 0, "1": "chat"}})");
    receive(R"({"action": "msgFromClient", "params": {"0": 0, "1": {"action": "addText", "params": {"0": "hello"}}}})");
    chat->addText("hello from the server"); // the controller's own view, for calls from the server side

    services.removeController("chat"); // closes the client's subscription 0
}
