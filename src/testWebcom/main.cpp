// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

#include <catch2/catch_all.hpp>
#include <fmt/color.h>
#include <fmt/format.h>
#include <fon/json.h>
#include <fon/std/all.h>
#include <webcom/webcom.h>

// compact single line json, as sent to the client
using webcom::detail::toJsonString;
#include <webcom/widget/all.h>

#include <simplyfile/Epoll.h>
#include <simplyfile/socket/Host.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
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
            // stored and sent under one lock: all clients get the messages in the stored order,
            // and a new client's 'init' contains exactly the messages sent before it
            auto [g, list] = *chat;
            list->push_back(str);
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
    uv.reset(); // closes the subscription without a message
    services.removeController("chat");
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
            registerMethod("functor",  Functor{model});
        }
        // function object with a ref-qualified call operator
        struct Functor {
            Shapes& model;
            void operator()(int x) const& { model.log.push_back("functor" + std::to_string(x)); }
        };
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
    view->dispatchSignalFromClient(clientCall("functor", 5));
    auto& log = (*controller).model.log;
    CHECK(log == std::vector<std::string>{"constRefa", "constFn1", "returns2", "nothrow3", "lambda4", "functor5"});
}

namespace {
struct Hiding {
    struct View : webcom::View {
        View(Hiding&) {
            registerMethod("visible", &View::visible);
            registerMethod("hidden",  &View::hidden);
            removeMethod("hidden"); // allowed in the constructor
        }
        void visible() {}
        void hidden() {}
    };
};
}

TEST_CASE("the methods can only change before the client got their list", "[webcom][view]") {
    auto controller = webcom::Controller<Hiding>{};
    auto inbox = Inbox{};
    auto view = controller.makeView(inbox.sender());
    CHECK(inbox.last()["action"] == "__ctor");
    CHECK(inbox.last()["params"]["0"] == fon::json::serialize(std::vector<std::string>{"visible"}));
    CHECK_THROWS_AS(view->dispatchSignalFromClient(clientCall("hidden")), webcom::ClientError);

    auto& v = *controller;
    CHECK_THROWS_AS(v.removeMethod("visible"), std::logic_error);
    CHECK_THROWS_AS(v.registerMethod("later", &Hiding::View::hidden), std::logic_error);
    CHECK_THROWS_AS(v.registerMethod("lambda", [] {}), std::logic_error);
    view->dispatchSignalFromClient(clientCall("visible")); // unchanged
}

namespace {
// runs _f in a child process; true if the child was aborted (SIGABRT), false if it exited normally
bool abortsInChild(auto _f) {
    auto pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        std::freopen("/dev/null", "w", stderr); // the expected abort message
        std::signal(SIGABRT, SIG_DFL);          // inherited from Catch2, which would report it as a failure
        _f();
        ::_exit(0);
    }
    int status{};
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    return WIFSIGNALED(status) and WTERMSIG(status) == SIGABRT;
}

// runs _f in a child process, true if it returned true and the process ended normally (no crash on teardown)
bool succeedsInChild(auto _f) {
    auto pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        auto ok = _f();
        std::fflush(nullptr);
        ::_exit(ok ? 0 : 1);
    }
    int status{};
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) and WEXITSTATUS(status) == 0;
}
}

TEST_CASE("a Controller still in use can not be destroyed", "[webcom][controller]") {
    // still registered
    CHECK(abortsInChild([] {
        auto services = webcom::Services{};
        auto chat     = webcom::Controller<Chat>{};
        services.registerController("chat", chat);
    }));
    // with an open view
    CHECK(abortsInChild([] {
        auto view = std::unique_ptr<webcom::View>{};
        auto chat = webcom::Controller<Chat>{};
        view = chat.makeView([](Json::Value) {});
    }));
    // removed (or its Services destroyed first) and without views: fine
    CHECK_FALSE(abortsInChild([] {
        auto services = webcom::Services{};
        auto chat     = webcom::Controller<Chat>{};
        services.registerController("chat", chat);
        services.removeController("chat");
    }));
    CHECK_FALSE(abortsInChild([] {
        auto chat     = webcom::Controller<Chat>{};
        auto services = webcom::Services{};
        services.registerController("chat", chat);
        auto view = chat.makeView([](Json::Value) {});
    }));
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

TEST_CASE("subscriptions per connection are limited", "[webcom][services]") {
    auto services = webcom::Services{};
    services.maxSubscriptions = 3;
    auto chat = webcom::Controller<Chat>{};
    services.registerController("chat", chat);
    auto uv = services.subscribe("services", [](Json::Value) {});
    auto nested = [](size_t _id, Json::Value _call) {
        return clientCall("msgFromClient", _id, std::move(_call));
    };

    uv->dispatchSignalFromClient(subscribeMsg(0, "chat"));
    uv->dispatchSignalFromClient(subscribeMsg(1, "services"));
    uv->dispatchSignalFromClient(nested(1, subscribeMsg(0, "chat")));                 // 3 in total
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(2, "chat")), std::runtime_error);
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(nested(1, subscribeMsg(1, "chat"))), std::runtime_error); // nesting does not help

    // closed subscriptions free their slots, also those of nested ones
    uv->dispatchSignalFromClient(clientCall("unsubscribe", size_t{1}));              // closes 2
    uv->dispatchSignalFromClient(subscribeMsg(1, "chat"));
    uv->dispatchSignalFromClient(subscribeMsg(2, "chat"));
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(3, "chat")), std::runtime_error);

    // removeController frees them as well
    services.removeController("chat");
    uv->dispatchSignalFromClient(subscribeMsg(0, "services"));
    uv.reset();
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

