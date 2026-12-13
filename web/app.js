"use strict";

const el = (id) => document.getElementById(id);
const OP = { sync: 0x09, edit: 0x03, list: 0x16, boards: 0x17, redeem: 0x33, error: 0xFF };
const boardUpdates = new Set([2, 3, 4, 5, 6, 7, 8, 0x11, 0x12, 0x13, 0x15]);
const drafts = new Map();
const format = new TextEncoder();
const share = /^\/board\/([1-9][0-9]{0,9})$/.exec(location.pathname);
let target = share ? Number(share[1]) : 0;
let invitation = new URLSearchParams(location.hash.slice(1)).get("invite") || "";
if (!/^[a-f0-9]{64}$/.test(invitation)) invitation = "";
if (location.hash) history.replaceState({}, "", location.pathname);
let session = null;
let socket = null;
let reconnect = null;
let reconnectDelay = 750;
let board = null;
let selected = 0;
let available = [];
let syncing = false;
let wantedRevision = 0;

function status(text) { el("status").textContent = text; }
function online() { return socket?.readyState === WebSocket.OPEN; }
function send(op, body) {
    if (!online()) return false;
    socket.send(JSON.stringify({op, body}));
    return true;
}
function editable() { return board?.role === "editor" || board?.role === "owner"; }
function key(card) { return JSON.stringify([session?.name, board.boardID, board.createdAt, card.cardID]); }
function getCard() { return board?.cards.find((card) => card.cardID === selected); }
function draftFor(card) { return drafts.get(key(card)); }

