// Admin page: asks /admin/api/status every few seconds and redraws. Read-only.
"use strict";
const API = "/admin/api/status";
const $ = (id) => document.getElementById(id);

function el(tag, text, cls) {
  const e = document.createElement(tag);
  if (text !== undefined && text !== null) e.textContent = text;
  if (cls) e.className = cls;
  return e;
}
function span(seconds) {
  seconds = Math.max(0, Math.round(seconds));
  if (seconds < 60) return seconds + " s";
  if (seconds < 3600) return Math.floor(seconds / 60) + " min";
  if (seconds < 86400) return Math.floor(seconds / 3600) + " h " + Math.floor((seconds % 3600) / 60) + " min";
  return Math.floor(seconds / 86400) + " d " + Math.floor((seconds % 86400) / 3600) + " h";
}
function clock(t) {
  return new Date(t * 1000).toLocaleString([], { month: "short", day: "numeric", hour: "2-digit", minute: "2-digit", second: "2-digit" });
}
function setState(text, cls) {
  $("state").textContent = text;
  $("state").className = "pill " + cls;
}

const EVENTS = {
  connected: (e) => ["Connected", e.id + (e.address ? " from " + e.address : "") + (e.replaced ? " (replaced its old connection)" : "")],
  disconnected: (e) => ["Disconnected", e.id + (e.dropped ? ", " + e.dropped + " frames dropped" : "")],
  talked: (e) => ["Talked", e.id + " for " + e.seconds + " s" + (e.ended === "released" ? "" : " (ended: " + e.ended.replace("_", " ") + ")")],
  listening: (e) => ["Started listening", (e.email || "someone") + " on channel " + e.channel],
  listened: (e) => ["Stopped listening", (e.email || "someone") + " on channel " + e.channel + " after " + span(e.seconds)],
  rejected: (e) => ["Refused a walkie", "bad or missing token, from " + e.address],
  admin_refused: (e) => ["Refused this page", e.reason + ", from " + e.address],
};

function draw(d) {
  setState("healthy", "ok");
  $("connected").textContent = d.connected + " of " + d.registered;
  const talking = d.channels.filter((c) => c.speaker).map((c) => c.speaker);
  $("talking").textContent = talking.length ? talking.join(", ") : "nobody";
  $("uptime").textContent = span(d.now - d.started);
  $("version").textContent = d.version;
  $("viewer").textContent = d.viewer ? "Signed in as " + d.viewer + "." : "";
  $("updated").textContent = "Updated " + new Date().toLocaleTimeString() + ".";

  setChannels(d.channels.map((c) => c.name)); // in listen.js

  const box = $("channels");
  box.replaceChildren();
  if (!d.channels.length) box.append(el("p", "No walkies are registered yet. Add one on the server with: sudo walkie-devices add <id>", "hint"));
  for (const c of d.channels) {
    const section = el("section");
    section.append(el("h2", "Channel " + c.name + (c.listeners ? " (" + c.listeners + " listening here)" : "")));
    const wrap = el("div", null, "wrap");
    const table = el("table");
    const head = el("tr");
    for (const h of ["Walkie", "Name", "State", "Connected for", "Address", "Frames dropped", "Last seen"]) head.append(el("th", h));
    const thead = el("thead"); thead.append(head);
    const body = el("tbody");
    for (const w of c.devices) {
      const row = el("tr");
      row.append(el("td", w.id), el("td", w.name));
      const state = el("td");
      state.append(el("span", w.talking ? "talking" : w.online ? "online" : "offline", "pill " + (w.talking ? "talk" : w.online ? "ok" : "off")));
      row.append(state);
      row.append(el("td", w.online ? span(d.now - w.connected_at) : "", "num"));
      row.append(el("td", w.online ? w.address : ""));
      row.append(el("td", w.online ? String(w.dropped) : "", "num"));
      row.append(el("td", w.online ? "now" : w.last_seen ? clock(w.last_seen) : "not since the relay started"));
      body.append(row);
    }
    table.append(thead, body); wrap.append(table); section.append(wrap); box.append(section);
  }

  const rows = $("events").tBodies[0];
  rows.replaceChildren();
  if (!d.events.length) {
    const row = el("tr"); const cell = el("td", "Nothing yet."); cell.colSpan = 3; row.append(cell); rows.append(row);
  }
  for (const e of d.events) {
    const [what, detail] = (EVENTS[e.kind] || ((x) => [x.kind, ""]))(e);
    const row = el("tr");
    row.append(el("td", clock(e.t), "num"), el("td", what), el("td", detail));
    rows.append(row);
  }
}

async function refresh() {
  try {
    const r = await fetch(API, { cache: "no-store", credentials: "same-origin", redirect: "manual" });
    if (r.status === 200) draw(await r.json());
    else if (r.status === 0 || r.status === 401 || r.status === 403) setState("signed out: reload the page to sign in again", "bad");
    else setState("the relay answered " + r.status, "bad");
  } catch (e) {
    setState("can't reach the relay", "bad");
  }
}
refresh();
setInterval(refresh, 3000);
