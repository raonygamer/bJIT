#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace bjit
{
    /// A callable that owns its target and is moved, never copied, as std::move_only_function.
    ///
    /// @tparam Signature The function type it calls with, const where it is called as const.
    template <typename Signature>
    class MoveOnlyFunction;

    /// What bJIT's public headers need and nothing outside them uses.
    namespace detail
    {
        /// The target of a MoveOnlyFunction, called through a const or non-const operator as
        /// its signature says.
        ///
        /// @tparam Const Whether the target is called as const.
        /// @tparam Result What a call returns.
        /// @tparam Arguments What a call takes.
        template <bool Const, typename Result, typename... Arguments>
        class MoveOnlyTarget
        {
        public:
            /// Makes an empty target.
            MoveOnlyTarget() noexcept = default;

            /// Makes an empty target, as from nullptr.
            MoveOnlyTarget(std::nullptr_t) noexcept
            {
            }

            /// Takes a callable as the target.
            ///
            /// @tparam Callable The callable's type.
            /// @param callable The callable, moved or copied in.
            template <typename Callable>
                requires(std::is_invocable_r_v<Result, std::conditional_t<Const, const std::decay_t<Callable>&, std::decay_t<Callable>&>, Arguments...>)
            explicit MoveOnlyTarget(Callable&& callable) :
                target(std::make_unique<Target<std::decay_t<Callable>>>(std::forward<Callable>(callable)))
            {
            }

            /// @return Whether there is a target to call.
            explicit operator bool() const noexcept
            {
                return target != nullptr;
            }

        protected:
            /// A target of any type, called through one virtual function.
            struct Callable
            {
                virtual ~Callable() = default;

                /// Calls the target.
                ///
                /// @param arguments What the call takes.
                /// @return What the target returns.
                virtual Result Invoke(Arguments&&... arguments) = 0;
            };

            /// A target of one type.
            ///
            /// @tparam Function The target's type.
            template <typename Function>
            struct Target final : Callable
            {
                /// Takes the target.
                ///
                /// @tparam From The type it is made from.
                /// @param function The target, moved or copied in.
                template <typename From>
                explicit Target(From&& function) :
                    Wrapped(std::forward<From>(function))
                {
                }

                /// Calls the target, as const where the signature is.
                ///
                /// @param arguments What the call takes.
                /// @return What the target returns.
                Result Invoke(Arguments&&... arguments) override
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

                Function Wrapped; ///< The target.
            };

            std::unique_ptr<Callable> target; ///< The target, or null for none.
        };
    }

    /// A MoveOnlyFunction called as const, whose target is called as const.
    ///
    /// @tparam Result What a call returns.
    /// @tparam Arguments What a call takes.
    template <typename Result, typename... Arguments>
    class MoveOnlyFunction<Result(Arguments...) const> : public detail::MoveOnlyTarget<true, Result, Arguments...>
    {
        /// The target it holds.
        using Base = detail::MoveOnlyTarget<true, Result, Arguments...>;

    public:
        /// Makes an empty function, which must not be called.
        MoveOnlyFunction() noexcept = default;

        /// Makes an empty function, as from nullptr.
        MoveOnlyFunction(std::nullptr_t) noexcept
        {
        }

        /// Takes a callable as the target.
        ///
        /// @tparam Callable The callable's type, callable as const with the signature.
        /// @param callable The callable, moved or copied in.
        template <typename Callable>
            requires(!std::is_same_v<std::remove_cvref_t<Callable>, MoveOnlyFunction> && std::is_constructible_v<Base, Callable>)
        MoveOnlyFunction(Callable&& callable) :
            Base(std::forward<Callable>(callable))
        {
        }

        /// Calls the target, which must be there.
        ///
        /// @param arguments What the call takes.
        /// @return What the target returns.
        Result operator()(Arguments... arguments) const
        {
            return this->target->Invoke(std::forward<Arguments>(arguments)...);
        }
    };

    /// A MoveOnlyFunction whose target may change as it is called.
    ///
    /// @tparam Result What a call returns.
    /// @tparam Arguments What a call takes.
    template <typename Result, typename... Arguments>
    class MoveOnlyFunction<Result(Arguments...)> : public detail::MoveOnlyTarget<false, Result, Arguments...>
    {
        /// The target it holds.
        using Base = detail::MoveOnlyTarget<false, Result, Arguments...>;

    public:
        /// Makes an empty function, which must not be called.
        MoveOnlyFunction() noexcept = default;

        /// Makes an empty function, as from nullptr.
        MoveOnlyFunction(std::nullptr_t) noexcept
        {
        }

        /// Takes a callable as the target.
        ///
        /// @tparam Callable The callable's type, callable with the signature.
        /// @param callable The callable, moved or copied in.
        template <typename Callable>
            requires(!std::is_same_v<std::remove_cvref_t<Callable>, MoveOnlyFunction> && std::is_constructible_v<Base, Callable>)
        MoveOnlyFunction(Callable&& callable) :
            Base(std::forward<Callable>(callable))
        {
        }

        /// Calls the target, which must be there.
        ///
        /// @param arguments What the call takes.
        /// @return What the target returns.
        Result operator()(Arguments... arguments)
        {
            return this->target->Invoke(std::forward<Arguments>(arguments)...);
        }
    };
}
