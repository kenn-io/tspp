#pragma once

// A non-owning reference to a callable, for callbacks that do not outlive the call that receives them (Go's
// func-typed parameters such as ast.Visitor).

#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace tspp::core {

template <class Signature>
class FunctionRef;

template <class R, class... Args>
class FunctionRef<R(Args...)> {
  template <class F>
  static constexpr bool isFunction = std::is_function_v<std::remove_pointer_t<std::remove_cvref_t<F>>>;
  template <class F>
  using FunctionPointer = std::add_pointer_t<std::remove_pointer_t<std::remove_cvref_t<F>>>;

  union Target {
    void* object;
    void (*function)();
  };

 public:
  template <class F>
    requires(!std::is_same_v<std::remove_cvref_t<F>, FunctionRef> && !isFunction<F> &&
             std::is_invocable_r_v<R, F&, Args...>)
  FunctionRef(F&& f) noexcept  // NOLINT: implicit, like a Go func value
      : target_{.object = const_cast<void*>(static_cast<const void*>(std::addressof(f)))},
        call_([](Target target, Args... args) -> R {
          return std::invoke(*static_cast<std::remove_reference_t<F>*>(target.object), std::forward<Args>(args)...);
        }) {}

  // A plain function, such as a predicate passed by name.
  template <class F>
    requires(isFunction<F> && std::is_invocable_r_v<R, F&, Args...>)
  FunctionRef(F&& f) noexcept  // NOLINT: implicit, like a Go func value
      : target_{.function = reinterpret_cast<void (*)()>(static_cast<FunctionPointer<F>>(f))},
        call_([](Target target, Args... args) -> R {
          return std::invoke(reinterpret_cast<FunctionPointer<F>>(target.function), std::forward<Args>(args)...);
        }) {}

  R operator()(Args... args) const { return call_(target_, std::forward<Args>(args)...); }

 private:
  Target target_;
  R (*call_)(Target, Args...);
};

}  // namespace tspp::core
