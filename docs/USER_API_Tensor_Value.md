# `gr::Tensor<T>` & `gr::pmt::Value` User-API Reference

## `gr::Tensor<T, Extents...>` — Multi-Dimensional Array

GR4's high-performance signal processing needs dense N-dimensional storage with:

- **compile-time shape optimisation** — static tensors live on the stack with zero allocation
- **SIMD-friendly contiguous layout** — row-major storage enables vectorised operations
- **zero-copy views** — `TensorView` is trivially copyable for host↔device transfers (SYCL, CUDA, …)
- **PMR allocator support** — custom memory pools for arena-based allocation and streamlined CPU↔GPU interoperability

### TL;DR

```cpp
#include <gnuradio-4.0/Tensor.hpp>

Tensor<float>              dynamic{extents_from, {3, 4}}; // 3×4, heap (PMR)
Tensor<float, 3, 4>        fixed;                 // 3×4, stack (no allocation)
Tensor<float, std::dynamic_extent, 4> semi({3, 4}); // 3 rows dynamic, 4 cols fixed
TensorView<float>          view{tensor};          // mutable non-owning view
TensorView<const float>    cview{tensor};         // const non-owning view (read-only)
```

### Construction

```cpp
// dynamic tensor — shape at runtime, PMR-allocated
Tensor<float> a{extents_from, {3, 4}};            // 3×4, zero-initialized
Tensor<float> b{{2, 3}, {1,2,3,4,5,6}};           // 2×3 with data

// static tensor — shape at compile-time (std::array storage, no heap)
Tensor<float, 2, 3> c;                            // stack-allocated 2×3
Tensor<float, 2, 3> d{1,2,3,4,5,6};               // with initialiser

// semi-static — mix of compile-time and runtime extents
Tensor<float, std::dynamic_extent, 4> e({3, 4}); // 3 rows dynamic, 4 cols fixed

// view from raw pointer + shape
float* ptr = get_buffer();
TensorView<float> raw{ptr, std::array{rows, cols}};
TensorView<float> row0 = tensor.slice({{0, 1}});         // first row, as a 1×cols view
TensorView<float> sub  = tensor.slice({{1, 3}, {0, 2}}); // submatrix: rows [1, 3), columns [0, 2)
TensorView<const float> flipped = constTensor.transpose(); // a const tensor gives a read-only view

// disambiguate ambiguous initializer_list cases
// N.B. Tensor<int>{{1,2,3}} and Tensor<float>{{1,2,3}} do not compile: rank-3 shape or 1D data?
Tensor<int> f{data_from, {1,2,3}};               // → [1,2,3] (1D, 3 elements)
Tensor<int> g{extents_from, {1,2,3}};            // → shape 1×2×3 (6 elements)

Tensor<float> h{data_from, {1,2,3}};             // → [1.f,2.f,3.f] (1D, 3 elements)

// unambiguous cases:
Tensor<float> i{{2UZ, 3UZ}};                      // → shape 2×3 (std::size_t → extents)
Tensor<float> j{{2, 3}, {1,2,3,4,5,6}};           // → shape + data

// pass tensors via concepts
void process(TensorLike auto& input);
```

### Element Access

```cpp
tensor[0, 1]           // multi-index — primary access
tensor[5]              // flat linear index (row-major order)
tensor.at(0, 1)        // bounds-checked (throws on out-of-range)

tensor.data()          // raw T* pointer (contiguous storage)
tensor.size()          // total element count
tensor.extents()       // shape as std::span<const std::size_t>
tensor.rank()          // number of dimensions
tensor.extent(0)       // size of dimension 0
tensor.strides()       // stride array (row-major: last stride = 1)
// + range adapters: begin(), end(), rbegin(), …
```

### Operations

```cpp
tensor.reshape({6, 2});                           // reinterpret shape (same total size)
tensor.fill(0.0f);                                // set all elements
tensor.resize({4, 5});                            // change size (dynamic only, reallocates)
tensor.reserve(100);                              // pre-allocate capacity (dynamic only)

// STL compatibility — Tensor is a contiguous range
for (auto& x : tensor) { x *= 2; }
std::ranges::sort(tensor);
std::copy(tensor.begin(), tensor.end(), output);

// conversion to STL containers
std::vector<float> vec(tensor.begin(), tensor.end());
```

Tensor arithmetic, linear algebra, and decomposition algorithms are provided by
the downstream `gnuradio4-library` package.

