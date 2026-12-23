#include <cordis/cordis.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace cordis;

namespace {

int g_tests_passed = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": assertion failed: " << expr << '\n';
        std::exit(1);
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __LINE__)

struct LoggerService {
    std::string tag;
    std::atomic<int> calls{0};

    explicit LoggerService(std::string t) : tag(std::move(t)) {}
    void log(std::string_view) { calls.fetch_add(1, std::memory_order_relaxed); }
};

struct ModelWeightsService {
    int version = 0;
    size_t weight_bytes = 0;
    MmapHandle weights;

    ModelWeightsService(int ver, size_t bytes)
        : version(ver),
          weight_bytes(bytes),
          weights(MmapHandle::allocate_anonymous(bytes, "gguf.weights")) {}
};

struct TokenizerService {
    int vocab_size = 0;
    explicit TokenizerService(int v) : vocab_size(v) {}
};

struct InferenceConfig {
    int max_tokens = 256;
    float temperature = 0.7f;
};

struct InferencePlugin {
    static constexpr const char* name = "inference.engine";
    static constexpr std::array<std::string_view, 2> inject = {"weights", "tokenizer"};

    static inline std::atomic<int> activations{0};
    static inline std::atomic<int> teardowns{0};

    void apply(Context& ctx, const InferenceConfig& cfg) {
        auto weights = ctx.get<ModelWeightsService>("weights");
        auto tok = ctx.get<TokenizerService>("tokenizer");
        CHECK(weights != nullptr);
        CHECK(tok != nullptr);
        CHECK(cfg.max_tokens > 0);
        activations.fetch_add(1, std::memory_order_relaxed);

        ctx.effect([&]() {
            teardowns.fetch_add(1, std::memory_order_relaxed);
        }, "inference.teardown");
    }
};

struct CustomService : public Service {
    int value = 0;
    CustomService(std::shared_ptr<Context> ctx, int v)
        : Service(std::move(ctx), "custom.svc"), value(v) {}
};

struct LifetimePlugin {
    static inline bool alive_during_teardown = false;
    static inline bool destroyed = false;
    int magic = 0x5A5A;

    ~LifetimePlugin() {
        magic = 0;
        destroyed = true;
    }

    void apply(Context& ctx) {
        ctx.effect([this]() {
            alive_during_teardown = (!destroyed && magic == 0x5A5A);
        }, "instance.effect");
    }
};

void test_context_isolation_and_exclusion() {
    auto root = Context::create();
    auto logger_root = std::make_shared<LoggerService>("root");
    auto logger_a = std::make_shared<LoggerService>("realmA");
    auto logger_b = std::make_shared<LoggerService>("realmB");

    auto d_root = root->provide<LoggerService>("logger", logger_root);
    CHECK(root->has<LoggerService>("logger"));
    CHECK(root->get<LoggerService>("logger")->tag == "root");
    CHECK(root->get<TokenizerService>("logger") == nullptr); // Type mismatch returns nullptr

    // Separate isolate realms do not leak into parent or each other.
    auto ctx_a = root->isolate("logger");
    auto ctx_b = root->isolate("logger");
    CHECK(ctx_a->get<LoggerService>("logger") == nullptr);
    CHECK(ctx_b->get<LoggerService>("logger") == nullptr);

    auto d_a = ctx_a->provide<LoggerService>("logger", logger_a);
    auto d_b = ctx_b->provide<LoggerService>("logger", logger_b);

    CHECK(root->get<LoggerService>("logger")->tag == "root");
    CHECK(ctx_a->get<LoggerService>("logger")->tag == "realmA");
    CHECK(ctx_b->get<LoggerService>("logger")->tag == "realmB");

    // Shared RealmId joins two isolated contexts.
    const RealmId shared_realm = next_realm_id();
    auto joined_1 = root->isolate("logger", shared_realm);
    auto joined_2 = root->isolate("logger", shared_realm);
    auto logger_shared = std::make_shared<LoggerService>("shared");
    auto d_s = joined_1->provide<LoggerService>("logger", logger_shared);
    CHECK(joined_2->get<LoggerService>("logger")->tag == "shared");
    CHECK(root->get<LoggerService>("logger")->tag == "root");

    // exclude() masks service visibility in child scope without mutating parent.
    auto masked = root->exclude("logger");
    CHECK(masked->has<LoggerService>("logger") == false);
    CHECK(masked->get<LoggerService>("logger") == nullptr);
    CHECK(root->has<LoggerService>("logger") == true);

    // intercept() metadata propagation.
    auto intercepted = root->intercept<int>("logger", 42);
    CHECK(intercepted->get_intercept<int>("logger") != nullptr);
    CHECK(*intercepted->get_intercept<int>("logger") == 42);
    CHECK(root->get_intercept<int>("logger") == nullptr);

    // Duplicate provide in same realm throws ServiceConflict.
    bool threw_conflict = false;
    try {
        (void)root->provide<LoggerService>("logger", logger_a);
    } catch (const FiberError& ex) {
        threw_conflict = (ex.code() == FiberErrorCode::ServiceConflict);
    }
    CHECK(threw_conflict);

    d_s();
    d_b();
    d_a();
    d_root();
    CHECK(!root->has("logger"));
    ++g_tests_passed;
    std::cout << "[PASS] test_context_isolation_and_exclusion\n";
}

