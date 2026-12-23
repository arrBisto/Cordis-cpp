#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cordis {

class Context;
class Fiber;

/**
 * Transparent std::hash functor enabling allocation-free heterogeneous
 * lookup with std::string_view across unordered associative containers.
 */
struct TransparentHash {
    using is_transparent = void;

    [[nodiscard]] size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }

    [[nodiscard]] size_t operator()(const std::string& s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }

    [[nodiscard]] size_t operator()(const char* s) const noexcept {
        return s ? std::hash<std::string_view>{}(s) : 0;
    }
};

struct TransparentEqual {
    using is_transparent = void;

    [[nodiscard]] bool operator()(std::string_view lhs, std::string_view rhs) const noexcept {
        return lhs == rhs;
    }
};

template <typename Value>
using StringMap = std::unordered_map<std::string, Value, TransparentHash, TransparentEqual>;

using StringSet = std::unordered_set<std::string, TransparentHash, TransparentEqual>;

/**
 * Monotonic unique realm identifier replacing JavaScript Symbol isolation keys.
 */
using RealmId = uint64_t;
inline constexpr RealmId kInvalidRealm = 0;

[[nodiscard]] inline RealmId next_realm_id() noexcept {
    static std::atomic<RealmId> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}

/**
 * Normalized dependency declaration list.
 */
using InjectList = std::vector<std::string>;

[[nodiscard]] inline InjectList make_inject(std::initializer_list<std::string_view> deps) {
    InjectList out;
    out.reserve(deps.size());
    for (std::string_view dep : deps) {
        out.emplace_back(dep);
    }
    return out;
}

/**
 * Error codes emitted by Fiber and ServiceRegistry lifecycle operations.
 */
enum class FiberErrorCode : uint8_t {
    NotLive = 0,
    Disposed,
    Pending,
    ServiceConflict,
    ServiceOwnership,
    InvalidComponent,
    PropertyConflict,
};

[[nodiscard]] constexpr std::string_view to_string(FiberErrorCode code) noexcept {
    switch (code) {
        case FiberErrorCode::NotLive:          return "NOT_LIVE";
        case FiberErrorCode::Disposed:         return "DISPOSED";
        case FiberErrorCode::Pending:          return "PENDING";
        case FiberErrorCode::ServiceConflict:  return "SERVICE_CONFLICT";
        case FiberErrorCode::ServiceOwnership: return "SERVICE_OWNERSHIP";
        case FiberErrorCode::InvalidComponent: return "INVALID_COMPONENT";
        case FiberErrorCode::PropertyConflict: return "PROPERTY_CONFLICT";
    }
    return "UNKNOWN";
}

class FiberError : public std::runtime_error {
public:
    explicit FiberError(FiberErrorCode code, std::string message = {})
        : std::runtime_error(message.empty() ? std::string(to_string(code)) : std::move(message)),
          code_(code) {}

    FiberError(FiberErrorCode code, std::string message, std::vector<std::string> missing)
        : std::runtime_error(std::move(message)),
          code_(code),
          missing_(std::move(missing)) {}

    [[nodiscard]] FiberErrorCode code() const noexcept { return code_; }
    [[nodiscard]] const std::vector<std::string>& missing() const noexcept { return missing_; }

private:
    FiberErrorCode code_;
    std::vector<std::string> missing_;
};

class ValidationError : public std::runtime_error {
public:
    explicit ValidationError(std::string message)
        : std::runtime_error(std::move(message)) {}
};

class AggregateError : public std::runtime_error {
public:
    AggregateError(std::string message, std::vector<std::exception_ptr> errors)
        : std::runtime_error(std::move(message)),
          errors_(std::move(errors)) {}

    [[nodiscard]] const std::vector<std::exception_ptr>& errors() const noexcept { return errors_; }

private:
    std::vector<std::exception_ptr> errors_;
};

/**
 * Idempotent, thread-safe disposal handle. Invoking operator() executes the
 * underlying teardown callback at most once across all copies.
 */
class Disposer {
public:
    Disposer() noexcept = default;

    explicit Disposer(std::function<void()> fn)
        : state_(fn ? std::make_shared<State>(std::move(fn)) : nullptr) {}

