// SPDX-License-Identifier: BSD-2-Clause

// This code is part of the sfizz library and is licensed under a BSD 2-clause
// license. You should have receive a LICENSE.md file along with the code.
// If not, contact the sfizz maintainers at https://github.com/sfztools/sfizz

#pragma once

#if !defined(NDEBUG) || defined(SFIZZ_ENABLE_RELEASE_ASSERT)
#include <iostream>

// Break in source code
#if defined(_WIN32) && defined(_MSC_VER)
#pragma intrinsic(__debugbreak)
#define debugBreak() __debugbreak()
#elif defined(_WIN32)
#define debugBreak() __debugbreak()
#elif defined(__x86_64__) || defined(__i386__)
#define debugBreak() asm volatile("int3")
#elif defined(__clang__) && ((__clang_major__ > 3) || (__clang_major__ == 3 && __clang_minor__ >= 2))
#define debugBreak() __builtin_debugtrap()
#elif defined(__GNUC__)
#define debugBreak() __builtin_trap()
#else
#include <csignal>
#define debugBreak() ::raise(SIGTRAP)
#endif

// Assert stuff
#define ASSERTFALSE                                                              \
    do {                                                                         \
        std::cerr << "Assert failed at " << __FILE__ << ":" << __LINE__ << '\n'; \
        debugBreak();                                                            \
    } while (0)

#define ASSERT(expression)                                          \
    do {                                                            \
        if (!(expression)) {                                        \
            std::cerr << "Assert failed: " << #expression << '\n';  \
            ASSERTFALSE;                                            \
        }                                                           \
    } while (0)

#define CHECKFALSE                                                              \
    do {                                                                        \
        std::cerr << "Check failed at " << __FILE__ << ":" << __LINE__ << '\n'; \
    } while (0)

#define SFIZZ_CHECK(expression)                                         \
    do {                                                          \
        if (!(expression)) {                                      \
            std::cerr << "Check failed: " << #expression << '\n'; \
            CHECKFALSE;                                           \
        }                                                         \
    } while (0)

#else // NDEBUG

#define ASSERTFALSE do {} while (0)
#define ASSERT(expression) do {} while (0)
#define CHECKFALSE do {} while (0)
#define SFIZZ_CHECK(expression) do {} while (0)

#endif

// Debug message
#include <iostream>
#if !defined(NDEBUG) || defined(SFIZZ_ENABLE_RELEASE_DBG)
#include <cstdio>
#include <iomanip>
#include <streambuf>

namespace sfz {

/**
 * @brief One debug message, written in a single call when it goes out of scope.
 *
 * Voices and file loading jobs log from their own threads. Through std::cerr
 * they would change its format flags at the same time and mix their lines. The
 * text stays on the stack because the audio thread logs too. What does not fit
 * is cut.
 */
class DebugLine : private std::streambuf, public std::ostream {
public:
    explicit DebugLine(std::FILE* output = stderr)
        : std::ostream(static_cast<std::streambuf*>(this)), output_(output)
    {
        setp(text_, text_ + sizeof(text_) - 1);
        *this << std::fixed << std::setprecision(2);
    }

    ~DebugLine() override
    {
        char* const end = pptr();
        *end = '\n';
        std::fwrite(text_, 1, static_cast<size_t>(end + 1 - text_), output_);
    }

private:
    std::FILE* output_;
    char text_[1024];
};

} // namespace sfz

#define DBG(ostream) do { sfz::DebugLine debugLine; debugLine << ostream; } while (0)
#else
#define DBG(ostream) do { if (0) { std::cerr << ostream; } } while (0)
#endif
