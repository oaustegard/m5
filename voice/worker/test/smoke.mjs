// Smoke test for the voice worker. Plain node, no framework, no network, no
// credentials: every upstream (ASR socket, chat SSE, Workers AI, DO storage,
// device socket) is a fake injected through the seams in src/index.js.
// Run with `npm test`.

import assert from "node:assert/strict";
import worker, { VoiceSession, SentenceSplitter, pcmToWav } from "../src/index.js";

// Every line the worker logs, checked at the end for speech and keys.
const logged = [];
{
  const print = console.log.bind(console);
  console.log = (...a) => { logged.push(a.join(" ")); print(...a); };
}

let checks = 0;
const check = (name, cond, extra) => {
  checks++;
  try { assert.ok(cond); } catch {
    console.error(`FAIL ${name}`, extra === undefined ? "" : extra);
    process.exit(1);
  }
};
const eq = (name, a, b) => {
  checks++;
  try { assert.deepEqual(a, b); } catch {
    console.error(`FAIL ${name}\n  got      ${JSON.stringify(a)}\n  expected ${JSON.stringify(b)}`);
    process.exit(1);
  }
};
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(cond, what, ms = 3000) {
  const t0 = Date.now();
  while (!cond()) {
    if (Date.now() - t0 > ms) { console.error(`TIMEOUT waiting for ${what}`); process.exit(1); }
    await sleep(2);
  }
}

// ---- fakes

class FakeSocket {
  constructor() { this.l = {}; this.sent = []; this.closed = null; this.accepted = false; }
  accept() { this.accepted = true; }
  addEventListener(t, f) { (this.l[t] ||= []).push(f); }
  send(d) { this.sent.push(d); }
  close(code, reason) { this.closed = { code, reason }; }
  emit(t, ev = {}) { for (const f of this.l[t] || []) f(ev); }
  // device-side helpers
  say(obj) { this.emit("message", { data: JSON.stringify(obj) }); }
  audio(bytes) { this.emit("message", { data: new Uint8Array(bytes).buffer }); }
  get json() { return this.sent.filter((d) => typeof d === "string").map((d) => JSON.parse(d)); }
  get binary() { return this.sent.filter((d) => typeof d !== "string"); }
}

const fakeStorage = () => {
  const m = new Map();
  return { m, get: async (k) => m.get(k), put: async (k, v) => { m.set(k, structuredClone(v)); } };
};

// Fake of Muse ASR realtime: the server half of a socket pair.
class FakeAsr {
  constructor(script) { this.script = script; this.l = {}; this.in = []; this.accepted = false; this.closed = false; }
  accept() { this.accepted = true; }
  addEventListener(t, f) { (this.l[t] ||= []).push(f); }
  emit(t, ev = {}) { for (const f of this.l[t] || []) f(ev); }
  reply(obj) { this.emit("message", { data: JSON.stringify(obj) }); }
  send(d) {
    this.in.push(d);
    if (typeof d !== "string") return;
    const j = JSON.parse(d);
    if (j.authorization) setTimeout(() => this.reply({ sessionId: "sess-1" }), 1);
    if (j.type === "endStream") setTimeout(() => this.script(this), 5);
  }
  close() { this.closed = true; }
  get handshake() { return this.in.find((d) => typeof d === "string" && JSON.parse(d).authorization); }
  get audioBytes() { return this.in.filter((d) => typeof d !== "string").reduce((n, b) => n + b.byteLength, 0); }
}

const happyAsr = (a) => {
  a.reply({ type: "speechStart" });
  a.reply({ type: "audioProgress", ms: 100 });
  a.reply({ type: "transcript", text: "what is", final: false });
  a.reply({ type: "transcript", transcript: "what is the weather", final: false });
  a.reply({ type: "speaker", id: 1 });
  a.reply({ type: "speechEnd" });
  a.reply({ type: "mystery", x: 1 });
  a.reply({ type: "speechComplete", text: "What is the weather?" });
  a.emit("close");
};

const ANSWER = "Hello there. It is 3.5 degrees outside, and sunny! Stay warm.";
const SENTENCES = ["Hello there.", "It is 3.5 degrees outside, and sunny!", "Stay warm."];