TEST_CASE("origins are normalized", "[webcom][cndl]") {
    using webcom::detail::normalizeOrigin;
    CHECK(normalizeOrigin("HTTP://Example.COM") == "http://example.com");
    CHECK(normalizeOrigin("http://example.com:80") == "http://example.com");
    CHECK(normalizeOrigin("https://example.com:443") == "https://example.com");
    CHECK(normalizeOrigin("http://example.com:443") == "http://example.com:443");
    CHECK(normalizeOrigin("http://example.com:8080") == "http://example.com:8080");
    CHECK(normalizeOrigin("null") == "null");
}

TEST_CASE("client controlled text is escaped for logging", "[webcom][cndl]") {
    using webcom::detail::escapeForLog;
    CHECK(escapeForLog("plain text") == "plain text");
    CHECK(escapeForLog("a\nb\r\x1b\"\\") == R"(a\x0ab\x0d\x1b\x22\x5c)");
    CHECK(escapeForLog("\xc3\xa4") == R"(\xc3\xa4)");
    CHECK(escapeForLog(std::string(500, 'x')) == std::string(200, 'x') + "... (500 bytes)");
}

TEST_CASE("parameter types are checked strictly", "[webcom][params]") {
    // parameters as a client would send them
    auto params = [](std::string_view _value) {
        auto text = "{\"0\":" + std::string{_value} + "}";
        auto node = Json::Value{};
        REQUIRE(webcom::detail::parseJson(text, node));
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
    SECTION("small integer") {
        using P = std::tuple<int8_t>;
        CHECK(std::get<0>(deserializeParams<P>(params("-128"))) == -128);
        CHECK_THROWS(deserializeParams<P>(params("300"))); // out of range
    }
    SECTION("nested values") {
        using P = std::tuple<std::vector<int>>;
        CHECK(std::get<0>(deserializeParams<P>(params("[1, 2]"))) == std::vector{1, 2});
        CHECK_THROWS(deserializeParams<P>(params("[1, \"2\"]")));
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
        void temporary() && {}
        void unstable() volatile {}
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

TEST_CASE("removeController tells the client which subscriptions it closed", "[webcom][services]") {
    auto services = webcom::Services{};
    auto chat     = webcom::Controller<Chat>{};
    auto other    = webcom::Controller<Echo>{};
    services.registerController("chat", chat);
    services.registerController("other", other);
    auto inbox = Inbox{};
    auto uv = services.subscribe("services", inbox.sender());
    uv->dispatchSignalFromClient(subscribeMsg(0, "chat"));
    uv->dispatchSignalFromClient(subscribeMsg(1, "other"));
    uv->dispatchSignalFromClient(subscribeMsg(2, "chat"));
    inbox.calls.clear();

    services.removeController("chat");
    auto closed = std::vector<Json::UInt64>{};
    for (auto const& c : inbox.calls) {
        CHECK(c["action"] == "unsubscribed");
        closed.push_back(c["params"]["0"].asUInt64());
    }
    std::ranges::sort(closed);
    CHECK(closed == std::vector<Json::UInt64>{0, 2});

    // an unsubscribe of the client itself is not answered
    inbox.calls.clear();
    uv->dispatchSignalFromClient(clientCall("unsubscribe", size_t{1}));
    CHECK(inbox.calls.empty());

    uv.reset();
    services.removeController("other");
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

TEST_CASE("failures are reported to the client", "[webcom][services]") {
    auto services = webcom::Services{};
    services.maxSubscriptions = 2;
    auto remover = webcom::Controller<Remover>{Remover{services}};
    services.registerController("remover", remover);
    auto inbox = Inbox{};
    auto uv = services.subscribe("services", inbox.sender());
    auto expectLast = [&](std::string _action, size_t _id, std::string _reason) {
        CHECK(inbox.last()["action"] == _action);
        CHECK(inbox.last()["params"]["0"] == Json::UInt64{_id});
        CHECK(inbox.last()["params"]["1"] == _reason);
    };

    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(5, "unknown")), webcom::ClientError);
    expectLast("subscribeFailed", 5, R"(unknown service "unknown")");

    uv->dispatchSignalFromClient(subscribeMsg(0, "remover"));
    uv->dispatchSignalFromClient(subscribeMsg(1, "remover"));
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(2, "remover")), webcom::ClientError);
    expectLast("subscribeFailed", 2, "too many subscriptions");

    // an id in use is not reported, it would close the existing subscription on the client
    inbox.calls.clear();
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(0, "remover")), webcom::ClientError);
    CHECK(inbox.calls.empty());

    auto call = [](size_t _id, Json::Value _call) { return clientCall("msgFromClient", _id, std::move(_call)); };
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(call(0, clientCall("nope"))), webcom::ClientError);
    expectLast("callFailed", 0, "client called invalid function");
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(call(0, clientCall("remove"))), webcom::ClientError);
    expectLast("callFailed", 0, "expected 1 parameters");
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(call(0, Json::Value{5})), webcom::ClientError);
    expectLast("callFailed", 0, "invalid message");
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(call(7, clientCall("remove", std::string{"x"}))), webcom::ClientError);
    expectLast("callFailed", 7, "unknown subscription 7");

    // other exceptions do not reveal their message
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(call(0, clientCall("remove", std::string{"remover"}))), std::logic_error);
    expectLast("callFailed", 0, "internal error");

    // a failure inside a nested "services" subscription is only reported by the nested one
    uv->dispatchSignalFromClient(clientCall("unsubscribe", size_t{0}));
    uv->dispatchSignalFromClient(clientCall("unsubscribe", size_t{1}));
    uv->dispatchSignalFromClient(subscribeMsg(1, "services"));
    for (auto [inner, action, reason] : {std::tuple{subscribeMsg(3, "unknown"), "subscribeFailed", R"(unknown service "unknown")"},
                                         std::tuple{call(3, clientCall("nope")), "callFailed", "unknown subscription 3"}}) {
        inbox.calls.clear();
        CHECK_THROWS_AS(uv->dispatchSignalFromClient(call(1, inner)), webcom::ClientError);
        REQUIRE(inbox.calls.size() == 1);
        CHECK(inbox.last()["action"] == "msgToClient");
        CHECK(inbox.last()["params"]["0"] == Json::UInt64{1});
        auto reported = inbox.last()["params"]["1"][0];
        CHECK(reported["action"] == action);
        CHECK(reported["params"]["0"] == Json::UInt64{3});
        CHECK(reported["params"]["1"] == reason);
    }

    uv.reset();
    services.removeController("remover");
}

