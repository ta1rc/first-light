// Makes docs/film.mp4 and the pictures in the README. Needs ./run.sh board running, Google Chrome and ffmpeg.
//   node docs/film.mjs
import { execFileSync, spawn } from "node:child_process";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

const page = process.env.PAGE ?? "http://localhost:8420";
const chromePath = process.env.CHROME ?? "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome";
const folder = mkdtempSync(join(tmpdir(), "film-"));
const sleep = (ms) => new Promise((done) => setTimeout(done, ms));

// A Chrome of its own, with an empty profile, so that nobody's real browser is touched.
const chrome = spawn(chromePath, ["--headless=new", "--hide-scrollbars", "--remote-debugging-port=9337", `--user-data-dir=${folder}/profile`, "--window-size=1280,960", "about:blank"], { stdio: "ignore" });
let tab;
for (let i = 0; i < 60 && !tab; i++) {
  await sleep(300);
  tab = await fetch("http://127.0.0.1:9337/json").then((r) => r.json()).then((all) => all.find((t) => t.type === "page")).catch(() => undefined);
}
const line = new WebSocket(tab.webSocketDebuggerUrl);
await new Promise((done) => line.addEventListener("open", done));
let count = 0;
const waiting = new Map(), frames = [];
const send = (method, params = {}) => new Promise((done) => {
  waiting.set(++count, done);
  line.send(JSON.stringify({ id: count, method, params }));
});
line.addEventListener("message", ({ data }) => {
  const m = JSON.parse(data);
  if (m.id) waiting.get(m.id)?.(m.result);
  if (m.method !== "Page.screencastFrame") return;
  const file = join(folder, `${String(frames.length).padStart(5, "0")}.jpg`);
  writeFileSync(file, Buffer.from(m.params.data, "base64"));
  frames.push({ file, at: m.params.metadata.timestamp });
  send("Page.screencastFrameAck", { sessionId: m.params.sessionId });
});
const run = (code) => send("Runtime.evaluate", { expression: code, awaitPromise: true });
const press = (selector) => run(`document.querySelector(${JSON.stringify(selector)}).click()`);
const slide = (id, value) => run(`{const e = document.getElementById("${id}"); e.value = ${value}; e.dispatchEvent(new Event("input", { bubbles: true }))}`);
const shot = async (name) => {
  await run(`{const c = document.getElementById("caption"); if (c) c.style.display = "none"}`);
  const { data } = await send("Page.captureScreenshot", { format: "jpeg", quality: 90 });
  writeFileSync(`docs/${name}.jpg`, Buffer.from(data, "base64"));
  await run(`{const c = document.getElementById("caption"); if (c) c.style.display = ""}`);
};
const tell = (text) => run(`{
  let c = document.getElementById("caption");
  if (!c) {
    document.body.append(c = Object.assign(document.createElement("div"), { id: "caption" }));
    c.style.cssText = "position:fixed;left:0;right:0;bottom:0;z-index:9;background:#f6f6f5;color:#1c1c1c;padding:14px 24px;font:600 19px 'Avenir Next',sans-serif";
  }
  c.hidden = !${JSON.stringify(text)};
  c.textContent = ${JSON.stringify(text)};
}`);

await send("Page.enable");
await send("Emulation.setDeviceMetricsOverride", { width: 1280, height: 960, deviceScaleFactor: 1, mobile: false });
await send("Page.navigate", { url: page });
await sleep(6000);
await shot("screen");
await send("Page.startScreencast", { format: "jpeg", quality: 90, everyNthFrame: 1 });

await tell("A camera built from the chip up. This picture went through my chip, my Linux driver, my video encoder and a call.");
await sleep(6000);
await tell("Each bar is one picture. It takes under a twentieth of a second from light to screen.");
await sleep(5000);
await tell("This is what the sensor sees: one colour per pixel. The chip makes the picture.");
await press("#see-raw");
await sleep(1500);
await run(`{const c = document.getElementById("raw"), b = c.getBoundingClientRect(); let i = 0; const t = setInterval(() => { c.dispatchEvent(new PointerEvent("pointermove", { clientX: b.left + 90 + 3 * i, clientY: b.top + 230 + i / 2 })); if (++i > 75) clearInterval(t); }, 50)}`);
await sleep(2500);
await shot("raw");
await sleep(2300);
await press("#see-raw");
await tell("Change the lamp to candlelight. White stays white.");
for (let v = 0; v <= 90; v += 3) { await slide("warmth", v); await sleep(50); }
await sleep(3500);
await slide("warmth", 0);
await tell("Cut the cable to the sensor. Damaged pictures are kept back, and the call goes on.");
await press("[data-fault=sensor_cut]");
await sleep(5000);
await tell("Pull the camera out of the running board, and push it back in.");
await press("#unplug");
await sleep(5500);
await tell("A busy café: 5% of the packets get lost. Spare packets and repairs keep the picture whole.");
await press("[data-weather=cafe]");
await sleep(9000);
await shot("cafe");
await press("[data-weather=clear]");
await sleep(1500);
await tell("Pull the power. The board starts Linux and is back in the call.");
await sleep(1500);
await press("#power");
await sleep(6500);
await send("Page.stopScreencast");
await tell("");
await run("scrollTo(0, 9999)");
await sleep(500);
await shot("story");

line.close();
chrome.kill();
const list = frames.map((f, i) => `file '${f.file}'\nduration ${((frames[i + 1]?.at ?? f.at + 0.5) - f.at).toFixed(3)}`).join("\n");
writeFileSync(join(folder, "list"), `${list}\n`);
execFileSync("ffmpeg", ["-y", "-loglevel", "error", "-f", "concat", "-safe", "0", "-i", join(folder, "list"), "-vf", "fps=30", "-c:v", "libx264", "-crf", "25", "-pix_fmt", "yuv420p", "-movflags", "+faststart", "docs/film.mp4"]);
await sleep(500);
rmSync(folder, { recursive: true, force: true, maxRetries: 5, retryDelay: 300 });
console.log(`${frames.length} frames`);
