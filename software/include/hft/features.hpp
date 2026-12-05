// The C++23 features the host side uses (audit/17 K5-K7, audit/19 S0). Each one is checked by its feature-test
// macro, so a compiler or standard library without it stops here with the feature's name rather than somewhere
// inside the code. A new feature is added here before its first use. hft/device.hpp includes this header, so every
// translation unit checks it.
#pragma once

#include <version>

#if __cplusplus < 202302L
#error "C++23 is required: build with -std=c++23 (audit/17 K5)"
#endif

#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ < 14
#error "GCC 14 or newer is required (audit/17 K6)"
#endif

// Error returns without exceptions (audit/17 section 4), with the monadic operations.
#if !defined(__cpp_lib_expected) || __cpp_lib_expected < 202211L
#error "std::expected with monadic operations (<expected>, __cpp_lib_expected >= 202211) is missing"
#endif

// Big-endian ITCH and OUCH fields.
#if !defined(__cpp_lib_byteswap) || __cpp_lib_byteswap < 202110L
#error "std::byteswap (<bit>, __cpp_lib_byteswap >= 202110) is missing"
#endif

#if !defined(__cpp_lib_unreachable) || __cpp_lib_unreachable < 202202L
#error "std::unreachable (<utility>, __cpp_lib_unreachable >= 202202) is missing"
#endif

#if !defined(__cpp_lib_to_underlying) || __cpp_lib_to_underlying < 202102L
#error "std::to_underlying (<utility>, __cpp_lib_to_underlying >= 202102) is missing"
#endif

// Tools and tests only; never on the hot path (audit/17 section 4).
#if !defined(__cpp_lib_print) || __cpp_lib_print < 202207L
#error "std::print (<print>, __cpp_lib_print >= 202207) is missing"
#endif

// Reading the ring entries' ctrl bytes with acquire ordering (audit/06 section 2).
#if !defined(__cpp_lib_atomic_ref) || __cpp_lib_atomic_ref < 201806L
#error "std::atomic_ref (<atomic>, __cpp_lib_atomic_ref >= 201806) is missing"
#endif

// Hints on the hot path.
#if !defined(__has_cpp_attribute)
#error "__has_cpp_attribute is missing"
#elif __has_cpp_attribute(assume) < 202207L
#error "the [[assume]] attribute (__has_cpp_attribute(assume) >= 202207) is missing"
#endif