function sync() {
    if (target && !syncing && send(OP.sync, {boardID: target})) {
        syncing = true;
        renderEditor();
    }
}
function openBoard(id) {
    if (target !== id) for (const draft of drafts.values()) draft.sent = false;
    target = id;
    board = null;
    selected = 0;
    wantedRevision = 0;
    syncing = false;
    sync();
    renderBoard();
}
function activeUser(value) {
    session = value;
    el("sign-in-panel").hidden = Boolean(value);
    el("workspace").hidden = !value;
    el("sign-out").hidden = !value;
    if (!value) {
        board = null;
        available = [];
        selected = 0;
        renderList();
        renderBoard();
    }
}
async function checkSession() {
    const previous = session;
    try {
        const response = await fetch("/api/session", {signal: AbortSignal.timeout(4000)});
        if (response.ok) {
            const identity = await response.json();
            if (session !== previous) return false;
            activeUser(identity);
            return true;
        }
        if (response.status !== 401) throw new Error();
    } catch {
        if (session !== previous) return false;
        if (session?.expires_at * 1000 > Date.now()) {
            status("Connection lost. Reconnecting…");
            return true;
        }
        activeUser(null);
        status("Could not reach the OpenNote web service.");
        return false;
    }
    if (session !== previous) return false;
    activeUser(null);
    status("Sign in to open a board.");
    return false;
}
async function start() {
    if (await checkSession()) connect();
}
function connect() {
    if (!session || socket) return;
    clearTimeout(reconnect);
    status("Connecting…");
    const endpoint = new URL("/api/board-socket", location.href);
    endpoint.protocol = "wss:";
    const connection = new WebSocket(endpoint);
    socket = connection;
    connection.onopen = () => {
        if (connection !== socket) return;
        reconnectDelay = 750;
        status("Connected as " + session.name);
        syncing = false;
        send(OP.list, {});
        if (invitation) {
            send(OP.redeem, {code: invitation});
        } else {
            sync();
        }
        renderEditor();
    };
    connection.onmessage = (event) => {
        if (connection !== socket) return;
        try {
            handle(JSON.parse(event.data));
        } catch {
            status("The board returned an unsupported response.");
        }
    };
    connection.onclose = async (event) => {
        if (connection !== socket) return;
        socket = null;
        syncing = false;
        for (const draft of drafts.values()) draft.sent = false;
        renderEditor();
        if (event.code === 1008) {
            activeUser(null);
            status(event.reason || "Sign in again to open a board.");
            return;
        }
        status("Connection lost. Reconnecting…");
        if (await checkSession()) {
            reconnect = setTimeout(connect, reconnectDelay);
            reconnectDelay = Math.min(reconnectDelay * 2, 10000);
        }
    };
}
function handle({op, body}) {
    if (op === OP.boards) {
        available = body.boards;
        renderList();
    } else if (op === OP.redeem) {
        invitation = "";
        send(OP.list, {});
        openBoard(body.boardID);
    } else if (op === OP.sync && body.boardID === target) {
        board = body;
        history.replaceState({}, "", "/board/" + board.boardID);
        syncing = false;
        for (const card of board.cards) {
            const draft = draftFor(card);
            if (!draft) continue;
            if (draft.text === card.text) drafts.delete(key(card));
            else if (draft.base !== card.textRevision || draft.original !== card.text) {
                draft.sent = false;
                draft.conflict = true;
            }
        }
        renderList();
        renderBoard();
        if (wantedRevision > board.revision) sync();
        else wantedRevision = 0;
    } else if (op === OP.error) {
        status(body.errorMsg || "The server rejected the request.");
        if (body.requestType === "SYNC_BOARD") {
            board = null;
            selected = 0;
            syncing = false;
            renderBoard();
        } else if (body.requestType === "REDEEM_INVITE") {
            invitation = "";
            sync();
        } else if (body.requestType === "EDIT_CARD_CONTENT") {
            const card = board?.cards.find((item) => item.cardID === body.cardID) || getCard();
            const draft = card && draftFor(card);
            if (draft) {
                draft.sent = false;
                if (body.errCode === 409) {
                    card.text = body.currentText;
                    card.textRevision = body.textRevision;
                    draft.conflict = true;
                    sync();
                }
            }
            renderEditor();
        }
    } else if (boardUpdates.has(op) && Number(body.boardID) === target && Number.isSafeInteger(body.revision)) {
        wantedRevision = Math.max(wantedRevision, body.revision);
        if (!board || wantedRevision > board.revision) sync();
    }
}
function renderList() {
    el("board-list").replaceChildren();
    if (!available.length) {
        el("board-list").textContent = "No boards available";
        return;
    }
    for (const item of available) {
        const button = document.createElement("button");
        button.type = "button";
        button.textContent = item.boardName;
        button.setAttribute("aria-current", String(item.boardID === board?.boardID));
        button.addEventListener("click", () => openBoard(item.boardID));
        el("board-list").append(button);
    }
}
function renderBoard() {
    el("board-title").textContent = board?.boardName || "Open a board";
    el("share").hidden = !board;
    el("board-role").textContent = board ? ({viewer: "View only", editor: "Editor", owner: "Owner"})[board.role] || "" : "";
    el("cards").replaceChildren();
    if (board) {
        const cards = [...board.cards].sort((a, b) => a.y - b.y || a.x - b.x);
        if (!cards.length) el("cards").textContent = "This board has no cards yet.";
        for (const card of cards) {
            const button = document.createElement("button");
            button.type = "button";
            button.setAttribute("aria-pressed", String(card.cardID === selected));
            if (card.mediaURL) {
                if (/^data:image\/(png|jpe?g|gif|bmp|x-tga|webp|x-portable-pixmap|vnd\.adobe\.photoshop|hdr);base64,[A-Za-z0-9+/]+={0,2}$/.test(card.mediaURL)) {
                    const image = new Image();
                    image.alt = "Card attachment";
                    image.src = card.mediaURL;
                    image.addEventListener("error", () => image.replaceWith(imageUnavailable()));
                    button.append(image);
                } else {
                    button.append(imageUnavailable());
                }
            }
            button.append(document.createTextNode(card.text || "Untitled card"));
            button.addEventListener("click", () => {
                selected = card.cardID;
                renderBoard();
                el("draft").focus();
            });
            el("cards").append(button);
        }
    }
    renderEditor();
}
function imageUnavailable() {
    const label = document.createElement("span");
    label.className = "media-message";
    label.textContent = "Image unavailable";
    return label;
}
function renderEditor() {
    const card = getCard();
    el("editor").hidden = !card;
    if (!card) return;
    const draft = draftFor(card);
    const text = draft?.text ?? card.text;
    if (el("draft").value !== text) el("draft").value = text;
    el("draft").readOnly = !editable() || Boolean(draft?.sent);
    el("conflict").hidden = !draft?.conflict;
    el("latest").textContent = card.text;
    el("draft-state").textContent = draft?.conflict ? "The card changed while you were editing."
        : draft?.sent ? "Saving…" : draft ? "Draft kept on this device while the page is open." : "";
    el("save-text").disabled = !draft || draft.conflict || draft.sent || !editable() || !online() || syncing;
    el("replace-latest").disabled = !editable() || !online() || syncing;
}
function submitText(event) {
    event?.preventDefault();
    const card = getCard();
    const draft = card && draftFor(card);
    if (!draft || !editable() || draft.conflict || syncing || draft.sent) return;
    if (format.encode(draft.text).length > 4096) {
        status("Card text must fit within 4096 bytes.");
        return;
    }
    draft.sent = send(OP.edit, {cardID: card.cardID, text: draft.text, expectedTextRevision: draft.base});
    renderEditor();
}

