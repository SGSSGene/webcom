<!--
    SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
    SPDX-License-Identifier: CC0-1.0
-->

# webcom

Helper classes to build model–view–controller applications with a C++ backend and an HTML/JavaScript frontend.
The server keeps the model; every browser connection gets its own *view* onto it. Views and browsers call each
other's methods by name over a websocket (served by [cndl](https://github.com/SGSSGene/cndl)).

## Building

Requires CMake ≥ 3.31 and a C++26 compiler. Dependencies are fetched with CPM (see `cpmpack.json`).

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build
```

| Option                  | Default            | Meaning                                                               |
|-------------------------|--------------------|-----------------------------------------------------------------------|
| `WEBCOM_BUILD_TEST`     | top level project  | build the tests (`testWebcom`)                                        |
| `WEBCOM_BUILD_DEMO`     | top level project  | build the examples `exampleWebcom` and `exampleWebcom2`               |
| `WEBCOM_USE_REFLECTION` | `OFF`              | use C++26 reflection (`-freflection`), enables `registerAllMethods()` |

The tests are additionally built in the other reflection mode (`testWebcomReflection` /
`testWebcomNoReflection`) when possible. `exampleWebcom` serves a demo page at `http://127.0.0.1:8080/`,
`exampleWebcom2` prints the messages of a client connection driven by hand (the protocol, without a websocket); it
also runs as a test.

## Server side

A model is any type with a nested `View`, derived from `webcom::View`, that takes the model in its constructor:

```cpp
#include <webcom/webcom.h>

struct Chat : channel::value_mutex<std::vector<std::string>> {
    struct View : webcom::View {
        Chat& chat;

        View(Chat& _chat) : chat{_chat} {
            registerMethod("addText", &View::addText); // callable by the browser
            auto [g, list] = *chat;
            callBack("init", *list);                    // only this browser
        }

        void addText(std::string str) {
            auto [g, list] = *chat;                     // store and send under one lock
            list->push_back(str);
            callAll("addMsg", str);                     // all browsers
        }
    };
};
```

- Methods callable by the browser are registered with `registerMethod(name, &View::method)` (member functions,
  lambdas and other callables), via a `static constexpr void reflect(auto& visitor)` that calls
  `visitor(name, &View::method)`, or, with `WEBCOM_USE_REFLECTION`, all plain member functions at once with
  `registerAllMethods()`. Their return values are ignored, the browser gets nothing back: answer with `callBack`.
  The browser gets the list of methods once, after the view's constructor: `registerMethod` and `removeMethod` (e.g.
  to hide a method of `registerAllMethods()`) can only be used in the constructor, later they throw `std::logic_error`.
- Browser methods are called with `callBack` (this connection), `callAll` (all connections), `callOthers` (all but
  this one) or several at once with `bulkCall().add(...).add(...).sendAll()`.
- A view receives `callAll`/`callOthers` from the moment it is created, before its constructor took the snapshot of
  the model, so e.g. `addMsg` can arrive before `init`. Change the model and send under its lock (as `addText` above)
  and let the browser's `init` replace what it shows: then nothing is missed or shown twice.
