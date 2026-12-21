# LlamaEngine

Apple adapter for the portable `llama-engine`, packaged as an xcframework consumable via SwiftPM.

This example contains the Swift package and Apple build scripts for `llama-engine`. The portable C/C++ engine lives in the repository root under `engine/`. A SwiftUI demo app lives next to this package in `examples/apple/swift-llama-engine-demo-app/`.

## Overview

```
engine/
|-- include/             # Public C header (llama_engine.h)
|-- src/                 # Engine core, lifecycle, chat route adapter, params translator, C API bridge
|-- tests/               # Unit tests for pure C++ helpers
`-- CMakeLists.txt       # Built in-tree via the LLAMA_BUILD_ENGINE option

examples/apple/swift-llama-engine/
|-- Package.swift                    # SwiftPM package consumed by apps
|-- Sources/LlamaEngine/             # Swift facade (thread-safe class + value types)
|-- Sources/LlamaLanguageModel/      # Foundation Models adapter for local llama inference
|-- Sources/LlamaServerLanguageModel/# Foundation Models adapter for llama-server HTTP inference
|-- Sources/LlamaOpenAICompatible/   # Shared OpenAI-compatible codec, usage, and telemetry mapping
`-- scripts/                         # build-xcframework.sh
```

## Scope

- Single model lifecycle: `load` / `unload` / `pause` / `resume`
- Chat completions (OpenAI-compatible JSON in/out)
    - Non-stream: `chatCompletion(requestJSON:) async throws -> String`
    - Stream: `chatCompletionStream(requestJSON:) async throws -> EngineStream`
