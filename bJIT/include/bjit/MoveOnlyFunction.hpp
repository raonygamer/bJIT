#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace bjit
{
    template <typename Signature>
    class MoveOnlyFunction;

    // A callable that owns its target and is moved, never copied, as std::move_only_function
    // with a const call operator; that one is not in every standard library bJIT builds with
    // (Android's libc++ lacks it).
    template <typename Result, typename... Arguments>
    class MoveOnlyFunction<Result(Arguments...) const>
    {
    public:
        MoveOnlyFunction() noexcept = default;

        MoveOnlyFunction(std::nullptr_t) noexcept
        {
        }

        template <typename Callable>
            requires(!std::is_same_v<std::remove_cvref_t<Callable>, MoveOnlyFunction> && std::is_invocable_r_v<Result, const std::decay_t<Callable>&, Arguments...>)
        MoveOnlyFunction(Callable&& callable) :
            m_Target(std::make_unique<Target<std::decay_t<Callable>>>(std::forward<Callable>(callable)))
        {
        }

        MoveOnlyFunction(MoveOnlyFunction&&) noexcept = default;
        MoveOnlyFunction& operator=(MoveOnlyFunction&&) noexcept = default;
        MoveOnlyFunction(const MoveOnlyFunction&) = delete;
        MoveOnlyFunction& operator=(const MoveOnlyFunction&) = delete;

        Result operator()(Arguments... arguments) const
        {
            return m_Target->invoke(std::forward<Arguments>(arguments)...);
        }

        explicit operator bool() const noexcept
        {
            return m_Target != nullptr;
        }

    private:
        struct Callable
        {
            virtual ~Callable() = default;
            virtual Result invoke(Arguments&&... arguments) const = 0;
        };

        template <typename Function>
        struct Target final : Callable
        {
            template <typename From>
            explicit Target(From&& function) :
                Wrapped(std::forward<From>(function))
            {
            }

            Result invoke(Arguments&&... arguments) const override
            {
                return std::invoke(Wrapped, std::forward<Arguments>(arguments)...);
            }

            Function Wrapped;
        };

        std::unique_ptr<Callable> m_Target;
    };
}