el("sign-in").addEventListener("submit", async (event) => {
    event.preventDefault();
    const confirm = event.currentTarget.querySelector("button");
    confirm.disabled = true;
    const password = el("password").value;
    el("password").value = "";
    try {
        const reply = await fetch("/api/session", {
            method: "POST", headers: {"Content-Type": "application/json"},
            body: JSON.stringify({name: el("account").value, password})
        });
        if (!reply.ok) throw new Error(await reply.text());
        activeUser(await reply.json());
        connect();
    } catch (error) {
        status(error.message || "Could not sign in.");
    } finally {
        confirm.disabled = false;
    }
});
el("sign-out").addEventListener("click", async () => {
    const button = el("sign-out");
    button.disabled = true;
    try {
        const response = await fetch("/api/session", {method: "DELETE", signal: AbortSignal.timeout(4000)});
        if (!response.ok) throw new Error();
        clearTimeout(reconnect);
        socket?.close();
        socket = null;
        drafts.clear();
        activeUser(null);
        status("Signed out");
    } catch {
        if (session) status("Could not sign out. Try again when the server is reachable.");
    } finally {
        button.disabled = false;
    }
});
el("invite-form").addEventListener("submit", (event) => {
    event.preventDefault();
    if (send(OP.redeem, {code: el("invite").value.trim()})) el("invite").value = "";
});
el("share").addEventListener("click", async () => {
    try {
        await navigator.clipboard.writeText(new URL("/board/" + board.boardID, location.href));
        status("Board link copied.");
    } catch {
        status("Copy the board link from the address bar.");
    }
});
el("draft").addEventListener("input", () => {
    const card = getCard();
    if (!card || !editable()) return;
    const current = draftFor(card);
    const text = el("draft").value;
    if (text === card.text) drafts.delete(key(card));
    else drafts.set(key(card), current ? {...current, text, sent: false} :
        {text, base: card.textRevision, original: card.text, sent: false, conflict: false});
    renderEditor();
});
el("edit-form").addEventListener("submit", submitText);
el("use-latest").addEventListener("click", () => {
    const card = getCard();
    if (card) drafts.delete(key(card));
    renderEditor();
});
el("replace-latest").addEventListener("click", () => {
    const card = getCard();
    const draft = card && draftFor(card);
    if (!draft || !editable() || !online() || syncing) return;
    draft.base = card.textRevision;
    draft.original = card.text;
    draft.conflict = false;
    submitText();
});
start();
