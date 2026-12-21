// Listens to a channel over a WebSocket, plays it, and records it to an MP3 made here in the browser.
"use strict";
const RATE = 16000;
const FRAME_SAMPLES = 640; // 40 ms
const MP3_KBPS = 64;
const TURN_GAP = new Int16Array(RATE / 2); // recordings skip the quiet between turns, except for this much
const MAX_FILL = 125; // the longest run of lost frames to fill with silence: 5 s

// ---------------- audio frames (docs/PROTOCOL.md) ----------------
const STEPS = [
  7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
  130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166,
  1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845,
  8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
];
const INDEX_CHANGE = [-1, -1, -1, -1, 2, 4, 6, 8];

// A frame's samples, or null if it is damaged.
function decodeFrame(buffer) {
  const view = new DataView(buffer);
  if (view.byteLength < 8) return null;
  const codec = view.getUint8(0);
  if (codec === 2) {
    const pcm = new Int16Array((view.byteLength - 4) >> 1);
    for (let i = 0; i < pcm.length; i++) pcm[i] = view.getInt16(4 + 2 * i, true);
    return pcm;
  }
  let predictor = view.getInt16(4, true);
  let index = view.getUint8(6);
  if (codec !== 1 || index > 88) return null;
  const out = new Int16Array((view.byteLength - 8) * 2);
  for (let i = 0; i < out.length; i++) {
    const byte = view.getUint8(8 + (i >> 1));
    const code = i & 1 ? byte >> 4 : byte & 15;
    const step = STEPS[index];
    let diff = step >> 3;
    if (code & 4) diff += step;
    if (code & 2) diff += step >> 1;
    if (code & 1) diff += step >> 2;
    predictor = Math.max(-32768, Math.min(32767, predictor + (code & 8 ? -diff : diff)));
    index = Math.max(0, Math.min(88, index + INDEX_CHANGE[code & 7]));
    out[i] = predictor;
  }
  return out;
}

// ---------------- playing ----------------
let audio = null; // an AudioContext while listening
let playAt = 0;

function play(samples) {
  if (!audio || !samples.length) return;
  const buffer = audio.createBuffer(1, samples.length, RATE);
  const data = buffer.getChannelData(0);
  for (let i = 0; i < samples.length; i++) data[i] = samples[i] / 32768;
  const source = audio.createBufferSource();
  source.buffer = buffer;
  source.connect(audio.destination);
  if (playAt < audio.currentTime + 0.01) playAt = audio.currentTime + 0.15; // start again with some slack for late frames
  source.start(playAt);
  playAt += buffer.duration;
}

// ---------------- recording ----------------
let recording = null; // {encoder, parts, samples, started, channel}

function loadEncoder() {
  if (window.lamejs) return Promise.resolve();
  return new Promise((resolve, reject) => {
    const script = document.createElement("script");
    script.src = "/admin/lame.js";
    script.onload = resolve;
    script.onerror = () => { script.remove(); reject(new Error("can't load the MP3 encoder")); };
    document.head.append(script);
  });
}
function record(samples) {
  if (!recording) return;
  const mp3 = recording.encoder.encodeBuffer(samples);
  if (mp3.length) recording.parts.push(new Uint8Array(mp3));
  recording.samples += samples.length;
}
function finishRecording() {
  const r = recording;
  recording = null;
  if (!r) return;
  if (!r.samples) {
    say("Nobody talked while it was recording, so there is no file.");
    return;
  }
  const end = r.encoder.flush();
  if (end.length) r.parts.push(new Uint8Array(end));
  const blob = new Blob(r.parts, { type: "audio/mpeg" });
  const t = r.started;
  const two = (n) => String(n).padStart(2, "0");
  const stamp = t.getFullYear() + "-" + two(t.getMonth() + 1) + "-" + two(t.getDate()) + "-" + two(t.getHours()) + two(t.getMinutes()) + two(t.getSeconds());
  const link = document.createElement("a");
  link.href = URL.createObjectURL(blob);
  link.download = "walkie-" + r.channel + "-" + stamp + ".mp3";
  link.textContent = "Download " + link.download;
  const item = document.createElement("li");
  item.append(link, " (" + length(r.samples) + ", " + Math.max(1, Math.round(blob.size / 1024)) + " kB)");
  link.addEventListener("click", () => { item.dataset.saved = "yes"; });
  document.getElementById("recordings").prepend(item);
}
function length(samples) {
  const s = Math.round(samples / RATE);
  return Math.floor(s / 60) + ":" + String(s % 60).padStart(2, "0");
}

// ---------------- the connection ----------------
let socket = null;
let retry = 0;
let lastSequence = null; // null between turns
let speaker = null;

const wanted = () => audio !== null || recording !== null;