function sse(deltas, { gapAfter = -1, gapMs = 40 } = {}) {
  const enc = new TextEncoder();
  const events = [
    `data: ${JSON.stringify({ choices: [{ delta: { role: "assistant", reasoning_content: "thinking about weather" } }] })}\n\n`,
    ...deltas.map((d) => `data: ${JSON.stringify({ choices: [{ delta: { content: d } }] })}\n\n`),
    `data: ${JSON.stringify({ choices: [{ delta: {}, finish_reason: "stop" }] })}\n\n`,
    "data: [DONE]\n\n",
  ];
  // Re-chunk the bytes at awkward boundaries to exercise the line parser.
  const all = enc.encode(events.join(""));
  const parts = [];
  for (let i = 0; i < all.length; i += 37) parts.push(all.slice(i, i + 37));
  let i = 0;
  return new ReadableStream({
    async pull(c) {
      if (i >= parts.length) return c.close();
      if (gapAfter >= 0 && i === gapAfter) await sleep(gapMs);
      c.enqueue(parts[i++]);
    },
  });
}
const DELTAS = ["Hello", " there.", " It is 3", ".5 degrees outside,", " and sunny!", " Stay", " warm."];

// PCM of each sentence's synthesis: odd, RIFF-prefixed, odd.
const mkBytes = (n, fill) => new Uint8Array(n).fill(fill);
const TTS = [
  { chunks: [mkBytes(3001, 1), mkBytes(2000, 1)], delay: 40 }, // 5001 bytes: odd chunk, odd total
  { chunks: [concatU8([riff(), mkBytes(2000, 2)])], delay: 0 }, // WAV header to strip
  { chunks: [mkBytes(1001, 3)], delay: 0 },
];
function riff() { const h = new Uint8Array(44); h.set([0x52, 0x49, 0x46, 0x46]); return h; }
function concatU8(a) { const o = new Uint8Array(a.reduce((n, x) => n + x.length, 0)); let p = 0; for (const x of a) { o.set(x, p); p += x.length; } return o; }
const EXPECTED_PCM = concatU8([TTS[0].chunks[0], TTS[0].chunks[1], mkBytes(2000, 2), mkBytes(1001, 3)]);
const EXPECTED_AUDIO = EXPECTED_PCM.subarray(0, EXPECTED_PCM.length - (EXPECTED_PCM.length % 2));

function makeAi(log, { kind = "response" } = {}) {
  return {
    calls: [],
    async run(model, input, opts) {
      const idx = this.calls.length;
      this.calls.push({ model, input, opts });
      log.push(`tts${idx + 1}`);
      this.onCall?.(idx);
      const spec = TTS[idx % TTS.length];
      if (spec.delay) await sleep(spec.delay);
      const stream = new ReadableStream({
        start(c) { for (const ch of spec.chunks) c.enqueue(ch); c.close(); },
      });
      return kind === "stream" ? stream : new Response(stream);
    },
  };
}

function rig({ env = {}, asr = happyAsr, chat, tts = {} } = {}) {
  const log = [];
  const ai = makeAi(log, tts);
  const asrSockets = [];
  const calls = [];
  const full = { MUSE_API_KEY: "sk-secret-muse", DEVICE_KEY: "dev-key", AI: ai, ...env };
  const state = { storage: fakeStorage() };
  const session = new VoiceSession(state, full);
  session.fetchImpl = async (url, init = {}) => {
    calls.push({ url: String(url), init });
    if (String(url) === "https://api.meta.ai/v1/asr/realtime") {
      const a = new FakeAsr(asr);
      asrSockets.push(a);
      const r = new Response(null, { status: 200 });
      Object.defineProperty(r, "webSocket", { value: a });
      return r;
    }
    if (String(url) === "https://api.meta.ai/v1/asr/transcribe") {
      return new Response(JSON.stringify({ transcript: "batch words" }), { status: 200 });
    }
    if (String(url) === "https://api.meta.ai/v1/chat/completions") {
      if (chat) return chat(init, log);
      const body = sse(DELTAS, { gapAfter: 22, gapMs: 60 });
      return new Response(body, { status: 200, headers: { "content-type": "text/event-stream" } });
    }
    throw new Error("unexpected fetch " + url);
  };
  const dev = new FakeSocket();
  session.attach(dev);
  return { session, dev, ai, asrSockets, calls, log, state, env: full };
}

const summarize = (m) =>
  m.type === "state" ? `state:${m.state}`
    : m.type === "transcript" ? `transcript:${m.final ? "F" : "p"}:${m.text}`
      : m.type === "reply" ? "reply" : m.type;

// ================================================================ splitter

