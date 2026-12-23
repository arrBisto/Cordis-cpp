#pragma once

#include <cordis/component.hpp>
#include <cordis/events.hpp>
#include <cordis/fiber.hpp>
#include <cordis/service.hpp>
#include <cordis/utils.hpp>

#include <any>
#include <memory>
#include <string>
#include <string_view>
#include <typeindex>
#include <utility>

namespace cordis {

/**
 * Hierarchical spatiotemporal execution scope.
 *
 * Every plugin, service provision, event listener, and resource guard executes
 * inside a Context backed by an owning Fiber. Child contexts created via
 * extend(), isolate(), or exclude() inherit immutable snapshots of isolation
 * realms and exclusions without mutating their parent.
 */
class Context : public std::enable_shared_from_this<Context> {
public:
    /**
     * Construct a new root Context with fresh ServiceRegistry, EventEmitter,
     * ComponentRegistry, and active root Fiber.
     */
    [[nodiscard]] static std::shared_ptr<Context> create();

    ~Context() = default;

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // -------------------------------------------------------------------------
    // Hierarchy & Isolation
    // -------------------------------------------------------------------------

    /**
     * Create a child context inheriting this context's isolation realms,
     * exclusions, intercept metadata, and active Fiber scope.
     */
    [[nodiscard]] std::shared_ptr<Context> extend() const;

    /**
     * Create a child context with an isolated service realm for `key`.
     * Reads, writes, and provisions of `key` beneath the returned context
     * resolve against `label` (a fresh unique RealmId when omitted).
     * Passing the same `label` to separate isolate() calls joins their realms.
     */
    [[nodiscard]] std::shared_ptr<Context> isolate(std::string_view key, RealmId label = kInvalidRealm) const;

    /**
     * Create a child context that hides/excludes service `key` from get<T>(),
     * has<T>(), and plugin `inject` resolution without mutating the parent.
     */
    [[nodiscard]] std::shared_ptr<Context> exclude(std::string_view key) const;

    /**
     * Create a child context carrying interception metadata for service `key`.
     */
    template <typename T>
    [[nodiscard]] std::shared_ptr<Context> intercept(std::string_view key, T config) const {
        return intercept_erased(key, std::any(std::move(config)));
    }

    template <typename T>
    [[nodiscard]] const T* get_intercept(std::string_view key) const noexcept {
        auto it = intercept_map_.find(key);
        if (it == intercept_map_.end()) return nullptr;
        return std::any_cast<T>(&it->second);
    }

    [[nodiscard]] bool is_excluded(std::string_view key) const noexcept {
        return exclude_set_.find(key) != exclude_set_.end();
    }

    [[nodiscard]] RealmId realm_for(std::string_view key) const noexcept {
        auto it = isolate_map_.find(key);
        return it == isolate_map_.end() ? kInvalidRealm : it->second;
    }

    [[nodiscard]] std::shared_ptr<Context> root() const noexcept {
        return root_.lock() ? root_.lock() : std::const_pointer_cast<Context>(shared_from_this());
    }

    [[nodiscard]] std::shared_ptr<Fiber> fiber() const noexcept { return fiber_.lock(); }
    [[nodiscard]] ServiceRegistry& services() const noexcept { return *services_; }
    [[nodiscard]] EventEmitter& events() const noexcept { return *events_; }
    [[nodiscard]] ComponentRegistry& components() const noexcept { return *components_; }

    // -------------------------------------------------------------------------
    // Service Registry API
    // -------------------------------------------------------------------------

    template <CordisService T>
    Disposer provide(std::string_view name, std::shared_ptr<T> instance, ServiceCheck check = {}) {
        return services_->provide<T>(shared_from_this(), name, std::move(instance), std::move(check));
    }

    template <CordisService T>
    [[nodiscard]] std::shared_ptr<T> get(std::string_view name) const noexcept {
        return services_->get<T>(*this, name);
    }

    template <CordisService T>
    [[nodiscard]] bool has(std::string_view name) const noexcept {
        return services_->has<T>(*this, name);
    }

    [[nodiscard]] bool has(std::string_view name) const noexcept {
        return services_->has(*this, name);
    }

    template <CordisService T>
    bool set(std::string_view name, std::shared_ptr<T> instance) {
        return services_->set<T>(shared_from_this(), name, std::move(instance));
    }

    // -------------------------------------------------------------------------
    // Plugin & Dependency Injection API
    // -------------------------------------------------------------------------