namespace {
// a view method that blocks until it is released
struct Gate {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    entered{false};
    bool                    open{false};

    void enterAndWait() {
        auto g = std::unique_lock{mutex};
        entered = true;
        cv.notify_all();
        cv.wait(g, [&] { return open; });
    }
    void waitEntered() {
        auto g = std::unique_lock{mutex};
        cv.wait(g, [&] { return entered; });
    }
    void release() {
        auto g = std::lock_guard{mutex};
        open = true;
        cv.notify_all();
    }
};

struct Blocking {
    Gate* gate;

    struct View : webcom::View {
        Blocking& model;
        View(Blocking& _model)
            : model{_model}
        {
            registerMethod("block", &View::block);
            registerMethod("noop",  &View::noop);
        }
        void block() { model.gate->enterAndWait(); }
        void noop() {}
    };
};
}

TEST_CASE("client calls only lock the called view", "[webcom][services][threads]") {
    using namespace std::chrono_literals;
    auto services = webcom::Services{};
    auto gate     = Gate{};
    auto blocking = webcom::Controller<Blocking>{Blocking{&gate}};
    services.registerController("blocking", blocking);
    auto call = [](size_t _id, Json::Value _call) { return clientCall("msgFromClient", _id, std::move(_call)); };

    auto a = services.subscribe("services", [](Json::Value) {}); // two connections
    auto b = services.subscribe("services", [](Json::Value) {});
    a->dispatchSignalFromClient(subscribeMsg(0, "blocking"));
    a->dispatchSignalFromClient(subscribeMsg(1, "blocking"));
    b->dispatchSignalFromClient(subscribeMsg(0, "blocking"));

    auto blocked = std::jthread{[&] { a->dispatchSignalFromClient(call(0, clientCall("block"))); }};
    gate.waitEntered();

    // other views, of the same and of other connections, are not blocked
    b->dispatchSignalFromClient(call(0, clientCall("noop")));
    a->dispatchSignalFromClient(call(1, clientCall("noop")));
    b->dispatchSignalFromClient(subscribeMsg(1, "blocking"));

    // closing the busy view waits for its call
    auto done   = std::atomic<bool>{false};
    auto closer = std::jthread{};
    SECTION("removeController") {
        closer = std::jthread{[&] { services.removeController("blocking"); done = true; }};
    }
    SECTION("unsubscribe") {
        closer = std::jthread{[&] { a->dispatchSignalFromClient(clientCall("unsubscribe", size_t{0})); done = true; }};
    }
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(done);
    gate.release();
    closer.join();
    blocked.join();
    CHECK(done);

    a.reset();
    b.reset();
    services.removeController("blocking");
}

TEST_CASE("a model lock held while removing a controller does not deadlock with a subscription", "[webcom][services][threads]") {
    // in a child process: a deadlock is ended by the alarm and fails the test instead of hanging it
    auto ok = succeedsInChild([] {
        using namespace std::chrono_literals;
        ::alarm(10);
        auto services = webcom::Services{};
        auto model    = Chat{};
        auto chat     = webcom::Controller<Chat&>{model};
        auto other    = webcom::Controller<Echo>{};
        services.registerController("chat", chat);
        services.registerController("other", other);
        auto uv = services.subscribe("services", [](Json::Value) {});

        auto locked = std::atomic<bool>{false};
        auto remover = std::jthread{[&] {
            // e.g. a view method that changes the model and removes a controller
            auto [g, list] = *model;
            locked = true;
            std::this_thread::sleep_for(100ms); // the subscription below waits for the model meanwhile
            services.removeController("other");
        }};
        while (not locked) {
            std::this_thread::yield();
        }
        uv->dispatchSignalFromClient(subscribeMsg(0, "chat")); // its view's constructor locks the model
        remover.join();
        uv.reset();
        services.removeController("chat");
        return true;
    });
    CHECK(ok);
}

