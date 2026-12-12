#pragma once

// A compact std::expected-compatible result type. It mirrors the
// tl::expected used by Mooncake Store so that error handling reads the same
// way: `return value;` on success and `return Unexpected(ErrorCode::X);` on
// failure. Written by hand because the local clang cannot use libstdc++'s
// <expected>.

#include <concepts>
#include <type_traits>
#include <utility>
#include <variant>

namespace kvstore {

template <typename E>
class [[nodiscard]] Unexpected {
public:
    explicit Unexpected(const E& error) : error_(error) {}
    explicit Unexpected(E&& error) : error_(std::move(error)) {}

    const E& error() const { return error_; }

private:
    E error_;
};

template <typename E>
Unexpected(E) -> Unexpected<E>;

template <typename T, typename E>
class [[nodiscard]] Expected {
public:
    using value_type = T;
    using error_type = E;

    // No default constructor: an Expected is always either a value that
    // was produced or an error, never a silently default-constructed value.
    Expected() = delete;

    template <typename U>
        requires(!std::same_as<std::decay_t<U>, Expected> &&
                 std::constructible_from<T, U&&>)
    Expected(U&& value)
        : storage_(std::in_place_index<0>, std::forward<U>(value)) {}

    Expected(Unexpected<E> error)
        : storage_(std::in_place_index<1>, std::move(error.error())) {}

    Expected(const Expected&) = default;
    Expected(Expected&&) noexcept = default;
    Expected& operator=(const Expected&) = default;
    Expected& operator=(Expected&&) noexcept = default;

    bool has_value() const { return storage_.index() == 0; }
    explicit operator bool() const { return has_value(); }

    T& value() & { return std::get<0>(storage_); }
    const T& value() const& { return std::get<0>(storage_); }
    T&& value() && { return std::get<0>(std::move(storage_)); }

    const E& error() const& { return std::get<1>(storage_); }
    E& error() & { return std::get<1>(storage_); }
    E&& error() && { return std::get<1>(std::move(storage_)); }

    T& operator*() & { return value(); }
    const T& operator*() const& { return value(); }
    T&& operator*() && { return std::move(*this).value(); }
    T* operator->() { return &value(); }
    const T* operator->() const { return &value(); }

    // Applies `f` to the value; `f` returns an Expected<U, E>.
    template <typename F>
    auto and_then(F&& f) & {
        using Result = std::invoke_result_t<F, T&>;
        if (has_value()) {
            return std::forward<F>(f)(value());
        }
        return Result(Unexpected<E>(error()));
    }

    template <typename F>
    auto and_then(F&& f) const& {
        using Result = std::invoke_result_t<F, const T&>;
        if (has_value()) {
            return std::forward<F>(f)(value());
        }
        return Result(Unexpected<E>(error()));
    }

    template <typename F>
    auto and_then(F&& f) && {
        using Result = std::invoke_result_t<F, T&&>;
        if (has_value()) {
            return std::forward<F>(f)(std::move(*this).value());
        }
        return Result(Unexpected<E>(std::move(*this).error()));
    }

    // Applies `f` to the value; `f` returns a plain U.
    template <typename F>
    auto map(F&& f) const& {
        using Result = Expected<std::invoke_result_t<F, const T&>, E>;
        if (has_value()) {
            return Result(std::forward<F>(f)(value()));
        }
        return Result(Unexpected<E>(error()));
    }

    // Applies `f` to the error; `f` returns an Expected<T, G>.
    template <typename F>
    auto or_else(F&& f) const& {
        using Result = std::invoke_result_t<F, const E&>;
        if (has_value()) {
            return Result(value());
        }
        return std::forward<F>(f)(error());
    }

    template <typename U>
    T value_or(U&& fallback) const& {
        return has_value() ? value()
                           : static_cast<T>(std::forward<U>(fallback));
    }

private:
    std::variant<T, E> storage_;
};

template <typename E>
class [[nodiscard]] Expected<void, E> : public Expected<std::monostate, E> {
public:
    using Base = Expected<std::monostate, E>;
    using Base::Base;

    // The base class has no default constructor on purpose; this one is
    // the value (no error) state.
    Expected()  // NOLINT(modernize-use-equals-default)
        : Base(std::monostate{}) {}
    Expected(Unexpected<E> error) : Base(std::move(error)) {}
};

}  // namespace kvstore