void test_out_of_order_inject_and_struct_plugin() {
    InferencePlugin::activations = 0;
    InferencePlugin::teardowns = 0;

    auto root = Context::create();
    std::vector<std::string> service_events;
    auto ev_disp = root->on("internal/service", [&](std::string name, bool available) {
        service_events.push_back(name + (available ? ":up" : ":down"));
    });

    // Register dependent plugin BEFORE its required services exist.
    auto fiber = root->plugin<InferencePlugin>(InferenceConfig{512, 0.2f});
    CHECK(fiber->state() == FiberState::PENDING);
    CHECK(fiber->missing_dependencies().size() == 2);
    CHECK(InferencePlugin::activations.load() == 0);

    // Provide only the first dependency -> fiber remains PENDING.
    auto d_weights = root->provide<ModelWeightsService>(
        "weights",
        std::make_shared<ModelWeightsService>(1, 4096)
    );
    CHECK(fiber->state() == FiberState::PENDING);
    CHECK(fiber->missing_dependencies().size() == 1);
    CHECK(fiber->missing_dependencies()[0] == "tokenizer");

    // Provide the second dependency -> fiber boots automatically to ACTIVE.
    auto d_tok = root->provide<TokenizerService>(
        "tokenizer",
        std::make_shared<TokenizerService>(32000)
    );
    CHECK(fiber->state() == FiberState::ACTIVE);
    CHECK(InferencePlugin::activations.load() == 1);

    // Removing upstream dependency pauses dependent fiber back to PENDING.
    d_tok();
    CHECK(fiber->state() == FiberState::PENDING);
    CHECK(InferencePlugin::teardowns.load() == 1);

    // Re-providing upstream dependency re-boots dependent fiber automatically.
    auto d_tok2 = root->provide<TokenizerService>(
        "tokenizer",
        std::make_shared<TokenizerService>(64000)
    );
    CHECK(fiber->state() == FiberState::ACTIVE);
    CHECK(InferencePlugin::activations.load() == 2);

    // Verify internal/service lifecycle events were emitted.
    CHECK(service_events.size() >= 4);
    CHECK(service_events.front() == "weights:up");

    // Verify excluded child context keeps injected plugin PENDING.
    auto excluded_ctx = root->exclude("weights");
    int excluded_ran = 0;
    auto ex_fiber = excluded_ctx->inject(make_inject({"weights"}), [&](Context&) {
        ++excluded_ran;
    }, "excluded.consumer");
    CHECK(ex_fiber->state() == FiberState::PENDING);
    CHECK(excluded_ran == 0);

    // Permanent disposal transitions fiber to DISPOSED and prevents restart.
    fiber->dispose();
    CHECK(fiber->state() == FiberState::DISPOSED);
    CHECK(InferencePlugin::teardowns.load() == 2);

    bool threw_disposed = false;
    try {
        fiber->restart();
    } catch (const FiberError& ex) {
        threw_disposed = (ex.code() == FiberErrorCode::Disposed);
    }
    CHECK(threw_disposed);

    ex_fiber->dispose();
    d_tok2();
    d_weights();
    ev_disp();
    ++g_tests_passed;
    std::cout << "[PASS] test_out_of_order_inject_and_struct_plugin\n";
}

