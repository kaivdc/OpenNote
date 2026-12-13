#pragma once

inline constexpr auto AdminPage = R"html(<!doctype html>
<html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenNote server</title><link rel="stylesheet" href="/admin.css">
<script src="/admin.js" defer></script></head><body>
<main>
<header><h1>OpenNote server</h1><p id="health" role="status">Checking status…</p></header>
<section class="share" aria-labelledby="share-title">
<h2 id="share-title">Connection address</h2>
<p id="address" class="address">—</p><p id="scope"></p>
<button id="copy" type="button" disabled>Copy connection address</button>
<span id="copy-result" role="status"></span>
</section>
<dl>
<div><dt>Board listener</dt><dd id="listener">—</dd></div>
<div><dt>Connected clients</dt><dd id="clients">—</dd></div>
<div><dt>Saved boards</dt><dd id="boards">—</dd></div>
<div><dt>Last backup</dt><dd id="backup">—</dd></div>
<div class="wide"><dt>Board database</dt><dd id="database">—</dd></div>
</dl>
</main></body></html>
)html";

inline constexpr auto AdminStyle = R"css(
:root{color-scheme:dark;font:16px/1.55 system-ui,sans-serif;background:#17151d;color:#f5f0fa;--line:#55465f;--quiet:#c9bdcf}
*{box-sizing:border-box}body{margin:0}main{max-width:860px;padding:clamp(24px,6vw,68px) 24px;margin:auto}
header{display:flex;align-items:baseline;justify-content:space-between;gap:10px;flex-wrap:wrap}
h1,h2,p{margin:0}h1{font-size:clamp(26px,6vw,36px)}h2{font-size:16px;font-weight:600}
#health{color:#ffdcb0}#health[data-ready="true"]{color:#adf0cc}
.share,dl>div{padding:18px 20px;border:1px solid var(--line);border-radius:12px;background:#221e2b}
.share{margin:22px 0 14px; background:#2b2435}
.address{margin:8px 0 2px;font:600 clamp(17px,4.5vw,25px) ui-monospace,monospace;overflow-wrap:anywhere}
#scope,#copy-result,dt{font-size:14px;color:var(--quiet)}
button{font:inherit;font-weight:600;background:#ffc4a6;color:#231713;border:0;border-radius:8px;padding:7px 12px;margin-top:10px;cursor:pointer}
button:disabled{opacity:.5;cursor:default}button:focus-visible{outline:3px solid #fff;outline-offset:3px}
dl{margin:0;display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:12px}
dd{margin:5px 0 0;overflow-wrap:anywhere}.wide{grid-column:1/-1}
@media(max-width:480px){dl{grid-template-columns:1fr}}
)css";

inline constexpr auto AdminScript = R"js(
"use strict";
const field = (id) => document.getElementById(id);
const address = (value) => value ? value.host + ":" + value.port : "—";
let shared = "";
let busy = false;

async function refresh() {
    if (busy) return;
    busy = true;
    try {
        const response = await fetch("/api/status", { cache: "no-store", signal: AbortSignal.timeout(2500) });
        if (!response.ok) throw new Error();
        const state = await response.json();
        const label = {ready:"Ready", degraded:"Degraded", starting:"Starting", stopped:"Stopped"};
        field("health").textContent = label[state.state] || "Status unavailable";
        field("health").dataset.ready = String(state.state === "ready");
        field("listener").textContent = address(state.board_listener);
        field("clients").textContent = state.connected_clients ?? "—";
        field("boards").textContent = state.saved_boards ?? "—";
        field("database").textContent = state.database_path ?? "—";
        const backup = state.last_backup || {};
        field("backup").textContent = backup.state === "never" ? "No backups yet" :
            backup.finished_at ? (backup.state === "succeeded" ? "Succeeded" : "Failed") +
                " · " + new Date(backup.finished_at).toLocaleString() : "Unavailable";
        shared = state.share_endpoint ? address(state.share_endpoint) : "";
        field("address").textContent = shared || "No address available";
        const scope = state.share_scope === "loopback" ? "This device only" :
            state.share_scope === "lan" ? "For clients on the same network" : "";
        field("scope").textContent = [scope, state.share_endpoint?.tls ? "Requires a secure connection" : ""]
            .filter(Boolean).join(" · ");
        field("copy").disabled = !shared;
    } catch {
        field("health").textContent = "Status unavailable";
        field("health").dataset.ready = "false";
        field("copy").disabled = true;
    } finally {
        busy = false;
    }
}
field("copy").addEventListener("click", async () => {
    try {
        await navigator.clipboard.writeText(shared);
        field("copy-result").textContent = "Copied";
    } catch {
        const range = document.createRange();
        range.selectNodeContents(field("address"));
        const selection = window.getSelection();
        selection.removeAllRanges();
        selection.addRange(range);
        field("copy-result").textContent = "Address selected. Copy it with your keyboard.";
    }
});
refresh();
setInterval(refresh, 1500);
)js";
