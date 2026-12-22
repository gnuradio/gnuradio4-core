#ifndef GNURADIO_META_ATTRIBUTES_HPP
#define GNURADIO_META_ATTRIBUTES_HPP

// Portable spellings for attributes whose standard form not every compiler honours.

// MSVC ignores the standard attribute for ABI-compatibility reasons and honours only its own spelling.
#ifdef _MSC_VER
#define GR_NO_UNIQUE_ADDRESS [[msvc::no_unique_address]]
#else
#define GR_NO_UNIQUE_ADDRESS [[no_unique_address]]
#endif

// GR_ALWAYS_INLINE forces a function inline and declares it `inline`, on every compiler: MSVC's __forceinline implies
// `inline`, so the GNU spelling adds it. Without it GCC rejects [[gnu::always_inline]] on a function that is not
// otherwise inline, such as a non-constexpr function template at namespace scope ("might not be inlinable unless also
// declared inline", -Wattributes), while adding `inline` at the use instead is C4141 under MSVC. Write it in place of
// `inline`, ahead of the other decl-specifiers, and never next to `inline`.
#ifdef _MSC_VER
#define GR_ALWAYS_INLINE __forceinline
#else
#define GR_ALWAYS_INLINE [[gnu::always_inline]] inline
#endif

// GR_LAMBDA_ALWAYS_INLINE forces a lambda's call operator inline. A lambda takes neither __forceinline nor `inline`,
// and MSVC ignores the GNU attribute (C5030), so MSVC takes its own spelling. Write it after the capture list and any
// template parameter list, before the parameter list: `[&] GR_LAMBDA_ALWAYS_INLINE(auto x) { ... }`.
#if defined(_MSC_VER) && !defined(__clang__)
#define GR_LAMBDA_ALWAYS_INLINE [[msvc::forceinline]]
#else
#define GR_LAMBDA_ALWAYS_INLINE [[gnu::always_inline]]
#endif

// GR_COLD_NOINLINE keeps a rarely called function out of line. GCC and Clang also take a call to it as unlikely; MSVC
// ignores the GNU attributes (C5030) and has no counterpart of gnu::cold. Write it ahead of the other decl-specifiers.
#if defined(_MSC_VER) && !defined(__clang__)
#define GR_COLD_NOINLINE __declspec(noinline)
#else
#define GR_COLD_NOINLINE [[gnu::cold, gnu::noinline]]
#endif

#endif // GNURADIO_META_ATTRIBUTES_HPP