- Multimodal inputs (image / audio) via the OpenAI `image_url` / `input_audio` content parts, gated by the projector shipped with the model
- Realtime sessions (voice conversation, live transcription): `openRealtimeSession(intent:) async throws -> RealtimeSession`, see [Realtime sessions](#realtime-sessions)
- Speech generation (text to speech): `generateSpeech(_:) async throws -> SpeechAudio` and `speechStream(_:) async throws -> SpeechStream`, see [Speech generation](#speech-generation)
- Tokenize / detokenize
- Metal GPU backend with embedded library
- Thread-safe via the C++ Engine Core, with Swift `EngineStream.cancel()` propagating into `server-context` cancel tasks

Out of scope for now: embeddings, rerank, multiple concurrent models, parallel sampling (`n > 1`).

## Build

Prerequisites: Xcode 15+, CMake 3.28+.

By default, the script builds a production-ready Release xcframework with all supported slices: iOS device, iOS simulator, and macOS.

```bash
# From the repo root
./examples/apple/swift-llama-engine/scripts/build-xcframework.sh
```

For faster development builds, select one platform and Debug configuration. Use `--no-clean` to keep the native build directory for incremental C++ rebuilds:

```bash
./examples/apple/swift-llama-engine/scripts/build-xcframework.sh --platform ios --debug --no-clean
```

The script writes `examples/apple/swift-llama-engine/build/LlamaEngineCore.xcframework`, the binary target referenced by `examples/apple/swift-llama-engine/Package.swift`.

## Integration (from a sibling app repo)

Assuming your app repository and this repository are checked out next to each other:

In the app's `Package.swift`:

```swift
.package(name: "LlamaEngine", path: "../llama.cpp/examples/apple/swift-llama-engine")
```

Add `LlamaEngine` as a product dependency on any target.

## Usage

```swift
import LlamaEngine

let engine = LlamaEngine()
LlamaEngine.setLogLevel(.info)

try await engine.load(ModelConfig(
    modelPath: URL(fileURLWithPath: "/path/to/Meta-Llama-3-8B-Instruct.Q4_K_M.gguf"),
    contextSize: 4096,
    gpuLayers: -1,
    flashAttention: true
))

let request = #"""
{
  "messages": [{"role": "user", "content": "Say hello."}],
  "temperature": 0.7,
  "stream": true
}
"""#

let stream = try await engine.chatCompletionStream(requestJSON: request)
for try await chunk in stream {
    print(chunk)
}

try await engine.unload()
```

## Multimodal inputs (image / audio)

Pass an `mmproj` file (the projector that comes with the model, e.g. `mmproj-F16.gguf`) via `ModelConfig.mtmdProjectorPath`:

```swift
try await engine.load(ModelConfig(
    modelPath:          URL(fileURLWithPath: "…/Qwen2-VL-7B-Instruct-Q4_K_M.gguf"),
    mtmdProjectorPath:  URL(fileURLWithPath: "…/Qwen2-VL-7B-mmproj-F16.gguf")
))

// Ask the engine what the loaded model supports — *without* loading it.
// `LlamaEngine.modelInfo(...)` only reads GGUF metadata (no weights, no
// Metal init) so you can probe a freshly-downloaded model before deciding
// whether to load it / register it in your app.
let info = try await LlamaEngine.modelInfo(
    modelURL:  URL(fileURLWithPath: "…/Qwen2-VL-7B-Instruct-Q4_K_M.gguf"),
    mmprojURL: URL(fileURLWithPath: "…/Qwen2-VL-7B-mmproj-F16.gguf")
)
print(info.architecture, info.sizeLabel ?? "?", info.quantization ?? "?")
print(info.capabilities.supportsVision, info.capabilities.supportsAudio)
print(info.capabilities.supportsToolCalls, info.capabilities.supportsReasoning)
```

Then send a standard OpenAI multi-part `content`:

```json
{
    "messages": [
        {
            "role": "user",
            "content": [
                { "type": "text", "text": "What's in this picture?" },
                {
                    "type": "image_url",
                    "image_url": {
                        "url": "data:image/png;base64,iVBORw0KGgo..."
                    }
                }
            ]
        }
    ]
}
```

For audio, use `input_audio` with a base64-encoded `wav` or `mp3` payload:

```json
{
    "type": "input_audio",
    "input_audio": { "data": "…base64…", "format": "wav" }
}
```

Notes:

- `http://` URLs do not work — the xcframework is built with `LLAMA_HTTPLIB=OFF`.
  Use a data URL (base64) or a `file://` URL (see `media_path` below).
- `file://` URLs require the path gate: set `extraJSON: #"{"media_path":"/some/dir"}"#`
  in `ModelConfig`. Only the specified directory and its relative subpaths are accepted.
- Accepted audio formats at the OAI layer are `wav` and `mp3` only.

## Realtime sessions

Models with an audio stream encoder (e.g. `LiquidAI/LFM3-Omni-2B-GGUF`) run the `/v1/realtime` protocol of llama-server in-process, without a socket. Check `engineOperations.realtime` after loading. With `idlePauseSeconds` set, an open session keeps the model loaded and opening one wakes a sleeping model. `runtimeModelCapabilities.realtimeConversation` tells a voice conversation model from a live transcription one.

```swift
let session = try await engine.openRealtimeSession()
try session.updateSession(instructions: "Answer in one short sentence.", outputModalities: [.text])

// e.g. from an AVAudioEngine input tap, at the hardware rate
try session.appendAudio(buffer)
try session.commitAudio()
try session.createResponse()

for try await event in session {
    if let text = event.textDelta { print(text, terminator: "") }
    if let audio = event.audio { /* play it at session.outputSampleRate */ }
    if event.type == "response.done" { break }
}
session.close()
```

- One session at a time per engine. A chat completion while a session is open, or a session while a chat completion runs, throws `LlamaError.busy`.
- `appendAudio` mixes channels down and resamples to `inputSampleRate` (16 kHz for LFM3-Omni) with `AVAudioConverter`, keeping the resampler state across chunks; `commitAudio` flushes it. The audio goes as base64 PCM16 in 1 s chunks at most.
- Events are read on the session's own thread, one per `next()`, so a slow consumer does not grow memory: past 8 MiB of unread events the session ends with an `output_queue_full` error. The base64 audio of `response.output_audio.delta` is decoded on that thread (`event.audio`), unknown events keep their raw `json`.
- `supportsAudioOutput` is true when `session.created` announces an audio output (`outputSampleRate`, 24 kHz for LFM3-Omni). Ask for a spoken answer with `createResponse(outputModalities: [.text, .audio])`: the text comes as `textDelta`, the voice as `audio`. `maxOutputTokens` counts the audio steps too, and `response.done` comes before the voice has been played.
- Voice and language of the spoken answers: `updateSession(voice:language:)` before the first audio or message, an empty string for the model default; `outputVoice` and `outputLanguage` give what the session uses. LFM3-Omni has no predefined voice (`voices` is empty): its template takes `"female"` or `"male"` and ignores other names.
- Transcription: `updateSession(transcriptionLanguage:transcriptionPrompt:)` sets the language and replaces the default instruction ("Transcribe audio to text"), e.g. to give names or terms. The prompt can change between utterances, the language of LFM3 is fixed by the first audio; an empty string selects the default. They apply to a `.transcription` session or a model that can only transcribe.
- Live transcription: a model with an `asr` chat template (e.g. `LiquidAI/LFM3-Audio-2B-GGUF`) opened with `.transcription` writes the text while it listens, in `conversation.item.input_audio_transcription.delta` events of the current item, before any commit. `commitAudio()` flushes the words held back by the delay of the model and starts a new item, `commitAudio(final: true)` ends the input; the language and the prompt are ignored.
- Tools: pass `RealtimeTool`s and a `RealtimeToolChoice` to `updateSession` before the first audio or message. A call comes as `event.functionCall` once its arguments are complete; send its result with `sendFunctionCallOutput(callID:output:)`, then `createResponse()`. A call is always text, even when the response asked for `[.text, .audio]`; LFM3-Omni needs "Respond with function calls, and interleaved text and audio." in the instructions to call tools.
- `cancelResponse()` stops the response and keeps the conversation; `close()` ends the session. Cancelling the iterating task closes it too.
- Full duplex: a model with `runtimeModelCapabilities.audioDuplex` (e.g. Hibiki, French to English speech translation) speaks while it listens, and its session has `isFullDuplex`. The first `appendAudio` opens a response that streams `textDelta` and `audio` as the input comes, `cancelResponse()` ends it with `response.done` and the next audio opens another one. There are no turns: `commitAudio`, `addUserText`, `createResponse` and `sendFunctionCallOutput` throw `LlamaError.invalidRequest`, and the session is a conversation whatever the intent.
- Pause, unload and the end of the engine end the session with a last `error` event (`code == "session_terminated"`); the `RealtimeSession` stays safe to use after that.
- The engine does not capture or play audio and does not detect the end of a turn (no VAD): the app sends `commitAudio()` itself.

`swift-llama-engine-demo-app` has a command-line demo, `LlamaRealtimeFileDemo`, that sends an audio file as a microphone would; `--speak` writes the spoken answer to a WAV file.

## Speech generation

Models with an audio generation pipeline (e.g. LFM3-Omni) speak a text through the `/tts` route of llama-server. Check `engineOperations.speechGeneration` after loading.

```swift
let request = SpeechRequest(input: "Hello!", language: "English", seed: 42)
let audio = try await engine.generateSpeech(request)   // audio.samples at audio.sampleRate

for try await chunk in try await engine.speechStream(request) {
    // play chunk.samples as they come
}
```

- `voice` is one of `runtimeModelCapabilities.voices` (`"female"` or `"male"` for LFM3-Omni, which lists none); `speakerReference` is a WAV or MP3 clip to clone instead, when `audioSpeakerReference` is true.
- `speakerReferenceText` is the transcript of `speakerReference`, used by some models (Fish Audio S2 Pro, Qwen3-TTS) to clone the voice more closely. `cfgScale` and `flowSteps` only work with the models that support them (YuE2, MiniMax Music 3), the others refuse the request. `maxTokens` limits the audio frames, nil for the model limit.
- The audio is Float PCM at the model rate (24 kHz for LFM3-Omni), channels interleaved: `channelCount` is 1 for speech models, 2 for stereo music models, and `frameCount` is `samples.count / channelCount`. The stream opens once the first audio is ready; `cancel()` stops it.
- Like a chat completion, it throws `LlamaError.busy` while a realtime session is open.

## Foundation Models adapters

`LlamaLanguageModel` adapts a local `LlamaEngine` model to Apple's `LanguageModelSession`. `LlamaServerLanguageModel` is an independent SwiftPM target that adapts a remote llama-server `/chat/completions` endpoint. Both share the `LlamaOpenAICompatible` generation codec, so transcript conversion, tool calls, reasoning deltas, usage, and llama telemetry metadata are handled consistently.

Both adapters accept `extraBody` for llama.cpp-specific request fields such as `timings_per_token` and `return_progress`. Their `supportedReasoningLevels` are derived from the configured `reasoningEffortMapping`, so host apps can offer the `ContextOptions.ReasoningLevel` values that map to enabled llama.cpp thinking, including custom levels such as `.custom("xhigh")`. Shared telemetry keys live in `LlamaTelemetryMetadataKeys` and currently cover `timings` and `prompt_progress`.

## Token counting

After loading a model, use the token counting service to call upstream's OpenAI-compatible input-token routes in-process:

```swift
let count = try await engine.tokenCounting.chatCompletionInputTokens(requestJSON: #"""
{
  "messages": [{"role": "user", "content": "Say hello."}]
}
"""#)
print(count.inputTokens)
```

The returned `TokenCountResult` also carries the raw JSON response in `rawJSON`.

## On-demand MoE experts

For a mixture-of-experts GGUF, use GPU layers, `useMMap: true`, `useMlock: false`, and the following `extraJSON` to request a fixed 512 MiB cache. Choose the size for your device and model.

```json
{"fit_params":false,"moe":{"cpu_moe":true,"stream":true,"cache_mib":512}}
```

`stream` disables extra CPU weight buffers for this load because the cache cannot read repacked experts. Disabling automatic parameter fitting keeps the GPU placement consistent with the measurement. Other loads keep their usual CPU buffers.

Call `LlamaEngine.measureMemory(for:)` before loading. Its `effective.moeCacheBytes` is the requested size. Check `moeCacheAllocatedBytes`, `moeCachedLayers`, and `moeMappedExpertBytes` for the expected placement. Only host tensors covered by the cache can contribute to the last value. The raw report includes these tensors in model memory and includes the allocated cache in context memory. Allow room for the direct I/O staging buffer (64 MiB per device) and the system page cache.

After loading or resuming, read the same three placement fields from `try await engine.capabilities()` to verify the actual mapping. A zero mapped count means the application cannot assume any memory saving from streaming. Missing fields mean the engine does not report placement.

`try await engine.capabilities().moeCacheStats` reads cumulative hits, misses, uploaded bytes and direct I/O status without waking an idle model. It is absent when the cache is not resident. The counters reset when the context is recreated. `hitRate` ranges from 0 to 1 and is nil before the first lookup. `directIOBytes` counts payload read by the direct reader only. It cannot measure disk traffic from mmap page faults.

## Multi-Token Prediction (MTP) speculative decoding

For models that ship with an MTP head (e.g. recent Qwen3 MTP variants), enable speculative decoding with `enableMTP: true`:

```swift
var config = ModelConfig(
    modelPath:      URL(fileURLWithPath: "…/Qwen3-mtp.gguf"),
    flashAttention: true,
    enableMTP:      true // self-MTP
)
// External draft head variant (sibling `mtp-*.gguf` file):
// config.mtpDraftModelPath = URL(fileURLWithPath: "…/mtp-qwen3-head.gguf")

try await engine.load(config)
print(engine.isMTPActive)                              // true once wired up
```

## Design notes

### `cpp-httplib` is not linked

Upstream exposes a top-level `LLAMA_HTTPLIB` option (ON by default). When set to OFF:

- `vendor/cpp-httplib` is not added to the build.
- `llama-common` does not link `cpp-httplib`.
- `common/download.cpp` and `common/hf-cache.cpp` compile to inert stub bodies — every HTTP/HF/docker entry point returns an empty/error value without throwing at load time. `server-common.cpp` keeps calling `common_remote_get_content`; it now returns `{0, {}}`, which the existing status check treats as a failed download.

`build-xcframework.sh` passes `-DLLAMA_HTTPLIB=OFF` and omits `libcpp-httplib.a` from the combined archive, so the resulting `LlamaEngineCore.xcframework` contains no HTTP client code. Any `http://` media URL in a chat request will surface as a runtime download failure; pass `file://` or base64 `data:` URLs instead.

The option is guarded so that `LLAMA_BUILD_SERVER=ON` or `LLAMA_BUILD_TESTS=ON` together with `LLAMA_HTTPLIB=OFF` fails configuration — both of those downstream targets genuinely need the HTTP client.
