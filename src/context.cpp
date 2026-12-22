#include <cordis/context.hpp>

namespace cordis {

std::shared_ptr<Context> Context::create() {
    auto ctx = std::shared_ptr<Context>(new Context());
    ctx->root_ = ctx;
    ctx->services_ = std::make_shared<ServiceRegistry>(ctx);
    ctx->components_ = std::make_shared<ComponentRegistry>();
    ctx->events_ = std::make_shared<EventEmitter>(ctx, "ctx");
    ctx->services_->bind_events(ctx->events_);

    auto root_fiber = Fiber::create_root(ctx);
    ctx->fiber_ = root_fiber;
    ctx->root_fiber_keepalive_ = root_fiber;
    return ctx;
}

std::shared_ptr<Context> Context::extend() const {
    auto child = std::shared_ptr<Context>(new Context());
    child->root_ = root_.lock() ? root_ : std::const_pointer_cast<Context>(shared_from_this());
    child->fiber_ = fiber_;
    child->services_ = services_;
    child->events_ = events_;
    child->components_ = components_;
    child->isolate_map_ = isolate_map_;
    child->exclude_set_ = exclude_set_;
    child->intercept_map_ = intercept_map_;
    return child;
}

std::shared_ptr<Context> Context::isolate(std::string_view key, RealmId label) const {
    auto child = extend();
    const RealmId realm = label == kInvalidRealm ? next_realm_id() : label;
    child->isolate_map_[std::string(key)] = realm;
    return child;
}

std::shared_ptr<Context> Context::exclude(std::string_view key) const {
    auto child = extend();
    child->exclude_set_.emplace(key);
    return child;
}

std::shared_ptr<Context> Context::intercept_erased(std::string_view key, std::any config) const {
    auto child = extend();
    child->intercept_map_[std::string(key)] = std::move(config);
    return child;
}

std::shared_ptr<Context> Context::clone_for_fiber(const std::shared_ptr<Fiber>& owner) const {
    auto child = extend();
    child->fiber_ = owner;
    child->root_fiber_keepalive_.reset();
    return child;
}

Disposer Context::effect(std::function<void()> disposer, std::string_view label) {
    auto f = fiber_.lock();
    if (!f) {
        throw FiberError(FiberErrorCode::NotLive, "cannot register effect on context without active fiber");
    }
    return f->effect(std::move(disposer), label);
}

Disposer Context::effect(ResourceGuard guard) {
    auto f = fiber_.lock();
    if (!f) {
        throw FiberError(FiberErrorCode::NotLive, "cannot register resource guard on context without active fiber");
    }
    return f->effect(std::move(guard));
}

Disposer Context::effect(MmapHandle&& handle, std::string_view label) {
    auto f = fiber_.lock();
    if (!f) {
        throw FiberError(FiberErrorCode::NotLive, "cannot register mmap handle on context without active fiber");
    }
    return f->effect(std::move(handle), label);
}

void Context::dispose() {
    if (auto f = fiber_.lock()) {
        f->dispose();
    }
}

} // namespace cordis