{
  const run = (chunks) => { const s = new SentenceSplitter(); const o = []; for (const c of chunks) o.push(...s.push(c)); o.push(...s.flush()); return o; };
  eq("split basic", run(["Hello there. How are you? Fine!"]), ["Hello there.", "How are you?", "Fine!"]);
  eq("split streamed char by char", run([...ANSWER]), SENTENCES);
  eq("split decimal 3.5 kept", run(["It is 3.5 degrees. Ok"]), ["It is 3.5 degrees.", "Ok"]);
  eq("split decimal across chunks", run(["It is 3", ".5 and 4", ".25 now."]), ["It is 3.5 and 4.25 now."]);
  eq("split abbreviation deterministic", run(["Dr. Smith is here."]), run(["Dr. Smith ", "is here."]));
  eq("split newline flush", run(["first line\nsecond line"]), ["first line", "second line"]);
  eq("split quote after period", run(['He said "go." Then left.']), ['He said "go."', "Then left."]);
  eq("split ellipsis and ?!", run(["Wait... what?! Yes."]), ["Wait...", "what?!", "Yes."]);
  eq("split holds trailing period until flush", (() => { const s = new SentenceSplitter(); return s.push("Done."); })(), []);
  eq("split empty", run([""]), []);
  const long = "word ".repeat(45).trim() + ", " + "more ".repeat(10).trim();
  const parts = run([long]);
  check("split long clause at comma", parts.length === 2 && parts[0].endsWith(","), parts);
  const noComma = run(["abc ".repeat(150)]);
  check("split very long without punctuation", noComma.length >= 2 && noComma.every((p) => p.length <= 405), noComma.map((p) => p.length));
}

// ================================================================ wav

{
  const pcm = new Uint8Array([1, 2, 3, 4, 5, 6]);
  const w = pcmToWav(pcm);
  const v = new DataView(w.buffer);
  const tag = (o) => String.fromCharCode(...w.subarray(o, o + 4));
  check("wav RIFF/WAVE/fmt/data", tag(0) === "RIFF" && tag(8) === "WAVE" && tag(12) === "fmt " && tag(36) === "data");
  eq("wav riff size", v.getUint32(4, true), 36 + 6);
  eq("wav pcm format mono", [v.getUint16(20, true), v.getUint16(22, true)], [1, 1]);
  eq("wav 16000 Hz", v.getUint32(24, true), 16000);
  eq("wav byte rate / align / bits", [v.getUint32(28, true), v.getUint16(32, true), v.getUint16(34, true)], [32000, 2, 16]);
  eq("wav data length", v.getUint32(40, true), 6);
  eq("wav payload", [...w.subarray(44)], [1, 2, 3, 4, 5, 6]);
}

// ================================================================ auth / routing

