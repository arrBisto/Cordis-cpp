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

    const uint64_t id = next_id_.fetch_add(1, std::memory_order_relaxed);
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
        std::unique_lock<std::shared_mutex> lock(mutex_);
        auto& list = hooks_[event_name];
        if (options.prepend) {
            list.insert(list.begin(), hook);
        } else {
            list.push_back(hook);
        }
    }

    auto unregister = [this, event_name, hook, id]() {
        bool expected = false;
        if (!hook->removed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return;
        }
        remove_hook(event_name, id);
    };

    if (owner) {
        if (auto fiber = owner->fiber()) {
            const std::string effect_label = label_ + ".on(\"" + event_name + "\")";
            return fiber->effect(std::move(unregister), effect_label);
        }
    }

    return Disposer(std::move(unregister));
}

std::vector<std::shared_ptr<EventEmitter::Hook>> EventEmitter::resolve_hooks(
    std::string_view name,
    std::type_index args_type,
    const FilterFn& filter
) const {
    std::vector<std::shared_ptr<Hook>> snapshot;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        auto it = hooks_.find(name);
        if (it == hooks_.end()) {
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

void EventEmitter::remove_hook(std::string_view name, uint64_t hook_id) const noexcept {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = hooks_.find(name);
    if (it == hooks_.end()) return;

    auto& list = it->second;
    for (auto hit = list.begin(); hit != list.end(); ++hit) {
        if ((*hit)->id == hook_id) {
            (*hit)->removed.store(true, std::memory_order_release);
            list.erase(hit);
            break;
        }
    }
    if (list.empty()) {
        hooks_.erase(it);
    }
}

size_t EventEmitter::listener_count(std::string_view name) const noexcept {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = hooks_.find(name);
    if (it == hooks_.end()) return 0;
    size_t count = 0;
    for (const auto& hook : it->second) {
        if (!hook->removed.load(std::memory_order_acquire)) {
            ++count;
        }
    }
    return count;
}

void EventEmitter::clear() noexcept {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& [key, list] : hooks_) {
        for (auto& hook : list) {
            hook->removed.store(true, std::memory_order_release);
        }
    }
    hooks_.clear();
}

} // namespace cordis
