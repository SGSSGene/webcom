// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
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
#include <webcom/widget/all.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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
            chat->push_back(str);
            // call 'addMsg' of all clients
            callAll("addMsg", str);
        }
    };
};

TEST_CASE("try controller", "[webcom][controller]") {
    Chat chat;

    auto chatController = webcom::Controller<Chat&>{chat};

    auto expectedMessagesToBeSend = std::vector<std::string>{
R"([{"action":"init","params":{"0":[]}}])",
R"([{"action":"__ctor","params":{"0":["addText"]}}])",
R"([{"action":"addMsg","params":{"0":"uiae"}}])"};
    auto cc = chatController.makeView([&](Json::Value node) {
        auto actual = toJsonString(node);

        REQUIRE(!expectedMessagesToBeSend.empty());

        CHECK(expectedMessagesToBeSend[0] == actual);
        expectedMessagesToBeSend.erase(begin(expectedMessagesToBeSend));
    });

    {
        auto msg = Json::Value{};
        msg["action"] = "addText";
        msg["params"]["0"] = "uiae";
        cc->dispatchSignalFromClient(msg);
    }

    CHECK(expectedMessagesToBeSend.empty());
}

TEST_CASE("try services", "[webcom][services]") {
    auto services = webcom::Services{};

    auto chat = webcom::Controller<Chat>{};
    services.registerController("chat", chat);

    auto serviceController = webcom::Controller<webcom::Services&>{services};

    auto expectedMessagesToBeSend = std::vector<std::string>{
R"([{"action":"__ctor","params":{"0":["msgFromClient","ping","subscribe","unsubscribe"]}}])",
R"([{"action":"msgToClient","params":{"0":0,"1":[{"action":"init","params":{"0":[]}}]}}])",
R"([{"action":"msgToClient","params":{"0":0,"1":[{"action":"__ctor","params":{"0":["addText"]}}]}}])",
R"([{"action":"msgToClient","params":{"0":0,"1":[{"action":"addMsg","params":{"0":"uiae"}}]}}])"};
    auto uv = serviceController.makeView([&](Json::Value node) {
        auto actual = toJsonString(node);

        REQUIRE(!expectedMessagesToBeSend.empty());

        CHECK(expectedMessagesToBeSend[0] == actual);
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

    CHECK(expectedMessagesToBeSend.empty());
}

namespace {

// Collects every single call sent to a client (bulk messages are flattened)
struct Inbox {
    std::vector<Json::Value> calls;

    auto sender() {
        return [this](Json::Value node) {
            REQUIRE(node.isArray());
            for (auto const& call : node) {
                calls.push_back(call);
            }
        };
    }
    auto actions() const {
        auto r = std::vector<std::string>{};
        for (auto const& c : calls) r.push_back(c["action"].asString());
        return r;
    }
    auto last() const -> Json::Value const& {
        REQUIRE(!calls.empty());
        return calls.back();
    }
};

// A message as the client would send it
template <typename ...Args>
auto clientCall(std::string_view _action, Args&&... _args) {
    return webcom::detail::convertToMessage(_action, std::forward<Args>(_args)...);
}

auto subscribeMsg(size_t _id, std::string _service) {
    return clientCall("subscribe", _id, std::move(_service));
}

struct Echo {
    struct View : webcom::View {
        View(Echo&) {}

        static constexpr void reflect(auto& visitor) {
            visitor("shout", &View::shout);
            visitor("twice", &View::twice);
        }
        void shout(std::string s) {
            callOthers("heard", s);
        }
        void twice() {
            bulkCall().add("first", 1).add("second", 2).sendBack();
        }
    };
};

struct Shapes {
    std::vector<std::string> log;

    struct View : webcom::View {
        Shapes& model;
        View(Shapes& _model) : model{_model} {
            registerMethod("constRef", &View::constRef);
            registerMethod("constFn",  &View::constFn);
            registerMethod("returns",  &View::returns);
            registerMethod("nothrow",  &View::nothrow);
            registerMethod("lambda",   [this](int x) { model.log.push_back("lambda" + std::to_string(x)); });
        }
        void constRef(std::string const& s) { model.log.push_back("constRef" + s); }
        void constFn(int x) const           { model.log.push_back("constFn" + std::to_string(x)); }
        int  returns(int x)                 { model.log.push_back("returns" + std::to_string(x)); return x; }
        void nothrow(int x) noexcept        { model.log.push_back("nothrow" + std::to_string(x)); }
    };
};

}

TEST_CASE("ReadValue widget", "[webcom][widget]") {
    auto controller = webcom::Controller<webcom::widget::ReadValue<int>>{};
    auto inbox = Inbox{};
    auto view = controller.makeView(inbox.sender());

    CHECK(inbox.actions() == std::vector<std::string>{"init", "__ctor"});
    CHECK(inbox.calls[0]["params"]["0"] == 0);
    CHECK(inbox.calls[1]["params"]["0"].empty()); // nothing callable by the client

    controller->setValue(5);
    CHECK(inbox.last()["action"] == "setValue");
    CHECK(inbox.last()["params"]["0"] == 5);

    // a client can not write the value
    CHECK_THROWS_AS(view->dispatchSignalFromClient(clientCall("setValue", 7)), std::runtime_error);
}

TEST_CASE("ReadAndWriteValue widget", "[webcom][widget]") {
    auto controller = webcom::Controller<webcom::widget::ReadAndWriteValue<int>>{};
    auto inboxA = Inbox{};
    auto inboxB = Inbox{};
    auto viewA = controller.makeView(inboxA.sender());
    auto viewB = controller.makeView(inboxB.sender());

    viewA->dispatchSignalFromClient(clientCall("setValue", 7));
    for (auto* inbox : {&inboxA, &inboxB}) {
        CHECK(inbox->last()["action"] == "setValue");
        CHECK(inbox->last()["params"]["0"] == 7);
    }

    // a new client starts with the current value
    auto inboxC = Inbox{};
    auto viewC = controller.makeView(inboxC.sender());
    CHECK(inboxC.calls.at(0)["action"] == "init");
    CHECK(inboxC.calls.at(0)["params"]["0"] == 7);
}

TEST_CASE("callOthers and bulk calls", "[webcom][view]") {
    auto controller = webcom::Controller<Echo>{};
    auto inboxA = Inbox{};
    auto inboxB = Inbox{};
    auto viewA = controller.makeView(inboxA.sender());
    auto viewB = controller.makeView(inboxB.sender());
    inboxA.calls.clear();
    inboxB.calls.clear();

    viewA->dispatchSignalFromClient(clientCall("shout", std::string{"hi"}));
    CHECK(inboxA.calls.empty());
    CHECK(inboxB.actions() == std::vector<std::string>{"heard"});

    auto raw = std::vector<Json::Value>{};
    auto viewC = controller.makeView([&](Json::Value n) { raw.push_back(n); });
    raw.clear();
    viewC->dispatchSignalFromClient(clientCall("twice"));
    REQUIRE(raw.size() == 1); // one message ...
    REQUIRE(raw[0].size() == 2); // ... carrying two calls
    CHECK(raw[0][0]["action"] == "first");
    CHECK(raw[0][1]["action"] == "second");
}

TEST_CASE("registerMethod accepts different callable shapes", "[webcom][view]") {
    auto controller = webcom::Controller<Shapes>{};
    auto inbox = Inbox{};
    auto view = controller.makeView(inbox.sender());
    view->dispatchSignalFromClient(clientCall("constRef", std::string{"a"}));
    view->dispatchSignalFromClient(clientCall("constFn", 1));
    view->dispatchSignalFromClient(clientCall("returns", 2));
    view->dispatchSignalFromClient(clientCall("nothrow", 3));
    view->dispatchSignalFromClient(clientCall("lambda", 4));
    auto& log = (*controller).model.log;
    CHECK(log == std::vector<std::string>{"constRefa", "constFn1", "returns2", "nothrow3", "lambda4"});
}

TEST_CASE("services: ping, subscribe and unsubscribe", "[webcom][services]") {
    auto services = webcom::Services{};
    auto chat = webcom::Controller<Chat>{};
    services.registerController("chat", chat);
    auto serviceController = webcom::Controller<webcom::Services&>{services};
    auto inbox = Inbox{};
    auto uv = serviceController.makeView(inbox.sender());

    uv->dispatchSignalFromClient(clientCall("ping"));
    CHECK(inbox.last()["action"] == "pong");

    uv->dispatchSignalFromClient(subscribeMsg(0, "chat"));
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(0, "chat")), std::runtime_error);   // id in use
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(1, "unknown")), std::runtime_error);

    uv->dispatchSignalFromClient(clientCall("unsubscribe", size_t{0}));
    auto msg = clientCall("msgFromClient", size_t{0}, clientCall("addText", std::string{"x"}));
    CHECK_THROWS(uv->dispatchSignalFromClient(msg)); // no longer subscribed

    uv.reset();
    services.removeController("chat");
}