---

## `gr::pmt::Value` — Polymorphic Type-Erased Container

Tags and block settings need a single type that holds scalars, strings, tensors, or maps. The previous `rva::variant`-based `pmtv::pmt` had issues:

- **compile-time overhead** — recursive variant instantiation inflates build times
- **binary bloat** — variant machinery increases symbol tables and binary size
- **exception dependency** — `std::bad_variant_access` incompatible with `-fno-exceptions`
- **RTTI dependency** — conflicts with `-fno-rtti` builds (common on microcontrollers)

`gr::pmt::Value` is a compact, hand-rolled type-erased container with:

- **24-byte footprint** — scalars stored inline (zero heap allocation)
- **PMR allocator support** — complex types use configurable memory pools
- **exception-free** — uses `assert` + `std::unreachable()` for type mismatches
- **monadic API** — `value_or`, `or_else`, `transform`, `and_then` for safe access

### TL;DR

```cpp
#include <gnuradio-4.0/Value.hpp>
using gr::pmt::Value;

Value v{std::int64_t{42}};                        // int64 (inline, no heap)
Value s{"hello"};                                 // string (heap via PMR)
Value t{Tensor<float>{extents_from, {3,3}}};      // tensor (heap via PMR)

int64_t x = v.value_or<int64_t>(0);               // safe access with fallback
```

### Storage Layout

```
┌─────────┬─────────────┬─────────────────┬─────────────────┬─────────┐
│ 1 byte  │ 1 byte      │     8 bytes     │     8 bytes     │ 6 bytes │
│ValueType│ContainerType|  Inline Union   │   PMR Resource  │ Padding │
└─────────┴─────────────┴─────────────────┴─────────────────┴─────────┘
         ← 24 bytes total →
```

Scalars (bool, int8–64, uint8–64, float, double) stored inline. Complex numbers, strings, tensors, and maps allocate through PMR.

### Construction

```cpp
Value empty;                                      // monostate
Value i{std::int64_t{42}};                        // scalar (inline)
Value d{3.14};                                    // float64
Value c{std::complex<float>{1, 2}};               // complex (PMR heap)
Value s{std::string_view{"text"}};                // string (PMR heap)
Value t{Tensor<double>{extents_from, {2, 3}}};    // tensor (PMR heap)
Value m{Map{{"key", Value{1}}}};                  // map (PMR heap)
```

### Type Queries

```cpp
// category predicates
v.is_monostate();         // empty/null
v.is_arithmetic();        // any numeric (scalar or complex)
v.is_integral();          // int8–64, uint8–64
v.is_signed_integral();   // int8–64
v.is_unsigned_integral(); // uint8–64
v.is_floating_point();    // float, double
v.is_complex();           // complex<float/double>
v.is_string();            // pmr::string
v.is_tensor();            // Tensor<T>
v.is_map();               // Map (string → Value)

v.has_value();            // !is_monostate()
if (v) { /* has value */ }

// exact type inspection
v.value_type();           // ValueType enum
v.container_type();       // ContainerType enum
v.holds<std::int64_t>();  // true if the Value holds T exactly; true for any string type when it holds a string
```

### Direct Access

#### `get_if<T>()` — safe pointer access

Returns pointer to stored value, or `nullptr` on type mismatch. Use for zero-copy access when you need to check before accessing.

```cpp
Value v{std::int64_t{42}};

if (auto* p = v.get_if<std::int64_t>()) {
    *p += 1;  // modify in-place
}

v.get_if<double>();  // nullptr — type mismatch
```

> **Note:** for `std::string`/`std::string_view`, use `value_or()` instead — `get_if` returns the underlying `std::pmr::string*`.

### Monadic Access — `value_or<T>(fallback)`

The template parameter encodes **ownership semantics**:

| Syntax                   | Returns     | Value's state after        |
| ------------------------ | ----------- | -------------------------- |
| `value_or<T>(fb)`        | `T` (copy)  | unchanged                  |
| `value_or<T&>(fb)`       | `T&`        | unchanged (mutable borrow) |
| `value_or<const T&>(fb)` | `const T&`  | unchanged (const borrow)   |
| `value_or<T&&>(fb)`      | `T` (moved) | reset to monostate         |