{
  const stubReqs = [];
  const env = {
    DEVICE_KEY: "dev-key",
    VOICE: {
      idFromName: (n) => n,
      get: (id) => ({ fetch: async (r) => { stubReqs.push({ id, r }); return new Response("do-reached"); } }),
    },
  };
  const req = (path, headers = {}, method = "GET") => new Request("https://w.example" + path, { method, headers });
  const ws = { Upgrade: "websocket" };
  eq("health", await (await worker.fetch(req("/"), env)).text(), "m5-voice ok\n");
  eq("no auth 401", (await worker.fetch(req("/ws", ws), env)).status, 401);
  eq("wrong key 401", (await worker.fetch(req("/ws", { ...ws, authorization: "Bearer nope" }), env)).status, 401);
  eq("non-bearer 401", (await worker.fetch(req("/ws", { ...ws, authorization: "dev-key" }), env)).status, 401);
  {
    // No DEVICE_KEY: the Durable Object answers from the hash it holds.
    const open = { ...env, DEVICE_KEY: undefined };
    const status = async (path, headers, e = open) => (await worker.fetch(req(path, { ...ws, ...headers }), e)).status;
    const k1 = "a".repeat(64), k2 = "b".repeat(64);
    const n = stubReqs.length;
    eq("no DEVICE_KEY: unknown device name 401", await status("/ws?device=stranger", { authorization: "Bearer " + k1 }), 401);
    eq("DEVICE_KEY: unknown device name 401, right key", await status("/ws?device=stranger", { authorization: "Bearer dev-key" }, env), 401);
    eq("epoch suffix is not a device name", await status("/ws?device=core2@4", { authorization: "Bearer " + k1 }), 401);
    eq("DEVICES replaces the default", await status("/ws", { authorization: "Bearer dev-key" }, { ...env, DEVICES: "kitchen" }), 401);
    eq("no DEVICE_KEY: no key 401", await status("/ws", {}), 401);
    eq("none of these reached a DO", stubReqs.length, n);
    eq("no DEVICE_KEY: known name goes to the DO", await status("/ws", { authorization: "Bearer " + k1 }), 200);

    const s = new VoiceSession({ storage: fakeStorage() }, {});
    const doStatus = async (key) => (await s.fetch(req("/ws", { ...ws, ...(key ? { authorization: "Bearer " + key } : {}) }))).status;
    eq("no key configured: DO 401", await doStatus(k1), 401);
    eq("no key configured: same key again 401", await doStatus(k1), 401);
    eq("no key configured: nothing is paired", s.state.storage.m.size, 0);

    // SHA-256 of k1, as an earlier version stored it when it paired.
    const h1 = Array.from(new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(k1))), (b) => b.toString(16).padStart(2, "0")).join("");
    await s.state.storage.put("device_key_sha256", h1);
    eq("paired: its key accepted", await s.keyAccepted(k1), true);
    eq("paired: wrong key 401", await doStatus(k2), 401);
    eq("paired: no key 401", await doStatus(null), 401);
    eq("paired: the hash itself is not a key", await doStatus(h1), 401);
    eq("paired: hash unchanged", s.state.storage.m.get("device_key_sha256"), h1);

    s.env = { DEVICE_KEY: k2 };
    eq("DEVICE_KEY wins over the pairing", [await s.keyAccepted(k2), await s.keyAccepted(k1)], [true, false]);
  }
  eq("unknown path 404", (await worker.fetch(req("/nope"), env)).status, 404);
  eq("POST /ws 404", (await worker.fetch(req("/ws", ws, "POST"), env)).status, 404);
  eq("no upgrade header 426", (await worker.fetch(req("/ws", { authorization: "Bearer dev-key" }), env)).status, 426);
  eq("good key reaches DO", await (await worker.fetch(req("/ws", { ...ws, authorization: "Bearer dev-key" }), env)).text(), "do-reached");
  eq("default device id core2", stubReqs[0].id, "core2");
  await worker.fetch(req("/ws?device=kitchen", { ...ws, authorization: "Bearer dev-key" }), { ...env, DEVICES: "core2, kitchen" });
  eq("?device= picks the DO", stubReqs.at(-1).id, "kitchen");
}

// ================================================================ full realtime turn

