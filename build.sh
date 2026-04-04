#!/bin/bash
set -e

LLAMA_CPP_VERSION="9f102a1"  # pin to our tested commit

echo "=== JAC LLM Server Build ==="
echo "Platform: $(uname -s) $(uname -m)"

# Clone llama.cpp at pinned version
if [ ! -d "llama.cpp" ]; then
    git clone https://github.com/ggml-org/llama.cpp.git
    cd llama.cpp
    git checkout $LLAMA_CPP_VERSION
else
    cd llama.cpp
fi

# Apply JAC patches (pmem lazy loading, TurboQuant, etc.)
git apply ../jac-llm.patch --allow-empty 2>/dev/null || true

# Copy TurboQuant source
cp ../turboquant.h ../turboquant.c ggml/src/

# Build
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -DGGML_METAL=ON -DGGML_ACCELERATE=ON 2>/dev/null || \
cmake .. -DCMAKE_BUILD_TYPE=Release 2>/dev/null

cmake --build . --target llama-server -j$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)

echo "=== Build complete ==="
ls -lh bin/llama-server*
