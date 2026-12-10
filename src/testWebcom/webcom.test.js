// SPDX-FileCopyrightText: 2026 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0

// Tests of the browser client share/webcom/webcom.js, run with `node --test` (no dependencies).
// webcom.js is loaded into a fresh context with a fake WebSocket, fake timers and a captured console.
const test   = require('node:test');
const assert = require('node:assert/strict');
const fs     = require('node:fs');
const path   = require('node:path');
const vm     = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../../share/webcom/webcom.js'), 'utf8');

function load() {
    const env = {sockets: [], timers: [], console: []};

    class FakeWebSocket {
        static CONNECTING = 0;
        static OPEN       = 1;
        static CLOSING    = 2;
        static CLOSED     = 3;
        constructor(url) {
            this.url        = url;
            this.readyState = FakeWebSocket.CONNECTING;
            this.sent       = [];
            env.sockets.push(this);
        }
        send(text) {
            // a browser would not deliver it
            assert.equal(this.readyState, FakeWebSocket.OPEN, 'send on a socket that is not open');
            this.sent.push(JSON.parse(text));
        }
        close() { this.readyState = FakeWebSocket.CLOSING; }

        // driven by the tests, as the browser would
        open()                 { this.readyState = FakeWebSocket.OPEN; this.onopen({}); }
        receive(calls)         { this.onmessage({data: JSON.stringify(calls)}); }
        closedByServer()       { this.readyState = FakeWebSocket.CLOSED; this.onclose({}); }
        sentActions()          { return this.sent.map(m => m.action); }
    }

    const record = (level) => (...args) => env.console.push([level, args.map(String).join(' ')]);
    const context = vm.createContext({
        WebSocket:     FakeWebSocket,
        JSON,
        Object,
        Error,
        console:       {log: record('log'), warn: record('warn'), error: record('error')},
        setInterval:   (f, ms) => { env.timers.push({f, ms, active: true}); return env.timers.length - 1; },
        clearInterval: (id) => { if (env.timers[id]) env.timers[id].active = false; },
    });
    vm.runInContext(source + '\n;this.connectWebcom = connectWebcom;', context);
    env.connectWebcom = context.connectWebcom;
    return env;
}

// the server's first message on a new connection
const servicesCtor = {action: '__ctor', params: {'0': ['msgFromClient', 'ping', 'subscribe', 'unsubscribe']}};
const msgToClient  = (id, calls) => ({action: 'msgToClient', params: {'0': id, '1': calls}});

// a connection with one subscription to "chat", whose view offers 'addText'
function connectedChat(env, methods = {}) {
    const webcom = env.connectWebcom('ws://host/ws');
    const ws = env.sockets[0];
    let chat;
    webcom.onCTor = () => {
        chat = webcom.subscribe('chat');
        chat.methods = methods;
    };
    ws.open();
    ws.receive([servicesCtor]);
    ws.receive([msgToClient(0, [{action: '__ctor', params: {'0': ['addText']}}])]);
    return {webcom, ws, chat};
}

test('subscribe, receive calls from the server and call the server', () => {
    const env = load();
    const received = [];
    let ready = 0;
    const {ws, chat} = connectedChat(env, {
        __ctor: () => ++ready,
        init:   (list) => received.push(['init', list]),
        addMsg: (msg) => received.push(['addMsg', msg]),
    });
    assert.deepEqual(ws.sent[0], {action: 'subscribe', params: {'0': 0, '1': 'chat'}});
    assert.equal(ready, 1);
    assert.equal(typeof chat.call.addText, 'function');

    // several calls in one message are all dispatched
    ws.receive([msgToClient(0, [{action: 'init', params: {'0': ['a', 'b']}}, {action: 'addMsg', params: {'0': 'c'}}])]);
    assert.deepEqual(received, [['init', ['a', 'b']], ['addMsg', 'c']]);

    chat.call.addText('hi');
    assert.deepEqual(ws.sent.at(-1), {action: 'msgFromClient', params: {'0': 0, '1': {action: 'addText', params: {'0': 'hi'}}}});
});