void test_hotswap_and_lifo_resource_guards() {
    auto root = Context::create();
    std::vector<std::string> teardown_order;
    std::vector<int> observed_versions;
    size_t peak_bytes = 0;

    auto d_weights = root->provide<ModelWeightsService>(
        "weights",
        std::make_shared<ModelWeightsService>(1, 1024 * 64)
    );

    auto engine = root->inject(make_inject({"weights"}), [&](Context& ctx) {
        auto w = ctx.get<ModelWeightsService>("weights");
        CHECK(w != nullptr);
        observed_versions.push_back(w->version);

        // Step 1: register GGUF mmap weights arena (must release LAST).
        auto mmap_arena = MmapHandle::allocate_anonymous(16384, "arena.gguf_mmap");
        CHECK(mmap_arena.valid());
        ctx.effect(ResourceGuard(
            [&teardown_order]() { teardown_order.push_back("gguf_mmap"); },
            "arena.gguf_mmap",
            16384
        ));
        ctx.effect(std::move(mmap_arena), "arena.gguf_mmap_os");

        // Step 2: register KV-cache buffer (must release SECOND).
        ctx.effect(ResourceGuard(
            [&teardown_order]() { teardown_order.push_back("kv_cache"); },
            "arena.kv_cache",
            8192
        ));

        // Step 3: register TTS voice tensor pool (must release FIRST).
        ctx.effect([&teardown_order]() {
            teardown_order.push_back("voice_tensors");
        }, "arena.voice_tensors");

        peak_bytes = std::max(peak_bytes, ctx.fiber()->tracked_bytes());
    }, "llm.runtime");

    CHECK(engine->state() == FiberState::ACTIVE);
    CHECK(observed_versions.size() == 1 && observed_versions[0] == 1);
    CHECK(peak_bytes == 16384 + 16384 + 8192);
    CHECK(engine->tracked_bytes() == peak_bytes);

    // Hot-swap v1 -> dispose -> provide v2.
    d_weights();
    CHECK(engine->state() == FiberState::PENDING);
    CHECK(engine->tracked_bytes() == 0);
    CHECK(teardown_order.size() == 3);
    CHECK(teardown_order[0] == "voice_tensors");
    CHECK(teardown_order[1] == "kv_cache");
    CHECK(teardown_order[2] == "gguf_mmap");

    teardown_order.clear();
    auto d_weights_v2 = root->provide<ModelWeightsService>(
        "weights",
        std::make_shared<ModelWeightsService>(2, 1024 * 128)
    );
    CHECK(engine->state() == FiberState::ACTIVE);
    CHECK(observed_versions.size() == 2 && observed_versions[1] == 2);

    // Verify Service base class registration and lookup.
    int replaced_runs = 0;
    auto custom = std::make_shared<CustomService>(root, 77);
    auto d_custom = root->provide<CustomService>("custom.svc", custom);
    CHECK(root->get<CustomService>("custom.svc")->value == 77);

    // Verify manual early disposal of an effect runs exactly once.
    int manual_count = 0;
    auto d_manual = root->effect([&manual_count]() { ++manual_count; }, "manual");
    d_manual();
    d_manual(); // idempotent
    CHECK(manual_count == 1);

    // Verify replace on a registered component type.
    struct ReplaceTarget {
        void apply(Context& ctx) {
            ctx.effect([]() {}, "replace.v1");
        }
    };
    auto rep_fiber = root->plugin<ReplaceTarget>();
    CHECK(rep_fiber->state() == FiberState::ACTIVE);
    const size_t swapped_count = root->components().replace<ReplaceTarget>(
        {},
        [&replaced_runs](const std::shared_ptr<Context>&) { ++replaced_runs; },
        "replace.v2"
    );
    CHECK(swapped_count == 1);
    CHECK(replaced_runs == 1);
    CHECK(rep_fiber->name() == "replace.v2");

    rep_fiber->dispose();
    d_custom();
    engine->dispose();
    CHECK(teardown_order.size() == 3);
    CHECK(teardown_order[0] == "voice_tensors");
    CHECK(teardown_order[1] == "kv_cache");
    CHECK(teardown_order[2] == "gguf_mmap");
    d_weights_v2();

    ++g_tests_passed;
    std::cout << "[PASS] test_hotswap_and_lifo_resource_guards\n";
}