namespace {
// a model whose views remove a controller in their constructor or destructor
struct RemovingViews {
    webcom::Services* services;
    std::string       inConstructor; // controller to remove, empty for none
    std::string       inDestructor;
    std::string       destructorError{};

    struct View : webcom::View {
        RemovingViews& model;
        View(RemovingViews& _model)
            : model{_model}
        {
            if (not model.inConstructor.empty()) {
                model.services->removeController(model.inConstructor);
            }
        }
        ~View() override {
            if (not model.inDestructor.empty()) {
                try {
                    model.services->removeController(model.inDestructor);
                } catch (std::logic_error const& e) {
                    model.destructorError = e.what();
                }
            }
        }
    };
};
}

TEST_CASE("removeController from a view constructor or destructor throws instead of deadlocking", "[webcom][services]") {
    // in a child process: a deadlock is ended by the alarm and fails the test instead of hanging it
    auto ok = succeedsInChild([] {
        ::alarm(10);
        auto services = webcom::Services{};
        auto other    = webcom::Controller<Echo>{};
        services.registerController("other", other);
        auto uv = services.subscribe("services", [](Json::Value) {});

        // the constructor removes its own controller: it would wait for its own construction
        auto selfRemoving = webcom::Controller<RemovingViews>{RemovingViews{&services, "selfRemoving", ""}};
        services.registerController("selfRemoving", selfRemoving);
        auto threw = false;
        try {
            uv->dispatchSignalFromClient(subscribeMsg(0, "selfRemoving"));
        } catch (std::logic_error const&) {
            threw = true;
        }

        // the destructor runs under subscriptionMutex (here: closed by removeController)
        auto removing = webcom::Controller<RemovingViews>{RemovingViews{&services, "", "other"}};
        services.registerController("removing", removing);
        uv->dispatchSignalFromClient(subscribeMsg(1, "removing"));
        services.removeController("removing");
        auto error = (*removing).model.destructorError;

        uv.reset();
        services.removeController("selfRemoving");
        services.removeController("other");
        return threw and error == R"(controller "other" can not be removed from the destructor of a view)";
    });
    CHECK(ok);
}

namespace {
// a model whose views block in their constructor until released
struct SlowViews {
    Gate* gate;
    bool  block{false}; // not for the controller's own view

    struct View : webcom::View {
        View(SlowViews& _model) {
            if (_model.block) {
                _model.gate->enterAndWait();
            }
            callBack("init");
        }
    };
};
}

TEST_CASE("the id and slot of a subscription are reserved while its view is constructed", "[webcom][services][threads]") {
    auto services = webcom::Services{};
    services.maxSubscriptions = 1;
    auto gate  = Gate{};
    auto model = SlowViews{&gate};
    auto slow  = webcom::Controller<SlowViews&>{model};
    model.block = true;
    services.registerController("slow", slow);

    auto mutex = std::mutex{};
    auto calls = std::vector<Json::Value>{};
    auto uv = services.subscribe("services", [&](Json::Value _node) {
        auto g = std::lock_guard{mutex};
        for (auto const& c : _node) {
            calls.push_back(c);
        }
    });
    auto received = [&] {
        auto g = std::lock_guard{mutex};
        return std::exchange(calls, {});
    };
    received(); // the services' own __ctor

    auto constructing = std::jthread{[&] { uv->dispatchSignalFromClient(subscribeMsg(0, "slow")); }};
    gate.waitEntered();

    // the id is in use: not reported (it would close the subscription on the client), nothing reaches id 0
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(0, "slow")), webcom::ClientError);
    CHECK(received().empty());
    // the slot is taken
    CHECK_THROWS_AS(uv->dispatchSignalFromClient(subscribeMsg(1, "slow")), webcom::ClientError);
    auto failed = received();
    REQUIRE(failed.size() == 1);
    CHECK(failed[0]["action"] == "subscribeFailed");
    CHECK(failed[0]["params"]["1"] == "too many subscriptions");

    SECTION("unsubscribe waits for the construction") {
        using namespace std::chrono_literals;
        auto done = std::atomic<bool>{false};
        auto unsubscriber = std::jthread{[&] {
            uv->dispatchSignalFromClient(clientCall("unsubscribe", size_t{0}));
            done = true;
        }};
        std::this_thread::sleep_for(50ms);
        CHECK_FALSE(done);
        gate.release();
        unsubscriber.join();
        constructing.join();
        CHECK(done);
        received();
        // the subscription is gone, not added after the unsubscribe
        CHECK_THROWS_AS(uv->dispatchSignalFromClient(clientCall("msgFromClient", size_t{0}, clientCall("x"))),
                        webcom::ClientError);
        CHECK(received()[0]["params"]["1"] == "unknown subscription 0");
    }
    SECTION("only the one view talks to the client") {
        gate.release();
        constructing.join();
        auto actions = std::vector<std::string>{};
        for (auto const& c : received()) {
            CHECK(c["action"] == "msgToClient");
            CHECK(c["params"]["0"] == Json::UInt64{0});
            for (auto const& inner : c["params"]["1"]) {
                actions.push_back(inner["action"].asString());
            }
        }
        CHECK(actions == std::vector<std::string>{"init", "__ctor"});
    }
    uv.reset();
    services.removeController("slow");
}

