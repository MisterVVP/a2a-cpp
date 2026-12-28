# C++ Conventions and Tips

This document defines repository-wide C++ implementation conventions for maintainability and performance.

## Core conventions
- Prefer C++20 standard library facilities over third-party wrappers when equivalent.
- Favor value semantics and RAII for lifetime/resource ownership.
- When a class explicitly manages copy, move, or destruction, follow the [Rule of Three/Five/Zero](https://en.cppreference.com/cpp/language/rule_of_three) and define or delete the relevant special member functions deliberately.
- Keep interfaces explicit (`explicit`, `override`, const-correctness, `enum class`).
- Keep functions focused and side-effect minimal.
- Treat clang-tidy's `readability-function-cognitive-complexity` threshold of **25** as a hard limit for every function, including test bodies and test helpers; split logic before committing rather than suppressing the check.
- Validate external inputs at boundaries and return structured errors.

## File and type organization
- Give each file a cohesive responsibility. Separate concerns such as scheduling, protocol adaptation, and streaming when they can be understood and changed independently. Keep tightly coupled logic together.
- Keep type declarations focused on interfaces and state. Move substantial implementation bodies into `.cpp` files and keep internal type declarations in private headers shared only by their consumers.
- Define internal types in dependency order where practical. Use forward declarations for intentional opaque interfaces or when types must refer to one another through pointers or references.
- Preserve request-path costs when splitting code. Keep small hot-path operations visible to the compiler when inlining matters, and measure changes that could affect allocation, locking, or scheduling.

## Performance-focused guidelines
- Avoid unnecessary allocations/copies in hot paths.
- Prefer pre-sizing (`reserve`) for strings/vectors when estimated size is known.
- Prefer linear-time single-pass transforms over repeated scans.

## String building rule (mandatory)
- **Do not compose multi-part strings with repeated `operator+` chains.**
- Use one of these approaches instead:
  1. `std::string` + `reserve` + `append`/`push_back`
  2. `std::ostringstream` for complex formatting
  3. `absl::StrAppend` (only where Abseil is already part of the target)
- This applies to both production and test code.

## Practical tips
- Use `std::string_view` for read-only string parameters where ownership is not needed.
- Keep headers self-contained and include only what you use.
- Prefer named `constexpr` constants over magic literals.
- Define shared `constexpr` constants in headers (or namespace scope), not inside function bodies, to improve readability and discoverability.
