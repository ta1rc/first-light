// Shows what arrives: decodes the pictures with the browser's own H.264 decoder, and draws how long each one took.
const $ = (id) => document.getElementById(id);
const pressed = (button, on) => button.setAttribute("aria-pressed", String(on));
const STATIONS = [["sensor", "Sensor", "#c98a12"], ["driver", "Linux", "#4a78d6"], ["encode", "Encoder", "#7a9a1e"], ["network", "Network", "#a868b8"], ["screen", "Screen", "#1a9c7c"]];
const median = (list) => { const s = list.filter(Number.isFinite).sort((a, b) => a - b); return s.length ? s[s.length >> 1] : NaN; };
const ms = (v) => Number.isFinite(v) ? `${v < 9.95 ? v.toFixed(1) : Math.round(v)} ms` : "–";

let socket, state = {}, decoder, needKey = true, ticket = 0, offset = null, bestTrip = 1e9;
let pictures = [], held = false, seen = 0, badlyDecoded = 0;
const open = new Map();
const say = (m) => socket?.readyState === 1 && socket.send(JSON.stringify(m));
const clock = () => performance.now() / 1000;

// ---- Pictures

const screen = $("picture").getContext("2d", { alpha: false, desynchronized: true });

function startDecoder() {
  if (!("VideoDecoder" in window)) return $("note").textContent = "This browser cannot decode video by itself. Chrome, Edge, Safari 16.4 and Firefox 130 can.";
  decoder = new VideoDecoder({
    output(frame) {
      if (!showingRaw) screen.drawImage(frame, 0, 0, 640, 480);
      const m = open.get(frame.timestamp);
      frame.close();
      if (!m) return;
      open.delete(m.ticket);
      seen++;
      if (m.start && offset !== null) {
        m.screen = Math.max(1000 * (clock() + offset - m.complete), 0);
        m.total = m.sensor + m.driver + m.encode + m.network + m.screen;
        pictures.push(m);
        if (pictures.length > 150) pictures.shift();
      }
      $("note").textContent = showingRaw ? RAW_NOTE : "";
    },
    error(e) { console.error(e); badlyDecoded++; needKey = true; startDecoder(); say({ do: "key" }); },
  });
  decoder.configure({ codec: "avc1.42E028", optimizeForLatency: true, hardwareAcceleration: "prefer-software" });
}

let asked = 0;
function decode(m, bytes) {
  if (needKey && !m.key) {
    if (clock() > asked + 1) asked = clock(), say({ do: "key" });
    return;
  }
  needKey = false;
  m.ticket = ticket += 1000;
  m.came = clock();
  open.set(m.ticket, m);
  if (open.size > 60) open.delete(open.keys().next().value);
  if (decoder?.state === "configured") decoder.decode(new EncodedVideoChunk({ type: m.key ? "key" : "delta", timestamp: m.ticket, data: bytes }));
}

// ---- What the sensor saw, before the chip: one colour per pixel

const RAW_NOTE = "Straight from the sensor: each pixel saw only red, green or blue. Move over it to look closer. The chip does the rest.";
const rawScreen = $("raw").getContext("2d", { alpha: false });
let showingRaw = false;

function drawRaw(bytes) {
  const image = rawScreen.createImageData(640, 480), out = image.data;
  for (let y = 0, i = 0; y < 480; y++)
    for (let x = 0; x < 640; x++, i++) {
      const light = Math.min(255, 255 * Math.pow(Math.max(bytes[i] - 16, 0) / 239, 0.45));
      out[4 * i + (y & 1 ? (x & 1 ? 2 : 1) : (x & 1 ? 1 : 0))] = light;
      out[4 * i + 3] = 255;
    }
  rawScreen.putImageData(image, 0, 0);
  if (showingRaw) setTimeout(() => say({ do: "raw" }), 150);
}

$("see-raw").onclick = () => {
  showingRaw = !showingRaw;
  pressed($("see-raw"), showingRaw);
  $("raw").hidden = !showingRaw;
  $("picture").hidden = showingRaw;
  $("loupe").hidden = true;
  $("note").textContent = showingRaw ? RAW_NOTE : "";
  if (showingRaw) say({ do: "raw" });
};
$("raw").onpointermove = (e) => {
  const box = $("raw").getBoundingClientRect(), x = (e.clientX - box.left) * 640 / box.width, y = (e.clientY - box.top) * 480 / box.height;
  const loupe = $("loupe"), g = loupe.getContext("2d");
  loupe.hidden = false;
  g.imageSmoothingEnabled = false;
  g.fillRect(0, 0, 168, 168);
  g.drawImage($("raw"), Math.floor(x) - 10, Math.floor(y) - 10, 21, 21, 0, 0, 168, 168);
  loupe.style.left = `${Math.min(e.clientX - box.left + 16, box.width - 172)}px`;
  loupe.style.top = `${Math.min(e.clientY - box.top + 16, box.height - 172)}px`;
};
$("raw").onpointerleave = () => $("loupe").hidden = true;

