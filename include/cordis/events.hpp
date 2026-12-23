#pragma once

#include <cordis/utils.hpp>

#include <any>
#include <atomic>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <typeindex>
#include <utility>
#include <vector>

namespace cordis {

class Context;

/**
 * Listener registration flags mirroring Cordis v4 EventOptions.
 */
struct EventOptions {
    bool prepend = false;
    bool global = false;
};

/**
 * Typed event bus with reader-writer lock concurrency, heterogeneous
 * std::string_view lookup, prepend priority ordering, and automatic owner
 * Fiber cleanup via Disposer handles.
 *
 * Internal state is stored in a shared_ptr so Disposer handles that outlive
 * the EventEmitter safely no-op via weak_ptr instead of dangling.
 */
class EventEmitter {
public:
    using FilterFn = std::function<bool(const Context&)>;

    explicit EventEmitter(std::weak_ptr<Context> owner = {}, std::string label = "ctx")
        : owner_(std::move(owner)),
          label_(std::move(label)),
          state_(std::make_shared<State>()) {}

    EventEmitter(const EventEmitter&) = delete;
    EventEmitter& operator=(const EventEmitter&) = delete;

    /**
     * Register a listener whose signature is deduced automatically.
     * Supports plain return values, void, or std::optional<R> for bail/serial.
     */
    template <typename Fn>
    Disposer on(std::string_view name, Fn&& listener, EventOptions options = {}) {
        return on_for(owner_.lock(), name, std::forward<Fn>(listener), options);
    }

    /**
     * Register a listener scoped to an explicit owner context.
     * The returned Disposer is automatically attached to owner->effect().
     */
    template <typename Fn>
    Disposer on_for(const std::shared_ptr<Context>& owner, std::string_view name, Fn&& listener, EventOptions options = {}) {
        using Traits = detail::FunctionTraits<std::decay_t<Fn>>;
        using RawReturn = typename Traits::Return;
        using RawArgsTuple = typename Traits::ArgsTuple;
        using NormArgsTuple = detail::NormalizeTupleT<RawArgsTuple>;

        auto decayed = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(listener));

        auto invoker = [fn = std::move(decayed)](const void* args_ptr) -> std::any {
            const auto& norm_args = *static_cast<const NormArgsTuple*>(args_ptr);
            return invoke_normalized<RawReturn, RawArgsTuple>(*fn, norm_args);
        };

        return register_hook(
            owner,
            name,
            std::type_index(typeid(NormArgsTuple)),
            std::type_index(typeid(RawReturn)),
            std::move(invoker),
            options,
            false
        );
    }

    /**
     * Register a listener that unregisters itself on its first invocation.
     */
    template <typename Fn>
    Disposer once(std::string_view name, Fn&& listener, EventOptions options = {}) {
        return once_for(owner_.lock(), name, std::forward<Fn>(listener), options);
    }

    template <typename Fn>
    Disposer once_for(const std::shared_ptr<Context>& owner, std::string_view name, Fn&& listener, EventOptions options = {}) {
        using Traits = detail::FunctionTraits<std::decay_t<Fn>>;
        using RawReturn = typename Traits::Return;
        using RawArgsTuple = typename Traits::ArgsTuple;
        using NormArgsTuple = detail::NormalizeTupleT<RawArgsTuple>;

        auto decayed = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(listener));

        auto invoker = [fn = std::move(decayed)](const void* args_ptr) -> std::any {
            const auto& norm_args = *static_cast<const NormArgsTuple*>(args_ptr);
            return invoke_normalized<RawReturn, RawArgsTuple>(*fn, norm_args);
        };

