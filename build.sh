#!/bin/bash
set -e

LLAMA_CPP_VERSION="9f102a1"

echo "=== JAC LLM Server Build ==="
echo "Platform: $(uname -s) $(uname -m)"

NPROC=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)

# ── Step 1: Clone llama.cpp ──────────────────────────────────────────────────

if [ ! -d "llama.cpp" ]; then
    git clone https://github.com/ggml-org/llama.cpp.git
    cd llama.cpp
    git checkout $LLAMA_CPP_VERSION
else
    cd llama.cpp
fi

# ── Step 2: Apply JAC patches ────────────────────────────────────────────────

git apply ../jac-llm.patch --allow-empty 2>/dev/null || true

# Copy TurboQuant into ggml (for ggml type system)
cp ../turboquant.h ../turboquant.c ggml/src/

# Copy ALL pmem source files into llama.cpp's src/ directory
# This way they get compiled as part of libllama — no separate library needed
cp ../pmem/src/pmem_mmap.c ../pmem/src/pmem_mmap.h src/
cp ../pmem/src/file_backend.c src/
cp ../pmem/src/clockpro.c src/
cp ../pmem/src/turboquant.c ../pmem/src/turboquant.h src/
cp ../pmem/src/tq_tier.c ../pmem/src/tq_tier.h src/
cp ../pmem/src/tq_backend.c ../pmem/src/tq_backend.h src/
cp ../pmem/cache.c ../pmem/cache.h src/
cp ../pmem/tinylfu.c ../pmem/tinylfu.h src/
cp ../pmem/types.h src/pmem_types.h

# Platform-specific frontend
if [ "$(uname -s)" = "Darwin" ]; then
    cp ../pmem/src/mach_frontend.c src/
    cp ../pmem/include/mach_frontend.h src/
elif [ "$(uname -s)" = "Linux" ]; then
    cp ../pmem/src/uffd_frontend.c src/
    cp ../pmem/include/uffd_frontend.h src/
fi

# Copy include headers
cp ../pmem/include/backend.h src/pmem_backend.h
cp ../pmem/include/clockpro.h src/pmem_clockpro.h
cp ../pmem/include/platform.h src/pmem_platform.h

# Add pmem sources to llama's CMakeLists.txt
# Find the line with "llama-mmap.cpp" and add pmem sources after it
if ! grep -q "pmem_mmap.c" src/CMakeLists.txt; then
    sed -i.bak '/llama-mmap.cpp/a\
    pmem_mmap.c\
    file_backend.c\
    clockpro.c\
    cache.c\
    tinylfu.c\
    tq_tier.c\
    tq_backend.c' src/CMakeLists.txt

    # Platform-specific frontend
    if [ "$(uname -s)" = "Darwin" ]; then
        sed -i.bak '/pmem_mmap.c/a\
    mach_frontend.c' src/CMakeLists.txt
    elif [ "$(uname -s)" = "Linux" ]; then
        sed -i.bak '/pmem_mmap.c/a\
    uffd_frontend.c' src/CMakeLists.txt
    fi
fi

# ── Step 3: Fix include paths in pmem files ──────────────────────────────────
# pmem files reference "../cache.h", "../types.h" etc — fix to local paths
cd src
for f in pmem_mmap.c file_backend.c clockpro.c tq_tier.c tq_backend.c cache.c; do
    if [ -f "$f" ]; then
        sed -i.bak 's|"../cache.h"|"cache.h"|g' "$f"
        sed -i.bak 's|"../types.h"|"pmem_types.h"|g' "$f"
        sed -i.bak 's|"../tinylfu.h"|"tinylfu.h"|g' "$f"
        sed -i.bak 's|"../include/backend.h"|"pmem_backend.h"|g' "$f"
        sed -i.bak 's|"../include/clockpro.h"|"pmem_clockpro.h"|g' "$f"
        sed -i.bak 's|"../include/mach_frontend.h"|"mach_frontend.h"|g' "$f"
        sed -i.bak 's|"../include/seh_frontend.h"|"seh_frontend.h"|g' "$f"
        sed -i.bak 's|"../include/uffd_frontend.h"|"uffd_frontend.h"|g' "$f"
        sed -i.bak 's|"../include/platform.h"|"pmem_platform.h"|g' "$f"
        rm -f "$f.bak"
    fi
done
# Fix cache.h which includes types.h
sed -i.bak 's|"types.h"|"pmem_types.h"|g' cache.h && rm -f cache.h.bak
sed -i.bak 's|"include/clockpro.h"|"pmem_clockpro.h"|g' cache.h && rm -f cache.h.bak
cd ..

# ── Step 4: Build ────────────────────────────────────────────────────────────

mkdir -p build && cd build

CMAKE_EXTRA=""
if [ "$(uname -s)" = "Darwin" ]; then
    CMAKE_EXTRA="-DGGML_METAL=ON -DGGML_ACCELERATE=ON"
fi

cmake .. \
    -DCMAKE_BUILD_TYPE=Release \
    ${CMAKE_EXTRA} \
    -DCMAKE_C_FLAGS="-DPMEM_TIER_MMAP -DPMEM_THREAD_SAFE" \
    -DCMAKE_CXX_FLAGS="-DPMEM_TIER_MMAP -DPMEM_THREAD_SAFE"

cmake --build . --target llama-server -j${NPROC}

echo "=== Build complete ==="
ls -lh bin/llama-server*
