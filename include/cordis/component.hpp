#pragma once

#include <cordis/fiber.hpp>
#include <cordis/utils.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace cordis {

class Context;

/**
 * Shared runtime record tracking all Fiber instances created for a component.
 */
struct ComponentRuntime {
    uint64_t id = 0;
    std::string name;
    std::type_index key;
    std::mutex mutex;
    std::vector<std::weak_ptr<Fiber>> fibers;

    ComponentRuntime(uint64_t runtime_id, std::string runtime_name, std::type_index runtime_key)
        : id(runtime_id), name(std::move(runtime_name)), key(runtime_key) {}
};

/**
 * Component registry managing plugin runtimes, fiber ID allocation,
 * replacement hot-swapping, and lifecycle observers (fiber, status, replace, error).
 */
class ComponentRegistry {
public:
    using FiberCallback = std::function<void(const std::shared_ptr<Fiber>&)>;
    using StatusCallback = std::function<void(const std::shared_ptr<Fiber>&, FiberState /*old_state*/)>;
    using ErrorCallback = std::function<void(const std::shared_ptr<Fiber>&, std::string_view /*message*/)>;

    ComponentRegistry() = default;

    ComponentRegistry(const ComponentRegistry&) = delete;
    ComponentRegistry& operator=(const ComponentRegistry&) = delete;

    [[nodiscard]] uint64_t allocate_fiber_id() noexcept {
        return next_fiber_id_.fetch_add(1, std::memory_order_relaxed);
    }

    [[nodiscard]] std::shared_ptr<ComponentRuntime> get_or_create(
        std::type_index key,
        std::string_view name
    ) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = runtimes_.find(key);
        if (it != runtimes_.end()) {
            return it->second;
        }
        auto rt = std::make_shared<ComponentRuntime>(
            next_runtime_id_.fetch_add(1, std::memory_order_relaxed),
            std::string(name),
            key
        );
        runtimes_.emplace(key, rt);
        return rt;
    }

    void track_fiber(const std::shared_ptr<ComponentRuntime>& runtime, const std::shared_ptr<Fiber>& fiber) {
        if (!runtime) return;
        {
            std::lock_guard<std::mutex> lock(runtime->mutex);
            runtime->fibers.push_back(fiber);
        }
        emit_fiber(fiber);
    }

    void untrack_fiber(const std::shared_ptr<ComponentRuntime>& runtime, const Fiber* fiber) noexcept {
        if (!runtime) return;
        bool empty = false;
        {
            std::lock_guard<std::mutex> lock(runtime->mutex);
            auto& list = runtime->fibers;
            for (auto it = list.begin(); it != list.end();) {
                auto sp = it->lock();
                if (!sp || sp.get() == fiber) {
                    it = list.erase(it);
                } else {
                    ++it;
                }
            }
            empty = list.empty();
        }
        if (empty) {
            std::lock_guard<std::mutex> lock(mutex_);
            runtimes_.erase(runtime->key);
        }
    }

    /**
     * Hot-swap all live fibers registered under component type OldP to use
     * a new executable callback and dependency list.
     */
    template <typename OldP>
    size_t replace(InjectList inject, Fiber::ExecuteFn exec, std::string_view new_name = {}) {
        std::shared_ptr<ComponentRuntime> runtime;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = runtimes_.find(std::type_index(typeid(std::decay_t<OldP>)));
            if (it == runtimes_.end()) return 0;
            runtime = it->second;
        }

        std::vector<std::shared_ptr<Fiber>> live_fibers;
        {
            std::lock_guard<std::mutex> lock(runtime->mutex);
            for (const auto& wf : runtime->fibers) {
                if (auto f = wf.lock()) {
                    live_fibers.push_back(std::move(f));
                }
            }
        }

        auto target_runtime = new_name.empty()
            ? runtime
            : std::make_shared<ComponentRuntime>(
                next_runtime_id_.fetch_add(1, std::memory_order_relaxed),
                std::string(new_name),
                runtime->key
            );

        for (const auto& fiber : live_fibers) {
            fiber->replace_runtime(target_runtime, inject, exec);
            emit_replace(fiber);
        }
        return live_fibers.size();
    }

    [[nodiscard]] size_t runtime_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return runtimes_.size();
    }

    Disposer on_fiber(FiberCallback cb) {
        return add_observer(fiber_observers_, std::move(cb));
    }

    Disposer on_status(StatusCallback cb) {
        return add_observer(status_observers_, std::move(cb));
    }

    Disposer on_replace(FiberCallback cb) {
        return add_observer(replace_observers_, std::move(cb));
    }

    Disposer on_error(ErrorCallback cb) {
        return add_observer(error_observers_, std::move(cb));
    }

    void emit_fiber(const std::shared_ptr<Fiber>& fiber) const {
        auto snap = snapshot_observers(fiber_observers_);
        for (const auto& fn : snap) {
            try { fn(fiber); } catch (...) {}
        }
    }

    void emit_status(const std::shared_ptr<Fiber>& fiber, FiberState old_state) const {
        auto snap = snapshot_observers(status_observers_);
        for (const auto& fn : snap) {
            try { fn(fiber, old_state); } catch (...) {}
        }
    }

    void emit_replace(const std::shared_ptr<Fiber>& fiber) const {
        auto snap = snapshot_observers(replace_observers_);
        for (const auto& fn : snap) {
            try { fn(fiber); } catch (...) {}
        }
    }

    void emit_error(const std::shared_ptr<Fiber>& fiber, std::string_view message) const {
        auto snap = snapshot_observers(error_observers_);
        for (const auto& fn : snap) {
            try { fn(fiber, message); } catch (...) {}
        }
    }

private:
    template <typename Fn>
    struct ObserverEntry {
        uint64_t id = 0;
        Fn callback;
    };

    template <typename Fn>
    Disposer add_observer(std::vector<ObserverEntry<Fn>>& vec, Fn cb) {
        const uint64_t id = next_observer_id_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(observer_mutex_);
            vec.push_back(ObserverEntry<Fn>{id, std::move(cb)});
        }
        return Disposer([this, &vec, id]() {
            std::lock_guard<std::mutex> lock(observer_mutex_);
            for (auto it = vec.begin(); it != vec.end(); ++it) {
                if (it->id == id) {
                    vec.erase(it);
                    break;
                }
            }
        });
    }

    template <typename Fn>
    [[nodiscard]] std::vector<Fn> snapshot_observers(const std::vector<ObserverEntry<Fn>>& vec) const {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        std::vector<Fn> out;
        out.reserve(vec.size());
        for (const auto& entry : vec) {
            out.push_back(entry.callback);
        }
        return out;
    }

    std::atomic<uint64_t> next_fiber_id_{1};
    std::atomic<uint64_t> next_runtime_id_{1};
    std::atomic<uint64_t> next_observer_id_{1};

    mutable std::mutex mutex_;
    std::unordered_map<std::type_index, std::shared_ptr<ComponentRuntime>> runtimes_;

    mutable std::mutex observer_mutex_;
    std::vector<ObserverEntry<FiberCallback>> fiber_observers_;
    std::vector<ObserverEntry<StatusCallback>> status_observers_;
    std::vector<ObserverEntry<FiberCallback>> replace_observers_;
    std::vector<ObserverEntry<ErrorCallback>> error_observers_;
};

} // namespace cordis