TEST_CASE("removeController keeps subscriptions made after the controller was registered again", "[webcom][services][threads]") {
    using namespace std::chrono_literals;
    auto services = webcom::Services{};
    auto gate     = Gate{};
    auto blocking = webcom::Controller<Blocking>{Blocking{&gate}};
    services.registerController("blocking", blocking);
    auto call = [](size_t _id, Json::Value _call) { return clientCall("msgFromClient", _id, std::move(_call)); };

    auto mutex    = std::mutex{};
    auto received = std::vector<Json::Value>{};
    auto a = services.subscribe("services", [&](Json::Value _msg) {
        auto g = std::lock_guard{mutex};
        for (auto const& c : _msg) {
            received.push_back(c);
        }
    });
    a->dispatchSignalFromClient(subscribeMsg(0, "blocking"));

    // the removal waits for the call on subscription 0
    auto blocked = std::jthread{[&] { a->dispatchSignalFromClient(call(0, clientCall("block"))); }};
    gate.waitEntered();
    auto removed = std::atomic<bool>{false};
    auto remover = std::jthread{[&] { services.removeController("blocking"); removed = true; }};
    while (true) { // until the removal marked subscription 0 as closed
        auto g = std::lock_guard{mutex};
        if (std::ranges::any_of(received, [](auto const& c) { return c["action"] == "unsubscribed"; })) {
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK_FALSE(removed);

    // registered again meanwhile, a new subscription onto it
    services.registerController("blocking", blocking);
    a->dispatchSignalFromClient(subscribeMsg(1, "blocking"));
    gate.release();
    remover.join();
    blocked.join();

    // subscription 1 is still open, only subscription 0 was closed
    CHECK_NOTHROW(a->dispatchSignalFromClient(call(1, clientCall("noop"))));
    {
        auto g = std::lock_guard{mutex};
        auto closed = std::vector<Json::Value>{};
        for (auto const& c : received) {
            if (c["action"] == "unsubscribed") {
                closed.push_back(c["params"]["0"]);
            }
        }
        REQUIRE(closed.size() == 1);
        CHECK(closed[0] == Json::UInt64{0});
    }

    a.reset();
    services.removeController("blocking");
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

namespace {
// a free tcp port on localhost (bound to port 0, then released again)
auto freePort() -> int {
    auto fd   = ::socket(AF_INET, SOCK_STREAM, 0);
    auto addr = sockaddr_in{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    auto len = socklen_t{sizeof(addr)};
    REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    ::close(fd);
    return ntohs(addr.sin_port);
}

// minimal websocket client, just enough to talk to CndlServices
struct WsClient {
    int fd{-1};
    std::string status; // first line of the http response
    std::string buffer;

    WsClient(int _port, std::optional<std::string> _origin, std::optional<std::string> _host = std::nullopt) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        auto addr = sockaddr_in{};
        addr.sin_family      = AF_INET;
        addr.sin_port        = htons(_port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        auto request = "GET /ws HTTP/1.1\r\nHost: " + _host.value_or("127.0.0.1:" + std::to_string(_port)) + "\r\n"
                       "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                       + (_origin ? "Origin: " + *_origin + "\r\n" : "") + "\r\n";
        sendAll(request);
        while (buffer.find("\r\n\r\n") == std::string::npos and readSome(2000)) {}
        status = buffer.substr(0, buffer.find("\r\n"));
        if (auto end = buffer.find("\r\n\r\n"); end != std::string::npos) {
            buffer.erase(0, end + 4);
        }
    }
    WsClient(WsClient const&) = delete;
    ~WsClient() { ::close(fd); }

    bool upgraded() const { return status.starts_with("HTTP/1.1 101"); }

    void sendAll(std::string_view _data) {
        while (not _data.empty()) {
            auto n = ::send(fd, _data.data(), _data.size(), MSG_NOSIGNAL);
            REQUIRE(n > 0);
            _data.remove_prefix(n);
        }
    }
    // client frames must be masked
    void sendFrame(int _opcode, std::string_view _payload) {
        REQUIRE(_payload.size() < 0x10000);
        auto frame = std::string{static_cast<char>(0x80 | _opcode)};
        if (_payload.size() < 126) {
            frame += static_cast<char>(0x80 | _payload.size());
        } else {
            frame += static_cast<char>(0x80 | 126);
            frame += static_cast<char>(_payload.size() >> 8);
            frame += static_cast<char>(_payload.size() & 0xff);
        }
        char const mask[4] = {1, 2, 3, 4};
        frame.append(mask, 4);
        for (size_t i{0}; i < _payload.size(); ++i) {
            frame += static_cast<char>(_payload[i] ^ mask[i % 4]);
        }
        sendAll(frame);
    }
    void sendText(std::string_view _text) { sendFrame(0x1, _text); }

    bool readSome(int _timeoutMs) {
        auto pfd = pollfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, _timeoutMs) <= 0) return false;
        char data[4096];
        auto n = ::recv(fd, data, sizeof(data), 0);
        if (n <= 0) return false;
        buffer.append(data, n);
        return true;
    }
    // the next frame from the server {opcode, payload}, nullopt on timeout or closed connection
    auto readFrame(int _timeoutMs) -> std::optional<std::pair<int, std::string>> {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{_timeoutMs};
        while (true) {
            if (buffer.size() >= 2) {
                auto opcode = buffer[0] & 0x0f;
                auto len    = size_t(buffer[1] & 0x7f);
                auto offset = size_t{2};
                if (len == 126 and buffer.size() >= 4) {
                    len = (size_t(uint8_t(buffer[2])) << 8) | uint8_t(buffer[3]);
                    offset = 4;
                }
                if (len < 126 or offset == 4) {
                    if (buffer.size() >= offset + len) {
                        auto payload = buffer.substr(offset, len);
                        buffer.erase(0, offset + len);
                        return std::pair{opcode, payload};
                    }
                }
            }
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0 or not readSome(left.count())) return std::nullopt;
        }
    }
    // reads frames until a text frame contains _text
    bool waitForText(std::string_view _text, int _timeoutMs = 2000) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{_timeoutMs};
        while (std::chrono::steady_clock::now() < deadline) {
            auto frame = readFrame(50);
            if (frame and frame->first == 0x1 and frame->second.find(_text) != std::string::npos) return true;
        }
        return false;
    }
};
}

