#pragma once

#include <cordis/events.hpp>
#include <cordis/utils.hpp>

#include <any>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace cordis {

class Context;
class Fiber;

/**
 * Optional availability predicate evaluated in a dependent context before
 * admitting the service implementation (mirrors Cordis v4 Service.check).
 */
using ServiceCheck = std::function<bool(const Context&)>;

/**
 * Active service implementation record stored in ServiceRegistry.
 * Uses weak back-references to owner Context/Fiber and dependent Fibers to
 * guarantee zero cyclic shared_ptr leaks.
 */
struct ServiceImpl {
    const std::string name;
    const RealmId isolate = kInvalidRealm;
    const std::type_index type;
    const std::shared_ptr<void> value;
    std::weak_ptr<Context> ctx;
    std::weak_ptr<Fiber> owner;
    const ServiceCheck check;
    std::atomic<bool> active{true};
    std::vector<std::weak_ptr<Fiber>> dependents;

    ServiceImpl(
        std::string svc_name,
        RealmId realm,
        std::type_index svc_type,
        std::shared_ptr<void> svc_value,
        std::weak_ptr<Context> owner_ctx,
        std::weak_ptr<Fiber> owner_fiber,
        ServiceCheck svc_check
    )
        : name(std::move(svc_name)),
          isolate(realm),
          type(svc_type),
          value(std::move(svc_value)),
          ctx(std::move(owner_ctx)),
          owner(std::move(owner_fiber)),
          check(std::move(svc_check)) {}
};

/**
 * Optional base class for object-oriented services registered on a Context,
 * mirroring Cordis v4 service.ts.
 */
class Service {
public:
    Service(std::shared_ptr<Context> ctx, std::string name)
        : ctx_(std::move(ctx)), name_(std::move(name)) {}

    virtual ~Service() = default;

    [[nodiscard]] std::string_view service_name() const noexcept { return name_; }
    [[nodiscard]] virtual bool check(const Context&) const { return true; }

protected:
    [[nodiscard]] std::shared_ptr<Context> context() const noexcept { return ctx_.lock(); }

private:
    std::weak_ptr<Context> ctx_;
    std::string name_;
};

/**
 * Thread-safe, zero-overhead C++20 service registry replacing JavaScript Proxy
 * resolution (reflect.ts). Uses std::shared_mutex for lock-shared concurrent
 * reads and heterogeneous std::string_view hashing to eliminate hot-path
 * heap allocations.
 */
class ServiceRegistry {
public:
    explicit ServiceRegistry(std::weak_ptr<Context> root_ctx);

    ServiceRegistry(const ServiceRegistry&) = delete;
    ServiceRegistry& operator=(const ServiceRegistry&) = delete;

    /**
     * Register a strongly-typed service instance within `ctx`'s isolation realm.
     * Emits `internal/service` and notifies dependent fibers when the owning
     * fiber is ready (or upon transition to ACTIVE).
     * Returns an idempotent Disposer automatically bound to ctx->effect().
     */
    template <CordisService T>
    Disposer provide(
        const std::shared_ptr<Context>& ctx,
        std::string_view name,
        std::shared_ptr<T> instance,
        ServiceCheck check = {}
    ) {
        if (!check && instance) {
            if constexpr (std::is_base_of_v<Service, T>) {
                std::weak_ptr<T> weak_svc = instance;
                check = [weak_svc](const Context& c) {
                    if (auto svc = weak_svc.lock()) {
                        return svc->check(c);
                    }
                    return false;
                };
            }
        }
        return provide_erased(
            ctx,
            name,
            std::type_index(typeid(T)),
            std::static_pointer_cast<void>(std::move(instance)),
            std::move(check)
        );
    }

    /**
     * Replace the value of a service owned by the calling fiber in place.
     */
    template <CordisService T>
    bool set(
        const std::shared_ptr<Context>& ctx,
        std::string_view name,
        std::shared_ptr<T> instance
    ) {
        return set_erased(
            ctx,
            name,
            std::type_index(typeid(T)),
            std::static_pointer_cast<void>(std::move(instance))
        );
    }