- Parameters are converted with [fon](https://github.com/SGSSGene/flattensObjectsNeatly). Calls with the wrong
  number of parameters or values of the wrong type (also inside containers and structs, and integers out of range)
  are rejected.

A `webcom::Controller<Model>` owns the model and creates the views; `CndlServices` publishes controllers under a name
on a websocket route:

```cpp
auto epoll        = simplyfile::Epoll{};
auto server       = cndl::Server{epoll};
auto cndlServices = webcom::CndlServices{server, "/ws"}; // a regular expression matching the whole path

auto chat = webcom::Controller<Chat>{};
cndlServices.registerController("chat", chat);

chat->addText("hello from the server");   // a view without a browser, for calls from the server side

// server.listen(...) and run epoll.work() in a loop, see src/exampleWebcom

cndlServices.removeController("chat");    // closes all subscriptions onto "chat"
```

`Controller<Model&>` uses a model that lives elsewhere. Ready-made models are in `webcom/widget/all.h`:
`ReadValue<T>` (set by the server, shown by the browser) and `ReadAndWriteValue<T>` (set by both).

### Lifetime

Views must not outlive their controller. `removeController(name)` closes every subscription onto that controller
(the browsers are told with `unsubscribed(id)`, their adapter's `methods.onclose` is called); after it returned the
controller may be destroyed. Called from a method of one of that controller's own views (e.g. a "close this room"
command), it would destroy the running view: it throws `std::logic_error` instead and changes nothing. The same
holds when called from the constructor of one of its views or from the destructor of any view. Removing
*other* controllers from a view's methods or constructor is fine. `CndlServices` must not outlive its `cndl::Server`.

A view created directly with `Services::subscribe(name, send)` (e.g. for a non-websocket transport) is not tracked:
`removeController` does not close it, destroy it before removing its controller. Destroying a `Controller` that is
still registered or still has open views prints an error and terminates the program (`std::terminate`), instead of
leaving dangling views behind; declare controllers before the `Services`/`CndlServices` they are registered at, so
they are destroyed after it.

To shut down, stop the loop and destroy `CndlServices` (it closes all websockets, the browsers get "server shutting
down"), then the server and the epoll. `src/exampleWebcom` stops this way on Ctrl+C.

### Settings

The settings `cndlServices.handler.allowedOrigins`, `allowedHosts`, `pingInterval`, `pingTimeout`, `log` and
`cndlServices.maxSubscriptions` are plain members read without synchronisation: set them before the thread running
`epoll.work()` starts (or from that thread), not while connections are being handled.

### Threads

Only the called view is locked while it executes a client call: each view (and each connection) handles one call at a
time, different views run concurrently when `epoll.work()` runs on several threads. With a single thread running
`epoll.work()` (as above and in the examples) everything runs one after another: a slow method blocks all
connections, including their pings. Run `epoll.work()` on several threads (e.g. a few `std::jthread`s calling it in a
loop), then a slow method only delays the calls of its own connection. Views of the same controller share the
model, protect it (e.g. with a `channel::value_mutex`, as `Chat` above), also against calls from the server side
(`callAll`, `chat->addText(...)` from another thread). `handler.log` may be called from several threads at once.

`unsubscribe` and `removeController` wait for a call that is running on an affected view, and for an affected view
that is still being constructed. A view method that removes a controller therefore waits for calls on that
controller's views; two views that remove each other's controllers at the same time deadlock.

### Origin check

Websocket upgrades from foreign web pages are rejected (cross-site websocket hijacking): a browser request is
accepted if its `Origin` matches the `Host` the page was served from, or if it is listed in
`cndlServices.handler.allowedOrigins` (e.g. `"https://example.com"`). Requests without `Origin` (non-browser clients)
are accepted.

This does not protect against DNS rebinding: a foreign page whose domain is made to resolve to the server (e.g. to
`127.0.0.1`) sends a matching `Origin` and `Host`. Servers that are reachable only locally or under known names should
list them in `cndlServices.handler.allowedHosts` (e.g. `{"localhost", "127.0.0.1"}`, an entry without port matches
any port); then every request with another `Host` is rejected. It is empty by default (any `Host`).

### Logging

Connection events and dropped client messages are passed to `cndlServices.handler.log` (a
`std::function<void(std::string_view)>`, default: print to stderr); client controlled text is escaped and truncated.
Set it to an empty function to disable logging.

### Dead connections

Every connection is pinged (websocket ping) every `cndlServices.handler.pingInterval` (default 10 s). A connection
that does not answer within `cndlServices.handler.pingTimeout` (default 5 s, capped to half the interval) is closed
and its views are destroyed. The timeout is extended as long as the browser keeps taking the data sent to it (the
answer waits behind it, e.g. a large message), so it is not a hard limit. Browsers answer pings automatically. A
`pingInterval` of `0` disables this.

## Browser side

```html
<script src="webcom/webcom.js"></script>
```

```js
let scheme = window.location.protocol === "https:" ? "wss://" : "ws://"; // https pages need wss://
let webcom = connectWebcom(scheme + window.location.host + "/ws", onClose);
webcom.onerror = (text) => { ... };          // errors no adapter handles (default: console.error)
webcom.onCTor = () => {                      // connection is ready
    let chat = webcom.subscribe("chat");
    chat.methods = {                         // called by the server
        __ctor: () => { chat.call.addText("hello"); },  // chat.call is ready
        init:   (list) => { ... },
        addMsg: (msg) => { ... },
        onclose: () => { ... },              // connection or subscription closed
        onerror: (text) => { ... },          // subscription or a call failed (default: webcom.onerror)
    };
    // later: chat.unsubscribe(); webcom.close();
};
```

`adapter.call.<name>(...)` exists for every method the view registered, once the view's `__ctor` arrived. Once the
connection is closing or closed, every `adapter.call.<name>(...)` throws an `Error`; `methods.onclose` of each adapter
and the `onClose` callback passed to `connectWebcom` tell when that happens. `methods.onclose` is also called when the
server closes the subscription (e.g. `removeController`). Errors reported by the server go to `methods.onerror` of the
subscription they belong to; `webcom.onerror` gets the others (e.g. a message the server dropped, `error(reason)`)
and those of subscriptions without `methods.onerror`.

## Protocol

All messages are JSON. Parameters are objects with the keys `"0"`, `"1"`, …

- Browser → server: one call, `{"action": "<name>", "params": {"0": ..., ...}}`.
- Server → browser: an array of calls, `[{"action": "<name>", "params": {...}}, ...]`.

Every connection is a view onto the built-in `services` controller, which provides:

| Call (browser → server)               | Meaning                                                         |
|---------------------------------------|-----------------------------------------------------------------|
| `subscribe(id, serviceName)`          | open a view onto a registered controller under a client chosen `id` |
| `unsubscribe(id)`                     | close it                                                        |
| `msgFromClient(id, call)`             | forward `call` (`{"action", "params"}`) to the view `id`        |
| `ping()`                              | answered with `pong()`                                          |

A connection may have at most `maxSubscriptions` (default 1000) subscriptions. The server forwards everything a
subscribed view sends as `msgToClient(id, [calls...])`, and tells the client with `unsubscribed(id)` when it closes a
subscription itself (`removeController`). A failed `subscribe` is answered with `subscribeFailed(id, reason)` (the
subscription does not exist), a failed `msgFromClient` with `callFailed(id, reason)`, any other dropped message
(invalid JSON, a binary message, unknown action, wrong parameters) with `error(reason)`. The reason is the message of
a `webcom::ClientError` (thrown by webcom for invalid requests, view methods may throw it as well), other exceptions
are reported as `"internal error"`. Every new view first sends the calls of its constructor (e.g. `init`) and then
`__ctor(names)`, the sorted list of methods it accepts.

## License

The library (`src/webcom`, `share/webcom`) is licensed under AGPL-3.0-or-later, the examples, tests and build files
under CC0-1.0; see `LICENSES/` and the SPDX headers of the files.
