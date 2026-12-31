# voice

A push-to-talk voice assistant on the Core2, built on Meta's Muse models.
Hold button A and speak; the Core2 streams the microphone to a Cloudflare
Worker, which transcribes it with Muse Voice Transcribe, answers with Muse
Ember 1.1 (streamed to the screen as it is written), and speaks the answer
back through the Core2's speaker with Deepgram Aura on Workers AI. Meta has
no text-to-speech model, so speech out is the one non-Muse step.

```
Core2 ──ws──▶ Worker ──▶ VoiceSession Durable Object (one per device, keeps the conversation)
 mic PCM ──────────────▶ wss://api.meta.ai/v1/asr/realtime  (muse-voice-transcribe-1.0)
 text   ◀── stream ───── https://api.meta.ai/v1/chat/completions (muse-ember-1.1)
 PCM    ◀── per sentence ─ env.AI @cf/deepgram/aura-1 (linear16, 16 kHz)
```

## Protocol (Core2 ⇄ Worker)

One WebSocket at `wss://<worker>/ws`, authenticated with the header
`Authorization: Bearer <DEVICE_KEY>`. Audio both ways is raw PCM, signed
16-bit little-endian, mono, 16 000 Hz, sent as binary frames. Control
messages are JSON text frames with a `type`.

Core2 → Worker

| message | meaning |
|---|---|
| `{"type":"start"}` | button A went down: a new utterance begins; stop any reply in progress |
| binary | microphone audio for the current utterance, about 100 ms per frame |
| `{"type":"stop"}` | button A came up: the utterance is complete |
| `{"type":"cancel"}` | stop speaking / generating now |
| `{"type":"reset"}` | forget the conversation |

Worker → Core2

| message | meaning |
|---|---|
| `{"type":"state","state":"listening"\|"thinking"\|"speaking"\|"idle"}` | what the assistant is doing |
| `{"type":"transcript","text":"…","final":false\|true}` | what it heard so far (cumulative) |
| `{"type":"reply","text":"…"}` | the next piece of the answer, to append on screen |
| `{"type":"reply_end"}` | the answer text is complete |
| binary | speech audio to play, in order |
| `{"type":"audio_end"}` | no more audio for this answer |
| `{"type":"error","message":"…"}` | something failed; shown on screen |

### Who may connect

The Worker answers 401 to everyone but the Core2. The device name (`?device=`,
`core2` when absent) must be listed in the `DEVICES` variable. The key must
match the `DEVICE_KEY` secret or, when that is unset, the key whose SHA-256 the
device's Durable Object already holds. That hash dates from an earlier version
that paired with the first key it saw; new keys are no longer paired. The
object's name includes `DO_EPOCH`, so changing that variable drops the pairing.

To give the Core2 a new key, do step 3 of the setup: once `DEVICE_KEY` is set
it is the only key that works.

The logs record lengths, timings and status codes, never what was said.

## Buttons

| button | does |
|---|---|
| hold A | talk; release to send |
| B | stop the answer (text and speech) |
| C | start a new conversation |
| hold C 3 s | forget WiFi |

## Setup

1. **Worker.** With a Meta Model API key (dev.meta.ai):
   ```sh
   cd voice/worker
   npm install
   npx wrangler deploy
   npx wrangler secret put MUSE_API_KEY
   ```
   Note the `https://m5-voice.<subdomain>.workers.dev` URL it prints.

   Without `MUSE_API_KEY`, speech to text is Workers AI Whisper and Ember goes
   through the AI Gateway `claude-and-friends`, whose custom provider `muse`
   holds the Meta key. The gateway only applies a stored key on its
   provider-native URL, so the Worker needs an AI Gateway token (permission
   AI Gateway Run) as the secret `AIG_TOKEN`. The Workers AI binding routes
   (`gateway().run`, `AI.run("custom-muse/…")`) skip the stored key and fail
   with 502 code 2006.
2. **Flash** the Core2 (pulls main, builds, finds the USB port, flashes):
   ```sh
   ~/Projects/m5/voice/flash.sh
   ```
   With `--url wss://m5-voice.<subdomain>.workers.dev/ws` (and `--wifi <SSID>`)
   it also does step 3.
3. **Provision** over USB. Without `--key`, setup.py makes a device key,
   prints it once, and sends it to the Core2:
   ```sh
   python3 tools/setup.py --url wss://m5-voice.<subdomain>.workers.dev/ws
   cd worker && npx wrangler secret put DEVICE_KEY   # paste the printed key
   ```
   Add `--wifi <SSID>` to set WiFi; WiFi saved by `whatsapp/` or `spotify/`
   carries over (same NVS partition).

Worker settings live in `wrangler.toml` `[vars]`: `MUSE_MODEL`
(`muse-ember-1.1`; `muse-spark-1.3` for the bigger model), `REASONING_EFFORT`
(`low`), `TTS_SPEAKER` (an Aura voice, `asteria`), `ASR_MODE` (`realtime`,
or `batch` to send the whole clip after release).

## Cost

Per Meta's and Cloudflare's price lists (December 2026): transcription
$0.18 per hour of speech, Ember $0.07 per million input tokens and $0.35 per
million output (free on Meta's API through 2026-12-15), Aura $0.015 per
thousand characters spoken. A ten-second question with a two-sentence answer
costs well under a tenth of a cent, most of it the speech.

## Status

The Worker passes its offline checks against fakes (`npm test`) and a
`wrangler deploy --dry-run`; the firmware links (about 2.2 MB of the 3 MB
app partition). Neither has met the real services or the real Core2 yet.
Unverified: the realtime transcription event shapes, Aura's raw PCM output,
switching the Core2's shared mic/speaker pins, and gapless playback.

`ASR_MODE=batch` is the fallback if the realtime socket misbehaves.