{
  const { dev, ai, asrSockets, calls, log, state, session } = rig();
  check("device socket accepted", dev.accepted);
  dev.say({ type: "start" });
  dev.audio(new Array(3200).fill(1));
  dev.audio(new Array(3200).fill(2));
  await until(() => asrSockets.length === 1, "asr socket");
  dev.audio(new Array(1600).fill(3));
  await until(() => asrSockets[0].handshake && asrSockets[0].audioBytes === 8000, "audio forwarded");
  const asr = asrSockets[0];
  let replyEndAtTts1 = null;
  ai.onCall = (i) => { if (i === 0) replyEndAtTts1 = dev.json.some((m) => m.type === "reply_end"); };

  const hs = JSON.parse(asr.handshake);
  eq("handshake body", hs, {
    authorization: { accessToken: "Bearer sk-secret-muse" },
    audioEncoding: "PCM_16KHZ", model: "muse-voice-transcribe-1.0", mode: "PUSH_TO_TALK",
    partialMode: "CUMULATIVE", emitAudioProgress: false,
  });
  check("handshake is the first frame", typeof asr.in[0] === "string" && JSON.parse(asr.in[0]).authorization);
  check("asr connect with Upgrade header", calls[0].init.headers.Upgrade === "websocket");
  check("asr socket accepted", asr.accepted);
  check("buffered audio forwarded as binary", asr.in.slice(1).every((d) => typeof d !== "string"));

  // Make the LLM slower than TTS so overlap is observable.
  const origFetch = session.fetchImpl;
  session.fetchImpl = async (url, init) => { const r = await origFetch(url, init); if (String(url).includes("chat")) log.push("llm-open"); return r; };

  dev.say({ type: "stop" });
  await until(() => dev.json.some((m) => m.type === "state" && m.state === "idle"), "idle");

  const seq = dev.json.map(summarize);
  eq("message sequence", seq.filter((s) => s !== "reply"), [
    "state:listening",
    "state:thinking",
    "transcript:p:what is",
    "transcript:p:what is the weather",
    "transcript:F:What is the weather?",
    "reply_end",
    "state:speaking",
    "audio_end",
    "state:idle",
  ]);
  check("asr received endStream", asr.in.some((d) => d === JSON.stringify({ type: "endStream" })));
  check("asr socket closed after", asr.closed);

  const replies = dev.json.filter((m) => m.type === "reply").map((m) => m.text);
  eq("reply deltas concatenate to the answer", replies.join(""), ANSWER);
  eq("reply deltas were incremental", replies, DELTAS);
  check("reasoning deltas not forwarded", !dev.sent.some((d) => typeof d === "string" && d.includes("thinking about")));

  // chat request
  const chat = calls.find((c) => c.url.endsWith("/chat/completions"));
  const body = JSON.parse(chat.init.body);
  eq("chat auth header", chat.init.headers.Authorization, "Bearer sk-secret-muse");
  eq("chat model/effort/stream/max_tokens", [body.model, body.reasoning_effort, body.stream, body.max_tokens], ["muse-ember-1.1", "low", true, 4096]);
  eq("chat messages", [body.messages[0].role, body.messages.at(-1)], ["system", { role: "user", content: "What is the weather?" }]);
  check("system prompt says short spoken", /one to three short spoken sentences/.test(body.messages[0].content) && /no markdown/.test(body.messages[0].content));

  // TTS
  eq("tts called once per sentence", ai.calls.length, 3);
  eq("tts args", ai.calls[0], {
    model: "@cf/deepgram/aura-1",
    input: { text: SENTENCES[0], speaker: "asteria", encoding: "linear16", container: "none", sample_rate: 16000 },
    opts: { returnRawResponse: true },
  });
  eq("tts sentence texts", ai.calls.map((c) => c.input.text), SENTENCES);
  eq("tts of sentence 1 started before the LLM finished", replyEndAtTts1, false);

  // audio
  const bins = dev.binary;
  check("audio frames <= 4096", bins.every((b) => b.byteLength <= 4096));
  check("audio frames even length", bins.every((b) => b.byteLength % 2 === 0));
  const got = concatU8(bins.map((b) => new Uint8Array(b)));
  eq("audio total bytes", got.length, 8002);
  check("audio in sentence order, header stripped, odd bytes carried", Buffer.compare(Buffer.from(got), Buffer.from(EXPECTED_AUDIO)) === 0);
  const firstSpeaking = dev.sent.findIndex((d) => typeof d === "string" && d.includes('"speaking"'));
  const firstBin = dev.sent.findIndex((d) => typeof d !== "string");
  eq("speaking announced right before first audio", firstSpeaking + 1, firstBin);
  check("audio_end after last audio", dev.sent.findLastIndex((d) => typeof d !== "string") < dev.sent.findIndex((d) => typeof d === "string" && d.includes("audio_end")));

  // history
  await sleep(5);
  eq("history saved to storage", state.storage.m.get("history"), [
    { role: "user", content: "What is the weather?" },
    { role: "assistant", content: ANSWER },
  ]);

  // second turn sees the history
  dev.say({ type: "start" });
  dev.audio(new Array(320).fill(1));
  await until(() => asrSockets.length === 2, "second asr");
  dev.say({ type: "stop" });
  await until(() => dev.json.filter((m) => m.state === "idle").length === 2, "second idle");
  const body2 = JSON.parse(calls.filter((c) => c.url.endsWith("/chat/completions"))[1].init.body);
  eq("second turn includes history", body2.messages.slice(1, 3).map((m) => m.role), ["user", "assistant"]);
  eq("history has two turns now", state.storage.m.get("history").length, 4);

  // reset
  dev.say({ type: "reset" });
  await until(() => state.storage.m.get("history").length === 0, "reset");
  check("reset clears history", state.storage.m.get("history").length === 0);
  check("key never sent to the device", !JSON.stringify(dev.json).includes("sk-secret"));
}

// ================================================================ TTS returning a bare ReadableStream

{
  const { dev, ai } = rig({ tts: { kind: "stream" } });
  dev.say({ type: "start" });
  dev.audio(new Array(320).fill(1));
  await sleep(10);
  dev.say({ type: "stop" });
  await until(() => dev.json.some((m) => m.type === "audio_end"), "audio_end (stream kind)");
  eq("ReadableStream TTS return handled", concatU8(dev.binary.map((b) => new Uint8Array(b))).length, 8002);
  eq("ai called 3x", ai.calls.length, 3);
}

// ================================================================ empty transcript

