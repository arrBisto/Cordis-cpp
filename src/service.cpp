#include <cordis/context.hpp>
#include <cordis/fiber.hpp>
#include <cordis/service.hpp>

#include <algorithm>

namespace cordis {

ServiceRegistry::ServiceRegistry(std::weak_ptr<Context> root_ctx)
    : root_ctx_(std::move(root_ctx)),
      local_events_(std::make_unique<EventEmitter>(root_ctx_, "ctx.services")) {}

void ServiceRegistry::bind_events(const std::shared_ptr<EventEmitter>& events) noexcept {
    root_events_ = events;
}

RealmId ServiceRegistry::ensure_root_realm(std::string_view name) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = root_realms_.find(name);
    if (it != root_realms_.end()) {
        return it->second;
    }
    const RealmId id = next_realm_id();
    root_realms_.emplace(std::string(name), id);
    return id;
}

RealmId ServiceRegistry::find_root_realm(std::string_view name) const noexcept {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    auto it = root_realms_.find(name);
    return it == root_realms_.end() ? kInvalidRealm : it->second;
}

RealmId ServiceRegistry::resolve_realm_locked(const Context& ctx, std::string_view name) const noexcept {
    const RealmId isolated = ctx.realm_for(name);
    if (isolated != kInvalidRealm) {
        return isolated;
    }
    auto it = root_realms_.find(name);
    return it == root_realms_.end() ? kInvalidRealm : it->second;
}

bool ServiceRegistry::has(const Context& ctx, std::string_view name) const noexcept {
    return static_cast<bool>(get_impl_visible(ctx, name, true));
}

std::shared_ptr<ServiceImpl> ServiceRegistry::resolve_impl(
    const Context& ctx,
    std::string_view name,
    bool strict
) const noexcept {
    if (ctx.is_excluded(name)) {
        return nullptr;
    }

    std::shared_ptr<ServiceImpl> impl;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        const RealmId realm = resolve_realm_locked(ctx, name);
        if (realm == kInvalidRealm) {
            return nullptr;
        }
        auto it = store_.find(realm);
        if (it == store_.end()) {
            return nullptr;
        }
        impl = it->second;
    }

    if (!impl || !impl->active.load(std::memory_order_acquire)) {
        return nullptr;
    }

    auto owner = impl->owner.lock();
    if (!owner) {
        return nullptr;
    }

    if (strict && !owner->is_ready()) {
        return nullptr;
    }

    return impl;
}

std::shared_ptr<ServiceImpl> ServiceRegistry::get_impl_visible(
    const Context& ctx,
    std::string_view name,
    bool strict
) const noexcept {
    auto impl = resolve_impl(ctx, name, strict);
    if (!impl) {
        return nullptr;
    }

    auto owner = impl->owner.lock();
    if (!owner) {
        return nullptr;
    }

    if (!owner->is_ready()) {
        if (auto caller = ctx.fiber()) {
            if (caller->has_provision(name, impl->isolate) ||
                caller->has_committed_service(name, impl->isolate)) {
                return impl;
            }
        }
        return nullptr;
    }

    return impl;
}

Disposer ServiceRegistry::provide_erased(
    const std::shared_ptr<Context>& ctx,
    std::string_view name,
    std::type_index type,
    std::shared_ptr<void> value,
    ServiceCheck check
) {
    if (!ctx) {
        throw FiberError(FiberErrorCode::InvalidComponent, "cannot provide service on null context");
    }
    auto fiber = ctx->fiber();
    if (!fiber) {
        throw FiberError(FiberErrorCode::NotLive, "cannot provide service without active fiber");
    }
    fiber->assert_live();

    const std::string svc_name(name);
    std::shared_ptr<ServiceImpl> impl;
    RealmId realm = kInvalidRealm;
    bool notify_now = false;

    // Resolve/validate property kind and realm, then register provision on fiber
    // BEFORE publishing impl in store_ so observers always see consistent state.
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        auto pit = props_.find(svc_name);
        if (pit != props_.end() && pit->second != PropertyKind::Service) {
            throw FiberError(
                FiberErrorCode::PropertyConflict,
                "property \"" + svc_name + "\" is already declared with a different kind"
            );
        }
        props_[svc_name] = PropertyKind::Service;

        realm = ctx->realm_for(svc_name);
        if (realm == kInvalidRealm) {
            auto rit = root_realms_.find(svc_name);
            if (rit == root_realms_.end()) {
                realm = next_realm_id();
                root_realms_.emplace(svc_name, realm);
            } else {
                realm = rit->second;
            }
        }

        auto sit = store_.find(realm);
        if (sit != store_.end() && sit->second && sit->second->active.load(std::memory_order_acquire)) {
            auto existing_owner = sit->second->owner.lock();
            const std::string owner_name = existing_owner ? existing_owner->name() : "unknown";
            throw FiberError(
                FiberErrorCode::ServiceConflict,
                "service \"" + svc_name + "\" is already registered at <" + owner_name + ">"
            );
        }
    }

    impl = std::make_shared<ServiceImpl>(
        svc_name,
        realm,
        type,
        std::move(value),
        ctx,
        fiber,
        std::move(check)
    );

    // Publish provision on owning fiber prior to store_ insertion.
    fiber->register_provision(impl);

    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        auto sit = store_.find(realm);
        if (sit != store_.end() && sit->second && sit->second->active.load(std::memory_order_acquire)) {
            auto existing_owner = sit->second->owner.lock();
            const std::string owner_name = existing_owner ? existing_owner->name() : "unknown";
            lock.unlock();
            fiber->unregister_provision(impl.get());
            throw FiberError(
                FiberErrorCode::ServiceConflict,
                "service \"" + svc_name + "\" is already registered at <" + owner_name + ">"
            );
        }
        store_[realm] = impl;
        notify_now = fiber->is_ready();
    }

    if (notify_now) {
        notify(svc_name, realm, true);
    }

    const std::string label = "ctx.provide(\"" + svc_name + "\")";
    return fiber->effect(
        [this, svc_name, realm, weak_fiber = std::weak_ptr<Fiber>(fiber)]() {
            std::shared_ptr<ServiceImpl> removed;
            {
                std::unique_lock<std::shared_mutex> lock(mutex_);
                auto it = store_.find(realm);
                if (it != store_.end() && it->second) {
                    auto f = weak_fiber.lock();
                    auto owner = it->second->owner.lock();
                    if (!f || owner.get() == f.get()) {
                        removed = it->second;
                        removed->active.store(false, std::memory_order_release);
                        store_.erase(it);
                    }
                }
            }
            if (!removed) return;

            notify(svc_name, realm, false);

            if (auto f = weak_fiber.lock()) {
                f->unregister_provision(removed.get());
            }
        },
        label
    );
}