TEST_CASE("invalid usage is rejected", "[webcom][errors]") {
    auto controller = webcom::Controller<Chat>{};
    auto inbox = Inbox{};
    auto view = controller.makeView(inbox.sender());

    CHECK_THROWS_AS(view->dispatchSignalFromClient(clientCall("unknown")), std::runtime_error);
    auto wrongType = Json::Value{};
    wrongType["action"] = "addText";
    wrongType["params"]["0"]["not"] = "a string";
    CHECK_THROWS(view->dispatchSignalFromClient(wrongType)); // wrong parameter type

    CHECK_THROWS_AS(view->dispatchSignalFromClient(clientCall("addText", std::string{"a"}, 2)), std::runtime_error); // extra
    CHECK_THROWS_AS(view->dispatchSignalFromClient(clientCall("addText")), std::runtime_error);                       // missing
    CHECK_THROWS_AS(view->dispatchSignalFromClient(clientCall("addText", 1)), std::runtime_error);                    // int for string
    auto nullForInt = webcom::Controller<webcom::widget::ReadAndWriteValue<int>>{};
    auto nullView = nullForInt.makeView([](Json::Value) {});
    auto nullMsg = clientCall("setValue", 1);
    nullMsg["params"]["0"] = Json::Value{};
    CHECK_THROWS_AS(nullView->dispatchSignalFromClient(nullMsg), std::runtime_error);                             // null for int

    auto chat = Chat{};
    CHECK_THROWS_AS(Chat::View{chat}, std::logic_error); // views only via Controller::makeView

    auto services = webcom::Services{};
    services.registerController("chat", controller);
    CHECK_THROWS_AS(services.registerController("chat", controller), std::logic_error);
    services.removeController("chat");
}

