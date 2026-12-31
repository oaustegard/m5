// m5-voice: gateway for the Core2 push-to-talk voice assistant.
//
// The Core2 holds one WebSocket to /ws (protocol: ../README.md). Per
// utterance the VoiceSession Durable Object
//   1. streams the microphone PCM to Muse Voice Transcribe (realtime
//      WebSocket, or one batch POST when ASR_MODE=batch),
//   2. sends the text to Muse Ember (OpenAI-compatible chat, streamed) and
//      relays each delta to the screen,
//   3. cuts the streaming answer into sentences and synthesises each with
//      Deepgram Aura on Workers AI, sending the PCM back strictly in order.
//
// Secrets: MUSE_API_KEY, DEVICE_KEY. Vars: MUSE_MODEL, REASONING_EFFORT,
// TTS_SPEAKER, ASR_MODE (realtime|batch), DEVICES (accepted device names),
// DO_EPOCH. Binding: AI, VOICE.
//
// Every upstream goes through a seam so tests can mock it: the DO calls
// this.fetchImpl (default globalThis.fetch) and env.AI.run, and takes a
// socket-like object in attach() (the real WebSocketPair is only used in
// fetch()).

const ASR_REALTIME_URL = "https://api.meta.ai/v1/asr/realtime";
const ASR_BATCH_URL = "https://api.meta.ai/v1/asr/transcribe";
const CHAT_URL = "https://api.meta.ai/v1/chat/completions";
const ASR_MODEL = "muse-voice-transcribe-1.0";
const WHISPER_MODEL = "@cf/openai/whisper-large-v3-turbo";
const DEFAULT_GATEWAY = "claude-and-friends"; // its custom provider "custom-muse" holds the Meta key
const TTS_MODEL = "@cf/deepgram/aura-1";
const SAMPLE_RATE = 16000;
const AUDIO_CHUNK = 4096;
const HISTORY_KEEP = 40; // messages: 20 turns
const MAX_TOKENS = 4096; // the model reasons first; reasoning bills as output
const COMMA_SPLIT_AT = 200;
const HARD_SPLIT_AT = 400;
const ASR_FINISH_MS = 15000;

const SYSTEM_PROMPT =
  "You are a voice assistant running on a tiny handheld device with a small " +
  "screen and a speaker. Your answer is spoken aloud. Answer in one to three " +
  "short spoken sentences. Use plain words only: no markdown, no lists, no " +
  "emoji, no symbols, no URLs. If you do not know, say so briefly.";

const text = (body, status = 200) =>
  new Response(body, { status, headers: { "content-type": "text/plain; charset=utf-8" } });

// Constant-time comparison: hash both sides to equal length, then XOR.
async function safeEqual(a, b) {
  const enc = new TextEncoder();
  const [ha, hb] = await Promise.all([
    crypto.subtle.digest("SHA-256", enc.encode(String(a))),
    crypto.subtle.digest("SHA-256", enc.encode(String(b))),
  ]);
  const x = new Uint8Array(ha);
  const y = new Uint8Array(hb);
  let diff = 0;
  for (let i = 0; i < x.length; i++) diff |= x[i] ^ y[i];
  return diff === 0;
}

const bearer = (request) => /^Bearer (.+)$/.exec(request.headers.get("authorization") || "")?.[1] || null;

async function authorized(request, env) {
  if (!env.DEVICE_KEY) return false;
  const key = bearer(request);
  if (!key) return false;
  return safeEqual(key, env.DEVICE_KEY);
}

// The names a device may give in ?device= (comma-separated in DEVICES). Any
// other name is refused before a Durable Object is created for it.
const deviceNames = (env) => (env.DEVICES || "core2").split(",").map((s) => s.trim()).filter(Boolean);

async function sha256hex(s) {
  const d = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(s));
  return Array.from(new Uint8Array(d), (b) => b.toString(16).padStart(2, "0")).join("");
}

// ---------------------------------------------------------------- helpers

// One JSON line per pipeline step, for Workers Logs. Never pass a key here, nor
// anything that can hold what was said: no transcript, answer or upstream body.
const vlog = (step, data = {}) => { try { console.log(JSON.stringify({ voice: step, ...data })); } catch {} };

