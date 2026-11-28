// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Minimal test registry and check macros for GcCore tests (no external test framework is vendored).

#pragma once

#include <sstream>
#include <string>
#include <vector>

namespace GcTest
{
// One registered test case.
struct Case
{
    const char* name;
    void (*body)();
};

// Every test case registered by GC_TEST, in registration order.
std::vector<Case>& Registry();

// Records a failed check for the running case.
void Fail(const char* file, int line, const std::string& message);

// Adds a test case to the registry during static initialization.
struct Registration
{
    Registration(const char* name, void (*body)())
    {
        Registry().push_back(Case{ name, body });
    }
};
} // namespace GcTest

#define GC_TEST(name)                                                       \
    static void name();                                                     \
    static const GcTest::Registration name##Registration(#name, name);      \
    static void name()

#define GC_CHECK(expr)                                  \
    do                                                  \
    {                                                   \
        if (!(expr))                                    \
        {                                               \
            GcTest::Fail(__FILE__, __LINE__, #expr);    \
        }                                               \
    } while (0)

#define GC_CHECK_EQ(actual, expected)                                                                         \
    do                                                                                                        \
    {                                                                                                         \
        const auto& gcActual = (actual);                                                                      \
        const auto& gcExpected = (expected);                                                                  \
        if (!(gcActual == gcExpected))                                                                        \
        {                                                                                                     \
            std::ostringstream gcMessage;                                                                     \
            gcMessage << #actual << " == " << #expected << " (got " << gcActual << ", want " << gcExpected << ")"; \
            GcTest::Fail(__FILE__, __LINE__, gcMessage.str());                                                \
        }                                                                                                     \
    } while (0)