// ---- One bar per picture

const bars = $("bars"), plot = bars.getContext("2d");
let rows = [], hover = null, top = 60;

function drawBars() {
  requestAnimationFrame(drawBars);
  const scale = devicePixelRatio, w = bars.clientWidth, h = bars.clientHeight;
  if (bars.width !== Math.round(w * scale) || bars.height !== Math.round(h * scale)) bars.width = Math.round(w * scale), bars.height = Math.round(h * scale);
  plot.setTransform(scale, 0, 0, scale, 0, 0);
  plot.clearRect(0, 0, w, h);
  const left = 16, right = w - 60, head = 44, step = 15, count = Math.floor((h - head - 8) / step);
  if (!held && !hover) rows = pictures.slice(-count).reverse();
  const need = Math.max(50, ...rows.map((r) => r.total));
  const nice = [60, 80, 100, 160, 200, 300, 400, 600, 800, 1200, 2000, 5000].find((v) => v >= need * 1.05) ?? 10000;
  top = nice;
  const x = (v) => left + (right - left) * v / top;
  const din = getComputedStyle(document.body).getPropertyValue("--din");
  plot.textBaseline = "middle";
  // The legend, then the scale.
  plot.font = `${w < 420 ? 11 : 13}px "Avenir Next", "Segoe UI", sans-serif`;
  let at = left;
  const gap = w < 420 ? 6 : 14;
  for (const [, name, colour] of STATIONS) {
    plot.fillStyle = colour; plot.fillRect(at, 10, 10, 10);
    plot.fillStyle = "#dcdcda"; plot.textAlign = "left"; plot.fillText(name, at + 15, 15.5);
    at += 15 + plot.measureText(name).width + gap;
  }
  plot.font = "11px \"Avenir Next\", \"Segoe UI\", sans-serif";
  plot.textAlign = "center";
  for (let v = 0; v <= top; v += top / 4) {
    plot.fillStyle = "#3a3a39"; plot.fillRect(Math.round(x(v)), head - 6, 1, h - head);
    plot.fillStyle = "#a2a2a0"; plot.fillText(v ? `${Math.round(v)}` : "0 ms", v ? x(v) : x(v) + 8, head - 13);
  }
  rows.forEach((r, i) => {
    const y = head + i * step;
    let from = 0;
    plot.globalAlpha = hover && hover !== r ? 0.4 : 1;
    for (const [key, , colour] of STATIONS) {
      const a = x(from), b = x(from + r[key]);
      from += r[key];
      if (b - a < 0.4) continue;
      plot.fillStyle = colour;
      plot.fillRect(a, y, Math.max(b - a - (b - a > 4 ? 1.5 : 0), 1), 10);
    }
    plot.fillStyle = r.key ? "#fff" : "#a2a2a0";
    plot.font = `700 12px ${din}`;
    plot.textAlign = "left";
    plot.fillText(`${Math.round(r.total)}`, x(from) + 6, y + 5.5);
    if (r.key || r.resent) {
      plot.font = "11px \"Avenir Next\", \"Segoe UI\", sans-serif";
      const word = r.key ? "fresh start" : "repaired";
      if (x(from) + 30 + plot.measureText(word).width < w) plot.fillText(word, x(from) + 30, y + 5.5);
    }
    plot.globalAlpha = 1;
  });
}
bars.onpointermove = (e) => {
  const box = bars.getBoundingClientRect(), i = Math.floor((e.clientY - box.top - 42) / 15), r = rows[i], tip = $("tip");
  hover = r ?? null;
  tip.hidden = !r;
  if (!r) return;
  tip.textContent = `Picture ${r.frame}\n` + STATIONS.map(([key, name]) => `${name}: ${ms(r[key])}`).join("\n") +
    `\n${(r.bytes / 1024).toFixed(1)} KB in ${r.packets} packet${r.packets > 1 ? "s" : ""}${r.resent ? `, ${r.resent} sent again` : ""}` +
    (r.key ? "\nDrawn from nothing" : `\nDrawn from the picture ${r.picture - r.reference === 1 ? "before" : `${(r.picture - r.reference + 65536) % 65536} before`}`);
  tip.style.left = `${Math.min(e.clientX - box.left + 14, box.width - 190)}px`;
  tip.style.top = `${bars.offsetTop + Math.min(e.clientY - box.top + 14, box.height - 170)}px`;
};
bars.onpointerleave = () => { hover = null; $("tip").hidden = true; };
$("hold").onclick = () => { held = !held; pressed($("hold"), held); };

// ---- Numbers, twice a second

