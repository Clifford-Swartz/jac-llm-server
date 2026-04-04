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

# Core files (always needed)
cp ../pmem/src/pmem_mmap.c ../pmem/src/pmem_mmap.h src/
cp ../pmem/src/file_backend.c src/
cp ../pmem/src/clockpro.c src/
cp ../pmem/src/turboquant.c ../pmem/src/turboquant.h src/
cp ../pmem/src/tq_tier.c ../pmem/src/tq_tier.h src/
cp ../pmem/src/tq_backend.c ../pmem/src/tq_backend.h src/
cp ../pmem/cache.c ../pmem/cache.h src/
cp ../pmem/tinylfu.c ../pmem/tinylfu.h src/
cp ../pmem/types.h src/pmem_types.h

# Include headers (renamed to avoid conflicts)
cp ../pmem/include/backend.h src/pmem_backend.h
cp ../pmem/include/clockpro.h src/pmem_clockpro.h
cp ../pmem/include/platform.h src/pmem_platform.h

# Detect platform
PLATFORM="unknown"
case "$(uname -s)" in
    Darwin)  PLATFORM="macos" ;;
    Linux)   PLATFORM="linux" ;;
    MINGW*|MSYS*) PLATFORM="windows" ;;
esac
[ "$OS" = "Windows_NT" ] && PLATFORM="windows"

# Platform-specific frontend
if [ "$PLATFORM" = "macos" ]; then
    cp ../pmem/src/mach_frontend.c src/
    cp ../pmem/include/mach_frontend.h src/
elif [ "$PLATFORM" = "linux" ]; then
    cp ../pmem/src/uffd_frontend.c src/
    cp ../pmem/include/uffd_frontend.h src/
elif [ "$PLATFORM" = "windows" ]; then
    cp ../pmem/src/seh_frontend.c src/ 2>/dev/null || true
    cp ../pmem/include/seh_frontend.h src/ 2>/dev/null || true
fi

# ── Step 3: Fix ALL include paths in pmem files ─────────────────────────────
# pmem files use relative paths like "../cache.h", "../types.h", "../include/..."
# Since everything is now flat in src/, fix all of them at once.

cd src

# Fix every .c and .h file that came from pmem
PMEM_FILES="pmem_mmap.c pmem_mmap.h file_backend.c clockpro.c
    turboquant.c turboquant.h tq_tier.c tq_tier.h tq_backend.c tq_backend.h
    cache.c cache.h tinylfu.c tinylfu.h pmem_types.h
    pmem_backend.h pmem_clockpro.h pmem_platform.h"

# Add platform-specific files
if [ "$PLATFORM" = "macos" ]; then
    PMEM_FILES="$PMEM_FILES mach_frontend.c mach_frontend.h"
elif [ "$PLATFORM" = "linux" ]; then
    PMEM_FILES="$PMEM_FILES uffd_frontend.c uffd_frontend.h"
elif [ "$PLATFORM" = "windows" ]; then
    PMEM_FILES="$PMEM_FILES seh_frontend.c seh_frontend.h"
fi

for f in $PMEM_FILES; do
    if [ -f "$f" ]; then
        # ../types.h → pmem_types.h
        sed -i.bak 's|"../types\.h"|"pmem_types.h"|g' "$f"
        # "types.h" → "pmem_types.h" (used by tinylfu.h, etc.)
        sed -i.bak 's|"types\.h"|"pmem_types.h"|g' "$f"
        # ../cache.h → cache.h
        sed -i.bak 's|"\.\./cache\.h"|"cache.h"|g' "$f"
        # ../tinylfu.h → tinylfu.h
        sed -i.bak 's|"\.\./tinylfu\.h"|"tinylfu.h"|g' "$f"
        # ../include/backend.h → pmem_backend.h
        sed -i.bak 's|"\.\./include/backend\.h"|"pmem_backend.h"|g' "$f"
        sed -i.bak 's|"include/backend\.h"|"pmem_backend.h"|g' "$f"
        # ../include/clockpro.h → pmem_clockpro.h
        sed -i.bak 's|"\.\./include/clockpro\.h"|"pmem_clockpro.h"|g' "$f"
        sed -i.bak 's|"include/clockpro\.h"|"pmem_clockpro.h"|g' "$f"
        # ../include/platform.h → pmem_platform.h
        sed -i.bak 's|"\.\./include/platform\.h"|"pmem_platform.h"|g' "$f"
        sed -i.bak 's|"include/platform\.h"|"pmem_platform.h"|g' "$f"
        # ../include/mach_frontend.h → mach_frontend.h
        sed -i.bak 's|"\.\./include/mach_frontend\.h"|"mach_frontend.h"|g' "$f"
        # ../include/uffd_frontend.h → uffd_frontend.h
        sed -i.bak 's|"\.\./include/uffd_frontend\.h"|"uffd_frontend.h"|g' "$f"
        # ../include/seh_frontend.h → seh_frontend.h
        sed -i.bak 's|"\.\./include/seh_frontend\.h"|"seh_frontend.h"|g' "$f"
        # ../include/nbd_frontend.h → nbd_frontend.h (not used but be safe)
        sed -i.bak 's|"\.\./include/nbd_frontend\.h"|"nbd_frontend.h"|g' "$f"
        rm -f "$f.bak"
    fi