    /**
     * Register a function plugin: `void(Context&)` or `void(const shared_ptr<Context>&)`.
     */
    template <CordisContextCallback Fn>
    std::shared_ptr<Fiber> plugin(Fn&& fn, InjectList deps = {}, std::string_view name = {}) {
        using Decayed = std::decay_t<Fn>;
        auto callable = std::make_shared<Decayed>(std::forward<Fn>(fn));
        auto runtime = components_->get_or_create(std::type_index(typeid(Decayed)), name);
        return Fiber::create_child(
            shared_from_this(),
            std::move(runtime),
            std::move(deps),
            [callable = std::move(callable)](const std::shared_ptr<Context>& c) {
                if constexpr (std::invocable<Decayed&, Context&>) {
                    (*callable)(*c);
                } else {
                    (*callable)(c);
                }
            },
            std::string(name)
        );
    }

    /**
     * Register a configurable function plugin: `void(Context&, const Config&)`
     * or `void(const shared_ptr<Context>&, const Config&)`.
     */
    template <typename Config, CordisConfigurableCallback<Config> Fn>
    std::shared_ptr<Fiber> plugin(Fn&& fn, Config config, InjectList deps = {}, std::string_view name = {}) {
        using Decayed = std::decay_t<Fn>;
        auto callable = std::make_shared<Decayed>(std::forward<Fn>(fn));
        auto cfg = std::make_shared<Config>(std::move(config));
        auto runtime = components_->get_or_create(std::type_index(typeid(Decayed)), name);
        return Fiber::create_child(
            shared_from_this(),
            std::move(runtime),
            std::move(deps),
            [callable = std::move(callable), cfg = std::move(cfg)](const std::shared_ptr<Context>& c) {
                if constexpr (std::invocable<Decayed&, Context&, const Config&>) {
                    (*callable)(*c, *cfg);
                } else {
                    (*callable)(c, *cfg);
                }
            },
            std::string(name)
        );
    }

    /**
     * Register a struct/class plugin with `apply(Context&)` (or constructible
     * from `(Context&)`). Automatically extracts optional static `inject` and `name`.
     */
    template <typename P>
        requires (!CordisContextCallback<P>) &&
                 (CordisApplyPlugin<std::decay_t<P>> || CordisConstructiblePlugin<std::decay_t<P>>)
    std::shared_ptr<Fiber> plugin(InjectList explicit_deps = {}, std::string_view explicit_name = {}) {
        using PluginT = std::decay_t<P>;
        InjectList deps = explicit_deps.empty() ? detail::extract_static_inject<PluginT>() : std::move(explicit_deps);
        std::string resolved_name = explicit_name.empty() ? detail::extract_static_name<PluginT>() : std::string(explicit_name);
        auto runtime = components_->get_or_create(std::type_index(typeid(PluginT)), resolved_name);

        return Fiber::create_child(
            shared_from_this(),
            std::move(runtime),
            std::move(deps),
            [](const std::shared_ptr<Context>& c) {
                if constexpr (CordisApplyPlugin<PluginT>) {
                    auto instance = std::make_shared<PluginT>();
                    // Register instance hold BEFORE apply() so LIFO teardown releases
                    // effects created inside apply() while `this` is still alive.
                    c->effect([instance]() mutable { instance.reset(); }, "plugin.instance");
                    instance->apply(*c);
                } else {
                    auto instance = std::make_shared<PluginT>(*c);
                    c->effect([instance]() mutable { instance.reset(); }, "plugin.instance");
                    if constexpr (detail::HasInitMethod<PluginT>::value) {
                        instance->init();
                    }
                }
            },
            std::move(resolved_name)
        );
    }

    /**
     * Register a pre-constructed struct/class plugin instance with `apply(Context&)`.
     */
    template <typename P>
        requires (!CordisContextCallback<P>) && CordisApplyPlugin<std::decay_t<P>>
    std::shared_ptr<Fiber> plugin(std::shared_ptr<P> instance, InjectList explicit_deps = {}, std::string_view explicit_name = {}) {
        using PluginT = std::decay_t<P>;
        InjectList deps = explicit_deps.empty() ? detail::extract_static_inject<PluginT>() : std::move(explicit_deps);
        std::string resolved_name = explicit_name.empty() ? detail::extract_static_name<PluginT>() : std::string(explicit_name);
        auto runtime = components_->get_or_create(std::type_index(typeid(PluginT)), resolved_name);

        return Fiber::create_child(
            shared_from_this(),
            std::move(runtime),
            std::move(deps),
            [instance = std::move(instance)](const std::shared_ptr<Context>& c) {
                instance->apply(*c);
            },
            std::move(resolved_name)
        );
    }