let before = null;
setInterval(() => {
  const recent = pictures.filter((p) => p.came > clock() - 2.5), c = state.camera ?? {}, n = state.network ?? {};
  $("total").textContent = recent.length ? Math.round(median(recent.map((p) => p.total))) : "–";
  for (const [key] of STATIONS) $(`n-${key}`).textContent = ms(median(recent.map((p) => p[key])));
  const t = clock(), now = { t, finished: c.finished ?? 0, seen, bytes: n.bytes ?? 0 };
  if (!before || t > before.t + 1.9) {
    if (before && now.finished >= before.finished) {
      $("n-chip").textContent = `${Math.round((now.finished - before.finished) / (t - before.t))} fps`;
      const mbit = 8e-6 * (now.bytes - before.bytes) / (t - before.t);
      $("s-screen").textContent = `${Math.round((seen - before.seen) / (t - before.t))} pictures a second, ${badlyDecoded || "no"} broken ones`;
      if (mbit >= 0) $("s-encode").textContent = `${mbit.toFixed(1)} Mbit/s, ${c.keys ?? 0} fresh start${c.keys === 1 ? "" : "s"}, ${c.repairs ?? 0} repair${c.repairs === 1 ? "" : "s"}`;
    }
    before = now;
  }
  if (c.exposure) $("s-sensor").textContent = `Exposure ${(c.exposure / 1000).toFixed(1)} ms, amplified ${(c.gain / 256).toFixed(1)} times`;
  $("s-chip").textContent = c.finished === undefined ? "" : `${c.dropped} dropped, ${c.unusable} damaged ones kept back`;
  $("s-driver").textContent = c.finished === undefined ? "" : c.camera ? `${c.interrupts} interrupts, ${c.rescued} rescued by the watchdog` : "The camera is unplugged";
  $("s-network").textContent = n.packets ? `${n.lost} packets lost, ${n.rebuilt} rebuilt from spares, ${n.recovered} sent again` : "";
}, 500);

// ---- Buttons

for (const b of document.querySelectorAll("[data-fault]")) b.onclick = () => { say({ fault: b.dataset.fault }); flash(b, 900); };
function flash(b, time) { b.classList.add("doing"); setTimeout(() => b.classList.remove("doing"), time); }
$("unplug").onclick = () => { say({ do: "unplug" }); flash($("unplug"), 1100); };
$("power").onclick = () => { say({ do: "power" }); $("note").textContent = "The power is off"; };
$("stress").onclick = () => { const on = $("stress").getAttribute("aria-pressed") !== "true"; pressed($("stress"), on); say({ stress: on }); };
$("full").onclick = () => document.querySelector(".glass").requestFullscreen?.();
for (const b of document.querySelectorAll("[data-recover]")) b.onclick = () => say({ recover: b.dataset.recover });

// Speed is on a bent scale: 100 is no limit, below that from 10 Mbit/s down to 200 kbit/s.
const kbps = (v) => v >= 100 ? 0 : Math.round(200 * Math.pow(50, v / 99) / 10) * 10;
const slider = (k) => k ? Math.min(99, Math.round(99 * Math.log(k / 200) / Math.log(50))) : 100;
const WEATHER = {
  clear: { loss: 0, burst: 1, delay: 0, jitter: 0, kbps: 0 },
  cafe: { loss: 0.05, burst: 2, delay: 30, jitter: 8, kbps: 2500 },
  lift: { loss: 0.15, burst: 4, delay: 50, jitter: 10, kbps: 800 },
};
for (const b of document.querySelectorAll("[data-weather]")) b.onclick = () => say({ weather: WEATHER[b.dataset.weather] });
let touched = 0;
for (const id of ["loss", "delay", "speed"])
  $(id).oninput = () => {
    touched = clock();
    const w = { loss: $("loss").value / 100, burst: state.weather?.burst > 1 ? state.weather.burst : 1.5, delay: +$("delay").value, jitter: $("delay").value / 6, kbps: kbps(+$("speed").value) };
    showWeather(w);
    say({ weather: w });
  };
function showWeather(w) {
  $("loss-says").textContent = w.loss ? `${Math.round(w.loss * 100)}%` : "none";
  $("delay-says").textContent = w.delay ? `${Math.round(w.delay)} ms` : "none";
  $("speed-says").textContent = w.kbps ? (w.kbps >= 1000 ? `${(w.kbps / 1000).toFixed(1)} Mbit/s` : `${Math.round(w.kbps)} kbit/s`) : "no limit";
}

