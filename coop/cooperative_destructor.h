#pragma once

#include <memory>
#include <optional>
#include <type_traits>

namespace coop
{

// Explicit zero-size IKWIAD marker mixin for types whose destructor performs cooperative I/O or
// requires a live Context* (coop::Self() != nullptr), such as coop::io::Descriptor.
//
// Ordinary non-trivial value types (std::string, std::vector, std::unique_ptr<PlainData>) do not
// inherit CooperativeDestructor and pay zero runtime or codegen overhead when destroyed on a
// cooperator's bare scheduler stack. Cross-thread channels such as chan::Passage consult
// HasCooperativeDestructor<T> via `if constexpr` so unread cooperative resources are retired
// inside a valid Context* rather than during a stackless scheduler notification drain.
//
struct CooperativeDestructor {};

template<typename T>
struct HasCooperativeDestructorTrait
    : std::bool_constant<
          std::is_base_of_v<CooperativeDestructor, std::remove_cvref_t<T>>>
{
};

template<typename U, typename D>
struct HasCooperativeDestructorTrait<std::unique_ptr<U, D>>
    : std::bool_constant<
          (std::is_same_v<std::remove_cvref_t<D>, std::default_delete<U>> &&
           HasCooperativeDestructorTrait<U>::value) ||
          std::is_base_of_v<CooperativeDestructor, std::remove_cvref_t<D>>>
{
};

template<typename U>
struct HasCooperativeDestructorTrait<std::shared_ptr<U>>
    : HasCooperativeDestructorTrait<U>
{
};

template<typename U>
struct HasCooperativeDestructorTrait<std::optional<U>>
    : HasCooperativeDestructorTrait<U>
{
};

template<typename T>
struct HasCooperativeDestructorTrait<T const>
    : HasCooperativeDestructorTrait<T>
{
};

template<typename T>
struct HasCooperativeDestructorTrait<T volatile>
    : HasCooperativeDestructorTrait<T>
{
};

template<typename T>
struct HasCooperativeDestructorTrait<T const volatile>
    : HasCooperativeDestructorTrait<T>
{
};

template<typename T>
struct HasCooperativeDestructorTrait<T&>
    : HasCooperativeDestructorTrait<T>
{
};

template<typename T>
struct HasCooperativeDestructorTrait<T&&>
    : HasCooperativeDestructorTrait<T>
{
};

template<typename T>
concept HasCooperativeDestructor = HasCooperativeDestructorTrait<T>::value;

} // end namespace coop