void test_event_pipelines() {
    auto root = Context::create();
    std::vector<std::string> log;

    // Basic on + prepend + once.
    auto d1 = root->on("tick", [&](int x) { log.push_back("normal:" + std::to_string(x)); });
    auto d2 = root->on("tick", [&](int x) { log.push_back("prepend:" + std::to_string(x)); }, EventOptions{.prepend = true});
    auto d3 = root->once("tick", [&](int x) { log.push_back("once:" + std::to_string(x)); });

    root->emit("tick", 1);
    root->emit("tick", 2);
    CHECK(log.size() == 5);
    CHECK(log[0] == "prepend:1");
    CHECK(log[1] == "normal:1");
    CHECK(log[2] == "once:1");
    CHECK(log[3] == "prepend:2");
    CHECK(log[4] == "normal:2");

    // Listener automatically unregistered when its owning plugin fiber disposes.
    int plugin_hits = 0;
    auto ev_plugin = root->plugin([&](Context& ctx) {
        ctx.on("ping", [&]() { ++plugin_hits; });
    }, {}, "ev.plugin");
    root->emit("ping");
    CHECK(plugin_hits == 1);
    ev_plugin->dispose();
    root->emit("ping");
    CHECK(plugin_hits == 1);

    // bail() short-circuits on the first non-empty std::optional.
    int bail_calls = 0;
    auto b1 = root->on("auth", [&](std::string_view token) -> std::optional<std::string> {
        ++bail_calls;
        if (token == "invalid") return std::nullopt;
        return std::string("user:alpha");
    });
    auto b2 = root->on("auth", [&](std::string_view) -> std::optional<std::string> {
        ++bail_calls;
        return std::string("user:fallback");
    });
    auto res_ok = root->bail<std::string>("auth", "valid");
    CHECK(res_ok.has_value() && *res_ok == "user:alpha");
    CHECK(bail_calls == 1); // b2 skipped

    bail_calls = 0;
    auto res_fallback = root->bail<std::string>("auth", "invalid");
    CHECK(res_fallback.has_value() && *res_fallback == "user:fallback");
    CHECK(bail_calls == 2);

    // serial() executes sequentially and short-circuits on first non-empty optional.
    std::vector<int> serial_order;
    auto s1 = root->on("route", [&](int code) -> std::optional<std::string> {
        serial_order.push_back(1);
        if (code == 1) return std::string("r1");
        return std::nullopt;
    });
    auto s2 = root->on("route", [&](int code) -> std::optional<std::string> {
        serial_order.push_back(2);
        if (code == 2) return std::string("r2");
        return std::nullopt;
    });
    auto s_res = root->serial<std::string>("route", 2);
    CHECK(s_res.has_value() && *s_res == "r2");
    CHECK(serial_order.size() == 2 && serial_order[0] == 1 && serial_order[1] == 2);

    // waterfall() middleware pipeline with next().
    std::vector<std::string> wf_order;
    auto w1 = root->on("req", [&](int v, std::function<int()> next) -> int {
        wf_order.push_back("w1:in");
        int out = next() + v;
        wf_order.push_back("w1:out");
        return out;
    });
    auto w2 = root->on("req", [&](int v, std::function<int()> next) -> int {
        wf_order.push_back("w2:in");
        int out = next() * v;
        wf_order.push_back("w2:out");
        return out;
    });
    const int wf_result = root->waterfall<int>("req", []() { return 10; }, 3);
    // inner=10 -> w2: 10*3=30 -> w1: 30+3=33
    CHECK(wf_result == 33);
    CHECK(wf_order.size() == 4);
    CHECK(wf_order[0] == "w1:in" && wf_order[1] == "w2:in" && wf_order[2] == "w2:out" && wf_order[3] == "w1:out");

    // parallel() executes listeners concurrently and waits for all.
    std::atomic<int> par_sum{0};
    auto p1 = root->on("par", [&](int n) { par_sum.fetch_add(n); });
    auto p2 = root->on("par", [&](int n) { par_sum.fetch_add(n * 2); });
    auto p3 = root->on("par", [&](int n) { par_sum.fetch_add(n * 3); });
    root->parallel("par", 5);
    CHECK(par_sum.load() == 30);

    // AggregateError collects exceptions across listeners without skipping siblings.
    int survivor = 0;
    auto e1 = root->on("boom", [&]() { throw std::runtime_error("first failure"); });
    auto e2 = root->on("boom", [&]() { ++survivor; });
    bool caught_agg = false;
    try {
        root->emit("boom");
    } catch (const AggregateError& ex) {
        caught_agg = (ex.errors().size() == 1);
    }
    CHECK(caught_agg);
    CHECK(survivor == 1);

    e2(); e1();
    p3(); p2(); p1();
    w2(); w1();
    s2(); s1();
    b2(); b1();
    d3(); d2(); d1();
    ++g_tests_passed;
    std::cout << "[PASS] test_event_pipelines\n";
}

