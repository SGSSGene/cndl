// SPDX-FileCopyrightText: 2020 Lutz Freitag
// SPDX-License-Identifier: MIT
#pragma once
#include <utility>
#include <memory>

namespace cndl {

template <typename T> struct unique_func;

template <typename Res, typename... Args> struct unique_func<Res(Args...)> {
private:
    struct PimplBase {
        virtual ~PimplBase() = default;
        virtual Res invoke(Args &&... args) const = 0;
    };

    template <typename Functor> struct TypedPimpl : PimplBase {
        // mutable: e.g. mutable lambdas can be held. Like any state of a handler, theirs is not synchronized
        mutable Functor ftor;
        TypedPimpl(Functor _ftor) : ftor{std::move(_ftor)} {}
        Res invoke(Args &&... args) const override {
            return ftor(std::forward<Args>(args)...);
        }
    };
    std::unique_ptr<PimplBase> pimpl;

public:
    template <typename Functor>
    unique_func(Functor functor)
        : pimpl{std::make_unique<TypedPimpl<Functor>>(std::move(functor))} {}

    unique_func() noexcept = default;
    unique_func(unique_func &&) noexcept = default;
    unique_func &operator=(unique_func &&) noexcept = default;
    unique_func(unique_func const &) = delete;
    unique_func &operator=(unique_func const&) = delete;

    explicit operator bool() const noexcept {
        return static_cast<bool>(pimpl);
    }

    Res operator()(Args... args) const noexcept(noexcept(pimpl->invoke(std::forward<Args>(args)...))) {
        return pimpl->invoke(std::forward<Args>(args)...);
    }
};

namespace detail {

template <typename> struct function_guide_helper {};

template <typename Res, typename Tp, bool Nx, typename... Args>
struct function_guide_helper<Res (Tp::*)(Args...) noexcept(Nx)> {
    using type = Res(Args...);
};

template <typename Res, typename Tp, bool Nx, typename... Args>
struct function_guide_helper<Res (Tp::*)(Args...) & noexcept(Nx)> {
    using type = Res(Args...);
};

template <typename Res, typename Tp, bool Nx, typename... Args>
struct function_guide_helper<Res (Tp::*)(Args...) const noexcept(Nx)> {
    using type = Res(Args...);
};

template <typename Res, typename Tp, bool Nx, typename... Args>
struct function_guide_helper<Res (Tp::*)(Args...) const & noexcept(Nx)> {
    using type = Res(Args...);
};

} // namespace detail

template <typename Functor,
          typename Signature = typename detail::function_guide_helper<
              decltype(&Functor::operator())>::type>
unique_func(Functor)->unique_func<Signature>;

} // namespace cndl