    /**
     * Register a configurable struct/class plugin with `apply(Context&, const Config&)`
     * or constructor `(Context&, const Config&)`.
     */
    template <typename P, typename Config>
        requires (!CordisContextCallback<P>) &&
                 (CordisConfigurableApplyPlugin<std::decay_t<P>, Config> ||
                  CordisConfigurableConstructiblePlugin<std::decay_t<P>, Config>)
    std::shared_ptr<Fiber> plugin(Config config, InjectList explicit_deps = {}, std::string_view explicit_name = {}) {
        using PluginT = std::decay_t<P>;
        InjectList deps = explicit_deps.empty() ? detail::extract_static_inject<PluginT>() : std::move(explicit_deps);
        std::string resolved_name = explicit_name.empty() ? detail::extract_static_name<PluginT>() : std::string(explicit_name);
        auto cfg = std::make_shared<Config>(std::move(config));
        auto runtime = components_->get_or_create(std::type_index(typeid(PluginT)), resolved_name);

        return Fiber::create_child(
            shared_from_this(),
            std::move(runtime),
            std::move(deps),
            [cfg = std::move(cfg)](const std::shared_ptr<Context>& c) {
                if constexpr (CordisConfigurableApplyPlugin<PluginT, Config>) {
                    auto instance = std::make_shared<PluginT>();
                    // Register instance hold BEFORE apply() so LIFO teardown releases
                    // effects created inside apply() while `this` is still alive.
                    c->effect([instance]() mutable { instance.reset(); }, "plugin.instance");
                    instance->apply(*c, *cfg);
                } else {
                    auto instance = std::make_shared<PluginT>(*c, *cfg);
                    c->effect([instance]() mutable { instance.reset(); }, "plugin.instance");
                    if constexpr (detail::HasInitMethod<PluginT>::value) {
                        instance->init();
                    }
                }
            },
            std::move(resolved_name)
        );
    }

    /**
     * Shorthand for declaring a callback plugin requiring all services in `deps`.
     */
    template <CordisContextCallback Fn>
    std::shared_ptr<Fiber> inject(InjectList deps, Fn&& callback, std::string_view name = {}) {
        return plugin(std::forward<Fn>(callback), std::move(deps), name);
    }

    // -------------------------------------------------------------------------
    // LIFO Effect & Resource Arena API
    // -------------------------------------------------------------------------

    Disposer effect(std::function<void()> disposer, std::string_view label = {});
    Disposer effect(ResourceGuard guard);
    Disposer effect(MmapHandle&& handle, std::string_view label = {});

    // -------------------------------------------------------------------------
    // Event Bus API
    // -------------------------------------------------------------------------

    template <typename Fn>
    Disposer on(std::string_view name, Fn&& listener, EventOptions options = {}) {
        return events_->on_for(shared_from_this(), name, std::forward<Fn>(listener), options);
    }

    template <typename Fn>
    Disposer once(std::string_view name, Fn&& listener, EventOptions options = {}) {
        return events_->once_for(shared_from_this(), name, std::forward<Fn>(listener), options);
    }

    template <typename... Args>
    void emit(std::string_view name, Args&&... args) const {
        events_->emit(name, std::forward<Args>(args)...);
    }

    template <typename R, typename... Args>
    [[nodiscard]] std::optional<R> bail(std::string_view name, Args&&... args) const {
        return events_->bail<R>(name, std::forward<Args>(args)...);
    }

    template <typename R, typename... Args>
    [[nodiscard]] std::optional<R> serial(std::string_view name, Args&&... args) const {
        return events_->serial<R>(name, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void serial_void(std::string_view name, Args&&... args) const {
        events_->serial_void(name, std::forward<Args>(args)...);
    }

    template <typename R, typename... Args, typename TailFn>
    [[nodiscard]] R waterfall(std::string_view name, TailFn&& tail, Args&&... args) const {
        return events_->waterfall<R>(name, std::forward<TailFn>(tail), std::forward<Args>(args)...);
    }

    template <typename... Args>
    void parallel(std::string_view name, Args&&... args) const {
        events_->parallel(name, std::forward<Args>(args)...);
    }

    /**
     * Dispose the underlying Fiber attached to this Context.
     * Because extend(), isolate(), and exclude() inherit the parent's Fiber,
     * calling dispose() on a derived branch disposes that shared Fiber.
     */
    void dispose();

private:
    friend class Fiber;

    Context() = default;

    [[nodiscard]] std::shared_ptr<Context> intercept_erased(std::string_view key, std::any config) const;
    [[nodiscard]] std::shared_ptr<Context> clone_for_fiber(const std::shared_ptr<Fiber>& owner) const;

    std::weak_ptr<Context> root_;
    std::weak_ptr<Fiber> fiber_;
    std::shared_ptr<Fiber> root_fiber_keepalive_;

    std::shared_ptr<ServiceRegistry> services_;
    std::shared_ptr<EventEmitter> events_;
    std::shared_ptr<ComponentRegistry> components_;

    // Immutable after Context construction — lock-free reads on hot paths.
    StringMap<RealmId> isolate_map_;
    StringSet exclude_set_;
    StringMap<std::any> intercept_map_;
};

} // namespace cordis