{
  const { dev, calls } = rig({ asr: (a) => { a.reply({ type: "speechStart" }); a.emit("close"); } });
  dev.say({ type: "start" });
  dev.audio(new Array(320).fill(0));
  await sleep(10);
  dev.say({ type: "stop" });
  await until(() => dev.json.some((m) => m.state === "idle"), "idle after empty");
  eq("empty utterance: listening, thinking, idle only", dev.json.map(summarize), ["state:listening", "state:thinking", "state:idle"]);
  check("empty utterance: no LLM call", !calls.some((c) => c.url.includes("chat")));
}

// ================================================================ upstream errors

{
  const { dev, ai } = rig({ chat: async () => new Response("boom sk-secret-muse", { status: 500 }) });
  dev.say({ type: "start" });
  await sleep(10);
  dev.say({ type: "stop" });
  await until(() => dev.json.some((m) => m.type === "error"), "error");
  await until(() => dev.json.at(-1).type === "state", "idle after error");
  const err = dev.json.find((m) => m.type === "error");
  check("LLM 500 -> error with status", /500/.test(err.message));
  check("error never includes the key", !JSON.stringify(dev.json).includes("sk-secret"));
  eq("error is followed by idle", dev.json.at(-1), { type: "state", state: "idle" });
  eq("no TTS after LLM failure", ai.calls.length, 0);
}
{
  const r = rig();
  r.ai.run = async () => { throw new Error("AI exploded sk-secret-muse"); };
  r.dev.say({ type: "start" });
  await sleep(10);
  r.dev.say({ type: "stop" });
  await until(() => r.dev.json.some((m) => m.type === "error"), "tts error");
  check("TTS failure -> error, key not leaked", !JSON.stringify(r.dev.json).includes("sk-secret") && r.dev.json.at(-1).state === "idle");
  const hist = r.state.storage.m.get("history");
  check("history kept the full reply when only TTS failed", Array.isArray(hist) && hist.length === 2);
}
{
  const r = rig();
  const orig = r.session.fetchImpl;
  r.session.fetchImpl = async (url, init) => {
    if (String(url).includes("asr/realtime")) return new Response("nope", { status: 403 });
    return orig(url, init);
  };
  r.dev.say({ type: "start" });
  await until(() => r.dev.json.some((m) => m.type === "error"), "asr refused");
  check("ASR refused -> error + idle", /403/.test(r.dev.json.find((m) => m.type === "error").message) && r.dev.json.at(-1).state === "idle");
}

// ================================================================ batch ASR

{
  const { dev, calls, asrSockets } = rig({ env: { ASR_MODE: "batch" } });
  dev.say({ type: "start" });
  dev.audio(new Array(320).fill(7));
  dev.audio(new Array(320).fill(9));
  dev.say({ type: "stop" });
  await until(() => dev.json.some((m) => m.type === "audio_end"), "batch turn");
  eq("batch does not open the realtime socket", asrSockets.length, 0);
  const tr = calls.find((c) => c.url === "https://api.meta.ai/v1/asr/transcribe");
  check("batch POSTs multipart", tr.init.method === "POST" && tr.init.body instanceof FormData);
  eq("batch auth header", tr.init.headers.Authorization, "Bearer sk-secret-muse");
  eq("batch request part", JSON.parse(await tr.init.body.get("request").text()), {
    model: "muse-voice-transcribe-1.0", mode: "PUSH_TO_TALK", partialMode: "CUMULATIVE", emitAudioProgress: false,
  });
  const wav = new Uint8Array(await tr.init.body.get("audio").arrayBuffer());
  const v = new DataView(wav.buffer);
  eq("batch wav RIFF", String.fromCharCode(...wav.subarray(0, 4)), "RIFF");
  eq("batch wav 16 kHz mono 16-bit", [v.getUint32(24, true), v.getUint16(22, true), v.getUint16(34, true)], [16000, 1, 16]);
  eq("batch wav data length", v.getUint32(40, true), 640);
  eq("batch wav total size", wav.length, 44 + 640);
  eq("batch wav payload order", [wav[44], wav[44 + 320]], [7, 9]);
  check("batch transcript relayed final", dev.json.some((m) => m.type === "transcript" && m.final === true && m.text === "batch words"));
  const body = JSON.parse(calls.find((c) => c.url.includes("chat")).init.body);
  eq("batch text reaches the LLM", body.messages.at(-1).content, "batch words");
}

// ================================================================ cancel mid-reply

