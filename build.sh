#!/bin/bash
set -e

LLAMA_CPP_VERSION="9f102a1"

echo "=== JAC LLM Server Build ==="
echo "Platform: $(uname -s) $(uname -m)"

NPROC=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)

# ── Step 1: Build pmem-tier static library ────────────────────────────────────

echo "--- Building pmem-tier ---"
mkdir -p pmem/build
cd pmem/build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . -j${NPROC}
PMEM_LIB=$(pwd)/libpmem-tier.a
PMEM_INCLUDE=$(cd .. && pwd)
cd ../..
echo "pmem-tier built: ${PMEM_LIB}"

# ── Step 2: Clone llama.cpp at pinned version ────────────────────────────────

if [ ! -d "llama.cpp" ]; then
    git clone https://github.com/ggml-org/llama.cpp.git
    cd llama.cpp
    git checkout $LLAMA_CPP_VERSION
else
    cd llama.cpp
fi

# ── Step 3: Apply JAC patches ─────────────────────────────────────────────────

git apply ../jac-llm.patch --allow-empty 2>/dev/null || true
cp ../turboquant.h ../turboquant.c ggml/src/

# ── Step 4: Build llama.cpp linked against pmem-tier ──────────────────────────

mkdir -p build && cd build

CMAKE_EXTRA=""
if [ "$(uname -s)" = "Darwin" ]; then
    CMAKE_EXTRA="-DGGML_METAL=ON -DGGML_ACCELERATE=ON"
fi

# Link pmem-tier: pass as both a linker flag AND ensure it comes after all objects
# On macOS, use -force_load to ensure all symbols are included
if [ "$(uname -s)" = "Darwin" ]; then
    LINK_FLAGS="-Wl,-force_load,${PMEM_LIB}"
else
    LINK_FLAGS="-Wl,--whole-archive ${PMEM_LIB} -Wl,--no-whole-archive"
fi

cmake .. \
    -DCMAKE_BUILD_TYPE=Release \
    ${CMAKE_EXTRA} \
    -DCMAKE_C_FLAGS="-DPMEM_TIER_MMAP -DPMEM_THREAD_SAFE -I${PMEM_INCLUDE} -I${PMEM_INCLUDE}/include -I${PMEM_INCLUDE}/src" \
    -DCMAKE_CXX_FLAGS="-DPMEM_TIER_MMAP -DPMEM_THREAD_SAFE -I${PMEM_INCLUDE} -I${PMEM_INCLUDE}/include -I${PMEM_INCLUDE}/src" \
    -DCMAKE_EXE_LINKER_FLAGS="${LINK_FLAGS}"

cmake --build . --target llama-server -j${NPROC}

echo "=== Build complete ==="
ls -lh bin/llama-server*
