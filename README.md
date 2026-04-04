# JAC LLM Server

Pre-built llama-server with TurboQuant KV cache compression for the JAC VSCode extension.

## What This Is

A patched version of [llama.cpp](https://github.com/ggml-org/llama.cpp) that adds:
- **TurboQuant (TQ4)** — native 4-bit KV cache compression at 0.996 cosine similarity
- **Lazy tensor loading** — instant startup for large models
- **Exact-size GPU buffers** — partial Metal offload for models exceeding RAM

## Downloads

See [Releases](https://github.com/Clifford-Swartz/jac-llm-server/releases) for pre-built binaries:
- macOS Apple Silicon (M1/M2/M3/M4)
- macOS Intel
- Linux x64
- Windows x64

## Usage

```bash
./llama-server --model path/to/model.gguf --port 8787 --cache-type-k tq4 --cache-type-v tq4
```

JAC's extension auto-downloads the correct binary on first use.

## Building from Source

```bash
./build.sh
```

Requires: git, cmake, C/C++ compiler.