function connect() {
  clearTimeout(retry);
  const ws = new WebSocket((location.protocol === "https:" ? "wss://" : "ws://") + location.host + "/admin/api/listen?channel=" + encodeURIComponent(channel()));
  ws.binaryType = "arraybuffer";
  socket = ws;
  ws.onmessage = (event) => {
    if (ws !== socket) return;
    if (typeof event.data === "string") {
      const message = JSON.parse(event.data);
      if (message.type === "listening") speaker = message.speaker;
      else if (message.type === "talking") speaker = message.id;
      else if (message.type === "idle") speaker = null;
      if (message.type !== "listening") lastSequence = null;
      show();
      return;
    }
    const samples = decodeFrame(event.data);
    if (!samples) return;
    const sequence = new DataView(event.data).getUint16(2, true);
    if (lastSequence === null) {
      if (recording && recording.samples) record(TURN_GAP);
    } else {
      // Fill what the network lost, so the timing stays right.
      const lost = (sequence - lastSequence - 1) & 0xffff;
      if (lost <= MAX_FILL) for (let i = 0; i < lost; i++) { const quiet = new Int16Array(FRAME_SAMPLES); play(quiet); record(quiet); }
    }
    lastSequence = sequence;
    play(samples);
    record(samples);
    show();
  };
  ws.onclose = (event) => {
    if (ws !== socket) return;
    socket = null;
    speaker = null;
    lastSequence = null;
    if (!wanted()) return;
    if (event.code === 4001) {
      stopListening();
      finishRecording();
      say("Your login ran out. Download any recording, then reload the page to sign in again.");
      show();
      return;
    }
    say("The connection dropped. Trying again.");
    retry = setTimeout(connect, 2000);
    show();
  };
  ws.onopen = () => { if (ws === socket) { say(""); show(); } };
}
function disconnectIfIdle() {
  if (wanted()) return;
  clearTimeout(retry);
  const ws = socket;
  socket = null;
  speaker = null;
  lastSequence = null;
  if (ws) ws.close();
}

// ---------------- the controls ----------------
const listenButton = document.getElementById("listen");
const recordButton = document.getElementById("record");
const channelPicker = document.getElementById("listen-channel");
const channel = () => channelPicker.value;

function say(text) { document.getElementById("listen-note").textContent = text; }

function show() {
  listenButton.textContent = audio ? "Stop listening" : "Listen";
  listenButton.setAttribute("aria-pressed", String(!!audio));
  recordButton.textContent = recording ? "Stop recording" : "Record";
  recordButton.setAttribute("aria-pressed", String(!!recording));
  channelPicker.disabled = wanted();
  let text = "off", cls = "off";
  if (wanted()) {
    const connected = socket && socket.readyState === WebSocket.OPEN;
    text = !connected ? "connecting" : speaker ? speaker + " is talking" : "nobody is talking";
    cls = !connected ? "wait" : speaker ? "talk" : "ok";
    if (recording) text += ", recorded " + length(recording.samples);
  }
  const state = document.getElementById("listen-state");
  if (state.textContent !== text) state.textContent = text;
  state.className = "pill " + cls;
}
function stopListening() {
  if (audio) audio.close();
  audio = null;
}

listenButton.addEventListener("click", () => {
  if (audio) {
    stopListening();
    disconnectIfIdle();
  } else {
    say("");
    audio = new AudioContext({ sampleRate: RATE }); // created on a click, or the browser keeps it silent
    playAt = 0;
    if (!socket) connect();
  }
  show();
});

recordButton.addEventListener("click", async () => {
  if (recording) {
    say("");
    finishRecording();
    disconnectIfIdle();
    show();
    return;
  }
  say("");
  recordButton.disabled = true;
  try {
    await loadEncoder();
    recording = { encoder: new lamejs.Mp3Encoder(1, RATE, MP3_KBPS), parts: [], samples: 0, started: new Date(), channel: channel() };
    if (!socket) connect();
  } catch (e) {
    say("Can't record: " + e.message + ".");
  }
  recordButton.disabled = false;
  show();
});

// admin.js calls this with the channel names each time it redraws.
function setChannels(names) {
  if (names.join() === [...channelPicker.options].map((o) => o.value).join()) return;
  const chosen = channel();
  channelPicker.replaceChildren(...names.map((name) => new Option(name, name)));
  if (names.includes(chosen)) channelPicker.value = chosen;
  document.getElementById("listen-pick").hidden = names.length < 2;
  listenButton.disabled = recordButton.disabled = !names.length;
}

window.addEventListener("beforeunload", (event) => {
  // Recordings exist only in this tab.
  if (recording || document.querySelector("#recordings li:not([data-saved])")) event.preventDefault();
});