void test_concurrent_reads_and_writes() {
    auto root = Context::create();
    auto initial = std::make_shared<LoggerService>("init");
    auto d_init = root->provide<LoggerService>("logger", initial);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> total_reads{0};
    std::atomic<uint64_t> total_emits{0};
    std::atomic<uint64_t> total_swaps{0};
    std::atomic<uint64_t> listener_hits{0};

    auto ev_disp = root->on("bench.msg", [&](int v) {
        listener_hits.fetch_add(static_cast<uint64_t>(v), std::memory_order_relaxed);
    });

    constexpr int kReaderThreads = 4;
    std::atomic<int> readers_ready{0};
    std::vector<std::thread> readers;
    readers.reserve(kReaderThreads);

    for (int t = 0; t < kReaderThreads; ++t) {
        readers.emplace_back([&]() {
            readers_ready.fetch_add(1, std::memory_order_acq_rel);
            uint64_t local_reads = 0;
            uint64_t local_emits = 0;
            while (!stop.load(std::memory_order_relaxed) || local_reads < 500) {
                auto svc = root->get<LoggerService>("logger");
                if (svc) {
                    svc->log("read");
                }
                ++local_reads;
                if ((local_reads & 15u) == 0u) {
                    root->emit("bench.msg", 1);
                    ++local_emits;
                }
            }
            total_reads.fetch_add(local_reads, std::memory_order_relaxed);
            total_emits.fetch_add(local_emits, std::memory_order_relaxed);
        });
    }

    // Writer thread waits until all readers are running, then repeatedly swaps.
    std::thread writer([&]() {
        while (readers_ready.load(std::memory_order_acquire) < kReaderThreads) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 60; ++i) {
            auto ctx = root->isolate("ephemeral");
            auto d = ctx->provide<TokenizerService>("ephemeral", std::make_shared<TokenizerService>(i));
            auto f = ctx->inject(make_inject({"ephemeral"}), [&](Context& c) {
                auto tok = c.get<TokenizerService>("ephemeral");
                CHECK(tok != nullptr && tok->vocab_size == i);
            });
            CHECK(f->state() == FiberState::ACTIVE);
            d();
            CHECK(f->state() == FiberState::PENDING);
            f->dispose();
            total_swaps.fetch_add(1, std::memory_order_relaxed);
        }
        stop.store(true, std::memory_order_release);
    });

    writer.join();
    for (auto& th : readers) {
        th.join();
    }

    CHECK(total_swaps.load() == 60);
    CHECK(total_reads.load() > 1000);
    CHECK(listener_hits.load() == total_emits.load());

    // Benchmark uncontended heterogeneous std::string_view lookup latency.
    constexpr uint64_t kLookups = 200'000;
    const auto t0 = std::chrono::steady_clock::now();
    volatile int sink = 0;
    for (uint64_t i = 0; i < kLookups; ++i) {
        auto svc = root->get<LoggerService>("logger");
        if (svc) sink = sink + 1;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double ns_per_lookup =
        std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(kLookups);

    std::cout << "[PASS] test_concurrent_reads_and_writes "
              << "(reads=" << total_reads.load()
              << ", emits=" << total_emits.load()
              << ", swaps=" << total_swaps.load()
              << ", avg_get=" << ns_per_lookup << " ns/op)\n";

    ev_disp();
    d_init();
    ++g_tests_passed;
}