    void operator()() const {
        if (!state_) return;
        bool expected = false;
        if (state_->disposed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            auto callback = std::move(state_->callback);
            if (callback) {
                callback();
            }
        }
    }

    [[nodiscard]] bool disposed() const noexcept {
        return !state_ || state_->disposed.load(std::memory_order_acquire);
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return static_cast<bool>(state_);
    }

    void detach() noexcept {
        if (!state_) return;
        bool expected = false;
        if (state_->disposed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            state_->callback = nullptr;
        }
    }

private:
    struct State {
        explicit State(std::function<void()> fn) : callback(std::move(fn)) {}
        std::atomic<bool> disposed{false};
        std::function<void()> callback;
    };

    std::shared_ptr<State> state_;
};

/**
 * Strict RAII wrapper that automatically invokes a Disposer on scope exit.
 */
class ScopedDisposer {
public:
    ScopedDisposer() noexcept = default;
    explicit ScopedDisposer(Disposer disposer) noexcept : disposer_(std::move(disposer)) {}

    ScopedDisposer(const ScopedDisposer&) = delete;
    ScopedDisposer& operator=(const ScopedDisposer&) = delete;

    ScopedDisposer(ScopedDisposer&& other) noexcept : disposer_(std::move(other.disposer_)) {
        other.disposer_ = Disposer{};
    }

    ScopedDisposer& operator=(ScopedDisposer&& other) noexcept {
        if (this != &other) {
            reset();
            disposer_ = std::move(other.disposer_);
            other.disposer_ = Disposer{};
        }
        return *this;
    }

    ~ScopedDisposer() noexcept {
        try {
            reset();
        } catch (...) {
        }
    }

    void reset() {
        if (disposer_) {
            auto d = std::move(disposer_);
            disposer_ = Disposer{};
            d();
        }
    }

    Disposer release() noexcept {
        Disposer out = std::move(disposer_);
        disposer_ = Disposer{};
        return out;
    }

    [[nodiscard]] const Disposer& get() const noexcept { return disposer_; }

private:
    Disposer disposer_;
};

/**
 * Deterministic RAII resource & memory-arena release hook designed for native
 * buffers such as GGUF weight mappings, KV-cache arenas, and tensor pools.
 */
class ResourceGuard {
public:
    ResourceGuard() noexcept = default;

    explicit ResourceGuard(
        std::function<void()> release_fn,
        std::string label = {},
        size_t bytes = 0
    ) noexcept
        : release_(std::move(release_fn)),
          label_(std::move(label)),
          bytes_(bytes) {}

    ResourceGuard(const ResourceGuard&) = delete;
    ResourceGuard& operator=(const ResourceGuard&) = delete;

    ResourceGuard(ResourceGuard&& other) noexcept
        : release_(std::exchange(other.release_, nullptr)),
          label_(std::move(other.label_)),
          bytes_(std::exchange(other.bytes_, 0)),
          released_(std::exchange(other.released_, true)) {}

    ResourceGuard& operator=(ResourceGuard&& other) noexcept {
        if (this != &other) {
            release();
            release_ = std::exchange(other.release_, nullptr);
            label_ = std::move(other.label_);
            bytes_ = std::exchange(other.bytes_, 0);
            released_ = std::exchange(other.released_, true);
        }
        return *this;
    }

    ~ResourceGuard() noexcept {
        release();
    }

    void release() noexcept {
        if (released_) return;
        released_ = true;
        auto fn = std::exchange(release_, nullptr);
        if (fn) {
            try {
                fn();
            } catch (...) {
            }
        }
    }

    void dismiss() noexcept {
        released_ = true;
        release_ = nullptr;
    }

    [[nodiscard]] bool active() const noexcept { return !released_ && static_cast<bool>(release_); }
    [[nodiscard]] std::string_view label() const noexcept { return label_; }
    [[nodiscard]] size_t bytes() const noexcept { return bytes_; }

private:
    std::function<void()> release_;
    std::string label_;
    size_t bytes_ = 0;
    bool released_ = false;
};

/**
 * RAII handle managing a memory-mapped or arena-backed byte region.
 * Supports adopting external mappings (e.g., mmap weights from llama.cpp)
 * with custom unmap deleters as well as OS-backed anonymous mappings.
 */