done

cd ..

# ── Step 4: Add pmem sources to CMakeLists.txt ──────────────────────────────

# Convert CRLF to LF first (Windows git checkout uses CRLF, breaks sed patterns)
if [ "$PLATFORM" = "windows" ]; then
    tr -d '\r' < src/CMakeLists.txt > src/CMakeLists.txt.tmp && mv src/CMakeLists.txt.tmp src/CMakeLists.txt
fi

if ! grep -q "pmem_mmap.c" src/CMakeLists.txt; then
    # Build list of pmem sources to inject
    PMEM_SOURCES="turboquant.c tq_backend.c tq_tier.c tinylfu.c cache.c clockpro.c file_backend.c pmem_mmap.c"

    if [ "$PLATFORM" = "macos" ]; then
        PMEM_SOURCES="mach_frontend.c $PMEM_SOURCES"
    elif [ "$PLATFORM" = "linux" ]; then
        PMEM_SOURCES="uffd_frontend.c $PMEM_SOURCES"
    elif [ "$PLATFORM" = "windows" ]; then
        PMEM_SOURCES="seh_frontend.c $PMEM_SOURCES"
    fi

    # Insert each source after llama-mmap.cpp (reverse order so they end up correct)
    for src in $PMEM_SOURCES; do
        sed -i.bak "/llama-mmap/a\\
    ${src}" src/CMakeLists.txt
        rm -f src/CMakeLists.txt.bak
    done

    echo "=== CMakeLists.txt pmem entries ==="
    grep -A20 "llama-mmap" src/CMakeLists.txt | head -25
fi

# ── Step 5: Build ────────────────────────────────────────────────────────────

mkdir -p build && cd build

CMAKE_EXTRA=""
if [ "$PLATFORM" = "macos" ]; then
    CMAKE_EXTRA="-DGGML_METAL=ON -DGGML_ACCELERATE=ON"
    # Cross-compile for Intel Macs from ARM64 runner
    if [ -n "$CROSS_ARCH" ]; then
        CMAKE_EXTRA="-DGGML_METAL=ON -DGGML_ACCELERATE=ON"
        CMAKE_EXTRA="$CMAKE_EXTRA -DCMAKE_OSX_ARCHITECTURES=${CROSS_ARCH}"
        CMAKE_EXTRA="$CMAKE_EXTRA -DGGML_NATIVE=OFF"
        CMAKE_EXTRA="$CMAKE_EXTRA -DGGML_CPU_ARM_ARCH="
        CMAKE_EXTRA="$CMAKE_EXTRA -DLLAMA_CURL=OFF"
        CMAKE_EXTRA="$CMAKE_EXTRA -DLLAMA_SERVER_SSL=OFF"
        # Prevent OpenSSL arch mismatch — brew only has ARM64 OpenSSL on this runner
        export OPENSSL_ROOT_DIR=/dev/null
    fi
fi

# Add pmem defines to the top-level CMakeLists.txt so they work on all platforms
# This avoids MSYS path translation mangling /D flags on Windows
if ! grep -q "PMEM_TIER_MMAP" ../CMakeLists.txt; then
    echo 'add_compile_definitions(PMEM_TIER_MMAP PMEM_THREAD_SAFE)' >> ../CMakeLists.txt
fi

cmake .. \
    -DCMAKE_BUILD_TYPE=Release \
    ${CMAKE_EXTRA}

if [ "$PLATFORM" = "windows" ]; then
    cmake --build . --target llama-server --config Release -j${NPROC}
else
    cmake --build . --target llama-server -j${NPROC}
fi

echo "=== Build complete ==="
ls -lh bin/llama-server* 2>/dev/null || ls -lh bin/Release/llama-server* 2>/dev/null || echo "Checking build output..."
find bin/ -name "llama-server*" -type f 2>/dev/null