test('an adapter without methods does not break the client', () => {
    const env = load();
    const webcom = env.connectWebcom('ws://host/ws');
    const ws = env.sockets[0];
    let chat;
    webcom.onCTor = () => { chat = webcom.subscribe('chat'); }; // no chat.methods assigned
    ws.open();
    ws.receive([servicesCtor]);
    ws.receive([msgToClient(0, [{action: '__ctor', params: {'0': ['addText']}}])]);
    assert.equal(typeof chat.call.addText, 'function');
    ws.receive([msgToClient(0, [{action: 'init', params: {'0': 1}}])]);
    assert.deepEqual(env.console, [['warn', "webcom: server called unknown method 'init'"]]);
});

test('unsubscribe stops the dispatch to the adapter', () => {
    const env = load();
    const calls = [];
    const {ws, chat} = connectedChat(env, {addMsg: (m) => calls.push(m)});
    chat.unsubscribe();
    assert.deepEqual(ws.sent.at(-1), {action: 'unsubscribe', params: {'0': 0}});
    ws.receive([msgToClient(0, [{action: 'addMsg', params: {'0': 'late'}}])]);
    assert.deepEqual(calls, []);
    assert.deepEqual(env.console, [['warn', 'webcom: message for unknown subscription 0']]);
});

test('the keep-alive ping is sent while open and silent', () => {
    const env = load();
    const {ws} = connectedChat(env);
    const timer = env.timers.find(t => t.active);
    assert.equal(timer.ms, 10000);
    timer.f();
    assert.equal(ws.sentActions().at(-1), 'ping');
    ws.receive([{action: 'pong', params: {}}]);
    assert.deepEqual(env.console, []);
});

test('after the connection closed, calls throw and close handlers run once', () => {
    const env = load();
    let adapterClosed = 0, connectionClosed = 0;
    const webcom = env.connectWebcom('ws://host/ws', () => ++connectionClosed);
    const ws = env.sockets[0];
    let chat;
    webcom.onCTor = () => {
        chat = webcom.subscribe('chat');
        chat.methods = {onclose: () => ++adapterClosed};
    };
    ws.open();
    ws.receive([servicesCtor]);
    ws.receive([msgToClient(0, [{action: '__ctor', params: {'0': ['addText']}}])]);
    const timer = env.timers.find(t => t.active);

    webcom.close();                                   // CLOSING
    assert.throws(() => chat.call.addText('x'), /connection is closed, can not call 'addText'/);
    const sent = ws.sent.length;
    timer.f();                                        // the ping timer stays quiet while closing
    assert.equal(ws.sent.length, sent);

    ws.closedByServer();                              // CLOSED, 'close' event
    assert.throws(() => chat.call.addText('x'), /connection is closed/);
    assert.equal(timer.active, false);
    assert.equal(adapterClosed, 1);
    assert.equal(connectionClosed, 1);
});

test('a websocket error is reported, close handling is left to the close event', () => {
    const env = load();
    let connectionClosed = 0;
    env.connectWebcom('ws://host/ws', () => ++connectionClosed);
    const ws = env.sockets[0];
    ws.onerror({type: 'error'});
    assert.equal(connectionClosed, 0);
    assert.equal(env.console.length, 1);
    assert.equal(env.console[0][0], 'error');
    ws.closedByServer();
    assert.equal(connectionClosed, 1);
});

test('a failed subscription is dropped and reported to onerror', () => {
    const env = load();
    const errors = [];
    const webcom = env.connectWebcom('ws://host/ws');
    const ws = env.sockets[0];
    let chat;
    webcom.onCTor = () => {
        chat = webcom.subscribe('chat');
        chat.methods = {onerror: (text) => errors.push(text)};
    };
    ws.open();
    ws.receive([servicesCtor]);
    ws.receive([{action: 'subscribeFailed', params: {'0': 0, '1': 'unknown service "chat"'}}]);
    assert.deepEqual(errors, ['subscription failed: unknown service "chat"']);
    assert.equal(0 in webcom.dispatcher, false);
    assert.deepEqual(env.console, []);
});

test('a failed call is reported to onerror, or to the console without one', () => {
    const env = load();
    const errors = [];
    const {webcom, ws, chat} = connectedChat(env, {onerror: (text) => errors.push(text)});
    ws.receive([{action: 'callFailed', params: {'0': 0, '1': 'invalid parameter'}}]);
    assert.deepEqual(errors, ['call failed: invalid parameter']);
    assert.equal(0 in webcom.dispatcher, true); // the subscription stays

    chat.methods = {};
    ws.receive([{action: 'callFailed', params: {'0': 0, '1': 'internal error'}}]);
    ws.receive([{action: 'callFailed', params: {'0': 9, '1': 'unknown subscription 9'}}]);
    assert.deepEqual(env.console, [['error', 'webcom: call failed: internal error'],
                                   ['error', 'webcom: call failed: unknown subscription 9']]);
});