    /**
     * Retrieve a strongly-typed service instance visible from `ctx`.
     * Uses std::shared_lock and zero-allocation std::string_view lookup.
     * Returns nullptr if excluded, missing, inactive, or type-mismatched.
     */
    template <CordisService T>
    [[nodiscard]] std::shared_ptr<T> get(const Context& ctx, std::string_view name) const noexcept {
        auto impl = get_impl_visible(ctx, name, false);
        if (!impl || impl->type != std::type_index(typeid(T))) {
            return nullptr;
        }
        return std::static_pointer_cast<T>(impl->value);
    }

    /**
     * Check whether a strongly-typed service is active and visible from `ctx`.
     */
    template <CordisService T>
    [[nodiscard]] bool has(const Context& ctx, std::string_view name) const noexcept {
        auto impl = get_impl_visible(ctx, name, true);
        return impl && impl->type == std::type_index(typeid(T));
    }

    /**
     * Check whether any service with key `name` is active and visible from `ctx`.
     */
    [[nodiscard]] bool has(const Context& ctx, std::string_view name) const noexcept;

    /**
     * Resolve or allocate the root default RealmId for `name`.
     */
    [[nodiscard]] RealmId ensure_root_realm(std::string_view name);

    /**
     * Lookup the root default RealmId for `name` without allocating.
     */
    [[nodiscard]] RealmId find_root_realm(std::string_view name) const noexcept;

    /**
     * Lookup an active ServiceImpl record for `name` in `ctx`'s realm.
     * Used internally by Fiber coeffect resolution.
     */
    [[nodiscard]] std::shared_ptr<ServiceImpl> resolve_impl(
        const Context& ctx,
        std::string_view name,
        bool strict = true
    ) const noexcept;

    /**
     * Track/untrack a fiber depending on service `name`.
     */
    void track_dependent(std::string_view name, const std::shared_ptr<Fiber>& fiber);
    void untrack_dependent(std::string_view name, const Fiber* fiber) noexcept;

    /**
     * Record/release a fiber's committed dependency hold on an implementation.
     */
    void add_impl_dependent(const std::shared_ptr<ServiceImpl>& impl, const std::shared_ptr<Fiber>& fiber);
    void remove_impl_dependent(const std::shared_ptr<ServiceImpl>& impl, const Fiber* fiber) noexcept;

    /**
     * Notify all dependent fibers watching `name` within `realm` and emit
     * `internal/service` on the root event bus.
     */
    void notify(std::string_view name, RealmId realm, bool available);

    /**
     * Attach the registry's internal event emitter (initialized by root Context).
     */
    void bind_events(const std::shared_ptr<EventEmitter>& events) noexcept;

    [[nodiscard]] EventEmitter& events() noexcept { return *local_events_; }
    [[nodiscard]] const EventEmitter& events() const noexcept { return *local_events_; }

private:
    enum class PropertyKind : uint8_t {
        Service,
        Accessor,
    };

    Disposer provide_erased(
        const std::shared_ptr<Context>& ctx,
        std::string_view name,
        std::type_index type,
        std::shared_ptr<void> value,
        ServiceCheck check
    );

    bool set_erased(
        const std::shared_ptr<Context>& ctx,
        std::string_view name,
        std::type_index type,
        std::shared_ptr<void> value
    );

    [[nodiscard]] std::shared_ptr<ServiceImpl> get_impl_visible(
        const Context& ctx,
        std::string_view name,
        bool strict
    ) const noexcept;

    [[nodiscard]] RealmId resolve_realm_locked(const Context& ctx, std::string_view name) const noexcept;

    std::weak_ptr<Context> root_ctx_;
    std::weak_ptr<EventEmitter> root_events_;
    std::unique_ptr<EventEmitter> local_events_;

    mutable std::shared_mutex mutex_;
    StringMap<RealmId> root_realms_;
    StringMap<PropertyKind> props_;
    std::unordered_map<RealmId, std::shared_ptr<ServiceImpl>> store_;
    StringMap<std::vector<std::weak_ptr<Fiber>>> dependents_;
};

} // namespace cordis
