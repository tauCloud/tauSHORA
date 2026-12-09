#pragma once
// result<T> and status: how shared-core code reports errors (decision D11, RFC 0023 section 9).
//
// A result holds either a T or an error_info {errc, message}. It never allocates and never throws, so
// it builds with -fno-exceptions -fno-rtti. A message must have static storage duration (a string
// literal): results are copied freely and outlive the function that failed. Reading the value of a
// failed result, or the error of a successful one, is a contract violation and stops the program.
//
// Shared-core functions return result<T>, or status when there is no value, and propagate failures
// with TAU_SHORA_TRY and TAU_SHORA_TRY_ASSIGN. Runtime classes that still throw convert at their
// boundary with value_or_throw (base.hpp). This header is part of the freestanding core: list every
// change of its includes against scripts/check_core.py.
#include <new>
#include <type_traits>
#include <utility>

namespace tau::shora
{
// Defined in core.hpp, which includes this header. Include core.hpp to name the error codes.
enum class errc;

// Stops the program. Core code cannot throw; a kernel build maps this to BUG().
[[noreturn]] inline void result_contract_violation() noexcept
{
    __builtin_trap();
}

struct error_info
{
    errc code{};
    const char* message = ""; // static storage duration, never null
};

// The failure that converts to any result<T> or status: `return fail(errc::corrupt, "bad magic");`.
constexpr error_info fail(errc code, const char* message) noexcept
{
    return {.code = code, .message = message != nullptr ? message : ""};
}

template <class T>
class result;

namespace detail
{
template <class T>
inline constexpr bool is_result = false;

template <class T>
inline constexpr bool is_result<result<T>> = true;
} // namespace detail

template <class T>
class [[nodiscard]] result
{
    static_assert(std::is_object_v<T> && !std::is_array_v<T>, "result<T> holds a non-array object type");
    static_assert(
        !std::is_same_v<std::remove_cv_t<T>, error_info> && !detail::is_result<std::remove_cv_t<T>>,
        "result<T> cannot hold an error_info or another result"
    );

    // Selects the defaulted (trivial) copy and move assignments.
    static constexpr bool trivially_copyable =
        std::is_trivially_copy_constructible_v<T> && std::is_trivially_copy_assignable_v<T>
        && std::is_trivially_move_constructible_v<T> && std::is_trivially_move_assignable_v<T>
        && std::is_trivially_destructible_v<T>;

public:
    using value_type = T;

    template <class U = T>
    requires(!std::is_same_v<std::remove_cvref_t<U>, result> && !std::is_same_v<std::remove_cvref_t<U>, error_info>
             && std::is_constructible_v<T, U>
             // A result<bool> is not built from another result through its explicit operator bool
             // (as std::expected, LWG 3836).
             && !(std::is_same_v<std::remove_cv_t<T>, bool> && detail::is_result<std::remove_cvref_t<U>>))
    constexpr explicit(!std::is_convertible_v<U, T>) result(U&& value) noexcept(std::is_nothrow_constructible_v<T, U>)
        : value_(std::forward<U>(value))
        , has_value_(true)
    {
    }

    constexpr result(error_info error) noexcept
        : error_(error)
        , has_value_(false)
    {
    }

    constexpr result(const result&)
    requires std::is_trivially_copy_constructible_v<T>
    = default;

    result(const result& other) noexcept(std::is_nothrow_copy_constructible_v<T>)
    requires(std::is_copy_constructible_v<T> && !std::is_trivially_copy_constructible_v<T>)
        : has_value_(other.has_value_)
    {
        construct_from(other);
    }

    constexpr result(result&&) noexcept
    requires std::is_trivially_move_constructible_v<T>
    = default;

