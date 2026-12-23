#include <cordis/component.hpp>
#include <cordis/context.hpp>
#include <cordis/fiber.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

#if defined(__unix__) || defined(__APPLE__) || defined(__ANDROID__)
#include <sys/mman.h>
#define CORDIS_HAS_POSIX_MMAP 1
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define CORDIS_HAS_WIN32_VIRTUAL_ALLOC 1
#endif

namespace cordis {

// -----------------------------------------------------------------------------
// MmapHandle platform implementation
// -----------------------------------------------------------------------------

MmapHandle MmapHandle::allocate_anonymous(size_t bytes, std::string_view label) {
    if (bytes == 0) {
        return {};
    }

#if defined(CORDIS_HAS_POSIX_MMAP)
    void* ptr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED) {
        return {};
    }
    return MmapHandle(
        ptr,
        bytes,
        [](void* p, size_t len) {
            if (p && len > 0) {
                ::munmap(p, len);
            }
        },
        std::string(label)
    );
#elif defined(CORDIS_HAS_WIN32_VIRTUAL_ALLOC)
    void* ptr = ::VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!ptr) {
        return {};
    }
    return MmapHandle(
        ptr,
        bytes,
        [](void* p, size_t) {
            if (p) {
                ::VirtualFree(p, 0, MEM_RELEASE);
            }
        },
        std::string(label)
    );
#else
    void* ptr = std::calloc(1, bytes);
    if (!ptr) {
        return {};
    }
    return MmapHandle(
        ptr,
        bytes,
        [](void* p, size_t) {
            std::free(p);
        },
        std::string(label)
    );
#endif
}

// -----------------------------------------------------------------------------
// Fiber lifecycle implementation
// -----------------------------------------------------------------------------

Fiber::Fiber(uint64_t id, std::string name, std::shared_ptr<ComponentRuntime> runtime, ExecuteFn exec)
    : id_(id),
      name_(std::move(name)),
      runtime_(std::move(runtime)),
      exec_(std::move(exec)) {}

Fiber::~Fiber() {
    if (!is_disposed()) {
        try {
            dispose();
        } catch (...) {
        }
    }
}

std::string Fiber::name() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return name_;
}

std::shared_ptr<ComponentRuntime> Fiber::runtime() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return runtime_;
}

std::shared_ptr<Fiber> Fiber::create_root(const std::shared_ptr<Context>& root_ctx) {
    auto fiber = std::shared_ptr<Fiber>(new Fiber(0, "root", nullptr, nullptr));
    fiber->init_root(root_ctx);
    return fiber;
}

void Fiber::init_root(const std::shared_ptr<Context>& root_ctx) {
    is_root_ = true;
    root_ctx_weak_ = root_ctx;
    parent_ctx_ = root_ctx;
    state_.store(FiberState::ACTIVE, std::memory_order_release);
}

std::shared_ptr<Fiber> Fiber::create_child(
    const std::shared_ptr<Context>& parent_ctx,
    std::shared_ptr<ComponentRuntime> runtime,
    InjectList inject,
    ExecuteFn exec,
    std::string name
) {
    auto parent_fiber = parent_ctx->fiber();
    if (!parent_fiber) {
        throw FiberError(FiberErrorCode::NotLive, "cannot instantiate plugin on context without live fiber");
    }
    parent_fiber->assert_live();

    const uint64_t id = parent_ctx->components().allocate_fiber_id();
    if (name.empty() && runtime && !runtime->name.empty()) {
        name = runtime->name;
    }
    if (name.empty()) {
        name = "plugin#" + std::to_string(id);
    }

    auto fiber = std::shared_ptr<Fiber>(new Fiber(id, std::move(name), std::move(runtime), std::move(exec)));
    fiber->init_child(parent_ctx, std::move(inject));
    return fiber;
}

void Fiber::init_child(const std::shared_ptr<Context>& parent_ctx, InjectList inject) {
    auto self = shared_from_this();
    parent_ctx_ = parent_ctx;
    parent_fiber_ = parent_ctx->fiber();
    ctx_ = parent_ctx->clone_for_fiber(self);

    if (auto pf = parent_fiber_.lock()) {
        pf->add_child_fiber(self);
    }

    std::shared_ptr<ComponentRuntime> rt = runtime();
    if (rt) {
        ctx_->components().track_fiber(rt, self);
    }

    set_inject_internal(std::move(inject));

    if (auto pf = parent_fiber_.lock()) {
        const std::string label = "ctx.plugin(" + name() + ")";
        pf->effect(
            [weak_self = std::weak_ptr<Fiber>(self)]() {
                if (auto f = weak_self.lock()) {
                    f->dispose();
                }
            },
            label
        );
    }

    evaluate();
}

