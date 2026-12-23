# Cordis-cpp

**Cordis-cpp** is a standalone, zero-dependency C++20 implementation of the Cordis v4 spatiotemporal plugin architecture. It replaces dynamic JavaScript `Proxy`, `Symbol`, and runtime reflection mechanics with compile-time C++20 `concepts`, heterogeneous `std::string_view` hashing, reader-writer concurrency (`std::shared_mutex`), atomic fiber state machines, and deterministic LIFO RAII teardown hooks for native resources (`mmap` weights, KV-cache buffers, GPU allocations, and tensor arenas).

## Architecture

Everything is a plugin. Every plugin runs inside an isolated `Context` backed by a `Fiber` that owns its services, event listeners, child plugins, and resource guards:

```text
+------------------------------------------------------------------------+
|                          Root Context Tree                             |
|   root.extend()   root.isolate("llm")   root.exclude("telemetry")      |
+-----------------------------------+------------------------------------+
                                    |
                                    v
+------------------------------------------------------------------------+
|                       Fiber Lifecycle Machine                          |
|                                                                        |
|    PENDING --(inject satisfied)--> LOADING --(ok)--> ACTIVE            |
|       ^                               |                |               |
|       |                            (throw)       (dep removed /        |
|       |                               v            hot-swap)           |
|       +-----(re-evaluate)--------- FAILED / DISPOSING -+               |
|                                                |                       |
|                                           (dispose())                  |
|                                                v                       |
|                                             DISPOSED                   |
+-----------------------------------+------------------------------------+
                                    |
          +-------------------------+-------------------------+
          v                         v                         v
+-------------------+   +-----------------------+   +--------------------+
| Service Registry  |   |   Typed Event Bus     |   |  LIFO Effect Stack |
| std::shared_mutex |   | std::shared_mutex     |   |  ResourceGuard /   |
| TransparentHash   |   | on / once / emit      |   |  MmapHandle        |
| provide/get/has   |   | bail / serial /       |   |  reverse-order     |
| internal/service  |   | waterfall / parallel  |   |  RAII release      |
+-------------------+   +-----------------------+   +--------------------+
```

## Key Capabilities

- **Zero External Dependencies**: Built strictly on the C++20 standard library (`<memory>`, `<any>`, `<typeindex>`, `<functional>`, `<shared_mutex>`, `<atomic>`, `<unordered_map>`, `<vector>`, `<string_view>`, `<concepts>`).
- **Compile-Time Safety with Concepts**: Enforces `CordisService`, `CordisPlugin`, `CordisContextCallback`, `CordisApplyPlugin`, and `CordisConstructiblePlugin` contracts at compile time.
- **Zero-Allocation Hot Paths**: `TransparentHash` and `TransparentEqual` allow heterogeneous `std::string_view` lookup on `ServiceRegistry` and `EventEmitter` without constructing temporary `std::string` objects.
- **Reader-Writer Concurrency**: Read-heavy paths (`get<T>()`, `has<T>()`, `emit()`, `bail()`) execute under `std::shared_lock<std::shared_mutex>`, releasing locks before invoking user callbacks to prevent deadlocks and re-entrancy hazards.
- **Cycle-Free Memory Model**: Parent back-references (`parent_ctx_`, `parent_fiber_`, `ServiceImpl::owner`, and `EventEmitter::Hook::owner`) strictly use `std::weak_ptr`.
- **Automatic Coeffect Dependency Resolution**: Plugins declare required service keys via `inject`. Fibers wait in `PENDING` until every required service is active in their scope, boot automatically when satisfied, and deterministically pause and unwind if an upstream service is unregistered or hot-swapped.
- **Native Resource & Arena Hooks (`ResourceGuard` / `MmapHandle`)**: Register deterministic RAII callbacks and OS memory mappings directly on `Context::effect()`. Teardown executes strictly in LIFO order so dependent allocations (e.g., KV-cache arenas and voice tensors) are freed before the underlying `mmap` model weights.

## Repository Layout

```text
.
├── CMakeLists.txt
├── .github/workflows/build.yml
├── include/cordis/
│   ├── cordis.hpp       # Umbrella header
│   ├── utils.hpp        # TransparentHash, Disposer, ResourceGuard, MmapHandle, concepts
│   ├── events.hpp       # Typed reader-writer EventEmitter
│   ├── service.hpp      # ServiceRegistry, ServiceImpl, Service base class
│   ├── fiber.hpp        # Atomic FiberState machine & LIFO effect stack
│   ├── component.hpp    # ComponentRegistry & runtime hot-swap replace()
│   └── context.hpp      # Hierarchical Context tree (extend/isolate/exclude)
├── src/
│   ├── context.cpp
│   ├── events.cpp
│   ├── fiber.cpp
│   └── service.cpp
└── tests/
    └── test_cordis.cpp  # Zero-dependency verification suite & lookup benchmark
```

## Quick Start