    result(result&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
    requires(std::is_move_constructible_v<T> && !std::is_trivially_move_constructible_v<T>)
        : has_value_(other.has_value_)
    {
        construct_from(std::move(other));
    }

    constexpr result& operator=(const result&)
    requires trivially_copyable
    = default;

    result& operator=(
        const result& other
    ) noexcept(std::is_nothrow_copy_constructible_v<T> && std::is_nothrow_copy_assignable_v<T>)
    requires(std::is_copy_constructible_v<T> && std::is_copy_assignable_v<T> && !trivially_copyable)
    {
        if (this != &other)
        {
            assign_from(other);
        }
        return *this;
    }

    constexpr result& operator=(result&&) noexcept
    requires trivially_copyable
    = default;

    result& operator=(
        result&& other
    ) noexcept(std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>)
    requires(std::is_move_constructible_v<T> && std::is_move_assignable_v<T> && !trivially_copyable)
    {
        if (this != &other)
        {
            assign_from(std::move(other));
        }
        return *this;
    }

    constexpr ~result()
    requires std::is_trivially_destructible_v<T>
    = default;

    constexpr ~result()
    requires(!std::is_trivially_destructible_v<T>)
    {
        if (has_value_)
        {
            value_.~T();
        }
    }

    constexpr bool has_value() const noexcept
    {
        return has_value_;
    }

    constexpr explicit operator bool() const noexcept
    {
        return has_value_;
    }

    constexpr T& value() & noexcept
    {
        expect_value();
        return value_;
    }

    constexpr const T& value() const& noexcept
    {
        expect_value();
        return value_;
    }

    constexpr T&& value() && noexcept
    {
        expect_value();
        return std::move(value_);
    }

    constexpr T& operator*() & noexcept
    {
        return value();
    }

    constexpr const T& operator*() const& noexcept
    {
        return value();
    }

    constexpr T&& operator*() && noexcept
    {
        return std::move(*this).value();
    }

    constexpr T* operator->() noexcept
    {
        return __builtin_addressof(value());
    }

    constexpr const T* operator->() const noexcept
    {
        return __builtin_addressof(value());
    }

    template <class U>
    constexpr T value_or(U&& fallback) const&
    {
        return has_value_ ? value_ : static_cast<T>(std::forward<U>(fallback));
    }

    template <class U>
    constexpr T value_or(U&& fallback) &&
    {
        return has_value_ ? std::move(value_) : static_cast<T>(std::forward<U>(fallback));
    }

    constexpr const error_info& error() const noexcept
    {
        if (has_value_)
        {
            result_contract_violation();
        }
        return error_;
    }

    constexpr errc code() const noexcept
    {
        return error().code;
    }

    constexpr const char* message() const noexcept
    {
        return error().message;
    }

private:
    constexpr void expect_value() const noexcept
    {
        if (!has_value_)
        {
            result_contract_violation();
        }
    }

    // Starts the lifetime of the member that `other` holds; has_value_ is already set.
    template <class Other>
    void construct_from(Other&& other)
    {
        if (has_value_)
        {
            ::new (static_cast<void*>(__builtin_addressof(value_))) T(std::forward<Other>(other).value_);
        }
        else
        {
            error_ = other.error_;
        }
    }

    struct error_restorer
    {
        error_info* error;
        error_info saved;

        explicit error_restorer(error_info* target) noexcept
            : error(target)
            , saved(*target)
        {
        }

        error_restorer(const error_restorer&) = delete;
        error_restorer(error_restorer&&) = delete;
        error_restorer& operator=(const error_restorer&) = delete;
        error_restorer& operator=(error_restorer&&) = delete;

        ~error_restorer()
        {
            if (error != nullptr)
            {
                ::new (static_cast<void*>(error)) error_info(saved);
            }
        }
    };

    template <class Other>
    void assign_from(Other&& other)
    {
        if (has_value_ && other.has_value_)
        {
            value_ = std::forward<Other>(other).value_;
        }
        else if (has_value_)
        {
            value_.~T();
            has_value_ = false;
            error_ = other.error_;
        }
        else if (other.has_value_)
        {
            // Constructing the value ends the failure. If T's constructor throws (hosted builds only),
            // the guard puts the failure back, so the result still reads as that failure.
            error_restorer restore(&error_);
            ::new (static_cast<void*>(__builtin_addressof(value_))) T(std::forward<Other>(other).value_);
            restore.error = nullptr;
            has_value_ = true;
        }
        else
        {
            error_ = other.error_;
        }
    }

    // The members of an anonymous union count as public for the naming check, but this one is private.
    // NOLINTBEGIN(readability-identifier-naming)
    union
    {
        T value_;
        error_info error_;
    };

    // NOLINTEND(readability-identifier-naming)

    bool has_value_;
};

// A result without a value. Default construction is success.
template <>
class [[nodiscard]] result<void>
{
public:
    using value_type = void;

    constexpr result() noexcept = default;

    constexpr result(error_info error) noexcept
        : error_(error)
        , has_value_(false)
    {
    }

    constexpr bool has_value() const noexcept
    {
        return has_value_;
    }

    constexpr explicit operator bool() const noexcept
    {
        return has_value_;
    }

    // Checks that the operation succeeded; lets generic code treat every result alike.
    constexpr void value() const noexcept
    {
        if (!has_value_)
        {
            result_contract_violation();
        }
    }

    constexpr const error_info& error() const noexcept
    {
        if (has_value_)
        {
            result_contract_violation();
        }
        return error_;
    }

    constexpr errc code() const noexcept
    {
        return error().code;
    }

    constexpr const char* message() const noexcept
    {
        return error().message;
    }

private:
    error_info error_{};
    bool has_value_ = true;
};

using status = result<void>;
} // namespace tau::shora

// Returns the failure of a result or status from the enclosing function, which must itself return a
// result or status. Any value is discarded.
//     TAU_SHORA_TRY(writer.u32(magic));
#define TAU_SHORA_TRY(...)                                                                                             \
    do                                                                                                                 \
    {                                                                                                                  \
        if (auto&& tau_shora_try_result = (__VA_ARGS__); !tau_shora_try_result)                                        \
        {                                                                                                              \
            return tau_shora_try_result.error();                                                                       \
        }                                                                                                              \
    } while (false)

// Like TAU_SHORA_TRY, then moves the value into `target`, which may be a declaration. An lvalue
// argument is copied first.
//     TAU_SHORA_TRY_ASSIGN(auto magic, reader.u32());
#define TAU_SHORA_TRY_ASSIGN(target, ...)                                                                              \
    TAU_SHORA_TRY_ASSIGN_IMPL(TAU_SHORA_TRY_JOIN(tau_shora_try_, __COUNTER__), target, __VA_ARGS__)
#define TAU_SHORA_TRY_JOIN(a, b) TAU_SHORA_TRY_JOIN_IMPL(a, b)
#define TAU_SHORA_TRY_JOIN_IMPL(a, b) a##b
// `target` cannot be parenthesized: it may be a declaration.
// NOLINTBEGIN(bugprone-macro-parentheses)
#define TAU_SHORA_TRY_ASSIGN_IMPL(temporary, target, ...)                                                              \
    auto temporary = (__VA_ARGS__);                                                                                    \
    if (!temporary)                                                                                                    \
    {                                                                                                                  \
        return temporary.error();                                                                                      \
    }                                                                                                                  \
    target = std::move(temporary).value()
// NOLINTEND(bugprone-macro-parentheses)