void Fiber::assert_live() const {
    if (!is_live()) {
        throw FiberError(
            FiberErrorCode::NotLive,
            "fiber <" + name() + "> is not live (state: " + std::string(to_string(state())) + ")"
        );
    }
}

Disposer Fiber::effect(std::function<void()> disposer, std::string_view label) {
    assert_live();
    if (!disposer) {
        return {};
    }

    const uint64_t eid = next_effect_id_.fetch_add(1, std::memory_order_relaxed);
    std::string effect_label(label.empty() ? "effect" : label);

    auto self_weak = std::weak_ptr<Fiber>(shared_from_this());
    auto raw_cb = std::make_shared<std::function<void()>>(std::move(disposer));

    Disposer handle([self_weak, eid, raw_cb]() {
        if (auto self = self_weak.lock()) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            for (auto it = self->effects_.begin(); it != self->effects_.end(); ++it) {
                if (it->id == eid) {
                    self->effects_.erase(it);
                    break;
                }
            }
        }
        std::function<void()> fn;
        if (raw_cb && *raw_cb) {
            fn = std::exchange(*raw_cb, nullptr);
        }
        if (fn) {
            fn();
        }
    });

    {
        std::lock_guard<std::mutex> lock(mutex_);
        effects_.push_back(EffectEntry{
            eid,
            std::move(effect_label),
            0,
            nullptr,
            nullptr,
            handle
        });
    }

    return handle;
}

Disposer Fiber::effect(ResourceGuard guard) {
    assert_live();
    if (!guard.active()) {
        return {};
    }

    const uint64_t eid = next_effect_id_.fetch_add(1, std::memory_order_relaxed);
    const size_t bytes = guard.bytes();
    std::string effect_label(guard.label().empty() ? "resource.guard" : guard.label());

    auto shared_guard = std::make_shared<ResourceGuard>(std::move(guard));
    // Single atomic flag per effect ensures tracked_bytes_ is decremented
    // exactly once across manual disposal and drain_effects().
    auto bytes_released = std::make_shared<std::atomic<bool>>(false);
    tracked_bytes_.fetch_add(bytes, std::memory_order_acq_rel);

    auto self_weak = std::weak_ptr<Fiber>(shared_from_this());

    Disposer handle([self_weak, eid, shared_guard, bytes_released, bytes]() {
        if (auto self = self_weak.lock()) {
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                for (auto it = self->effects_.begin(); it != self->effects_.end(); ++it) {
                    if (it->id == eid) {
                        self->effects_.erase(it);
                        break;
                    }
                }
            }
            bool expected = false;
            if (bytes > 0 && bytes_released->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                self->tracked_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
            }
        }
        shared_guard->release();
    });

    {
        std::lock_guard<std::mutex> lock(mutex_);
        effects_.push_back(EffectEntry{
            eid,
            std::move(effect_label),
            bytes,
            bytes_released,
            nullptr,
            handle
        });
    }

    return handle;
}

Disposer Fiber::effect(MmapHandle&& handle, std::string_view label) {
    assert_live();
    if (!handle.valid()) {
        return {};
    }
    std::string resolved = label.empty() ? std::string(handle.label()) : std::string(label);
    if (resolved.empty()) {
        resolved = "mmap.region";
    }
    ResourceGuard guard = std::move(handle).into_guard();
    const size_t bytes = guard.bytes();
    auto shared_guard = std::make_shared<ResourceGuard>(std::move(guard));
    return effect(ResourceGuard([shared_guard]() { shared_guard->release(); }, std::move(resolved), bytes));
}

void Fiber::set_inject(InjectList deps) {
    if (is_disposed()) {
        throw FiberError(FiberErrorCode::Disposed, "cannot call set_inject on disposed fiber");
    }
    set_inject_internal(std::move(deps));
    evaluate();
}

void Fiber::set_inject_internal(InjectList deps) {
    auto my_ctx = ctx();
    if (!my_ctx) return;
    auto self = shared_from_this();
    auto& services = my_ctx->services();

    InjectList old_deps;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_deps = inject_;
        inject_ = deps;
    }

    for (const auto& name : old_deps) {
        if (std::find(deps.begin(), deps.end(), name) == deps.end()) {
            services.untrack_dependent(name, this);
        }
    }
    for (const auto& name : deps) {
        if (std::find(old_deps.begin(), old_deps.end(), name) == old_deps.end()) {
            services.track_dependent(name, self);
        }
    }
}