void test_edge_cases_and_safety_invariants() {
    auto root = Context::create();

    // 1. Plugin throwing mid-apply() unwinds partial ResourceGuards in LIFO order.
    std::vector<std::string> partial_order;
    std::string reported_error;
    auto err_disp = root->components().on_error([&](const std::shared_ptr<Fiber>&, std::string_view msg) {
        reported_error = std::string(msg);
    });
    auto failing = root->plugin([&](Context& ctx) {
        ctx.effect(ResourceGuard([&]() { partial_order.push_back("first"); }, "p.first", 1024));
        ctx.effect(ResourceGuard([&]() { partial_order.push_back("second"); }, "p.second", 2048));
        throw std::runtime_error("boom mid-apply");
    }, {}, "failing.plugin");
    CHECK(failing->state() == FiberState::FAILED);
    CHECK(failing->tracked_bytes() == 0);
    CHECK(partial_order.size() == 2 && partial_order[0] == "second" && partial_order[1] == "first");
    CHECK(reported_error == "boom mid-apply");
    CHECK(failing->snapshot().error == "boom mid-apply");
    failing->dispose();
    err_disp();

    // 2. Copy-on-write set() updates service safely under concurrent reads and
    //    preserves cleanup through the original provide() disposer.
    auto d_ver = root->provide("versioned", std::make_shared<TokenizerService>(10));
    std::atomic<bool> stop_set{false};
    std::thread reader([&]() {
        while (!stop_set.load(std::memory_order_acquire)) {
            auto s = root->get<TokenizerService>("versioned");
            if (s) {
                CHECK(s->vocab_size >= 10);
            }
        }
    });
    for (int v = 11; v <= 30; ++v) {
        CHECK(root->set("versioned", std::make_shared<TokenizerService>(v)));
    }
    stop_set.store(true, std::memory_order_release);
    reader.join();
    CHECK(root->get<TokenizerService>("versioned")->vocab_size == 30);
    d_ver();
    CHECK(!root->has("versioned"));

    // 3. waterfall() throws when next() is invoked multiple times.
    auto wf_bad = root->on("double.next", [](int, std::function<int()> next) -> int {
        (void)next();
        return next();
    });
    bool threw_double_next = false;
    try {
        (void)root->waterfall<int>("double.next", []() { return 1; }, 0);
    } catch (const std::runtime_error&) {
        threw_double_next = true;
    }
    CHECK(threw_double_next);
    wf_bad();

    // 4. once() listener removes its EffectEntry from owner Fiber immediately.
    auto once_fiber = root->plugin([](Context& ctx) {
        ctx.once("one.shot", [](int) {});
    }, {}, "once.owner");
    CHECK(once_fiber->effect_labels().size() == 1);
    root->emit("one.shot", 7);
    CHECK(once_fiber->effect_labels().empty());
    once_fiber->dispose();

    // 5. plugin.instance LIFO teardown keeps `this` alive for effects registered in apply().
    LifetimePlugin::alive_during_teardown = false;
    LifetimePlugin::destroyed = false;
    auto lp_fiber = root->plugin<LifetimePlugin>();
    lp_fiber->dispose();
    CHECK(LifetimePlugin::alive_during_teardown);
    CHECK(LifetimePlugin::destroyed);

    // 6. Disposers safely no-op if EventEmitter or ComponentRegistry is destroyed first.
    Disposer orphan_event_disp;
    {
        EventEmitter temp_emitter({}, "temp");
        orphan_event_disp = temp_emitter.on("x", []() {});
    }
    orphan_event_disp(); // Must not dereference freed EventEmitter

    Disposer orphan_obs_disp;
    {
        ComponentRegistry temp_reg;
        orphan_obs_disp = temp_reg.on_error([](const std::shared_ptr<Fiber>&, std::string_view) {});
    }
    orphan_obs_disp(); // Must not dereference freed ComponentRegistry

    // 7. Service::check(const Context&) is auto-wired on provide<T>().
    struct GatedService : public Service {
        bool allow = true;
        explicit GatedService(std::shared_ptr<Context> ctx) : Service(std::move(ctx), "gated") {}
        bool check(const Context& c) const override {
            return allow && !c.is_excluded("allow.gate");
        }
    };
    auto gated = std::make_shared<GatedService>(root);
    auto d_gated = root->provide("gated", gated);
    int gated_boots = 0;
    auto f_ok = root->inject(make_inject({"gated"}), [&](Context&) { ++gated_boots; }, "gated.ok");
    auto f_blocked = root->exclude("allow.gate")->inject(make_inject({"gated"}), [&](Context&) { ++gated_boots; }, "gated.no");
    CHECK(f_ok->state() == FiberState::ACTIVE);
    CHECK(f_blocked->state() == FiberState::PENDING);
    CHECK(gated_boots == 1);
    f_blocked->dispose();
    f_ok->dispose();
    d_gated();

    // 8. Repeated replace<OldP>() with new_name keeps tracking the component runtime.
    struct MultiReplace {
        void apply(Context&) {}
    };
    int mr_stage = 0;
    auto mr = root->plugin<MultiReplace>();
    CHECK(root->components().replace<MultiReplace>({}, [&](const std::shared_ptr<Context>&) { mr_stage = 2; }, "mr.v2") == 1);
    CHECK(mr->name() == "mr.v2" && mr_stage == 2);
    CHECK(root->components().replace<MultiReplace>({}, [&](const std::shared_ptr<Context>&) { mr_stage = 3; }, "mr.v3") == 1);
    CHECK(mr->name() == "mr.v3" && mr_stage == 3);
    mr->dispose();

    // 9. TransparentHash safely hashes nullptr const char*.
    TransparentHash th;
    CHECK(th(static_cast<const char*>(nullptr)) == 0);

    // 10. noexcept function pointer works with EventEmitter::on().
    int noexcept_hits = 0;
    static int* g_noexcept_hits = nullptr;
    g_noexcept_hits = &noexcept_hits;
    auto noexcept_fn = +[](int v) noexcept { *g_noexcept_hits += v; };
    auto d_ne = root->on("noexcept.ev", noexcept_fn);
    root->emit("noexcept.ev", 4);
    CHECK(noexcept_hits == 4);
    d_ne();

    ++g_tests_passed;
    std::cout << "[PASS] test_edge_cases_and_safety_invariants\n";
}

} // namespace

int main() {
    test_context_isolation_and_exclusion();
    test_out_of_order_inject_and_struct_plugin();
    test_hotswap_and_lifo_resource_guards();
    test_event_pipelines();
    test_concurrent_reads_and_writes();
    test_edge_cases_and_safety_invariants();

    std::cout << "All " << g_tests_passed << " Cordis-cpp test suites passed.\n";
    return 0;
}
