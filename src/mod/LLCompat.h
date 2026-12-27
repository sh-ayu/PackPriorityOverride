#pragma once

// Lets one source tree build against LeviLamina 26.60 and the headers prepared for 26.70.

#include <ll/api/base/Alias.h>

#include <cstddef>
#include <type_traits>

namespace llcompat {

template <class T>
inline constexpr bool isTypedStorage = false;
template <std::size_t A, std::size_t S, class T>
inline constexpr bool isTypedStorage<::ll::TypedStorageImpl<A, S, T>> = true;

// Reads a game member. 26.60 wraps members in ll::TypedStorage, newer headers declare them as
// plain types. Checks for the wrapper itself because some members have a get() of their own.
template <class T>
[[nodiscard]] constexpr decltype(auto) raw(T& member) noexcept {
    if constexpr (isTypedStorage<std::remove_cv_t<T>>) return (member.get());
    else return (member);
}

// Constructor thunk: $ctor in 26.60, renamed to $constructor in newer headers.
template <class T>
constexpr auto constructorThunk() {
    if constexpr (requires { &T::$constructor; }) return &T::$constructor;
    else return &T::$ctor;
}

} // namespace llcompat