void Fiber::restart() {
    if (is_disposed()) {
        throw FiberError(FiberErrorCode::Disposed, "cannot restart disposed fiber");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_.clear();
    }
    epoch_.fetch_add(1, std::memory_order_acq_rel);

    const auto current = state();
    if (current == FiberState::ACTIVE || current == FiberState::FAILED || current == FiberState::LOADING) {
        unload(false);
    }
    evaluate();
}

void Fiber::dispose() {
    bool expected = false;
    if (!disposed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    epoch_.fetch_add(1, std::memory_order_acq_rel);

    auto my_ctx = ctx();
    if (my_ctx) {
        InjectList deps;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            deps = inject_;
        }
        auto& services = my_ctx->services();
        for (const auto& name : deps) {
            services.untrack_dependent(name, this);
        }
    }

    unload(true);

    if (auto pf = parent_fiber_.lock()) {
        pf->remove_child_fiber(this);
    }

    std::shared_ptr<ComponentRuntime> rt = runtime();
    if (rt && my_ctx) {
        my_ctx->components().untrack_fiber(rt, this);
    }
}

void Fiber::replace_runtime(std::shared_ptr<ComponentRuntime> runtime, InjectList inject, ExecuteFn exec) {
    if (is_disposed()) return;

    auto self = shared_from_this();
    std::shared_ptr<ComponentRuntime> old_runtime;
    std::shared_ptr<ComponentRuntime> new_runtime;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_runtime = runtime_;
        runtime_ = std::move(runtime);
        new_runtime = runtime_;
        exec_ = std::move(exec);
        if (runtime_ && !runtime_->name.empty()) {
            name_ = runtime_->name;
        }
        last_error_.clear();
    }

    if (old_runtime != new_runtime) {
        if (auto my_ctx = ctx()) {
            if (old_runtime) {
                my_ctx->components().untrack_fiber(old_runtime, this);
            }
            if (new_runtime) {
                my_ctx->components().track_fiber(new_runtime, self);
            }
        }
    }

    set_inject_internal(std::move(inject));
    epoch_.fetch_add(1, std::memory_order_acq_rel);
    unload(false);
    evaluate();
}

void Fiber::on_service_change(std::string_view name, RealmId realm) {
    if (is_disposed()) return;

    bool relevant = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& dep : inject_) {
            if (dep == name) {
                relevant = true;
                break;
            }
        }
    }
    if (!relevant) return;

    if (auto my_ctx = ctx()) {
        const RealmId my_realm = my_ctx->realm_for(name);
        const RealmId effective_realm = my_realm != kInvalidRealm
            ? my_realm
            : my_ctx->services().find_root_realm(name);
        if (effective_realm != kInvalidRealm && effective_realm != realm) {
            return;
        }
    }

    evaluate();
}

void Fiber::evaluate() {
    for (;;) {
        bool expected = false;
        if (!transition_busy_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            reevaluate_pending_.store(true, std::memory_order_seq_cst);
            return;
        }

        do {
            reevaluate_pending_.store(false, std::memory_order_seq_cst);

            if (is_disposed()) {
                if (state() != FiberState::DISPOSED) {
                    unload(true);
                }
                break;
            }

            const auto current = state();
            if (current == FiberState::ACTIVE) {
                if (!committed_still_valid()) {
                    unload(false);
                    if (!is_disposed() && check_all_dependencies()) {
                        load();
                    }
                }
            } else if (current == FiberState::PENDING) {
                if (check_all_dependencies()) {
                    load();
                }
            }
        } while (reevaluate_pending_.load(std::memory_order_seq_cst));

        transition_busy_.store(false, std::memory_order_seq_cst);

        // Close re-entrancy race window: if another thread requested re-evaluation
        // between exiting the inner loop and releasing transition_busy_, re-acquire.
        if (!reevaluate_pending_.load(std::memory_order_seq_cst)) {
            return;
        }
    }
}