TEST_CASE("websocket layer", "[webcom][cndl]") {
    using namespace std::chrono_literals;
    auto epoll  = simplyfile::Epoll{};
    auto server = cndl::Server{epoll};
    auto port   = freePort();
    for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
        server.listen(host);
    }
    auto chat     = webcom::Controller<Chat>{};
    auto services = webcom::CndlServices{server, "/ws"};
    services.registerController("chat", chat);
    services.handler.allowedOrigins = {"http://allowed.example"};
    services.handler.pingInterval   = 300ms;
    services.handler.pingTimeout    = 100ms;
    auto logMutex = std::mutex{};
    auto logLines = std::vector<std::string>{};
    services.handler.log = [&](std::string_view _line) {
        auto g = std::lock_guard{logMutex};
        logLines.emplace_back(_line);
    };
    auto logged = [&](std::string_view _text) {
        auto g = std::lock_guard{logMutex};
        return std::ranges::any_of(logLines, [&](auto const& l) { return l.find(_text) != std::string::npos; });
    };

    auto openConnections = [&] {
        auto g = std::lock_guard{services.handler.mutex};
        return services.handler.cndlUserData.size();
    };
    // the server runs on its own thread, it is stopped (and joined) before anything else is destroyed
    auto worker = std::jthread{[&](std::stop_token _stop) {
        while (not _stop.stop_requested()) {
            epoll.work(1, 20);
        }
    }};

    SECTION("origin check") {
        auto sameOrigin = WsClient{port, "http://127.0.0.1:" + std::to_string(port)};
        auto noOrigin   = WsClient{port, std::nullopt};
        auto allowed    = WsClient{port, "http://allowed.example"};
        auto foreign    = WsClient{port, "http://evil.example"};
        CHECK(sameOrigin.upgraded());
        CHECK(noOrigin.upgraded());
        CHECK(allowed.upgraded());
        CHECK_FALSE(foreign.upgraded());
        CHECK(foreign.status.find("404") != std::string::npos);

        // compared case-insensitively and without default ports
        CHECK(WsClient(port, "http://ALLOWED.example:80").upgraded());
        auto p = std::to_string(port);
        CHECK_FALSE(WsClient(port, "http://127.0.0.1:" + p, "LOCALHOST:" + p).upgraded()); // other host
        CHECK(WsClient(port, "http://localhost", "LocalHost:80").upgraded());
        CHECK(WsClient(port, "https://localhost", "localhost:443").upgraded());
        CHECK_FALSE(WsClient(port, "https://localhost", "localhost:80").upgraded());
    }

    SECTION("invalid messages are dropped, the connection stays usable") {
        auto client = WsClient{port, std::nullopt};
        REQUIRE(client.upgraded());
        CHECK(client.waitForText("__ctor"));
        for (auto msg : {R"(not json)", R"([1, 2])", R"({"action": "nope"})",
                         R"({"action": "subscribe", "params": {"0": "x", "1": "chat"}})",
                         R"({"action": "msgFromClient", "params": {"0": 5, "1": {"action": "addText", "params": {"0": "x"}}}})"}) {
            client.sendText(msg);
        }
        client.sendFrame(0x2, R"({"action": "ping", "params": {}})"); // binary
        // each one is answered once: with error(reason), or callFailed for the subscription it names
        client.sendText(R"({"action": "ping", "params": {}})");
        auto answers = std::vector<std::string>{};
        while (auto frame = client.readFrame(2000)) {
            if (frame->second.find(R"("action":"pong")") != std::string::npos) {
                break;
            }
            answers.push_back(frame->second);
        }
        CHECK(answers == std::vector<std::string>{
            R"([{"action":"error","params":{"0":"invalid message"}}])",
            R"([{"action":"error","params":{"0":"invalid message"}}])",
            R"([{"action":"error","params":{"0":"client called invalid function"}}])",
            R"([{"action":"error","params":{"0":"invalid parameter"}}])",
            R"([{"action":"callFailed","params":{"0":5,"1":"unknown subscription 5"}}])",
            R"([{"action":"error","params":{"0":"invalid message"}}])",
        });
        client.sendText(R"({"action": "subscribe", "params": {"0": 0, "1": "chat"}})");
        CHECK(client.waitForText(R"("action":"init")"));
        client.sendText(R"({"action": "ping", "params": {}})");
        CHECK(client.waitForText(R"("action":"pong")"));

        // dropped messages go to the log, client controlled text escaped
        client.sendText("evil\n\x1b[31mline");
        client.sendText(R"({"action": "ping", "params": {}})");
        CHECK(client.waitForText(R"("action":"pong")"));
        CHECK(logged(R"(dropped message "not json")"));
        CHECK(logged(R"(dropped message "evil\x0a\x1b[31mline")"));
        CHECK(logged("dropped binary message"));
    }

    SECTION("connections that do not answer pings are closed") {
        auto silent    = WsClient{port, std::nullopt};
        auto answering = WsClient{port, std::nullopt};
        REQUIRE(silent.upgraded());
        REQUIRE(answering.upgraded());

        auto silentClosed    = std::optional<std::string>{};
        auto answeringClosed = false;
        auto pongs           = 0;
        auto deadline = std::chrono::steady_clock::now() + 1500ms; // 5 ping intervals
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto frame = silent.readFrame(10); frame and frame->first == 0x8) {
                silentClosed = frame->second.substr(2); // close code, then reason
            }
            if (auto frame = answering.readFrame(10)) {
                if (frame->first == 0x9) {
                    answering.sendFrame(0xA, frame->second); // pong
                    ++pongs;
                }
                answeringClosed = answeringClosed or frame->first == 0x8;
            }
        }
        CHECK(silentClosed == "ping timeout");
        CHECK_FALSE(answeringClosed);
        CHECK(pongs >= 3);
        CHECK(openConnections() == 1);
    }

    // let the server notice the closed clients before it is stopped
    auto deadline = std::chrono::steady_clock::now() + 2s;
    while (openConnections() > 0 and std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(openConnections() == 0);
}