TEST_CASE("removeController closes its subscriptions", "[webcom][services]") {
    auto services = webcom::Services{};
    auto serviceController = webcom::Controller<webcom::Services&>{services};
    auto inbox = Inbox{};
    auto uv = serviceController.makeView(inbox.sender());

    auto other = webcom::Controller<Echo>{};
    services.registerController("other", other);
    uv->dispatchSignalFromClient(subscribeMsg(1, "other"));
    {
        auto chat = webcom::Controller<Chat>{};
        services.registerController("chat", chat);
        uv->dispatchSignalFromClient(subscribeMsg(0, "chat"));
        uv->dispatchSignalFromClient(subscribeMsg(2, "services")); // nested, closed by removeController("services") below
        services.removeController("chat");
    } // chat is destroyed, no view may refer to it anymore

    auto msg = clientCall("msgFromClient", size_t{0}, clientCall("addText", std::string{"x"}));
    CHECK_THROWS(uv->dispatchSignalFromClient(msg)); // subscription 0 is gone

    // other subscriptions are untouched
    inbox.calls.clear();
    uv->dispatchSignalFromClient(clientCall("msgFromClient", size_t{1}, clientCall("twice")));
    CHECK(inbox.actions() == std::vector<std::string>{"msgToClient"});

    // the id can be reused
    services.registerController("chat2", other);
    uv->dispatchSignalFromClient(subscribeMsg(0, "chat2"));

    services.removeController("services");
    CHECK_THROWS(uv->dispatchSignalFromClient(clientCall("msgFromClient", size_t{2}, clientCall("ping"))));

    services.removeController("chat2");
    services.removeController("other");
}

