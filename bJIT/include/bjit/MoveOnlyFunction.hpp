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

    namespace detail
    {
        // The target of a MoveOnlyFunction, called through a const or non-const operator as its
        // signature says.
        template <bool Const, typename Result, typename... Arguments>
        class MoveOnlyTarget
        {
        public:
            MoveOnlyTarget() noexcept = default;

            MoveOnlyTarget(std::nullptr_t) noexcept
            {
            }

            template <typename Callable>
                requires(std::is_invocable_r_v<Result, std::conditional_t<Const, const std::decay_t<Callable>&, std::decay_t<Callable>&>, Arguments...>)
            explicit MoveOnlyTarget(Callable&& callable) :
                m_Target(std::make_unique<Target<std::decay_t<Callable>>>(std::forward<Callable>(callable)))
            {
            }

            explicit operator bool() const noexcept
            {
                return m_Target != nullptr;
            }

        protected:
            struct Callable
            {
                virtual ~Callable() = default;
                virtual Result invoke(Arguments&&... arguments) = 0;
            };

            template <typename Function>
            struct Target final : Callable
            {
                template <typename From>
                explicit Target(From&& function) :
                    Wrapped(std::forward<From>(function))
                {
                }

                Result invoke(Arguments&&... arguments) override
                {
                    if constexpr (Const)
                    {
                        return std::invoke(std::as_const(Wrapped), std::forward<Arguments>(arguments)...);
                    }
                    else
                    {
                        return std::invoke(Wrapped, std::forward<Arguments>(arguments)...);
                    }
                }

                Function Wrapped;
            };

            std::unique_ptr<Callable> m_Target;
        };
    }

    // A callable that owns its target and is moved, never copied, as std::move_only_function;
    // that one is not in every standard library bJIT builds with (Android's libc++ lacks it).
    template <typename Result, typename... Arguments>
    class MoveOnlyFunction<Result(Arguments...) const> : public detail::MoveOnlyTarget<true, Result, Arguments...>
    {
        using Base = detail::MoveOnlyTarget<true, Result, Arguments...>;

    public:
        MoveOnlyFunction() noexcept = default;

        MoveOnlyFunction(std::nullptr_t) noexcept
        {
        }

        template <typename Callable>
            requires(!std::is_same_v<std::remove_cvref_t<Callable>, MoveOnlyFunction> && std::is_constructible_v<Base, Callable>)
        MoveOnlyFunction(Callable&& callable) :
            Base(std::forward<Callable>(callable))
        {
        }

        Result operator()(Arguments... arguments) const
        {
            return this->m_Target->invoke(std::forward<Arguments>(arguments)...);
        }
    };

    template <typename Result, typename... Arguments>
    class MoveOnlyFunction<Result(Arguments...)> : public detail::MoveOnlyTarget<false, Result, Arguments...>
    {
        using Base = detail::MoveOnlyTarget<false, Result, Arguments...>;

    public:
        MoveOnlyFunction() noexcept = default;

        MoveOnlyFunction(std::nullptr_t) noexcept
        {
        }

        template <typename Callable>
            requires(!std::is_same_v<std::remove_cvref_t<Callable>, MoveOnlyFunction> && std::is_constructible_v<Base, Callable>)
        MoveOnlyFunction(Callable&& callable) :
            Base(std::forward<Callable>(callable))
        {
        }

        Result operator()(Arguments... arguments)
        {
            return this->m_Target->invoke(std::forward<Arguments>(arguments)...);
        }
    };
}