// Cuts streamed text into speakable sentences. push() returns the complete
// sentences available so far; flush() returns the remainder. Deterministic:
// a boundary is . ! or ? (plus closing quotes/brackets) followed by
// whitespace, so "3.5" never splits, but "Dr. Smith" does. A newline always
// ends a sentence. Past ~200 characters without a boundary the buffer is cut
// at its last comma; past ~400 at its last space.
export class SentenceSplitter {
  constructor() {
    this.buf = "";
  }
  push(chunk) {
    this.buf += chunk;
    const out = [];
    for (;;) {
      const cut = this.#cutPoint();
      if (cut < 0) break;
      const s = this.buf.slice(0, cut).trim();
      this.buf = this.buf.slice(cut);
      if (s) out.push(s);
    }
    return out;
  }
  flush() {
    const s = this.buf.trim();
    this.buf = "";
    return s ? [s] : [];
  }
  #cutPoint() {
    const b = this.buf;
    const re = /[.!?]+["')\]]*(?=\s)|\n/g;
    const m = re.exec(b);
    if (m) return m.index + m[0].length;
    if (b.length > COMMA_SPLIT_AT) {
      const i = b.lastIndexOf(", ");
      if (i > 0) return i + 1;
    }
    if (b.length > HARD_SPLIT_AT) {
      const i = b.lastIndexOf(" ", HARD_SPLIT_AT);
      if (i > 0) return i + 1;
    }
    return -1;
  }
}

const speakable = (s) => /[\p{L}\p{N}]/u.test(s);

// 44-byte canonical WAV header for 16 kHz mono 16-bit PCM, followed by the PCM.
export function pcmToWav(pcm, sampleRate = SAMPLE_RATE) {
  const out = new Uint8Array(44 + pcm.length);
  const v = new DataView(out.buffer);
  const tag = (o, s) => { for (let i = 0; i < 4; i++) out[o + i] = s.charCodeAt(i); };
  tag(0, "RIFF");
  v.setUint32(4, 36 + pcm.length, true);
  tag(8, "WAVE");
  tag(12, "fmt ");
  v.setUint32(16, 16, true);
  v.setUint16(20, 1, true); // PCM
  v.setUint16(22, 1, true); // mono
  v.setUint32(24, sampleRate, true);
  v.setUint32(28, sampleRate * 2, true);
  v.setUint16(32, 2, true);
  v.setUint16(34, 16, true);
  tag(36, "data");
  v.setUint32(40, pcm.length, true);
  out.set(pcm, 44);
  return out;
}

function concat(parts) {
  let n = 0;
  for (const p of parts) n += p.length;
  const out = new Uint8Array(n);
  let o = 0;
  for (const p of parts) { out.set(p, o); o += p.length; }
  return out;
}

function toBytes(data) {
  if (data == null || typeof data === "string") return null;
  if (data instanceof Uint8Array) return data;
  if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  if (data instanceof ArrayBuffer) return new Uint8Array(data);
  // An ArrayBuffer from another realm fails instanceof; duck-type it.
  if (typeof data.byteLength === "number" && typeof data.slice === "function") return new Uint8Array(data);
  return null;
}

async function readAll(stream) {
  const reader = stream.getReader();
  const parts = [];
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    const b = toBytes(value);
    if (b) parts.push(b);
  }
  return concat(parts);
}

class AsyncQueue {
  constructor() { this.items = []; this.waiters = []; this.closed = false; }
  push(x) {
    const w = this.waiters.shift();
    if (w) w(x); else this.items.push(x);
  }
  close() {
    this.closed = true;
    for (const w of this.waiters.splice(0)) w(undefined);
  }
  next() {
    if (this.items.length) return Promise.resolve(this.items.shift());
    if (this.closed) return Promise.resolve(undefined);
    return new Promise((r) => this.waiters.push(r));
  }
}

// Carries a message that is safe to log and to show the device. detail is
// upstream text, which can quote the request: the device gets it, the logs don't.
class Failure extends Error {
  constructor(message, detail = "") {
    super(message);
    this.detail = detail;
  }
}