{
  const log = [];
  const { dev, state, ai, calls } = rig({
    chat: async (init) => {
      // Two deltas, then stall until aborted.
      const enc = new TextEncoder();
      const ev = (d) => enc.encode(`data: ${JSON.stringify({ choices: [{ delta: { content: d } }] })}\n\n`);
      let n = 0;
      const body = new ReadableStream({
        async pull(c) {
          if (n === 0) { c.enqueue(ev("First part.")); n++; return; }
          if (n === 1) { c.enqueue(ev(" Second")); n++; return; }
          await new Promise((res, rej) => init.signal.addEventListener("abort", () => { log.push("aborted"); rej(new Error("abort")); }));
        },
      });
      return new Response(body, { status: 200 });
    },
  });
  dev.say({ type: "start" });
  await sleep(10);
  dev.say({ type: "stop" });
  await until(() => dev.json.filter((m) => m.type === "reply").length === 2, "two deltas");
  const before = dev.sent.length;
  dev.say({ type: "cancel" });
  await until(() => log.includes("aborted"), "LLM fetch aborted");
  await sleep(150);
  check("cancel aborts the in-flight LLM fetch", log.includes("aborted"));
  eq("cancel sends idle", dev.json.at(-1), { type: "state", state: "idle" });
  const after = dev.sent.slice(before).filter((d) => typeof d === "string").map((d) => JSON.parse(d));
  eq("nothing but idle after cancel", after, [{ type: "state", state: "idle" }]);
  eq("partial reply stored on cancel", state.storage.m.get("history"), [
    { role: "user", content: "What is the weather?" },
    { role: "assistant", content: "First part. Second" },
  ]);
  check("no audio_end after cancel", !dev.json.some((m) => m.type === "audio_end"));
  check("tts began for the finished sentence only", ai.calls.length === 1 && ai.calls[0].input.text === "First part.");
}

// ================================================================ new start aborts the old turn

{
  let aborted = false;
  const { dev, asrSockets } = rig({
    chat: async (init) => new Response(new ReadableStream({
      pull: () => new Promise((_, rej) => init.signal.addEventListener("abort", () => { aborted = true; rej(new Error("x")); })),
    }), { status: 200 }),
  });
  dev.say({ type: "start" });
  await sleep(10);
  dev.say({ type: "stop" });
  await until(() => dev.json.some((m) => m.state === "thinking"), "thinking");
  await sleep(30);
  dev.say({ type: "start" });
  await until(() => aborted, "abort on new start");
  check("new start aborts in-flight LLM fetch", aborted);
  eq("new start announces listening", dev.json.at(-1), { type: "state", state: "listening" });
  await until(() => asrSockets.length === 2, "fresh asr");
  check("new start opens a fresh ASR socket", asrSockets[0].closed && !asrSockets[1].closed);
  check("no error from the aborted turn", !dev.json.some((m) => m.type === "error"));
}

// ================================================================ device disconnect / replacement

{
  const r = rig();
  const dev2 = new FakeSocket();
  r.session.attach(dev2);
  eq("second device socket replaces the first", r.dev.closed.reason, "replaced");
  r.dev.say({ type: "start" });
  await sleep(5);
  eq("old socket's messages are ignored", dev2.json.length, 0);
}

// ================================================================ keyless: Whisper + AI Gateway BYOK

{
  const r = rig({ env: { MUSE_API_KEY: undefined } });
  const ttsRun = r.ai.run.bind(r.ai);
  const whisper = [];
  r.ai.run = async (model, input, opts) => {
    if (model === "@cf/openai/whisper-large-v3-turbo") { whisper.push(input); return { text: " hello keyless " }; }
    if (model.startsWith("custom-muse/")) return new Response('{"success":false}', { status: 502 });
    return ttsRun(model, input, opts);
  };
  const gw = [];
  r.ai.gateway = (id) => ({
    run: async (req) => { gw.push({ id, req }); return new Response(sse(DELTAS), { status: 200 }); },
  });
  r.dev.say({ type: "start" });
  r.dev.audio(mkBytes(3200, 7));
  r.dev.say({ type: "stop" });
  await until(() => r.dev.json.some((m) => m.type === "audio_end"), "keyless audio_end");
  await until(() => r.dev.json.at(-1)?.state === "idle", "keyless idle");
  eq("keyless: no direct Meta calls", r.calls.length, 0);
  eq("keyless: whisper got a base64 wav", atob(whisper[0].audio).slice(0, 4), "RIFF");
  check("keyless: final transcript from whisper", r.dev.json.some((m) => m.type === "transcript" && m.final && m.text === "hello keyless"));
  eq("keyless: gateway id", gw[0].id, "claude-and-friends");
  eq("keyless: provider/endpoint", [gw[0].req.provider, gw[0].req.endpoint], ["custom-muse", "chat/completions"]);
  eq("keyless: model", gw[0].req.query.model, "muse-ember-1.1");
  check("keyless: no Authorization header sent", !Object.keys(gw[0].req.headers).some((k) => k.toLowerCase() === "authorization"));
  eq("keyless: reply text", r.dev.json.filter((m) => m.type === "reply").map((m) => m.text).join(""), ANSWER);
}

