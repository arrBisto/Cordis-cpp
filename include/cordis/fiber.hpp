#pragma once

#include <cordis/service.hpp>
#include <cordis/utils.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace cordis {

class Context;
struct ComponentRuntime;

/**
 * Deterministic lifecycle state machine of a Cordis Fiber.
 */
enum class FiberState : uint8_t {
    PENDING = 0,
    LOADING = 1,
    ACTIVE = 2,
    FAILED = 3,
    DISPOSING = 4,
    DISPOSED = 5,
};

[[nodiscard]] constexpr std::string_view to_string(FiberState state) noexcept {
    switch (state) {
        case FiberState::PENDING:   return "PENDING";
        case FiberState::LOADING:   return "LOADING";
        case FiberState::ACTIVE:    return "ACTIVE";
        case FiberState::FAILED:    return "FAILED";
        case FiberState::DISPOSING: return "DISPOSING";
        case FiberState::DISPOSED:  return "DISPOSED";
    }
    return "UNKNOWN";
}

/**
 * Point-in-time diagnostic snapshot of a Fiber.
 */
struct FiberSnapshot {
    FiberState state = FiberState::PENDING;
    std::vector<std::string> missing;
    std::string error;
    size_t effect_count = 0;
    size_t tracked_bytes = 0;
};

/**
 * Represents a single plugin instantiation with atomic lifecycle state
 * transitions, automatic coeffect dependency resolution (`inject`), and a
 * strict LIFO effect/resource cleanup stack.
 */
class Fiber : public std::enable_shared_from_this<Fiber> {
public:
    using ExecuteFn = std::function<void(const std::shared_ptr<Context>&)>;

    /**
     * Construct a root Fiber attached to the root Context.
     */
    static std::shared_ptr<Fiber> create_root(const std::shared_ptr<Context>& root_ctx);

    /**
     * Construct and attach a child Fiber executing `exec` once all services in
     * `inject` are active in `parent_ctx`.
     */
    static std::shared_ptr<Fiber> create_child(
        const std::shared_ptr<Context>& parent_ctx,
        std::shared_ptr<ComponentRuntime> runtime,
        InjectList inject,
        ExecuteFn exec,
        std::string name = {}
    );

    ~Fiber();

    Fiber(const Fiber&) = delete;
    Fiber& operator=(const Fiber&) = delete;

    [[nodiscard]] uint64_t id() const noexcept { return id_; }
    [[nodiscard]] std::string name() const;
    [[nodiscard]] std::shared_ptr<Context> ctx() const noexcept {
        return is_root_ ? root_ctx_weak_.lock() : ctx_;
    }
    [[nodiscard]] std::shared_ptr<Context> parent_ctx() const noexcept { return parent_ctx_.lock(); }
    [[nodiscard]] std::shared_ptr<Fiber> parent_fiber() const noexcept { return parent_fiber_.lock(); }
    [[nodiscard]] std::shared_ptr<ComponentRuntime> runtime() const;

    [[nodiscard]] FiberState state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool is_live() const noexcept {
        const auto s = state();
        return s == FiberState::LOADING || s == FiberState::ACTIVE;
    }

    [[nodiscard]] bool is_ready() const noexcept {
        return state() == FiberState::ACTIVE;
    }

    [[nodiscard]] bool is_disposed() const noexcept {
        return disposed_.load(std::memory_order_acquire);
    }

    void assert_live() const;

    /**
     * Register a LIFO cleanup callback bound to this Fiber's current execution.
     * Throws FiberError(NotLive) if the fiber is not LOADING or ACTIVE.
     */
    Disposer effect(std::function<void()> disposer, std::string_view label = {});

    /**
     * Register a ResourceGuard executed in strict LIFO order on unload/pause.
     */
    Disposer effect(ResourceGuard guard);

    /**
     * Register an MmapHandle executed in strict LIFO order on unload/pause.
     */
    Disposer effect(MmapHandle&& handle, std::string_view label = {});

    /**
     * Update this Fiber's declared dependency list and re-evaluate lifecycle.
     */
    void set_inject(InjectList deps);

