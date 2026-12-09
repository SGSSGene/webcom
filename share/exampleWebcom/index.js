// SPDX-FileCopyrightText: 2024 Simon Gene Gottlieb
// SPDX-License-Identifier: CC0-1.0
function initChat(adapter) {
    let msgsTag  = document.getElementById("msgs");

    let inputTag  = document.getElementById("input");
    inputTag.onkeyup =  function(event) {
        if (event.key === "Enter") {
            event.preventDefault();
            if (inputTag.value == "exit") {
                adapter.unsubscribe();
            } else {
                adapter.call.addText(inputTag.value);
            }
            inputTag.value = "";
        }
    };
    let onAddMessage = function(msg) {
        let tag = document.createElement("div");
        tag.textContent = msg;
        msgsTag.appendChild(tag);
    }

    // methods that are called by the server
    adapter.methods = {
        init: function(list) {
            // replaces what is shown: messages that arrived before 'init' are part of 'list'
            msgsTag.replaceChildren();
            if (list) {
                for (let entry of list) {
                    onAddMessage(entry);
                }
            }
        },
        addMsg: function(msg) {
            onAddMessage(msg);
        }
    };
}

function connectReadValue(adapter) {
    let tag  = document.getElementById("widget/readValue");

    // methods that are called by the server
    adapter.methods = {
        init: function(value) {
            tag.textContent = value;
        },
        setValue: function(value) {
            tag.textContent = value;
        }
    };
}

function connectReadAndWriteValue(adapter) {
    let tagText  = document.getElementById("widget/readAndWriteValue/Text");
    let tagInput  = document.getElementById("widget/readAndWriteValue/Input");

    tagInput.oninput = function() {
        tagInput.setCustomValidity("");
    };
    tagInput.onkeyup =  function(event) {
        if (event.key === "Enter") {
            event.preventDefault();
            // the server expects a non-negative whole number (size_t), anything else would be rejected
            let text  = tagInput.value.trim();
            let value = Number(text);
            if (!/^\d+$/.test(text) || !Number.isSafeInteger(value)) {
                tagInput.setCustomValidity("please enter a non-negative whole number");
                tagInput.reportValidity();
                return;
            }
            adapter.call.setValue(value);
            tagInput.value = "";
        }
    };

    // methods that are called by the server
    adapter.methods = {
        init: function(value) {
            tagText.textContent = value;
        },
        setValue: function(value) {
            tagText.textContent = value;
        }
    };
}



window.onload = function() {
    // wss:// for pages served via https (a https page may not open a ws:// connection)
    let scheme = window.location.protocol === "https:" ? "wss://" : "ws://";
    let webcom = connectWebcom(scheme + window.location.host + "/ws");
    webcom.onCTor = () => {
        connectReadValue(webcom.subscribe("readValue"));
        connectReadAndWriteValue(webcom.subscribe("readAndWriteValue"));

        initChat(webcom.subscribe("chat"));
    };
}