// --- gateway token: provider-native route, cf-aig-authorization ---
{
  const r = rig({ env: { MUSE_API_KEY: undefined, AIG_TOKEN: "aig-test-token" } });
  const ttsRun = r.ai.run.bind(r.ai);
  r.ai.run = async (model, input, opts) => {
    if (model === "@cf/openai/whisper-large-v3-turbo") return { text: "hi token" };
    return ttsRun(model, input, opts);
  };
  r.ai.gateway = (id) => ({ getUrl: async (p) => `https://gateway.ai.cloudflare.com/v1/acct/${id}/${p}/`, run: async () => { throw new Error("binding route used"); } });
  const inner = r.session.fetchImpl;
  r.session.fetchImpl = async (url, init = {}) => {
    if (String(url).startsWith("https://gateway.ai.cloudflare.com/")) {
      r.calls.push({ url: String(url), init });
      return new Response(sse(DELTAS), { status: 200, headers: { "content-type": "text/event-stream" } });
    }
    return inner(url, init);
  };
  r.dev.say({ type: "start" });
  r.dev.audio(mkBytes(3200, 7));
  r.dev.say({ type: "stop" });
  await until(() => r.dev.json.some((m) => m.type === "audio_end"), "token audio_end");
  const c = r.calls.find((x) => x.url.startsWith("https://gateway"));
  eq("token: provider-native url", c?.url, "https://gateway.ai.cloudflare.com/v1/acct/claude-and-friends/custom-muse/chat/completions");
  eq("token: cf-aig-authorization", c?.init.headers["cf-aig-authorization"], "Bearer aig-test-token");
  check("token: no provider Authorization", !("Authorization" in (c?.init.headers || {})));
  eq("token: reply text", r.dev.json.filter((m) => m.type === "reply").map((m) => m.text).join(""), ANSWER);
}

// --- upstream errors that quote the request: shown to the device, not logged ---
{
  const quote = JSON.stringify({ error: { code: 2006, message: "bad input: What is the weather?" } });
  const r = rig({ chat: () => new Response(quote, { status: 400 }) });
  r.dev.say({ type: "start" });
  await until(() => r.asrSockets.length, "asr socket");
  r.dev.say({ type: "stop" });
  await until(() => r.dev.json.some((m) => m.type === "error"), "llm error");
  check("llm error: device sees the detail", /\(400\).*2006/.test(r.dev.json.find((m) => m.type === "error").message));

  const g = rig({ env: { MUSE_API_KEY: undefined } });
  g.ai.run = async (model) => {
    if (model.startsWith("@cf/openai/whisper")) return { text: "What is the weather?" };
    throw new Error("cannot run: What is the weather?");
  };
  g.ai.gateway = () => ({ run: async () => new Response(quote, { status: 502 }) });
  g.dev.say({ type: "start" });
  g.dev.audio(mkBytes(3200, 7));
  g.dev.say({ type: "stop" });
  await until(() => g.dev.json.some((m) => m.type === "error"), "gateway error");
  check("gateway error: status and code logged", logged.some((l) => l.includes('"gw_attempt"') && l.includes('"status":502') && l.includes('"code":2006')));
}

// --- the logs hold no speech, answer or key ---
{
  check("logs: transcript length logged", logged.some((l) => /"voice":"transcript","chars":20,"ms":\d+}/.test(l)));
  for (const s of ["weather", "batch words", "hello keyless", "hi token", "degrees", "Stay warm", "sk-secret-muse", "dev-key", "aig-test-token", "a".repeat(64), "b".repeat(64)]) {
    check(`logs: no ${JSON.stringify(s.slice(0, 20))}`, !logged.some((l) => l.includes(s)), logged.find((l) => l.includes(s)));
  }
}

console.log(`ok: ${checks} checks`);
check("at least 30 checks", checks >= 30);