class MmapHandle {
public:
    using UnmapFn = std::function<void(void*, size_t)>;

    MmapHandle() noexcept = default;

    MmapHandle(void* addr, size_t size, UnmapFn unmapper, std::string label = {}) noexcept
        : addr_(addr),
          size_(size),
          unmapper_(std::move(unmapper)),
          label_(std::move(label)) {}

    MmapHandle(const MmapHandle&) = delete;
    MmapHandle& operator=(const MmapHandle&) = delete;

    MmapHandle(MmapHandle&& other) noexcept
        : addr_(std::exchange(other.addr_, nullptr)),
          size_(std::exchange(other.size_, 0)),
          unmapper_(std::exchange(other.unmapper_, nullptr)),
          label_(std::move(other.label_)) {}

    MmapHandle& operator=(MmapHandle&& other) noexcept {
        if (this != &other) {
            reset();
            addr_ = std::exchange(other.addr_, nullptr);
            size_ = std::exchange(other.size_, 0);
            unmapper_ = std::exchange(other.unmapper_, nullptr);
            label_ = std::move(other.label_);
        }
        return *this;
    }

    ~MmapHandle() noexcept {
        reset();
    }

    /**
     * Allocate an anonymous zero-initialized memory region backed by OS mmap
     * on POSIX/Android or VirtualAlloc/heap fallback on Windows.
     */
    [[nodiscard]] static MmapHandle allocate_anonymous(size_t bytes, std::string_view label = "mmap.anon");

    void reset() noexcept {
        if (addr_ && unmapper_) {
            auto fn = std::exchange(unmapper_, nullptr);
            void* ptr = std::exchange(addr_, nullptr);
            size_t len = std::exchange(size_, 0);
            try {
                fn(ptr, len);
            } catch (...) {
            }
        } else {
            addr_ = nullptr;
            size_ = 0;
            unmapper_ = nullptr;
        }
    }

    [[nodiscard]] void* data() noexcept { return addr_; }
    [[nodiscard]] const void* data() const noexcept { return addr_; }
    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] std::string_view label() const noexcept { return label_; }
    [[nodiscard]] bool valid() const noexcept { return addr_ != nullptr && size_ > 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return valid(); }

    /**
     * Convert ownership into a ResourceGuard suitable for LIFO registration on Context::effect().
     */
    [[nodiscard]] ResourceGuard into_guard() && noexcept {
        void* ptr = std::exchange(addr_, nullptr);
        size_t len = std::exchange(size_, 0);
        auto fn = std::exchange(unmapper_, nullptr);
        std::string lbl = std::move(label_);
        return ResourceGuard(
            [ptr, len, fn = std::move(fn)]() mutable {
                if (ptr && fn) {
                    fn(ptr, len);
                }
            },
            std::move(lbl),
            len
        );
    }

private:
    void* addr_ = nullptr;
    size_t size_ = 0;
    UnmapFn unmapper_;
    std::string label_;
};

/**
 * Compile-time concepts enforcing Cordis v4 type contracts.
 */
template <typename T>
concept CordisService = std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>;

template <typename Fn>
concept CordisContextCallback =
    std::invocable<std::decay_t<Fn>, Context&> ||
    std::invocable<std::decay_t<Fn>, const std::shared_ptr<Context>&>;

template <typename Fn, typename Config>
concept CordisConfigurableCallback =
    std::invocable<std::decay_t<Fn>, Context&, const Config&> ||
    std::invocable<std::decay_t<Fn>, const std::shared_ptr<Context>&, const Config&>;

template <typename P>
concept CordisApplyPlugin = requires(P plugin, Context& ctx) {
    { plugin.apply(ctx) };
};

template <typename P, typename Config>
concept CordisConfigurableApplyPlugin = requires(P plugin, Context& ctx, const Config& cfg) {
    { plugin.apply(ctx, cfg) };
};

template <typename P>
concept CordisConstructiblePlugin = std::constructible_from<P, Context&>;

template <typename P, typename Config>
concept CordisConfigurableConstructiblePlugin = std::constructible_from<P, Context&, const Config&>;