function lamp() {
  const warm = $("warmth").value / 100, light = Math.pow(2, $("bright").value / 25);
  const rgb = [1 + 0.55 * warm, 1, 1 - 0.6 * warm].map((v) => v * light);
  $("warmth-says").textContent = Math.abs(warm) < 0.1 ? "daylight" : warm > 0 ? (warm > 0.6 ? "candle" : "bulb") : (warm < -0.6 ? "blue sky" : "shade");
  $("bright-says").textContent = Math.abs(light - 1) < 0.1 ? "normal" : light > 1 ? `${light.toFixed(1)} times` : `one ${["", "", "half", "third", "quarter"][Math.round(1 / light)] ?? `part in ${Math.round(1 / light)}`}`;
  say({ lamp: rgb });
}
$("warmth").oninput = $("bright").oninput = lamp;

// ---- The webcam takes the place of the table. Its pictures never leave this computer.

let stream = null;
async function webcam(on) {
  stream?.getTracks().forEach((t) => t.stop());
  stream = null;
  if (on) {
    try {
      stream = await navigator.mediaDevices.getUserMedia({ video: { width: 640, height: 480, frameRate: 30 } });
      feed(stream);
    } catch (e) { $("note").textContent = `The webcam is not available: ${e.message}`; }
  }
  pressed($("webcam"), !!stream);
  pressed($("table"), !stream);
}
async function feed(mine) {
  const video = document.createElement("video"), small = new OffscreenCanvas(640, 480).getContext("2d", { willReadFrequently: true });
  video.srcObject = mine; video.muted = true;
  await video.play();
  while (stream === mine) {
    const k = Math.max(640 / video.videoWidth, 480 / video.videoHeight), w = video.videoWidth * k, h = video.videoHeight * k;
    small.drawImage(video, (640 - w) / 2, (480 - h) / 2, w, h);
    await fetch("/webcam", { method: "POST", body: small.getImageData(0, 0, 640, 480).data }).catch(() => {});
    await new Promise((r) => video.requestVideoFrameCallback ? video.requestVideoFrameCallback(r) : setTimeout(r, 30));
  }
}
$("webcam").onclick = () => webcam(true);
$("table").onclick = () => webcam(false);

// ---- The line to the server

const text = new TextDecoder();
function connect() {
  socket = new WebSocket(`ws://${location.host}/live`);
  socket.binaryType = "arraybuffer";
  socket.onopen = () => { needKey = true; $("events").replaceChildren(); $("console").textContent = ""; ping(); };
  socket.onclose = () => { $("where").textContent = "The server is not running"; setTimeout(connect, 1000); };
  socket.onmessage = ({ data }) => {
    if (typeof data !== "string") {
      const bytes = new Uint8Array(data), end = bytes.indexOf(0), m = JSON.parse(text.decode(bytes.subarray(0, end))), rest = bytes.subarray(end + 1);
      return m.kind === "raw" ? drawRaw(rest) : decode(m, rest);
    }
    const m = JSON.parse(data);
    if (m.kind === "state") showState(m);
    else if (m.kind === "pong") {
      const trip = clock() - m.ping;
      if (trip < bestTrip) bestTrip = trip, offset = m.now - (m.ping + trip / 2);
    } else if (m.kind === "event") {
      const li = document.createElement("li"), at = document.createElement("time");
      at.textContent = m.at;
      li.append(at, m.text);
      $("events").prepend(li);
    } else if (m.kind === "console") {
      const box = $("console"), low = box.scrollTop + box.clientHeight > box.scrollHeight - 30;
      box.append(`${m.line}\n`);
      if (low) box.scrollTop = box.scrollHeight;
    }
  };
}
function ping() { say({ ping: clock() }); }
setInterval(ping, 1000);

function showState(m) {
  if (state.mode === undefined) lampFrom(m.lamp);
  state = m;
  const board = m.mode === "board";
  $("where").textContent = m.painting !== null ? `Painting the scene, once: ${m.painting}%`
    : m.waiting ? "The power is on. Waiting for the first picture."
    : board ? `Running on the emulated board. First picture ${m.first_picture} s after power on.` : "Running on this laptop, without the board";
  $("console-name").textContent = board ? "The board's console" : "The camera's console";
  for (const b of document.querySelectorAll("[data-board]")) { b.disabled = !board; b.title = board ? "" : "Needs the board: ./run.sh board"; }
  for (const b of document.querySelectorAll("[data-recover]")) pressed(b, b.dataset.recover === m.recover);
  for (const b of document.querySelectorAll("[data-weather]")) {
    const w = WEATHER[b.dataset.weather];
    pressed(b, w.loss === m.weather.loss && w.delay === m.weather.delay && w.kbps === m.weather.kbps);
  }
  if (clock() > touched + 1) {
    $("loss").value = m.weather.loss * 100; $("delay").value = m.weather.delay; $("speed").value = slider(m.weather.kbps);
    showWeather(m.weather);
  }
}
function lampFrom([r, g]) {
  $("warmth").value = Math.round(100 * (r / g - 1) / 0.55);
  $("bright").value = Math.round(25 * Math.log2(g));
  lamp();
}

startDecoder();
connect();
drawBars();