TEST_CASE("shutting down with open connections", "[webcom][cndl]") {
    // in a child process: a crash on teardown fails the test instead of ending all tests
    auto ok = succeedsInChild([] {
        auto client = std::optional<WsClient>{}; // stays open until the server is gone
        {
            auto epoll  = simplyfile::Epoll{};
            auto server = cndl::Server{epoll};
            auto port   = freePort();
            for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
                server.listen(host);
            }
            auto chat     = webcom::Controller<Chat>{};
            auto services = webcom::CndlServices{server, "/ws"};
            services.handler.log = {};
            services.registerController("chat", chat);
            auto worker = std::jthread{[&](std::stop_token _stop) {
                while (not _stop.stop_requested()) {
                    epoll.work(1, 20);
                }
            }};
            client.emplace(port, std::nullopt);
            if (not client->upgraded() or not client->waitForText("__ctor")) {
                return false;
            }
            worker.request_stop(); // stop the loop
            worker.join();
            services.removeController("chat");
        } // CndlServices closes all websockets, then the server and the epoll are destroyed

        // the client was told
        while (auto frame = client->readFrame(1000)) {
            if (frame->first == 0x8) {
                return frame->second.substr(2) == "server shutting down";
            }
        }
        return false;
    });
    CHECK(ok);
}