```cpp
Value v{std::int64_t{42}};
std::int64_t fallback = -1;

// copy out (Value unchanged)
std::int64_t x = v.value_or<std::int64_t>(0);

// mutable borrow (modify in-place)
std::int64_t& ref = v.value_or<std::int64_t&>(fallback);
ref *= 2;  // v now holds 84

// const borrow (read without copy)
const auto& cref = v.value_or<const std::int64_t&>(fallback);

// ownership transfer (Value becomes monostate)
std::int64_t taken = v.value_or<std::int64_t&&>(0);
assert(v.is_monostate());
```

#### String conversion

String access handles `pmr::string` ↔ `std::string`/`std::string_view` automatically:

```cpp
Value v{std::string_view{"hello"}};

// auto-convert to std::string (allocates)
std::string s = v.value_or(std::string{""});

// zero-copy view (invalidated if Value modified)
std::string_view sv = v.value_or(std::string_view{""});
```

### Lazy Fallback — `or_else<T>(factory)`

Like `value_or` but the fallback is only evaluated on type mismatch. Use when computing the default is expensive.

```cpp
Value v{std::int64_t{42}};

// factory only called if type doesn't match
auto x = v.or_else<std::int64_t>([] { return expensive_computation(); });

// ownership transfer variant
auto y = v.or_else<std::int64_t&&>([] { return 0; });
```

String-specific variants:

```cpp
std::string s = v.or_else_string([] { return load_default_string(); });
std::string_view sv = v.or_else_string_view([] { return "default"sv; });
```

### Transform — `transform<T>(func)` / `transform_or<T>(func, default)`

Apply a function if the type matches; return default-constructed (or explicit fallback) otherwise.

```cpp
Value v{std::string_view{"hello"}};

// extract and convert — returns 0 on mismatch
std::size_t len = v.transform<std::pmr::string>([](const auto& s) {
    return s.size();
});

// with explicit fallback
std::size_t len2 = v.transform_or<std::pmr::string>(
    [](const auto& s) { return s.size(); },
    std::size_t{0}
);

// ownership transfer variant (resets Value to monostate)
auto moved = v.transform<std::pmr::string&&>([](auto&& s) {
    return process(std::move(s));
});
```

### Monadic Chaining — `and_then<T>(func)`

Like `transform` but `func` must return a `Value`. Enables fluent pipelines:

```cpp
Value v{std::int64_t{42}};

Value result = v.and_then<std::int64_t>([](auto& x) {
        return Value{x * 2};
    })
    .and_then<std::int64_t>([](auto& x) {
        return Value{std::to_string(x)};
    });

// result holds "84" as string
```

Returns default-constructed `Value` (monostate) on type mismatch.

---

## ValueHelper — Policy-Driven Conversion

`ValueHelper.hpp` provides batch conversion from `Value` to STL containers and Tensors with compile-time policy control.

```cpp
#include <gnuradio-4.0/ValueHelper.hpp>
using namespace gr::pmt;
```

### Three Orthogonal Policies

| Policy               | Options                                      | Purpose                       |
| -------------------- | -------------------------------------------- | ----------------------------- |
| **ConversionPolicy** | `Safe`, `Widening`, `Narrowing`, `Unchecked` | element type coercion rules   |
| **RankPolicy**       | `Strict`, `Flatten`, `Reshape`               | shape/dimensionality handling |
| **ResourcePolicy**   | `UseDefault`, `InheritFromSource`            | PMR memory propagation        |

**ConversionPolicy details:**

- `Safe` — `T→T` only (default)
- `Widening` — Safe + `int→larger_int`, `float→double`
- `Narrowing` — Widening + `double→float`, `int64→int32`
- `Unchecked` — any `static_cast`-able conversion

**RankPolicy details:**

- `Strict` — rank and extents must match exactly
- `Flatten` — any rank → rank-1 (linearise)
- `Reshape` — size-preserving reshape allowed

### `convertTo<T>()` — returns `std::expected`

```cpp
Value tensorVal = Tensor<float>{{2, 3}, {1, 2, 3, 4, 5, 6}};

// basic conversion (Safe policy, Strict rank)
auto vec = convertTo<std::vector<float>>(tensorVal);
if (vec) {
    // use *vec
} else {
    // vec.error().kind, vec.error().message
}

// with policies
auto wide = convertTo<std::vector<double>, ConversionPolicy::Widening>(tensorVal);
auto flat = convertTo<std::vector<float>, ConversionPolicy::Safe, RankPolicy::Flatten>(tensorVal);

// to fixed-size array
auto arr = convertTo<std::array<float, 6>>(tensorVal);

// to another Tensor
auto t2 = convertTo<Tensor<double>, ConversionPolicy::Widening>(tensorVal);
```

