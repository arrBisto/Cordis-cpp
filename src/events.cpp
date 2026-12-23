#include <cordis/context.hpp>
#include <cordis/events.hpp>
#include <cordis/fiber.hpp>

#include <algorithm>

namespace cordis {

Disposer EventEmitter::register_hook(
    const std::shared_ptr<Context>& owner,
    std::string_view name,
    std::type_index args_type,
    std::type_index return_type,
    std::function<std::any(const void*)> invoker,
    EventOptions options,
    bool is_once
) {
    if (owner) {
        if (auto fiber = owner->fiber()) {
            fiber->assert_live();
        }
    }

    const uint64_t id = state_->next_id.fetch_add(1, std::memory_order_relaxed);
    auto hook = std::make_shared<Hook>(
        id,
        owner,
        args_type,
        return_type,
        std::move(invoker),
        options.global,
        is_once
    );

    const std::string event_name(name);
    {
        std::unique_lock<std::shared_mutex> lock(state_->mutex);
        auto& list = state_->hooks[event_name];
        if (options.prepend) {
            list.insert(list.begin(), hook);
        } else {
            list.push_back(hook);
        }
    }

    // Capture weak_ptr<State> and weak_ptr<Hook> so Disposer safely no-ops
    // if the EventEmitter has already been destroyed and creates no cycles.
    std::weak_ptr<State> weak_state = state_;
    std::weak_ptr<Hook> weak_hook = hook;

    auto unregister = [weak_state, weak_hook, event_name, id]() {
        if (auto h = weak_hook.lock()) {
            bool expected = false;
            if (!h->removed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                return;
            }
        }
        if (auto state = weak_state.lock()) {
            remove_hook_from_state(state, event_name, id);
        }
    };

    Disposer disposer;
    if (owner) {
        if (auto fiber = owner->fiber()) {
            const std::string effect_label = label_ + ".on(\"" + event_name + "\")";
            disposer = fiber->effect(std::move(unregister), effect_label);
        } else {
            disposer = Disposer(std::move(unregister));
        }
    } else {
        disposer = Disposer(std::move(unregister));
    }

    bool already_fired = false;
    {
        std::unique_lock<std::shared_mutex> lock(state_->mutex);
        hook->effect_disposer = disposer;
        already_fired = hook->removed.load(std::memory_order_acquire) ||
                        hook->once_fired.load(std::memory_order_acquire);
    }
    if (already_fired && disposer) {
        disposer();
    }

    return disposer;
}

void EventEmitter::finalize_once(std::string_view name, const std::shared_ptr<Hook>& hook) const noexcept {
    Disposer effect_disposer;
    {
        std::unique_lock<std::shared_mutex> lock(state_->mutex);
        effect_disposer = hook->effect_disposer;
    }
    remove_hook_from_state(state_, name, hook->id);
    if (effect_disposer) {
        try {
            effect_disposer();
        } catch (...) {
        }
    }
}

std::vector<std::shared_ptr<EventEmitter::Hook>> EventEmitter::resolve_hooks(
    std::string_view name,
    std::type_index args_type,
    const FilterFn& filter
) const {
    std::vector<std::shared_ptr<Hook>> snapshot;
    {
        std::shared_lock<std::shared_mutex> lock(state_->mutex);
        auto it = state_->hooks.find(name);
        if (it == state_->hooks.end()) {
            return snapshot;
        }
        snapshot.reserve(it->second.size());
        for (const auto& hook : it->second) {
            if (hook->removed.load(std::memory_order_acquire)) continue;
            if (hook->args_type != args_type) continue;
            if (filter && !hook->global) {
                auto owner_ctx = hook->owner.lock();
                if (!owner_ctx || !filter(*owner_ctx)) continue;
            }
            snapshot.push_back(hook);
        }
    }
    return snapshot;
}

void EventEmitter::remove_hook_from_state(
    const std::shared_ptr<State>& state,
    std::string_view name,
    uint64_t hook_id
) noexcept {
    if (!state) return;
    std::unique_lock<std::shared_mutex> lock(state->mutex);
    auto it = state->hooks.find(name);
    if (it == state->hooks.end()) return;

    auto& list = it->second;
    for (auto hit = list.begin(); hit != list.end(); ++hit) {
        if ((*hit)->id == hook_id) {
            (*hit)->removed.store(true, std::memory_order_release);
            list.erase(hit);
            break;
        }
    }
    if (list.empty()) {
        state->hooks.erase(it);
    }
}

size_t EventEmitter::listener_count(std::string_view name) const noexcept {
    std::shared_lock<std::shared_mutex> lock(state_->mutex);
    auto it = state_->hooks.find(name);
    if (it == state_->hooks.end()) return 0;
    size_t count = 0;
    for (const auto& hook : it->second) {
        if (!hook->removed.load(std::memory_order_acquire)) {
            ++count;
        }
    }
    return count;
}

void EventEmitter::clear() noexcept {
    std::vector<Disposer> disposers;
    {
        std::unique_lock<std::shared_mutex> lock(state_->mutex);
        for (auto& [key, list] : state_->hooks) {
            for (auto& hook : list) {
                hook->removed.store(true, std::memory_order_release);
                if (hook->effect_disposer) {
                    disposers.push_back(std::move(hook->effect_disposer));
                }
            }
        }
        state_->hooks.clear();
    }
    for (auto& d : disposers) {
        try {
            d();
        } catch (...) {
        }
    }
}

} // namespace cordis
