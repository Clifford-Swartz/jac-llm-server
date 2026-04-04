cmake_minimum_required(VERSION 3.14)
project(pmem-tier C)

# ── Core sources (all platforms) ──────────────────────────────────────────────

set(PMEM_CORE_SOURCES
    cache.c
    tinylfu.c
    src/file_backend.c
    src/clockpro.c
    src/turboquant.c
    src/tq_tier.c
    src/tq_backend.c
    src/pmem_mmap.c
)

# ── Platform-specific frontends ───────────────────────────────────────────────

set(PMEM_PLATFORM_SOURCES "")

if(APPLE)
    list(APPEND PMEM_PLATFORM_SOURCES src/mach_frontend.c)
elseif(WIN32)
    list(APPEND PMEM_PLATFORM_SOURCES src/seh_frontend.c)
elseif(UNIX)
    list(APPEND PMEM_PLATFORM_SOURCES src/uffd_frontend.c)
endif()

# ── Static library ────────────────────────────────────────────────────────────

add_library(pmem-tier STATIC
    ${PMEM_CORE_SOURCES}
    ${PMEM_PLATFORM_SOURCES}
)

target_compile_definitions(pmem-tier PUBLIC
    PMEM_TIER_MMAP
    PMEM_THREAD_SAFE
)

target_include_directories(pmem-tier
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# C11 for stdatomic.h (mach_frontend.c)
set_target_properties(pmem-tier PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
)

# ── Platform link dependencies ────────────────────────────────────────────────

if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(pmem-tier PUBLIC Threads::Threads m rt)
elseif(APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(pmem-tier PUBLIC Threads::Threads m)
endif()