        return register_hook(
            owner,
            name,
            std::type_index(typeid(NormArgsTuple)),
            std::type_index(typeid(RawReturn)),
            std::move(invoker),
            options,
            true
        );
    }

    /**
     * Dispatch an event synchronously to all matching listeners.
     * Snapshots listeners under std::shared_lock and invokes outside locks.
     * Collects all thrown exceptions and rethrows AggregateError if any failed.
     */
    template <typename... Args>
    void emit(std::string_view name, Args&&... args) const {
        emit_filtered(name, FilterFn{}, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void emit_filtered(std::string_view name, const FilterFn& filter, Args&&... args) const {
        using NormArgsTuple = std::tuple<detail::NormalizeEventArgT<Args>...>;
        NormArgsTuple norm_args(detail::normalize_event_value(std::forward<Args>(args))...);

        auto hooks = resolve_hooks(name, std::type_index(typeid(NormArgsTuple)), filter);
        std::vector<std::exception_ptr> errors;

        for (const auto& hook : hooks) {
            if (!try_claim(hook)) continue;
            if (hook->once) {
                finalize_once(name, hook);
            }
            try {
                hook->invoker(&norm_args);
            } catch (...) {
                errors.push_back(std::current_exception());
            }
        }

        if (!errors.empty()) {
            throw AggregateError(
                "one or more listeners of event \"" + std::string(name) + "\" failed",
                std::move(errors)
            );
        }
    }

    /**
     * Dispatch an event synchronously and short-circuit on the first non-empty
     * std::optional<R> (or plain R) returned by a matching listener.
     */
    template <typename R, typename... Args>
    [[nodiscard]] std::optional<R> bail(std::string_view name, Args&&... args) const {
        using NormArgsTuple = std::tuple<detail::NormalizeEventArgT<Args>...>;
        NormArgsTuple norm_args(detail::normalize_event_value(std::forward<Args>(args))...);

        auto hooks = resolve_hooks(name, std::type_index(typeid(NormArgsTuple)), FilterFn{});
        for (const auto& hook : hooks) {
            if (!try_claim(hook)) continue;
            if (hook->once) {
                finalize_once(name, hook);
            }
            std::any result = hook->invoker(&norm_args);
            if (!result.has_value()) continue;

            if (auto* opt = std::any_cast<std::optional<R>>(&result)) {
                if (opt->has_value()) {
                    return std::move(*opt);
                }
            } else if (auto* val = std::any_cast<R>(&result)) {
                return std::move(*val);
            }
        }
        return std::nullopt;
    }

    /**
     * Sequential event pipeline (Cordis v4 serial). Invokes each matching
     * listener strictly in registration order and returns the first non-empty
     * std::optional<R>, or std::nullopt if none bails.
     */
    template <typename R, typename... Args>
    [[nodiscard]] std::optional<R> serial(std::string_view name, Args&&... args) const {
        return bail<R>(name, std::forward<Args>(args)...);
    }

    /**
     * Sequential void middleware pipeline executing listeners strictly in order.
     */
    template <typename... Args>
    void serial_void(std::string_view name, Args&&... args) const {
        emit(name, std::forward<Args>(args)...);
    }

    /**
     * Sequential middleware cascade (Cordis v4 waterfall/cascade).
     * Listeners receive `(Args..., std::function<R()>)` and call `next()` to
     * continue down the chain or return directly to short-circuit.
     */
    template <typename R, typename... Args, typename TailFn>
    [[nodiscard]] R waterfall(std::string_view name, TailFn&& tail, Args&&... args) const {
        using NextFn = std::function<R()>;
        using NormArgsTuple = std::tuple<detail::NormalizeEventArgT<Args>..., NextFn>;

        auto hooks = resolve_hooks(name, std::type_index(typeid(NormArgsTuple)), FilterFn{});
        auto base_args = std::make_tuple(detail::normalize_event_value(std::forward<Args>(args))...);

        std::function<R(size_t)> dispatch;
        dispatch = [this, &hooks, &base_args, &tail, name, &dispatch](size_t index) -> R {
            while (index < hooks.size() && hooks[index]->removed.load(std::memory_order_acquire)) {
                ++index;
            }
            if (index >= hooks.size()) {
                return std::forward<TailFn>(tail)();
            }

            auto hook = hooks[index];
            if (!try_claim(hook)) {
                return dispatch(index + 1);
            }
            if (hook->once) {
                finalize_once(name, hook);
            }

            auto called = std::make_shared<std::atomic<bool>>(false);
            NextFn next = [called, index, &dispatch]() -> R {
                bool expected = false;
                if (!called->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                    throw std::runtime_error("next() called multiple times in waterfall middleware");
                }
                return dispatch(index + 1);
            };

            NormArgsTuple call_args = std::tuple_cat(base_args, std::make_tuple(std::move(next)));
            std::any result = hook->invoker(&call_args);
            if constexpr (std::is_void_v<R>) {
                return;
            } else {
                return std::any_cast<R>(std::move(result));
            }
        };

        return dispatch(0);
    }

    /**
     * Dispatch an event concurrently across all matching listeners using
     * std::async(std::launch::async). Waits for every listener to settle and
     * rethrows AggregateError if any failed.
     */
    template <typename... Args>
    void parallel(std::string_view name, Args&&... args) const {
        using NormArgsTuple = std::tuple<detail::NormalizeEventArgT<Args>...>;
        auto shared_args = std::make_shared<NormArgsTuple>(
            detail::normalize_event_value(std::forward<Args>(args))...
        );

        auto hooks = resolve_hooks(name, std::type_index(typeid(NormArgsTuple)), FilterFn{});
        if (hooks.empty()) return;

        std::vector<std::future<void>> futures;
        futures.reserve(hooks.size());

        for (const auto& hook : hooks) {
            if (!try_claim(hook)) continue;
            if (hook->once) {
                finalize_once(name, hook);
            }
            futures.push_back(std::async(std::launch::async, [hook, shared_args]() {
                hook->invoker(shared_args.get());
            }));
        }

        std::vector<std::exception_ptr> errors;
        for (auto& fut : futures) {
            try {
                fut.get();
            } catch (...) {
                errors.push_back(std::current_exception());
            }
        }

        if (!errors.empty()) {
            throw AggregateError(
                "one or more parallel listeners of event \"" + std::string(name) + "\" failed",
                std::move(errors)
            );
        }
    }

    [[nodiscard]] size_t listener_count(std::string_view name) const noexcept;
    void clear() noexcept;

private:
    struct Hook {
        uint64_t id = 0;
        std::weak_ptr<Context> owner;
        std::type_index args_type;
        std::type_index return_type;
        std::function<std::any(const void*)> invoker;
        bool global = false;
        bool once = false;
        std::atomic<bool> removed{false};
        std::atomic<bool> once_fired{false};
        // Stored under State::mutex_ so once() cleanup removes the corresponding
        // EffectEntry from owner->fiber()->effects_ immediately when triggered.
        Disposer effect_disposer;

        Hook(
            uint64_t id_val,
            std::weak_ptr<Context> owner_ctx,
            std::type_index args_t,
            std::type_index ret_t,
            std::function<std::any(const void*)> fn,
            bool is_global,
            bool is_once
        )
            : id(id_val),
              owner(std::move(owner_ctx)),
              args_type(args_t),
              return_type(ret_t),
              invoker(std::move(fn)),
              global(is_global),
              once(is_once) {}
    };

    struct State {
        mutable std::shared_mutex mutex;
        std::atomic<uint64_t> next_id{1};
        StringMap<std::vector<std::shared_ptr<Hook>>> hooks;
    };

    template <typename RawReturn, typename RawArgsTuple, typename Fn, typename NormArgsTuple>
    static std::any invoke_normalized(Fn& fn, const NormArgsTuple& norm_args) {
        return invoke_normalized_impl<RawReturn, RawArgsTuple>(
            fn,
            norm_args,
            std::make_index_sequence<std::tuple_size_v<NormArgsTuple>>{}
        );
    }

    template <typename RawReturn, typename RawArgsTuple, typename Fn, typename NormArgsTuple, size_t... Is>
    static std::any invoke_normalized_impl(
        Fn& fn,
        const NormArgsTuple& norm_args,
        std::index_sequence<Is...>
    ) {
        if constexpr (std::is_void_v<RawReturn>) {
            fn(convert_arg<std::tuple_element_t<Is, RawArgsTuple>>(std::get<Is>(norm_args))...);
            return {};
        } else {
            return std::any(
                fn(convert_arg<std::tuple_element_t<Is, RawArgsTuple>>(std::get<Is>(norm_args))...)
            );
        }
    }

    template <typename Target, typename Source>
    static decltype(auto) convert_arg(const Source& value) {
        using DecayTarget = std::decay_t<Target>;
        if constexpr (std::is_same_v<DecayTarget, std::string_view> && std::is_same_v<Source, std::string>) {
            return std::string_view(value);
        } else if constexpr (std::is_same_v<DecayTarget, const char*> && std::is_same_v<Source, std::string>) {
            return value.c_str();
        } else {
            return static_cast<const Source&>(value);
        }
    }

    [[nodiscard]] static bool try_claim(const std::shared_ptr<Hook>& hook) noexcept {
        if (hook->removed.load(std::memory_order_acquire)) {
            return false;
        }
        if (hook->once) {
            bool expected = false;
            return hook->once_fired.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
        }
        return true;
    }

    void finalize_once(std::string_view name, const std::shared_ptr<Hook>& hook) const noexcept;

    Disposer register_hook(
        const std::shared_ptr<Context>& owner,
        std::string_view name,
        std::type_index args_type,
        std::type_index return_type,
        std::function<std::any(const void*)> invoker,
        EventOptions options,
        bool is_once
    );

    [[nodiscard]] std::vector<std::shared_ptr<Hook>> resolve_hooks(
        std::string_view name,
        std::type_index args_type,
        const FilterFn& filter
    ) const;

    static void remove_hook_from_state(
        const std::shared_ptr<State>& state,
        std::string_view name,
        uint64_t hook_id
    ) noexcept;

    std::weak_ptr<Context> owner_;
    std::string label_;
    std::shared_ptr<State> state_;
};

} // namespace cordis