### `convertTo_or<T>()` — fallback variants

Never fail — return fallback on error:

```cpp
// with fallback value
std::vector<float> v = convertTo_or<std::vector<float>>(val, std::vector<float>{});

// with lazy factory
std::vector<float> v2 = convertTo_or<std::vector<float>>(val, [] {
    return std::vector<float>{1.0f, 2.0f};
});
```

### `assignTo()` — in-place assignment

Reuses existing allocation when possible:

```cpp
std::vector<float> dst;
dst.reserve(1000);  // pre-allocate

// assigns into dst, preserving capacity if sufficient
auto result = assignTo(dst, tensorVal);
if (!result) { /* handle result.error() */ }

// works with Tensors too
Tensor<float> dstTensor{extents_from, {10}};
assignTo(dstTensor, sourceVal);

// and maps
std::unordered_map<std::string, Value> dstMap;
assignTo(dstMap, mapVal);
```

### Conversion Error Handling

`ConversionError` provides structured diagnostics:

```cpp
enum class Kind : std::uint8_t {
    None, TypeMismatch, ElementTypeMismatch,
    RankMismatch, ExtentsMismatch, SizeMismatch,
    NotATensor, NotAMap, EmptySourceNotAllowed,
    NarrowingNotAllowed, WideningNotAllowed
};

auto result = convertTo<std::vector<double>>(val);
if (!result) {
    switch (result.error().kind) {
    case ConversionError::Kind::NarrowingNotAllowed:
        // upgrade to Narrowing policy or handle
        break;
    case ConversionError::Kind::RankMismatch:
        // use RankPolicy::Flatten
        break;
    // …
    }
}
```

### Supported Conversions

| Source          | Target                          | Notes                             |
| --------------- | ------------------------------- | --------------------------------- |
| `Tensor<T>`     | `std::vector<U>`                | flattens if `RankPolicy::Flatten` |
| `Tensor<T>`     | `std::array<U, N>`              | size must match                   |
| `Tensor<T>`     | `Tensor<U>`                     | shape preserved                   |
| `Tensor<Value>` | typed containers                | element-wise conversion           |
| `Map`           | `std::unordered_map<string, T>` | Value extraction                  |
| `Map`           | `std::map<string, T>`           | Value extraction                  |

### Utility: Memory Usage

```cpp
std::size_t bytes = memory_usage(value);  // total allocation including PMR heap
```

## BinaryPmt — binary serialization

```cpp
#include <gnuradio-4.0/BinaryPmt.hpp>

std::expected<std::vector<std::byte>, gr::pmt::binary::Error> bytes = gr::pmt::binary::serialize(value);
if (bytes) {
    std::expected<gr::pmt::Value, gr::pmt::binary::Error> copy = gr::pmt::binary::deserialize(*bytes);
}
```

`deserialize()` is safe for untrusted input: malformed data gives an `Error` with a byte offset and a message.
Both functions refuse a value nested in more than 64 containers.

Layout, version 1. Every number is little-endian; sizes, counts and extents are `uint64`.

| Part                  | Bytes                                                                              |
| --------------------- | ---------------------------------------------------------------------------------- |
| header, once          | `GR4B`, `uint8` version                                                            |
| each value            | `uint8` `ContainerType`, `uint8` `ValueType`, payload                              |
| empty value           | no payload                                                                         |
| number, bool, complex | the number; a bool is one byte, 0 or 1; a complex is its real, then imaginary part |
| string                | size, characters                                                                   |
| map                   | count, then each key (as a string payload) and value, sorted by key                |
| tensor                | `uint8` rank, extents, element count, elements in row-major order                  |

Elements of a numeric tensor are plain numbers, those of a string tensor are string payloads, and those of a
`Tensor<Value>` are complete values without the header.

`BinaryMessage.hpp` does the same for a `gr::Message`, with `serialize(message)` and `deserializeMessage(bytes)`.
The message is encoded as a map with the keys `client_request_id`, `cmd` (`uint8`), `endpoint`, `data` or `error`,
`protocol`, `rbac` and `service_name`. An `error` holds `message` and `time_ns` (`int64`, since the Unix epoch); the
source location of the error is not sent.