bool ServiceRegistry::set_erased(
    const std::shared_ptr<Context>& ctx,
    std::string_view name,
    std::type_index type,
    std::shared_ptr<void> value
) {
    if (!ctx) return false;
    auto fiber = ctx->fiber();
    if (!fiber) return false;

    std::shared_ptr<ServiceImpl> old_impl;
    std::shared_ptr<ServiceImpl> new_impl;
    RealmId realm = kInvalidRealm;

    // Copy-on-write replacement keeps ServiceImpl::type and ServiceImpl::value
    // completely immutable for lock-free concurrent readers holding old snapshots.
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        realm = resolve_realm_locked(*ctx, name);
        if (realm == kInvalidRealm) {
            throw FiberError(
                FiberErrorCode::ServiceOwnership,
                "cannot set service \"" + std::string(name) + "\" without provide"
            );
        }
        auto it = store_.find(realm);
        if (it == store_.end() || !it->second) {
            throw FiberError(
                FiberErrorCode::ServiceOwnership,
                "cannot set service \"" + std::string(name) + "\" without provide"
            );
        }
        auto owner = it->second->owner.lock();
        if (owner.get() != fiber.get()) {
            throw FiberError(
                FiberErrorCode::ServiceOwnership,
                "cannot set service \"" + std::string(name) + "\" owned by another fiber"
            );
        }

        old_impl = it->second;
        new_impl = std::make_shared<ServiceImpl>(
            old_impl->name,
            old_impl->isolate,
            type,
            std::move(value),
            old_impl->ctx,
            old_impl->owner,
            old_impl->check
        );
        new_impl->dependents = old_impl->dependents;

        old_impl->active.store(false, std::memory_order_release);
        it->second = new_impl;
    }

    fiber->replace_provision(old_impl.get(), new_impl);
    notify(name, realm, true);
    return true;
}

void ServiceRegistry::track_dependent(std::string_view name, const std::shared_ptr<Fiber>& fiber) {
    if (!fiber) return;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto& list = dependents_[std::string(name)];
    for (const auto& wf : list) {
        if (wf.lock().get() == fiber.get()) {
            return;
        }
    }
    list.push_back(fiber);
}

void ServiceRegistry::untrack_dependent(std::string_view name, const Fiber* fiber) noexcept {
    if (!fiber) return;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = dependents_.find(name);
    if (it == dependents_.end()) return;

    auto& list = it->second;
    for (auto lit = list.begin(); lit != list.end();) {
        auto sp = lit->lock();
        if (!sp || sp.get() == fiber) {
            lit = list.erase(lit);
        } else {
            ++lit;
        }
    }
    if (list.empty()) {
        dependents_.erase(it);
    }
}

void ServiceRegistry::add_impl_dependent(
    const std::shared_ptr<ServiceImpl>& impl,
    const std::shared_ptr<Fiber>& fiber
) {
    if (!impl || !fiber) return;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (const auto& wf : impl->dependents) {
        if (wf.lock().get() == fiber.get()) {
            return;
        }
    }
    impl->dependents.push_back(fiber);
}

void ServiceRegistry::remove_impl_dependent(
    const std::shared_ptr<ServiceImpl>& impl,
    const Fiber* fiber
) noexcept {
    if (!impl || !fiber) return;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto& list = impl->dependents;
    for (auto it = list.begin(); it != list.end();) {
        auto sp = it->lock();
        if (!sp || sp.get() == fiber) {
            it = list.erase(it);
        } else {
            ++it;
        }
    }
}

void ServiceRegistry::notify(std::string_view name, RealmId realm, bool available) {
    std::vector<std::shared_ptr<Fiber>> targets;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        auto it = dependents_.find(name);
        if (it != dependents_.end()) {
            targets.reserve(it->second.size());
            for (const auto& wf : it->second) {
                if (auto f = wf.lock()) {
                    targets.push_back(std::move(f));
                }
            }
        }
    }

    // Invoke dependent fiber re-evaluation strictly outside ServiceRegistry::mutex_.
    for (const auto& fiber : targets) {
        fiber->on_service_change(name, realm);
    }

    if (auto events = root_events_.lock()) {
        try {
            events->emit("internal/service", std::string(name), available);
        } catch (...) {
        }
    }
    if (local_events_) {
        try {
            local_events_->emit("service", std::string(name), available);
        } catch (...) {
        }
    }
}

} // namespace cordis