TEST_CASE("parameter types are checked strictly", "[webcom][params]") {
    // parameters as a client would send them
    auto params = [](std::string_view _value) {
        auto text = "{\"0\":" + std::string{_value} + "}";
        auto node = Json::Value{};
        REQUIRE(webcom::details::parseJson(text, node));
        return node;
    };
    using webcom::detail::deserializeParams;

    SECTION("bool") {
        using P = std::tuple<bool>;
        CHECK(std::get<0>(deserializeParams<P>(params("true"))) == true);
        CHECK(std::get<0>(deserializeParams<P>(params("false"))) == false);
        CHECK_THROWS_AS(deserializeParams<P>(params("1")), std::runtime_error);
        CHECK_THROWS_AS(deserializeParams<P>(params("\"true\"")), std::runtime_error);
    }
    SECTION("floating point") {
        using P = std::tuple<double>;
        CHECK(std::get<0>(deserializeParams<P>(params("1.5"))) == 1.5);
        CHECK(std::get<0>(deserializeParams<P>(params("2"))) == 2.0);
        CHECK(std::get<0>(deserializeParams<P>(params("-3"))) == -3.0);
        CHECK_THROWS_AS(deserializeParams<P>(params("true")), std::runtime_error);
        CHECK_THROWS_AS(deserializeParams<P>(params("\"1.5\"")), std::runtime_error);
    }
    SECTION("integer") {
        using P = std::tuple<int>;
        CHECK(std::get<0>(deserializeParams<P>(params("1.0"))) == 1); // whole numbers are accepted
        CHECK(std::get<0>(deserializeParams<P>(params("-7"))) == -7);
        CHECK_THROWS_AS(deserializeParams<P>(params("1.5")), std::runtime_error);
        CHECK_THROWS_AS(deserializeParams<P>(params("true")), std::runtime_error);
        CHECK_THROWS(deserializeParams<P>(params("1e30"))); // out of range
    }
    SECTION("unsigned") {
        using P = std::tuple<size_t>;
        CHECK(std::get<0>(deserializeParams<P>(params("3"))) == 3);
        CHECK_THROWS(deserializeParams<P>(params("-1")));
    }
}

#ifdef WEBCOM_USE_REFLECTION
namespace {
struct Reflected {
    std::vector<std::string> log;

    struct View : webcom::View {
        Reflected& model;
        View(Reflected& _model) : model{_model} {
            registerAllMethods();
        }
        void first(int x)                { model.log.push_back("first" + std::to_string(x)); }
        void second(std::string s) const { model.log.push_back("second" + s); }

        // not exposed
        static void helper() {}
        auto operator==(View const&) const -> bool { return false; }
    };
};
}

TEST_CASE("registerAllMethods exposes plain member functions", "[webcom][reflection]") {
    auto controller = webcom::Controller<Reflected>{};
    auto inbox = Inbox{};
    auto view = controller.makeView(inbox.sender());

    auto names = Json::Value{};
    for (auto const& c : inbox.calls) {
        if (c["action"] == "__ctor") names = c["params"]["0"];
    }
    CHECK(names == fon::json::serialize(std::vector<std::string>{"first", "second"}));

    view->dispatchSignalFromClient(clientCall("first", 1));
    view->dispatchSignalFromClient(clientCall("second", std::string{"x"}));
    CHECK((*controller).model.log == std::vector<std::string>{"first1", "secondx"});
    CHECK_THROWS_AS(view->dispatchSignalFromClient(clientCall("helper")), std::runtime_error);
}
#endif