test('several calls in one top-level message are all dispatched', () => {
    const env = load();
    const {webcom, ws} = connectedChat(env);
    let pongs = 0;
    webcom.methods.pong = () => ++pongs;
    ws.receive([{action: 'pong', params: {}}, {action: 'pong', params: {}}]);
    assert.equal(pongs, 2);
});

test('the server can only call own methods, not prototype members or local handlers', () => {
    const env = load();
    let closed = 0, errors = 0;
    const {ws} = connectedChat(env, {onclose: () => ++closed, onerror: () => ++errors});
    for (const action of ['toString', 'constructor', '__proto__', 'hasOwnProperty', 'onclose', 'onerror']) {
        ws.receive([msgToClient(0, [{action, params: {}}])]);
    }
    assert.equal(closed, 0);
    assert.equal(errors, 0);
    assert.equal(env.console.length, 6);
    assert.ok(env.console.every(([level, text]) => level === 'warn' && text.startsWith('webcom: server called unknown method')));
});

test('subscribe before the connection is ready gives a clear error', () => {
    const env = load();
    const webcom = env.connectWebcom('ws://host/ws');
    assert.throws(() => webcom.subscribe('chat'), /before the connection is ready, subscribe in onCTor/);
    assert.equal(Object.keys(webcom.dispatcher).length, 0);

    // nothing was registered, the first real subscription gets id 0
    const ws = env.sockets[0];
    ws.open();
    ws.receive([servicesCtor]);
    webcom.subscribe('chat');
    assert.deepEqual(ws.sent.at(-1), {action: 'subscribe', params: {'0': 0, '1': 'chat'}});
});

test('a subscription closed by the server is dropped and its onclose called once', () => {
    const env = load();
    let closed = 0, connectionClosed = 0;
    const webcom = env.connectWebcom('ws://host/ws', () => ++connectionClosed);
    const ws = env.sockets[0];
    webcom.onCTor = () => {
        const chat = webcom.subscribe('chat');
        chat.methods = {onclose: () => ++closed};
    };
    ws.open();
    ws.receive([servicesCtor]);
    ws.receive([{action: 'unsubscribed', params: {'0': 0}}]);
    assert.equal(closed, 1);
    assert.equal(0 in webcom.dispatcher, false);

    ws.closedByServer(); // not called again for the closed subscription
    assert.equal(closed, 1);
    assert.equal(connectionClosed, 1);
    assert.deepEqual(env.console, []);
});

test('subscription ids of the server only match own subscriptions, not prototype members', () => {
    const env = load();
    const {ws} = connectedChat(env);
    ws.receive([msgToClient('constructor', [{action: 'addMsg', params: {'0': 'x'}}])]);
    ws.receive([{action: 'callFailed', params: {'0': 'toString', '1': 'nope'}}]);
    ws.receive([{action: 'unsubscribed', params: {'0': '__proto__'}}]);
    assert.deepEqual(env.console, [['warn', 'webcom: message for unknown subscription constructor'],
                                   ['error', 'webcom: call failed: nope']]);
});

test('a message the server dropped is reported on the console', () => {
    const env = load();
    const {ws} = connectedChat(env);
    ws.receive([{action: 'error', params: {'0': 'invalid message'}}]);
    assert.deepEqual(env.console, [['error', 'webcom: server dropped a message: invalid message']]);
});

test('errors no adapter handles go to webcom.onerror', () => {
    const env = load();
    const {webcom, ws} = connectedChat(env);
    const errors = [];
    webcom.onerror = (text) => errors.push(text);
    ws.receive([{action: 'error', params: {'0': 'invalid message'}}]);
    ws.receive([{action: 'callFailed', params: {'0': 0, '1': 'nope'}}]);    // the chat has no methods.onerror
    ws.receive([{action: 'callFailed', params: {'0': 9, '1': 'unknown'}}]); // no such subscription
    assert.deepEqual(errors, ['server dropped a message: invalid message', 'call failed: nope', 'call failed: unknown']);
    assert.deepEqual(env.console, []);
});