void Fiber::load() {
    auto my_ctx = ctx();
    if (is_disposed() || !my_ctx) return;

    InjectList deps;
    ExecuteFn exec_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!exec_) return;
        deps = inject_;
        exec_copy = exec_;
    }

    auto self = shared_from_this();
    auto& services = my_ctx->services();

    StringMap<std::shared_ptr<ServiceImpl>> next_committed;
    for (const auto& dep : deps) {
        auto impl = services.resolve_impl(*my_ctx, dep, true);
        if (!impl || !impl->active.load(std::memory_order_acquire)) {
            return;
        }
        if (impl->check) {
            try {
                if (!impl->check(*my_ctx)) {
                    return;
                }
            } catch (...) {
                return;
            }
        }
        next_committed.emplace(dep, impl);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        committed_ = next_committed;
    }

    for (const auto& [dep, impl] : next_committed) {
        services.add_impl_dependent(impl, self);
    }

    const uint64_t my_epoch = epoch_.load(std::memory_order_acquire);
    transition_state(FiberState::LOADING);

    bool failed = false;
    std::string error_msg;
    try {
        exec_copy(my_ctx);
    } catch (const std::exception& ex) {
        failed = true;
        error_msg = ex.what();
    } catch (...) {
        failed = true;
        error_msg = "unknown exception during plugin initialization";
    }

    if (failed) {
        drain_effects();
        release_committed();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_error_ = error_msg;
        }
        transition_state(FiberState::FAILED);
        report_error(error_msg);
        return;
    }

    if (is_disposed() || epoch_.load(std::memory_order_acquire) != my_epoch) {
        drain_effects();
        release_committed();
        transition_state(is_disposed() ? FiberState::DISPOSED : FiberState::PENDING);
        return;
    }

    transition_state(FiberState::ACTIVE);
    notify_provisions(true);
}

void Fiber::unload(bool permanent) {
    const auto prev = state();
    if (prev == FiberState::DISPOSED) {
        return;
    }
    if (prev == FiberState::PENDING && !permanent) {
        return;
    }
    if (prev == FiberState::PENDING && permanent) {
        release_committed();
        transition_state(FiberState::DISPOSED);
        return;
    }
    if (prev == FiberState::FAILED && permanent) {
        drain_effects();
        release_committed();
        transition_state(FiberState::DISPOSED);
        return;
    }

    transition_state(FiberState::DISPOSING);

    notify_provisions(false);

    std::vector<std::shared_ptr<Fiber>> child_snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        child_snapshot.reserve(children_.size());
        for (auto it = children_.rbegin(); it != children_.rend(); ++it) {
            if (auto child = it->lock()) {
                child_snapshot.push_back(std::move(child));
            }
        }
        children_.clear();
    }
    for (const auto& child : child_snapshot) {
        child->dispose();
    }

    drain_effects();
    release_committed();

    transition_state(permanent ? FiberState::DISPOSED : FiberState::PENDING);
}

void Fiber::drain_effects() {
    std::vector<EffectEntry> stack;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (effects_.empty()) return;
        stack = std::move(effects_);
        effects_.clear();
    }

    // Execute strictly in reverse registration order (LIFO) outside mutex_.
    // Each effect's Disposer handles tracked_bytes_ accounting via its atomic
    // bytes_released flag, eliminating double-subtraction risks.
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        if (it->bytes > 0 && it->bytes_released) {
            bool expected = false;
            if (it->bytes_released->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                tracked_bytes_.fetch_sub(it->bytes, std::memory_order_acq_rel);
            }
        }
        try {
            if (it->handle) {
                it->handle();
            } else if (it->disposer) {
                it->disposer();
            }
        } catch (const std::exception& ex) {
            report_error(std::string("effect \"") + it->label + "\" threw during disposal: " + ex.what());
        } catch (...) {
            report_error(std::string("effect \"") + it->label + "\" threw unknown exception during disposal");
        }
    }
}

void Fiber::release_committed() {
    StringMap<std::shared_ptr<ServiceImpl>> prev;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        prev = std::move(committed_);
        committed_.clear();
    }
    auto my_ctx = ctx();
    if (!my_ctx) return;
    auto& services = my_ctx->services();
    for (const auto& [name, impl] : prev) {
        services.remove_impl_dependent(impl, this);
    }
}

void Fiber::notify_provisions(bool available) {
    auto my_ctx = ctx();
    if (!my_ctx) return;
    std::vector<std::shared_ptr<ServiceImpl>> snap;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap = provisions_;
    }
    auto& services = my_ctx->services();
    for (const auto& impl : snap) {
        if (!available || impl->active.load(std::memory_order_acquire)) {
            services.notify(impl->name, impl->isolate, available);
        }
    }
}

