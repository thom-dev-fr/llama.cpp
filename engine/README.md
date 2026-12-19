# llama-engine

`llama-engine` is a small embeddable C API around llama.cpp server internals. It is intended for apps and language bindings that need local chat completion without running the HTTP server.

## What it provides

- Model lifecycle: load, unload, pause, and resume.
- Chat completions through OpenAI-compatible JSON requests.
- Streaming chat completions with cancellation.
- Realtime sessions (`/v1/realtime` protocol of llama-server) for voice conversation and live transcription models, over an in-memory connection.
- Speech generation (`/tts` route of llama-server), blocking or streamed, as F32 PCM samples with their rate and channel count (interleaved, mono or stereo).
- Tokenize, detokenize, and input token counting helpers.
- Lightweight GGUF capability and metadata probing.
- Optional multimodal projector and MTP speculative decoding support.

## Lifecycle and concurrency

Pause cancels active streams and interrupts a load at the next server progress event. A caller can keep a cancelled stream across a pause, but must close it before destroying the engine. Read `llama_engine_last_error()` on the thread that made the failed call.

Use `llama_engine_set_log_level()` or Swift's `LlamaEngine.setLogLevel` for process-wide logging. The engine ignores `extra_json.verbosity` so model fitting and memory measurement can run together without replacing the process logger.

## Layout

- `include/llama_engine.h`: public C API.
- `src/`: C++ implementation and adapters to common/server code.
- `tests/`: unit tests for the engine components.

## Building

From the repository root:

```sh
cmake -B build -DLLAMA_BUILD_ENGINE=ON
cmake --build build --target llama-engine
```

To build and run the tests:

```sh
cmake -S . -B build-engine-tests \
  -DLLAMA_BUILD_ENGINE=ON \
  -DLLAMA_BUILD_ENGINE_TESTS=ON \
  -DLLAMA_BUILD_COMMON=ON \
  -DLLAMA_BUILD_MTMD=ON \
  -DLLAMA_BUILD_TOOLS=OFF \
  -DLLAMA_BUILD_SERVER=OFF \
  -DLLAMA_HTTPLIB=OFF
cmake --build build-engine-tests --target test-llama-engine-pure test-llama-engine-capi test-llama-engine-memory test-llama-engine-realtime
ctest --test-dir build-engine-tests -L engine --output-on-failure --no-tests=error
```

Tests:

- `llama-engine-pure`: unit tests of the internal modules, no model.
- `llama-engine-memory-cpu` and `llama-engine-memory-metal` run a memory measurement alongside a model load, then compare the estimate with a real allocation.
- `llama-engine-realtime`: realtime sessions over the in-memory websocket connection and through the C API (exclusivity with chat, pause, unload and destroy during a session), and speech generation (blocking, streamed, cancelled, refused during a session), against a realtime conversation model. Opt-in: pass `-DLLAMA_ENGINE_TEST_REALTIME_MODEL=/path/to/LFM3-Omni-2B-Q4_K_M.gguf -DLLAMA_ENGINE_TEST_REALTIME_MMPROJ=/path/to/mmproj-LFM3-Omni-2B-Q8_0.gguf` (from `LiquidAI/LFM3-Omni-2B-GGUF`), skipped otherwise. Set `LLAMA_ENGINE_TEST_TRACE=1` to print every event. With `LLAMA_ENGINE_TEST_LIVE_PACED=1` it only runs a live transcription of the PCM file at its real pace (use LFM3-Audio and a long recording), each delta printed with its time; `LLAMA_ENGINE_TEST_CTX` sets the context size.
- `llama-engine-capi-cpu` (and `llama-engine-capi-metal` with Metal): end-to-end test of the public C API, written in C. It loads `stories15M-q4_0.gguf`, downloaded by the `llama-engine-download-model` fixture. Pass `-DLLAMA_ENGINE_TEST_MODEL=/path/to/model.gguf` to use a local file and skip the download. Without a model the test exits with code 77 and CTest reports it as skipped.

You can also run the test binaries directly:

```sh
./build-engine-tests/bin/test-llama-engine-pure
./build-engine-tests/bin/test-llama-engine-capi /path/to/stories15M-q4_0.gguf [gpu_layers]
```

CI runs these tests, the macOS XCFramework build and the Swift package tests in `.github/workflows/engine.yml`.

## Swift binding example

An Apple SwiftPM binding is available in `examples/apple/swift-llama-engine`.
Build its XCFramework first:

```sh
./examples/apple/swift-llama-engine/scripts/build-xcframework.sh
```

Then add it to an app package:

```swift
// Package.swift
.package(name: "LlamaEngine", path: "../llama.cpp/examples/apple/swift-llama-engine")

// Target dependency
.product(name: "LlamaEngine", package: "LlamaEngine")
```

Minimal usage:

```swift
import Foundation
import LlamaEngine

let engine = LlamaEngine()
try await engine.load(ModelConfig(
    modelPath: URL(fileURLWithPath: "/path/to/model.gguf"),
    gpuLayers: -1,
    flashAttention: true
))

let response = try await engine.chatCompletion(requestJSON: #"""
{
  "messages": [{"role": "user", "content": "Say hello."}]
}
"""#)
print(response)

try await engine.unload()
```