    /**
     * Reload this Fiber from scratch (tears down effects in LIFO order, then
     * re-executes once dependencies are satisfied).
     */
    void restart();

    /**
     * Permanently dispose this Fiber, draining child fibers and LIFO effects.
     */
    void dispose();

    /**
     * Snapshot lifecycle state, missing dependencies, error string, and arena bytes.
     */
    [[nodiscard]] FiberSnapshot snapshot() const;

    /**
     * Ordered labels of currently registered live effects (oldest first).
     */
    [[nodiscard]] std::vector<std::string> effect_labels() const;

    /**
     * Names of required services currently unavailable in this fiber's scope.
     */
    [[nodiscard]] std::vector<std::string> missing_dependencies() const;

    /**
     * Total bytes accounted by ResourceGuard / MmapHandle hooks currently live.
     */
    [[nodiscard]] size_t tracked_bytes() const noexcept;

    /**
     * Replace the executable implementation and dependency declaration (used by
     * ComponentRegistry::replace hot-swapping).
     */
    void replace_runtime(std::shared_ptr<ComponentRuntime> runtime, InjectList inject, ExecuteFn exec);

    /**
     * Internal hooks invoked by ServiceRegistry during dependency changes.
     */
    void on_service_change(std::string_view name, RealmId realm);
    void register_provision(const std::shared_ptr<ServiceImpl>& impl);
    void unregister_provision(const ServiceImpl* impl) noexcept;
    void replace_provision(const ServiceImpl* old_impl, const std::shared_ptr<ServiceImpl>& new_impl);
    [[nodiscard]] bool has_committed_service(std::string_view name, RealmId realm) const noexcept;
    [[nodiscard]] bool has_provision(std::string_view name, RealmId realm) const noexcept;
    void add_child_fiber(const std::shared_ptr<Fiber>& child);
    void remove_child_fiber(const Fiber* child) noexcept;

private:
    struct EffectEntry {
        uint64_t id = 0;
        std::string label;
        size_t bytes = 0;
        std::shared_ptr<std::atomic<bool>> bytes_released;
        std::function<void()> disposer;
        Disposer handle;
    };

    Fiber(uint64_t id, std::string name, std::shared_ptr<ComponentRuntime> runtime, ExecuteFn exec);

    void init_root(const std::shared_ptr<Context>& root_ctx);
    void init_child(const std::shared_ptr<Context>& parent_ctx, InjectList inject);

    void evaluate();
    void load();
    void unload(bool permanent);
    void drain_effects();
    void notify_provisions(bool available);
    void transition_state(FiberState next_state);
    void set_inject_internal(InjectList deps);
    void release_committed();
    void report_error(std::string_view message);

    [[nodiscard]] bool check_all_dependencies(std::vector<std::string>* missing_out = nullptr) const;
    [[nodiscard]] bool committed_still_valid() const;

    const uint64_t id_;
    std::string name_;
    std::shared_ptr<ComponentRuntime> runtime_;
    ExecuteFn exec_;

    std::shared_ptr<Context> ctx_;
    std::weak_ptr<Context> root_ctx_weak_;
    std::weak_ptr<Context> parent_ctx_;
    std::weak_ptr<Fiber> parent_fiber_;

    std::atomic<FiberState> state_{FiberState::PENDING};
    std::atomic<bool> disposed_{false};
    std::atomic<uint64_t> epoch_{0};
    std::atomic<bool> transition_busy_{false};
    std::atomic<bool> reevaluate_pending_{false};
    std::atomic<size_t> tracked_bytes_{0};
    std::atomic<uint64_t> next_effect_id_{1};

    mutable std::mutex mutex_;
    bool is_root_ = false;
    std::string last_error_;

    InjectList inject_;
    StringMap<std::shared_ptr<ServiceImpl>> committed_;
    std::vector<std::shared_ptr<ServiceImpl>> provisions_;
    std::vector<std::weak_ptr<Fiber>> children_;
    std::vector<EffectEntry> effects_;
};

} // namespace cordis