namespace {
// a model whose views remove controllers while executing a client call
struct Remover {
    webcom::Services& services;

    struct View : webcom::View {
        Remover& model;
        View(Remover& _model) : model{_model} {
            registerMethod("remove", &View::remove);
        }
        void remove(std::string name) {
            model.services.removeController(name);
            callBack("removed", name); // this view must still be alive
        }
    };
};
}

TEST_CASE("removeController from within a view", "[webcom][services]") {
    auto services = webcom::Services{};
    auto remover  = webcom::Controller<Remover>{Remover{services}};
    auto chat     = webcom::Controller<Chat>{};
    services.registerController("remover", remover);
    services.registerController("chat", chat);

    auto inbox = Inbox{};
    auto uv = services.subscribe("services", inbox.sender());
    uv->dispatchSignalFromClient(subscribeMsg(0, "remover"));
    uv->dispatchSignalFromClient(subscribeMsg(1, "chat"));
    auto removeMsg = [](std::string name) {
        return clientCall("msgFromClient", size_t{0}, clientCall("remove", std::move(name)));
    };

    // its own controller: rejected, nothing changed
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(removeMsg("remover")), std::logic_error);
    CHECK_NOTHROW(services.findController("remover"));

    // another controller: allowed, its subscription is closed
    uv->dispatchSignalFromClient(removeMsg("chat"));
    CHECK(inbox.last()["params"]["1"][0]["action"] == "removed");
    CHECK_THROWS(services.findController("chat"));
    CHECK_THROWS(uv->dispatchSignalFromClient(clientCall("msgFromClient", size_t{1}, clientCall("addText", std::string{"x"}))));

    // outside of a dispatch it works
    services.removeController("remover");
    CHECK_THROWS(uv->dispatchSignalFromClient(removeMsg("remover")));
}

TEST_CASE("removeController races with client calls", "[webcom][services][threads]") {
    auto services = webcom::Services{};
    auto received = std::atomic<size_t>{0};
    auto uv = services.subscribe("services", [&](Json::Value) { ++received; });

    // client thread: subscribes, calls and unsubscribes as fast as it can;
    // 'reached' counts calls that arrived at a live controller
    auto stop    = std::atomic<bool>{false};
    auto reached = std::atomic<size_t>{0};
    auto client = std::thread{[&] {
        for (size_t i{0}; not stop; ++i) {
            auto id = i % 4;
            try {
                uv->dispatchSignalFromClient(subscribeMsg(id, "value"));
            } catch (std::exception const&) {} // id in use or no controller registered
            try {
                uv->dispatchSignalFromClient(clientCall("msgFromClient", id, clientCall("setValue", int(i))));
                ++reached;
            } catch (std::exception const&) {} // not subscribed (anymore)
            if (i % 3 == 0) {
                uv->dispatchSignalFromClient(clientCall("unsubscribe", id));
            }
        }
    }};

    constexpr size_t rounds = 100;
    auto roundsWithClientCalls = size_t{0};
    for (size_t round{0}; round < rounds; ++round) {
        auto controller = webcom::Controller<webcom::widget::ReadAndWriteValue<int>>{};
        services.registerController("value", controller);

        // let the client reach this controller (bounded, so a broken build fails instead of hanging)
        auto start    = reached.load();
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (reached < start + 2 and std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        roundsWithClientCalls += (reached >= start + 2);

        controller->setValue(int(round)); // server side update, sent to the client's subscriptions
        services.removeController("value");
    } // controller destroyed while the client keeps calling

    stop = true;
    client.join();
    CHECK(roundsWithClientCalls == rounds);
    CHECK(received > 0);
}
