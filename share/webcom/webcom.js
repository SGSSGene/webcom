// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: AGPL-3.0-or-later
let connectWebcom = function(url, _onClose) {
    let rObj = {};

    let onClose = function() {
        for (const value of Object.values(rObj.dispatcher)) {
            if (value.methods?.onclose != null) {
                value.methods.onclose();
            }
        }
        if (_onClose) {
            _onClose();
        }
    }

    rObj.id = 0;
    rObj.ws = new WebSocket(url);
    rObj.dispatcher = {};
    rObj.ws.binaryType = 'arraybuffer';
    rObj.isOpen = false;
    rObj.ws.onopen = function(evt) {
        rObj.isOpen = true;
    }

    // methods called by the client itself, never by the server
    const localMethods = ['onclose', 'onerror'];

    let dispatch = function(_node, _adapter) {
        let action  = _node.action;
        let params = [];
        for (let i in _node.params) {
            params.push(_node.params[i]);
        }
        if (action == '__ctor') {
            _adapter.__ctor(...params);
        } else if (Object.hasOwn(_adapter.methods, action) && !localMethods.includes(action)
                   && typeof _adapter.methods[action] === 'function') {
            _adapter.methods[action](...params);
        } else {
            console.warn("webcom: server called unknown method '" + action + "'");
        }
    };

    rObj.ws.onmessage = function(evt) {
        if (evt.data) {
            let text = evt.data;
            // an array of calls (several, e.g. from a bulkCall)
            for (let node of JSON.parse(text)) {
                dispatch(node, rObj);
            }
        }
    }
    rObj.ws.onclose = function(evt) {
        rObj.isOpen = false;
        clearInterval(rObj.pingInterval);
        onClose();
    }
    rObj.ws.onerror = function(evt) {
        // 'close' always follows 'error', onClose is called from there
        console.error("webcom: websocket error", evt);
    }
    let sendRaw = function(msg) {
        // a closed connection never opens again, queuing the message would lose it silently
        if (rObj.ws.readyState === WebSocket.CLOSING || rObj.ws.readyState === WebSocket.CLOSED) {
            let action = msg.params?.["1"]?.action ?? msg.action; // the adapter's call inside msgFromClient
            throw new Error("webcom: connection is closed, can not call '" + action + "'");
        }
        // open: every call function is created by a __ctor that arrived over the open socket
        rObj.ws.send(JSON.stringify(msg));
    }

    let register__ctor = function(adapter, methodNames, send) {
        adapter.call = {};
        for (let n of methodNames) {
            adapter.call[n] = function() {
                send(n, arguments);
            };
        }
        if (adapter.methods.__ctor) {
            adapter.methods.__ctor();
        }
    };
    rObj.subscribe = function(serviceName) {
        if (rObj.call === undefined) {
            throw new Error("webcom: can not subscribe to '" + serviceName + "' before the connection is ready, subscribe in onCTor");
        }
        let adapter = {methods: {}};
        adapter.__ctor = function(methodNames) {
            register__ctor(adapter, methodNames, function(n, params) {
                sendRaw({
                    action: "msgFromClient",
                    params: {"0": adapter.id, "1": {
                        action: n,
                        params: params
                    }}
                });
            });
        };
        adapter.id = rObj.id++;
        adapter.unsubscribe = function() {
            delete rObj.dispatcher[adapter.id];
            rObj.call.unsubscribe(adapter.id);
        };
        rObj.dispatcher[adapter.id] = adapter;
        rObj.call.subscribe(adapter.id, serviceName);
        return adapter;
    }
    rObj.close = function() {
        rObj.ws.close();
    }

    rObj.__ctor = function(methodNames) {
        register__ctor(rObj, methodNames, function(n, params) {
            sendRaw({
                action: n,
                params: params
            });
        });
    };

    // errors of the server go to methods.onerror of the adapter, else to webcom.onerror (also those that belong to no
    // subscription), else to the console
    let reportError = function(adapter, text) {
        if (adapter?.methods?.onerror != null) {
            adapter.methods.onerror(text);
        } else if (rObj.onerror != null) {
            rObj.onerror(text);
        } else {
            console.error("webcom: " + text);
        }
    };

    // the adapter of a subscription id sent by the server (only own entries, never prototype members)
    let adapterOf = function(id) {
        return Object.hasOwn(rObj.dispatcher, id) ? rObj.dispatcher[id] : undefined;
    };

    rObj.methods = {
        __ctor: function() {
            rObj.pingInterval = setInterval(function() {
                if (rObj.ws.readyState === WebSocket.OPEN) {
                    rObj.call.ping()
                }
            }, 10000)
            if (rObj.onCTor){
                rObj.onCTor();
            }
        },
        msgToClient: function(id, list) {
            let adapter = adapterOf(id);
            if (adapter !== undefined) {
                for (let e of list) {
                    dispatch(e, adapter);
                }
            } else {
                console.warn("webcom: message for unknown subscription " + id);
            }
        },
        pong: function() {
            // answer to the keep-alive ping, nothing to do
        },
        unsubscribed: function(id) {
            // the server closed the subscription (e.g. its controller was removed)
            let adapter = adapterOf(id);
            delete rObj.dispatcher[id];
            if (adapter?.methods?.onclose != null) {
                adapter.methods.onclose();
            }
        },
        subscribeFailed: function(id, reason) {
            let adapter = adapterOf(id);
            delete rObj.dispatcher[id];
            reportError(adapter, "subscription failed: " + reason);
        },
        error: function(reason) {
            // the server dropped a message that belongs to no subscription
            reportError(undefined, "server dropped a message: " + reason);
        },
        callFailed: function(id, reason) {
            reportError(adapterOf(id), "call failed: " + reason);
        }
    };
    return rObj;
};