// The numeric error code in an upstream error body, for the logs.
const errorCode = (body) => Number(/"code"\s*:\s*"?(\d{1,6})\b/.exec(body)?.[1]) || undefined;

const wsText = (data) => (typeof data === "string" ? data : new TextDecoder().decode(data));

// ---------------------------------------------------------------- the DO

export class VoiceSession {
  constructor(state, env) {
    this.state = state;
    this.env = env;
    this.fetchImpl = globalThis.fetch.bind(globalThis);
    this.ws = null;
    this.utt = null;
    this.history = null;
  }

  // With a DEVICE_KEY secret only that key is accepted. Without one, only the
  // key whose SHA-256 this object already holds, from when a new object kept the
  // first key it saw (until 2026-12-31). Nothing writes that hash any more, so an
  // object without one refuses everybody.
  async keyAccepted(key) {
    if (!key) return false;
    if (this.env.DEVICE_KEY) return safeEqual(key, this.env.DEVICE_KEY);
    const stored = await this.state.storage.get("device_key_sha256");
    if (!stored) {
      vlog("refused", { reason: "no key configured" });
      return false;
    }
    const ok = await safeEqual(await sha256hex(key), stored);
    if (!ok) vlog("refused", { reason: "wrong key" });
    return ok;
  }

  // Durable Object entry: upgrade and hand the server half to attach().
  async fetch(request) {
    if ((request.headers.get("upgrade") || "").toLowerCase() !== "websocket") {
      return text("expected websocket", 426);
    }
    if (!(await this.keyAccepted(bearer(request)))) return text("unauthorized\n", 401);
    const pair = new WebSocketPair();
    const [client, server] = [pair[0], pair[1]];
    this.attach(server);
    return new Response(null, { status: 101, webSocket: client });
  }

  // Takes any socket-like object (accept/addEventListener/send/close).
  attach(socket) {
    if (this.ws && this.ws !== socket) {
      this.#abort(this.utt);
      try { this.ws.close(1000, "replaced"); } catch {}
    }
    this.ws = socket;
    socket.accept();
    socket.addEventListener("message", (ev) => {
      if (this.ws !== socket) return;
      this.#onDeviceMessage(ev.data).catch(() => {});
    });
    const gone = () => {
      if (this.ws !== socket) return;
      this.#abort(this.utt);
      this.ws = null;
    };
    socket.addEventListener("close", gone);
    socket.addEventListener("error", gone);
  }

  // ---- device side

  #send(u, obj) {
    if (u && u.dead) return;
    try { this.ws?.send(JSON.stringify(obj)); } catch {}
  }

  #sendBinary(u, bytes) {
    if (u.dead) return;
    try { this.ws?.send(bytes); } catch {}
  }

  #state(u, s) {
    if (u.dead || u.state === s) return;
    u.state = s;
    this.#send(u, { type: "state", state: s });
  }

  #fail(u, err, fallback) {
    if (u.dead) return;
    const known = err instanceof Failure;
    const message = known ? err.message : fallback;
    vlog("error", { message, ms: Date.now() - (u.t0 || Date.now()) });
    this.#send(u, { type: "error", message: (known && err.detail ? message + " " + err.detail : message).slice(0, 160) });
    this.#state(u, "idle");
    this.#abort(u, { silent: true });
  }

  async #onDeviceMessage(data) {
    if (data && typeof data !== "string" && typeof data.arrayBuffer === "function" && !(data instanceof ArrayBuffer)) {
      data = await data.arrayBuffer(); // Blob
    }
    const bytes = typeof data === "string" ? null : toBytes(data);
    if (typeof data !== "string" && !bytes) vlog("unknown_frame", { type: typeof data, ctor: data?.constructor?.name });
    if (bytes) {
      const u = this.utt;
      if (u && !u.frames) vlog("first_frame", { bytes: bytes.length, afterStartMs: Date.now() - u.tStart, dead: u.dead, stopped: u.stopped });
      if (u) u.frames = (u.frames || 0) + 1;
      if (!u || u.dead || u.stopped) return;
      if (u.mode !== "realtime") u.pcm.push(bytes.slice());
      else if (u.asrOpen) this.#asrSend(u, bytes.slice());
      else u.pending.push(bytes.slice());
      return;
    }
    if (typeof data !== "string") return;
    let msg;
    try { msg = JSON.parse(data); } catch { return; }
    switch (msg?.type) {
      case "start": return this.#start();
      case "stop": return this.#stop();
      case "cancel": return this.#cancel();
      case "reset": return this.#reset();
    }
  }

  // ---- lifecycle

  #abort(u, { silent = false } = {}) {
    if (!u || u.dead) return;
    u.dead = true;
    try { u.ac.abort(); } catch {}
    try { u.asr?.close(1000, "done"); } catch {}
    u.wakeAsr?.();
    // A cancelled answer keeps the part that was written.
    if (!silent && u.llmStarted && !u.saved && u.reply.trim()) this.#saveTurn(u, u.reply);
  }

  #newUtt() {
    return {
      dead: false, stopped: false, state: null, ac: new AbortController(),
      // Without a Meta key, speech goes to Whisper on Workers AI (no key needed).
      mode: !this.env.MUSE_API_KEY ? "whisper" : this.env.ASR_MODE === "batch" ? "batch" : "realtime",
      pcm: [], pending: [], asr: null, asrOpen: false, asrReady: null,
      finals: [], curFinal: "", lastPartial: "", sentFinalText: null,
      asrDone: null, wakeAsr: null,
      llmStarted: false, saved: false, reply: "", userText: "",
    };
  }

  #start() {
    this.#abort(this.utt);
    const u = this.#newUtt();
    u.tStart = Date.now();
    vlog("start", {});
    this.utt = u;
    this.#state(u, "listening");
    if (u.mode === "realtime") {
      u.asrReady = this.#openAsr(u).catch((e) => {
        this.#fail(u, e, "speech recognition unavailable");
      });
    }
  }

  #cancel() {
    const u = this.utt;
    if (!u) return;
    const wasActive = !u.dead;
    this.#abort(u);
    if (wasActive) {
      try { this.ws?.send(JSON.stringify({ type: "state", state: "idle" })); } catch {}
    }
  }

  async #reset() {
    this.#abort(this.utt);
    this.history = [];
    await this.state.storage.put("history", []);
  }

  async #stop() {
    const u = this.utt;
    if (!u || u.dead || u.stopped) return;
    u.stopped = true;
    u.t0 = Date.now();
    {
      const pcm = concat(u.pcm);
      let peak = 0;
      for (let i = 0; i + 1 < pcm.length; i += 2) { const v = Math.abs((pcm[i] | (pcm[i + 1] << 8)) << 16 >> 16); if (v > peak) peak = v; }
      vlog("stop", { heldMs: Date.now() - u.tStart, frames: u.frames || 0, mode: u.mode, bytes: pcm.length, seconds: +(pcm.length / 32000).toFixed(2), peak });
    }
    this.#state(u, "thinking");
    try {
      const userText = u.mode === "whisper" ? await this.#whisperAsr(u)
        : u.mode === "batch" ? await this.#batchAsr(u) : await this.#finishAsr(u);
      if (u.dead) return;
      u.userText = userText.trim();
      vlog("transcript", { chars: u.userText.length, ms: Date.now() - u.t0 });
      if (!u.userText) {
        this.#state(u, "idle");
        this.#abort(u, { silent: true });
        return;
      }
      await this.#answer(u);
    } catch (e) {
      if (u.dead) return;
      this.#fail(u, e, "something went wrong");
    }
  }

  // ---- speech to text: realtime

  async #openAsr(u) {
    let resp;
    try {
      resp = await this.fetchImpl(ASR_REALTIME_URL, { headers: { Upgrade: "websocket" }, signal: u.ac.signal });
    } catch (e) {
      if (u.dead) return;
      throw new Failure("speech recognition unreachable");
    }
    const ws = resp?.webSocket;
    if (!ws) throw new Failure(`speech recognition refused (${resp?.status ?? "no socket"})`);
    if (u.dead) { try { ws.accept(); ws.close(1000, "done"); } catch {} return; }
    ws.accept();
    u.asr = ws;
    u.asrDone = new Promise((resolve) => { u.wakeAsr = resolve; });
    ws.addEventListener("message", (ev) => this.#onAsrEvent(u, ev.data));
    ws.addEventListener("close", () => u.wakeAsr());
    ws.addEventListener("error", () => { u.asrError = true; u.wakeAsr(); });
    ws.send(JSON.stringify({
      authorization: { accessToken: "Bearer " + this.env.MUSE_API_KEY },
      audioEncoding: "PCM_16KHZ",
      model: ASR_MODEL,
      mode: "PUSH_TO_TALK",
      partialMode: "CUMULATIVE",
      emitAudioProgress: false,
    }));
    u.asrOpen = true;
    for (const b of u.pending.splice(0)) this.#asrSend(u, b);
  }

  #asrSend(u, bytes) {
    try { u.asr.send(bytes); } catch {}
  }

  #cumulative(u, partial) {
    return [...u.finals, partial].filter(Boolean).join(" ").trim();
  }

  #onAsrEvent(u, data) {
    if (u.dead) return;
    let ev;
    try { ev = JSON.parse(wsText(data)); } catch { return; }
    const body = (ev.text ?? ev.transcript ?? "");
    const t = typeof body === "string" ? body : "";
    switch (ev.type) {
      case "transcript":
        if (ev.final === true) {
          u.curFinal = t;
          u.lastPartial = "";
        } else {
          u.lastPartial = t;
        }
        {
          const cum = this.#cumulative(u, ev.final === true ? t : u.lastPartial);
          const fin = ev.final === true;
          if (fin) u.sentFinalText = cum;
          this.#send(u, { type: "transcript", text: cum, final: fin });
        }
        break;
      case "speechComplete": {
        const turn = (t || u.curFinal || u.lastPartial).trim();
        u.curFinal = "";
        u.lastPartial = "";
        if (turn) u.finals.push(turn);
        const all = u.finals.join(" ");
        if (all && u.sentFinalText !== all) {
          u.sentFinalText = all;
          this.#send(u, { type: "transcript", text: all, final: true });
        }
        break;
      }
      case "error":
        u.asrFailed = true;
        u.wakeAsr?.();
        break;
      default:
        break; // speechStart, speechEnd, speaker, audioProgress, sessionId, unknown
    }
  }

  async #finishAsr(u) {
    await u.asrReady;
    if (u.dead) return "";
    if (!u.asr) throw new Failure("speech recognition unavailable");
    try { u.asr.send(JSON.stringify({ type: "endStream" })); } catch {}
    let timer;
    const timeout = new Promise((r) => { timer = setTimeout(r, ASR_FINISH_MS); });
    await Promise.race([u.asrDone, timeout]);
    clearTimeout(timer);
    if (u.dead) return "";
    try { u.asr.close(1000, "done"); } catch {}
    if (u.asrFailed && !u.finals.length && !u.lastPartial && !u.curFinal) {
      throw new Failure("speech recognition failed");
    }
    // Leftovers that never got a speechComplete still count.
    const tail = (u.curFinal || u.lastPartial).trim();
    if (tail) u.finals.push(tail);
    const all = u.finals.join(" ").trim();
    if (all && u.sentFinalText !== all) this.#send(u, { type: "transcript", text: all, final: true });
    return all;
  }

  // ---- speech to text: Whisper on Workers AI (used when MUSE_API_KEY is unset)

  async #whisperAsr(u) {
    const pcm = concat(u.pcm);
    if (!pcm.length) return "";
    const wav = pcmToWav(pcm);
    let bin = "";
    for (let i = 0; i < wav.length; i += 0x8000) bin += String.fromCharCode(...wav.subarray(i, i + 0x8000));
    let out;
    try {
      out = await this.env.AI.run(WHISPER_MODEL, { audio: btoa(bin), language: "en" });
    } catch (e) {
      if (u.dead) return "";
      throw new Failure("speech recognition error", String(e?.message || e).slice(0, 80));
    }
    const t = String(out?.text ?? "").trim();
    if (t) this.#send(u, { type: "transcript", text: t, final: true });
    return t;
  }

  // ---- speech to text: batch

  async #batchAsr(u) {
    const pcm = concat(u.pcm);
    if (!pcm.length) return "";
    const form = new FormData();
    form.append("request", new Blob([JSON.stringify({
      model: ASR_MODEL, mode: "PUSH_TO_TALK", partialMode: "CUMULATIVE", emitAudioProgress: false,
    })], { type: "application/json" }), "request.json");
    form.append("audio", new Blob([pcmToWav(pcm)], { type: "audio/wav" }), "audio.wav");
    let resp;
    try {
      resp = await this.fetchImpl(ASR_BATCH_URL, {
        method: "POST",
        headers: { Authorization: "Bearer " + this.env.MUSE_API_KEY },
        body: form,
        signal: u.ac.signal,
      });
    } catch {
      if (u.dead) return "";
      throw new Failure("speech recognition unreachable");
    }
    if (!resp.ok) throw new Failure(`speech recognition error (${resp.status})`);
    let data;
    try { data = await resp.json(); } catch { throw new Failure("speech recognition returned junk"); }
    const t = String(data?.transcript ?? data?.text ?? "").trim();
    if (t) this.#send(u, { type: "transcript", text: t, final: true });
    return t;
  }

  // ---- answer: LLM stream -> sentences -> TTS -> device

  async #loadHistory() {
    if (!this.history) {
      const h = await this.state.storage.get("history");
      this.history = Array.isArray(h) ? h : [];
    }
    return this.history;
  }

  #saveTurn(u, reply) {
    u.saved = true;
    const h = this.history ?? [];
    h.push({ role: "user", content: u.userText }, { role: "assistant", content: reply });
    if (h.length > HISTORY_KEEP) h.splice(0, h.length - HISTORY_KEEP);
    this.history = h;
    return this.state.storage.put("history", h.slice());
  }

  async #answer(u) {
    const history = await this.#loadHistory();
    if (u.dead) return;
    const q = new AsyncQueue();
    const sender = this.#sendAudio(u, q);
    sender.catch(() => {});
    const splitter = new SentenceSplitter();
    const speak = (sentences) => {
      for (const s of sentences) {
        if (!speakable(s)) continue;
        const job = { text: s, promise: this.#synthesize(u, s) };
        job.promise.catch(() => {}); // surfaced by the sender, in order
        q.push(job);
      }
    };

    u.llmStarted = true;
    try {
      await this.#streamChat(u, history, (delta) => {
        u.reply += delta;
        this.#send(u, { type: "reply", text: delta });
        speak(splitter.push(delta));
      });
      if (u.dead) { q.close(); return; }
      speak(splitter.flush());
      q.close();
      this.#send(u, { type: "reply_end" });
      if (!u.reply.trim()) throw new Failure("empty answer");
      await this.#saveTurn(u, u.reply);
      await sender;
      if (u.dead) return;
      this.#send(u, { type: "audio_end" });
      vlog("done", { replyChars: u.reply.length, ms: Date.now() - u.t0 });
      this.#state(u, "idle");
      this.#abort(u, { silent: true });
    } catch (e) {
      q.close();
      if (u.dead) return;
      this.#fail(u, e, "something went wrong");
    }
  }

  async #streamChat(u, history, onDelta) {
    const env = this.env;
    const body = {
      model: env.MUSE_MODEL || "muse-ember-1.1",
      messages: [
        { role: "system", content: SYSTEM_PROMPT },
        ...history,
        { role: "user", content: u.userText },
      ],
      stream: true,
      reasoning_effort: env.REASONING_EFFORT || "low",
      max_tokens: MAX_TOKENS,
    };
    let resp;
    try {
      if (env.MUSE_API_KEY) {
        resp = await this.fetchImpl(CHAT_URL, {
          method: "POST",
          headers: {
            Authorization: "Bearer " + env.MUSE_API_KEY,
            "Content-Type": "application/json",
            Accept: "text/event-stream",
          },
          body: JSON.stringify(body),
          signal: u.ac.signal,
        });
      } else {
        // No key here: go through the AI Gateway, whose custom provider holds
        // the Meta key (BYOK). The binding is pre-authenticated to the gateway.
        // The universal endpoint skipped the stored key once (byok null, 502
        // 2006), so try the known shapes in order and keep the first that works.
        resp = await this.#gatewayChat(body);
      }
    } catch (e) {
      if (u.dead) return;
      throw new Failure("language model unreachable", String(e?.message || e).slice(0, 80));
    }
    vlog("llm_response", { status: resp.status, ms: Date.now() - u.t0 });
    if (!resp.ok) {
      let detail = "";
      try { detail = (await resp.text()).replace(/\s+/g, " ").slice(0, 100); } catch {}
      if (env.MUSE_API_KEY) detail = detail.split(env.MUSE_API_KEY).join("***");
      if (env.AIG_TOKEN) detail = detail.split(env.AIG_TOKEN).join("***");
      detail = detail.replace(/\b(sk|ghp|xox[a-z])[-_][\w-]+/gi, "***");
      throw new Failure(`language model error (${resp.status})`, detail);
    }
    if ((resp.headers?.get?.("content-type") || "").includes("application/json")) {
      let j; try { j = await resp.json(); } catch { throw new Failure("language model sent bad JSON"); }
      const c = j?.choices?.[0]?.message?.content;
      if (typeof c === "string" && c) onDelta(c);
      return;
    }
    if (!resp.body) throw new Failure("language model sent no stream");
    const reader = resp.body.getReader();
    const dec = new TextDecoder();
    let buf = "";
    const line = (l) => {
      if (!l.startsWith("data:")) return false;
      const payload = l.slice(5).trim();
      if (payload === "[DONE]") return true;
      let j;
      try { j = JSON.parse(payload); } catch { return false; }
      const c = j?.choices?.[0]?.delta?.content; // reasoning / reasoning_content are ignored
      if (typeof c === "string" && c) onDelta(c);
      return false;
    };
    try {
      for (;;) {
        if (u.dead) return;
        let r;
        try { r = await reader.read(); } catch {
          if (u.dead) return;
          throw new Failure("language model stream broke");
        }
        if (u.dead) return;
        if (r.done) break;
        buf += dec.decode(r.value, { stream: true });
        let nl;
        while ((nl = buf.indexOf("\n")) >= 0) {
          const l = buf.slice(0, nl).replace(/\r$/, "");
          buf = buf.slice(nl + 1);
          if (line(l)) return;
        }
      }
      buf += dec.decode();
      if (buf.trim()) line(buf.replace(/\r$/, ""));
    } finally {
      try { await reader.cancel(); } catch {}
    }
  }

  async #gatewayChat(body) {
    const env = this.env;
    const gwId = env.AI_GATEWAY || DEFAULT_GATEWAY;
    const provider = env.MUSE_PROVIDER || "custom-muse";
    const { model, ...rest } = body;
    const attempts = {
      run_model: () => env.AI.run(provider + "/" + model, rest, {
        gateway: { id: gwId }, returnRawResponse: true,
      }),
      universal_alias: () => env.AI.gateway(gwId).run({
        provider, endpoint: "chat/completions",
        headers: { "Content-Type": "application/json", Accept: "text/event-stream", "cf-aig-byok-alias": "default" },
        query: body,
      }),
      universal_nostream: () => env.AI.gateway(gwId).run({
        provider, endpoint: "chat/completions",
        headers: { "Content-Type": "application/json", "cf-aig-byok-alias": "default" },
        query: { ...body, stream: false },
      }),
      universal: () => env.AI.gateway(gwId).run({
        provider, endpoint: "chat/completions",
        headers: { "Content-Type": "application/json", Accept: "text/event-stream" },
        query: body,
      }),
    };
    if (env.AIG_TOKEN) {
      // Provider-native endpoint with a gateway token: the route on which the
      // gateway applies the stored Meta key (BYOK). Binding routes don't.
      let url = await env.AI.gateway(gwId).getUrl(provider);
      url = String(url).replace(/\/$/, "") + "/chat/completions";
      const r = await this.fetchImpl(url, {
        method: "POST",
        headers: {
          "cf-aig-authorization": "Bearer " + env.AIG_TOKEN,
          "Content-Type": "application/json",
          Accept: "text/event-stream",
        },
        body: JSON.stringify(body),
      });
      vlog("gw_attempt", { name: "native_token", status: r.status, ok: r.ok });
      return r;
    }
    const order = this.gwMode ? [this.gwMode] : Object.keys(attempts);
    let last;
    for (const name of order) {
      let r;
      try { r = await attempts[name](); } catch (e) {
        vlog("gw_attempt", { name, error: e?.name || "Error" });
        continue;
      }
      if (r && typeof r.ok === "boolean" && r.ok) {
        vlog("gw_attempt", { name, status: r.status, ok: true });
        this.gwMode = name;
        return r;
      }
      let detail = "";
      try { detail = await r.clone().text(); } catch {}
      vlog("gw_attempt", { name, status: r?.status, code: errorCode(detail) });
      last = r;
    }
    this.gwMode = undefined;
    if (last) return last;
    throw new Error("every gateway route threw");
  }

  // Resolves to the sentence's raw PCM bytes.
  async #synthesize(u, sentence) {
    let out;
    try {
      out = await this.env.AI.run(TTS_MODEL, {
        text: sentence,
        speaker: this.env.TTS_SPEAKER || "asteria",
        encoding: "linear16",
        container: "none",
        sample_rate: SAMPLE_RATE,
      }, { returnRawResponse: true });
      if (out && typeof out.arrayBuffer === "function" && out.ok === false) {
        throw new Failure(`speech synthesis error (${out.status})`);
      }
      if (out && typeof out.getReader === "function") return await readAll(out);
      if (out && out.body && typeof out.body.getReader === "function") return await readAll(out.body);
      if (out && typeof out.arrayBuffer === "function") return new Uint8Array(await out.arrayBuffer());
      const b = toBytes(out);
      if (b) return b;
    } catch (e) {
      if (u.dead) return new Uint8Array(0);
      if (e instanceof Failure) throw e;
      throw new Failure("speech synthesis failed");
    }
    throw new Failure("speech synthesis returned nothing");
  }

  // Sends audio strictly in sentence order, even-length frames <= 4096 bytes.
  async #sendAudio(u, q) {
    let carry = null; // an odd trailing byte, joined to the next bytes
    for (;;) {
      const job = await q.next();
      if (!job) return;
      let bytes = await job.promise;
      if (u.dead) return;
      if (bytes.length >= 44 && bytes[0] === 0x52 && bytes[1] === 0x49 && bytes[2] === 0x46 && bytes[3] === 0x46) {
        bytes = bytes.subarray(44); // RIFF header
      }
      if (carry !== null) { bytes = concat([Uint8Array.of(carry), bytes]); carry = null; }
      if (bytes.length % 2) { carry = bytes[bytes.length - 1]; bytes = bytes.subarray(0, bytes.length - 1); }
      for (let o = 0; o < bytes.length; o += AUDIO_CHUNK) {
        this.#state(u, "speaking");
        this.#sendBinary(u, bytes.slice(o, Math.min(o + AUDIO_CHUNK, bytes.length)));
      }
    }
  }
}

// ---------------------------------------------------------------- Worker

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/" && request.method === "GET") return text("m5-voice ok\n");
    if (url.pathname !== "/ws" || request.method !== "GET") return text("not found\n", 404);
    const device = url.searchParams.get("device") || "core2";
    if (!deviceNames(env).includes(device)) {
      vlog("refused", { reason: "unknown device" });
      return text("unauthorized\n", 401);
    }
    // With DEVICE_KEY set the key is checked here; without it the Durable Object
    // checks the hash it holds (see VoiceSession.keyAccepted).
    if (env.DEVICE_KEY ? !(await authorized(request, env)) : !bearer(request)) return text("unauthorized\n", 401);
    if ((request.headers.get("upgrade") || "").toLowerCase() !== "websocket") {
      return text("expected websocket\n", 426);
    }
    // DO_EPOCH is part of the object's name. Changing it leaves the stored key
    // hash and conversation behind, so set DEVICE_KEY first or nobody gets in.
    const stub = env.VOICE.get(env.VOICE.idFromName(device + (env.DO_EPOCH ? "@" + env.DO_EPOCH : "")));
    return stub.fetch(request);
  },
};
