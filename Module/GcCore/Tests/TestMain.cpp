// Copyright Armchair Developers / MagixGames. Licensed under GPLv3.

// Runs every registered GcCore test case and exits non-zero on any failed check.

#include "Check.h"

#include <iostream>

namespace GcTest
{
namespace
{
int s_caseFailures = 0;
} // namespace

std::vector<Case>& Registry()
{
    static std::vector<Case> cases;
    return cases;
}

void Fail(const char* file, int line, const std::string& message)
{
    ++s_caseFailures;
    std::cout << "  " << file << ":" << line << ": " << message << "\n";
}
} // namespace GcTest

// Runs each case and prints one ok/FAIL line per case plus a summary.
int main()
{
    int failedCases = 0;
    for (const GcTest::Case& testCase : GcTest::Registry())
    {
        GcTest::s_caseFailures = 0;
        testCase.body();
        const bool passed = GcTest::s_caseFailures == 0;
        failedCases += passed ? 0 : 1;
        std::cout << (passed ? "ok   " : "FAIL ") << testCase.name << "\n";
    }
    std::cout << (GcTest::Registry().size() - failedCases) << " passed, " << failedCases << " failed\n";
    return failedCases == 0 ? 0 : 1;
}