template <typename P>
concept CordisPlugin =
    CordisContextCallback<P> ||
    CordisApplyPlugin<std::decay_t<P>> ||
    CordisConstructiblePlugin<std::decay_t<P>>;

/**
 * Utility traits for extracting optional `inject` and `name` declarations from
 * plugin structs/classes without requiring a mandatory base class.
 */
namespace detail {

template <typename T, typename = void>
struct HasInjectMember : std::false_type {};

template <typename T>
struct HasInjectMember<T, std::void_t<decltype(T::inject)>> : std::true_type {};

template <typename T, typename = void>
struct HasNameMember : std::false_type {};

template <typename T>
struct HasNameMember<T, std::void_t<decltype(T::name)>> : std::true_type {};

template <typename T, typename = void>
struct HasInitMethod : std::false_type {};

template <typename T>
struct HasInitMethod<T, std::void_t<decltype(std::declval<T&>().init())>> : std::true_type {};

template <typename Range>
[[nodiscard]] inline InjectList to_inject_list(const Range& range) {
    InjectList out;
    for (const auto& item : range) {
        out.emplace_back(item);
    }
    return out;
}

template <typename T>
[[nodiscard]] inline InjectList extract_static_inject() {
    if constexpr (HasInjectMember<std::decay_t<T>>::value) {
        return to_inject_list(std::decay_t<T>::inject);
    } else {
        return {};
    }
}

template <typename T>
[[nodiscard]] inline std::string extract_static_name() {
    if constexpr (HasNameMember<std::decay_t<T>>::value) {
        return std::string(std::decay_t<T>::name);
    } else {
        return {};
    }
}

template <typename T>
struct FunctionTraits;

template <typename R, typename... Args>
struct FunctionTraits<R(*)(Args...)> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename R, typename... Args>
struct FunctionTraits<R(*)(Args...) noexcept> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename R, typename... Args>
struct FunctionTraits<R(Args...) noexcept> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename R, typename... Args>
struct FunctionTraits<std::function<R(Args...)>> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct FunctionTraits<R(C::*)(Args...)> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct FunctionTraits<R(C::*)(Args...) const> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct FunctionTraits<R(C::*)(Args...) noexcept> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename C, typename R, typename... Args>
struct FunctionTraits<R(C::*)(Args...) const noexcept> {
    using Return = R;
    using ArgsTuple = std::tuple<Args...>;
    using DecayedArgsTuple = std::tuple<std::decay_t<Args>...>;
    static constexpr size_t arity = sizeof...(Args);
};

template <typename F>
struct FunctionTraits : FunctionTraits<decltype(&std::decay_t<F>::operator())> {};

template <typename T>
struct NormalizeEventArg {
    using type = std::decay_t<T>;
};

template <>
struct NormalizeEventArg<const char*> {
    using type = std::string;
};

template <>
struct NormalizeEventArg<char*> {
    using type = std::string;
};

template <size_t N>
struct NormalizeEventArg<char[N]> {
    using type = std::string;
};

template <size_t N>
struct NormalizeEventArg<const char[N]> {
    using type = std::string;
};

template <>
struct NormalizeEventArg<std::string_view> {
    using type = std::string;
};

template <typename T>
using NormalizeEventArgT = typename NormalizeEventArg<std::decay_t<T>>::type;

template <typename T>
[[nodiscard]] inline NormalizeEventArgT<T> normalize_event_value(T&& value) {
    if constexpr (std::is_same_v<NormalizeEventArgT<T>, std::string>) {
        return std::string(std::forward<T>(value));
    } else {
        return std::forward<T>(value);
    }
}

template <typename Tuple>
struct NormalizeTuple;

template <typename... Ts>
struct NormalizeTuple<std::tuple<Ts...>> {
    using type = std::tuple<NormalizeEventArgT<Ts>...>;
};

template <typename Tuple>
using NormalizeTupleT = typename NormalizeTuple<Tuple>::type;

template <typename T>
struct IsOptional : std::false_type {};

template <typename T>
struct IsOptional<std::optional<T>> : std::true_type {};

template <typename T>
inline constexpr bool is_optional_v = IsOptional<std::decay_t<T>>::value;

} // namespace detail

} // namespace cordis
