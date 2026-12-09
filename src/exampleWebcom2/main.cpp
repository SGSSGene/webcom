// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <fmt/color.h>
#include <fmt/format.h>
#include <fon/json.h>
#include <fon/std/all.h>
#include <webcom/webcom.h>

// compact single line json, as sent to the client
static auto toJsonString(Json::Value const& _node) -> std::string {
    auto builder = Json::StreamWriterBuilder{};
    builder["indentation"] = "";
    return Json::writeString(builder, _node);
}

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

    webcom::Controller<Chat> chat;
    services.registerController("chat", chat);

    auto serviceController = webcom::Controller<webcom::Services&>{services};

    auto expectedMessagesToBeSend = std::vector<std::string>{
R"([{"action":"__ctor","params":{"0":["msgFromClient","ping","subscribe","unsubscribe"]}}])",
R"([{"action":"msgToClient","params":{"0":0,"1":[{"action":"init","params":{"0":[]}}]}}])",
R"([{"action":"msgToClient","params":{"0":0,"1":[{"action":"__ctor","params":{"0":["addText"]}}]}}])",
R"([{"action":"msgToClient","params":{"0":0,"1":[{"action":"addMsg","params":{"0":"uiae"}}]}}])"};
    auto uv = serviceController.makeView([&](Json::Value node) {
        auto actual = toJsonString(node);

        if (expectedMessagesToBeSend.empty()) {
            fmt::print("got:\n{}\n---\n", actual);
            throw std::runtime_error("didn't expect any message to be send");
        }
        if (expectedMessagesToBeSend[0] != actual) {
            fmt::print("expected:\n{}\n---\n", expectedMessagesToBeSend[0]);
            fmt::print("got:\n{}\n---\n", actual);
            throw std::runtime_error("unexpected message");
        }
        expectedMessagesToBeSend.erase(begin(expectedMessagesToBeSend));
    });

    {
        auto msg = Json::Value{};
        msg["action"] = "subscribe";
        msg["params"]["0"] = 0;
        msg["params"]["1"] = "chat";
        uv->dispatchSignalFromClient(msg);
    }
    {
        auto msg = Json::Value{};
        msg["action"] = "msgFromClient";
        msg["params"]["0"] = 0;
        auto params = Json::Value{};
        params["action"] = "addText";
        params["params"]["0"] = "uiae";
        msg["params"]["1"] = params;
        uv->dispatchSignalFromClient(msg);
    }

    if (!expectedMessagesToBeSend.empty()) {
        throw std::runtime_error("didn't send all expected messages");
    }
    services.removeController("chat");
}