### Build & Run Tests (Linux / macOS / Windows)

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCORDIS_BUILD_TESTS=ON
cmake --build build --parallel
./build/cordis_tests
```

### CMake Integration (`add_subdirectory`)

```cmake
add_subdirectory(third_party/cordis-cpp)
target_link_libraries(my_engine PRIVATE cordis::cordis-cpp)
```

### CMake Integration (`FetchContent`)

```cmake
include(FetchContent)
FetchContent_Declare(
    cordis-cpp
    GIT_REPOSITORY https://github.com/arrBisto/Cordis-cpp.git
    GIT_TAG main
)
FetchContent_MakeAvailable(cordis-cpp)

target_link_libraries(my_engine PRIVATE cordis::cordis-cpp)
```

### Android NDK Cross-Compilation (`arm64-v8a`)

```bash
cmake -B build-android-arm64 \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-26 \
    -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=Release \
    -DCORDIS_BUILD_TESTS=OFF \
    -DCORDIS_BUILD_SHARED=OFF

cmake --build build-android-arm64 --parallel
```

To consume the prebuilt `libcordis-cpp.a` artifact in an Android JNI project:

```cmake
add_library(cordis-cpp STATIC IMPORTED)
set_target_properties(cordis-cpp PROPERTIES
    IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/libs/arm64-v8a/libcordis-cpp.a"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/libs/include"
)

target_link_libraries(native-lib PRIVATE cordis-cpp log)
```

## Usage Examples

### Plugin Authoring, Dependency Injection & Hot-Swapping

```cpp
#include <cordis/cordis.hpp>
#include <array>
#include <iostream>
#include <memory>
#include <string_view>

struct WeightsService {
    int version = 1;
    cordis::MmapHandle mapping;

    WeightsService(int v, size_t bytes)
        : version(v),
          mapping(cordis::MmapHandle::allocate_anonymous(bytes, "gguf.weights")) {}
};

struct EngineConfig {
    int max_tokens = 2048;
};

struct InferenceEngine {
    static constexpr const char* name = "inference.engine";
    static constexpr std::array<std::string_view, 1> inject = {"weights"};

    void apply(cordis::Context& ctx, const EngineConfig& cfg) {
        auto weights = ctx.get<WeightsService>("weights");
        std::cout << "Booted engine v" << weights->version
                  << " (max_tokens=" << cfg.max_tokens << ")\n";

        // LIFO cleanup: KV-cache tears down BEFORE the weight arena.
        ctx.effect(cordis::ResourceGuard(
            []() { std::cout << "Released weight arena\n"; },
            "arena.weights",
            weights->mapping.size()
        ));
        ctx.effect(cordis::ResourceGuard(
            []() { std::cout << "Released KV-cache\n"; },
            "arena.kv_cache",
            1024 * 1024
        ));
    }
};

int main() {
    auto root = cordis::Context::create();

    // Register plugin BEFORE its dependency exists (stays PENDING).
    auto engine = root->plugin<InferenceEngine>(EngineConfig{4096});

    // Provide v1 weights -> engine automatically transitions to ACTIVE.
    auto d_v1 = root->provide("weights", std::make_shared<WeightsService>(1, 4096));

    // Hot-swap: dispose v1 -> KV-cache & weight arena unwind in strict LIFO order.
    d_v1();

    // Provide v2 weights -> engine automatically re-activates with v2.
    auto d_v2 = root->provide("weights", std::make_shared<WeightsService>(2, 8192));

    engine->dispose();
    d_v2();
    return 0;
}
```

### Event Middleware (`bail`, `serial`, `waterfall`, `parallel`)

```cpp
#include <cordis/cordis.hpp>
#include <functional>
#include <optional>
#include <string>

void setup_events(cordis::Context& ctx) {
    // Short-circuiting bail() handler
    ctx.on("auth/resolve", [](std::string_view token) -> std::optional<std::string> {
        if (token.empty()) return std::nullopt;
        return std::string("authenticated");
    });

    auto user = ctx.bail<std::string>("auth/resolve", "bearer-token");

    // Sequential waterfall middleware
    ctx.on("pipeline/transform", [](int value, std::function<int()> next) -> int {
        return next() + value;
    });

    int result = ctx.waterfall<int>("pipeline/transform", []() { return 10; }, 5);
    (void)user;
    (void)result;

    // Concurrent fan-out
    ctx.parallel("metrics/flush", 1);
}
```

> **Note on `Context::dispose()`**: Derived branches returned by `extend()`, `isolate()`, and `exclude()` share the parent's underlying `Fiber`. Calling `dispose()` on a branch disposes that shared `Fiber`.

## Performance

Measured by `cordis_tests` (compiled with `-std=c++20 -O3`, Linux x64, GCC 12.2.0):

| Benchmark | Result |
| --- | --- |
| Uncontended `ctx->get<T>("logger")` (`std::string_view` heterogeneous lookup, `std::shared_lock`) | ~75 ns/op (200,000 iterations) |

## License

MIT License