TEST_CASE("websocket connections are handled concurrently with several IO threads", "[webcom][cndl][threads]") {
    using namespace std::chrono_literals;
    auto epoll  = simplyfile::Epoll{};
    auto server = cndl::Server{epoll};
    auto port   = freePort();
    for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
        server.listen(host);
    }
    auto gate     = Gate{};
    auto blocking = webcom::Controller<Blocking>{Blocking{&gate}};
    auto services = std::optional<webcom::CndlServices>{std::in_place, server, "/ws"};
    services->handler.log = {};
    services->registerController("blocking", blocking);
    auto openConnections = [&] {
        auto g = std::lock_guard{services->handler.mutex};
        return services->handler.cndlUserData.size();
    };

    // two IO threads, stopped (and joined) before anything else is destroyed
    auto worker = [&](std::stop_token _stop) {
        while (not _stop.stop_requested()) {
            epoll.work(1, 20);
        }
    };
    auto workers = std::array{std::jthread{worker}, std::jthread{worker}};

    auto a = std::optional<WsClient>{std::in_place, port, std::nullopt};
    auto b = WsClient{port, std::nullopt};
    REQUIRE(a->waitForText("__ctor"));
    REQUIRE(b.waitForText("__ctor"));
    a->sendText(R"({"action": "subscribe", "params": {"0": 0, "1": "blocking"}})");
    REQUIRE(a->waitForText("msgToClient"));
    a->sendText(R"({"action": "msgFromClient", "params": {"0": 0, "1": {"action": "block", "params": {}}}})");
    gate.waitEntered();

    // the other connection is served meanwhile (by the other IO thread)
    b.sendText(R"({"action": "ping", "params": {}})");
    CHECK(b.waitForText(R"("action":"pong")"));

    auto released = std::atomic<bool>{false};
    auto release  = std::jthread{[&] {
        std::this_thread::sleep_for(100ms);
        released = true;
        gate.release();
    }};
    SECTION("a connection closed during a running message is destroyed after it") {
        a.reset();
        auto deadline = std::chrono::steady_clock::now() + 2s;
        while (openConnections() > 1 and std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        CHECK(openConnections() == 1);
        release.join(); // the view is destroyed once 'block' returned
    }
    SECTION("destroying CndlServices waits for running messages") {
        services.reset(); // closes the connections, destroys their views once 'block' returned
        CHECK(released);  // so it can only return after the release (independent of timing)
        release.join();
    }
    for (auto& w : workers) {
        w.request_stop();
        w.join();
    }
    if (services) {
        services->removeController("blocking");
    }
}

TEST_CASE("only listed hosts are accepted", "[webcom][cndl]") {
    auto epoll  = simplyfile::Epoll{};
    auto server = cndl::Server{epoll};
    auto port   = freePort();
    for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
        server.listen(host);
    }
    auto services = webcom::CndlServices{server, "/ws"};
    services.handler.allowedHosts = {"localhost", "127.0.0.1:" + std::to_string(port), "[::1]"};
    auto worker = std::jthread{[&](std::stop_token _stop) {
        while (not _stop.stop_requested()) {
            epoll.work(1, 20);
        }
    }};
    auto p = ":" + std::to_string(port);

    CHECK(WsClient(port, std::nullopt).upgraded());                                    // 127.0.0.1:port
    CHECK(WsClient(port, "http://LocalHost" + p, "LocalHost" + p).upgraded());          // any port, any case
    CHECK(WsClient(port, std::nullopt, "localhost").upgraded());
    CHECK(WsClient(port, std::nullopt, "[::1]" + p).upgraded());
    CHECK_FALSE(WsClient(port, std::nullopt, "127.0.0.1:1").upgraded());               // other port
    CHECK_FALSE(WsClient(port, "http://evil.example" + p, "evil.example" + p).upgraded()); // DNS rebinding
    CHECK_FALSE(WsClient(port, std::nullopt, "localhost.evil.example").upgraded());
    CHECK_FALSE(WsClient(port, std::nullopt, "[::2]" + p).upgraded());
}

TEST_CASE("CndlServices destroyed with open connections", "[webcom][cndl]") {
    using namespace std::chrono_literals;
    auto epoll  = simplyfile::Epoll{};
    auto server = cndl::Server{epoll};
    auto port   = freePort();
    for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
        server.listen(host);
    }
    auto worker = std::jthread{[&](std::stop_token _stop) {
        while (not _stop.stop_requested()) {
            epoll.work(1, 20);
        }
    }};
    auto client   = WsClient{port, std::nullopt};
    auto services = std::make_unique<webcom::CndlServices>(server, "/ws");
    auto client2  = WsClient{port, std::nullopt};
    REQUIRE(client2.upgraded());
    REQUIRE(client2.waitForText("__ctor"));
    CHECK_FALSE(client.upgraded()); // connected before the route existed

    services.reset();
    // data that arrives after the close must not reach the destroyed CndlServices
    client2.sendText(R"({"action": "ping", "params": {}})");
    auto closeFrame = std::optional<std::pair<int, std::string>>{};
    do {
        closeFrame = client2.readFrame(2000);
    } while (closeFrame and closeFrame->first != 0x8);
    REQUIRE(closeFrame);
    CHECK(closeFrame->second.substr(0, 2) == std::string{"\x03\xe9"}); // 1001 going away
    std::this_thread::sleep_for(100ms);
}

TEST_CASE("a connection that can not be opened is closed properly", "[webcom][cndl]") {
    using namespace std::chrono_literals;
    auto epoll  = simplyfile::Epoll{};
    auto server = cndl::Server{epoll};
    auto port   = freePort();
    for (auto const& host : simplyfile::getHosts("127.0.0.1", std::to_string(port))) {
        server.listen(host);
    }
    auto services = webcom::CndlServices{server, "/ws"};
    services.removeController("services"); // every new connection fails to subscribe to it
    auto worker = std::jthread{[&](std::stop_token _stop) {
        while (not _stop.stop_requested()) {
            epoll.work(1, 20);
        }
    }};

    auto client = WsClient{port, std::nullopt};
    REQUIRE(client.upgraded());
    auto frame = client.readFrame(2000);
    REQUIRE(frame);
    CHECK(frame->first == 0x8);                                   // a websocket close, not an http response
    CHECK(frame->second.substr(0, 2) == std::string{"\x03\xf3"}); // 1011 unexpected error
}