void Fiber::transition_state(FiberState next_state) {
    const FiberState old_state = state_.exchange(next_state, std::memory_order_acq_rel);
    if (old_state == next_state) return;

    // Avoid throwing std::bad_weak_ptr when transitioning inside ~Fiber().
    auto self = weak_from_this().lock();
    if (!self) return;

    if (auto my_ctx = ctx()) {
        my_ctx->components().emit_status(self, old_state);
    }
}

void Fiber::report_error(std::string_view message) {
    auto self = weak_from_this().lock();
    if (!self) return;

    if (auto my_ctx = ctx()) {
        my_ctx->components().emit_error(self, message);
    }
}

bool Fiber::check_all_dependencies(std::vector<std::string>* missing_out) const {
    auto my_ctx = ctx();
    if (!my_ctx) return false;
    InjectList deps;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        deps = inject_;
    }

    bool all_ok = true;
    auto& services = my_ctx->services();
    for (const auto& dep : deps) {
        auto impl = services.resolve_impl(*my_ctx, dep, true);
        bool ok = impl && impl->active.load(std::memory_order_acquire);
        if (ok && impl->check) {
            try {
                ok = impl->check(*my_ctx);
            } catch (...) {
                ok = false;
            }
        }
        if (!ok) {
            all_ok = false;
            if (missing_out) {
                missing_out->push_back(dep);
            } else {
                return false;
            }
        }
    }
    return all_ok;
}

bool Fiber::committed_still_valid() const {
    auto my_ctx = ctx();
    if (!my_ctx) return false;

    StringMap<std::shared_ptr<ServiceImpl>> snap;
    InjectList deps;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap = committed_;
        deps = inject_;
    }

    auto& services = my_ctx->services();
    for (const auto& dep : deps) {
        auto cit = snap.find(dep);
        if (cit == snap.end()) {
            return false;
        }
        auto current = services.resolve_impl(*my_ctx, dep, true);
        if (!current || current != cit->second || !current->active.load(std::memory_order_acquire)) {
            return false;
        }
        if (current->check) {
            try {
                if (!current->check(*my_ctx)) {
                    return false;
                }
            } catch (...) {
                return false;
            }
        }
    }
    return true;
}

void Fiber::register_provision(const std::shared_ptr<ServiceImpl>& impl) {
    if (!impl) return;
    std::lock_guard<std::mutex> lock(mutex_);
    provisions_.push_back(impl);
}

void Fiber::unregister_provision(const ServiceImpl* impl) noexcept {
    if (!impl) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = provisions_.begin(); it != provisions_.end(); ++it) {
        if (it->get() == impl) {
            provisions_.erase(it);
            break;
        }
    }
}

void Fiber::replace_provision(const ServiceImpl* old_impl, const std::shared_ptr<ServiceImpl>& new_impl) {
    if (!new_impl) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : provisions_) {
        if (slot.get() == old_impl) {
            slot = new_impl;
            return;
        }
    }
    provisions_.push_back(new_impl);
}

bool Fiber::has_committed_service(std::string_view name, RealmId realm) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = committed_.find(name);
    return it != committed_.end() && it->second && it->second->isolate == realm;
}

bool Fiber::has_provision(std::string_view name, RealmId realm) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& impl : provisions_) {
        if (impl && impl->name == name && impl->isolate == realm) {
            return true;
        }
    }
    return false;
}

void Fiber::add_child_fiber(const std::shared_ptr<Fiber>& child) {
    if (!child) return;
    std::lock_guard<std::mutex> lock(mutex_);
    children_.push_back(child);
}

void Fiber::remove_child_fiber(const Fiber* child) noexcept {
    if (!child) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = children_.begin(); it != children_.end();) {
        auto sp = it->lock();
        if (!sp || sp.get() == child) {
            it = children_.erase(it);
        } else {
            ++it;
        }
    }
}

FiberSnapshot Fiber::snapshot() const {
    FiberSnapshot snap;
    snap.state = state();
    snap.tracked_bytes = tracked_bytes();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap.error = last_error_;
        snap.effect_count = effects_.size();
    }
    if (snap.state == FiberState::PENDING) {
        (void)check_all_dependencies(&snap.missing);
    }
    return snap;
}

std::vector<std::string> Fiber::effect_labels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(effects_.size());
    for (const auto& entry : effects_) {
        out.push_back(entry.label);
    }
    return out;
}

std::vector<std::string> Fiber::missing_dependencies() const {
    std::vector<std::string> missing;
    (void)check_all_dependencies(&missing);
    return missing;
}

size_t Fiber::tracked_bytes() const noexcept {
    return tracked_bytes_.load(std::memory_order_acquire);
}

} // namespace cordis
