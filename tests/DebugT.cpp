// SPDX-License-Identifier: BSD-2-Clause

// This code is part of the sfizz library and is licensed under a BSD 2-clause
// license. You should have receive a LICENSE.md file along with the code.
// If not, contact the sfizz maintainers at https://github.com/sfztools/sfizz

#include "catch2/catch.hpp"
#ifndef SFIZZ_ENABLE_RELEASE_DBG
#define SFIZZ_ENABLE_RELEASE_DBG 1
#endif
#include "sfizz/utility/Debug.h"
#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
struct CloseFile {
    void operator()(std::FILE* file) const { std::fclose(file); }
};
using File = std::unique_ptr<std::FILE, CloseFile>;

std::vector<std::string> readLines(std::FILE* file)
{
    std::rewind(file);
    std::vector<std::string> lines { "" };
    for (int c = std::fgetc(file); c != EOF; c = std::fgetc(file)) {
        if (c == '\n')
            lines.emplace_back();
        else
            lines.back() += static_cast<char>(c);
    }
    return lines;
}
}

TEST_CASE("[Debug] Lines of several threads stay whole")
{
    static constexpr int numThreads = 4;
    static constexpr int numLines = 500;
    const File file { std::tmpfile() };
    REQUIRE(file);

    std::vector<std::thread> threads;
    for (int t = 0; t < numThreads; ++t)
        threads.emplace_back([&file, t] {
            for (int i = 0; i < numLines; ++i)
                sfz::DebugLine { file.get() } << "thread " << t << " line " << i << " value " << 0.5;
        });
    for (auto& thread : threads)
        thread.join();

    std::vector<std::string> expected { "" };
    for (int t = 0; t < numThreads; ++t)
        for (int i = 0; i < numLines; ++i)
            expected.push_back("thread " + std::to_string(t) + " line " + std::to_string(i) + " value 0.50");
    auto lines = readLines(file.get());
    std::sort(lines.begin(), lines.end());
    std::sort(expected.begin(), expected.end());
    REQUIRE(lines == expected);
}

TEST_CASE("[Debug] A line that does not fit is cut")
{
    const File file { std::tmpfile() };
    REQUIRE(file);
    sfz::DebugLine { file.get() } << "start " << std::string(5000, 'x') << " end";
    sfz::DebugLine { file.get() } << "next";

    const auto lines = readLines(file.get());
    REQUIRE(lines.size() == 3);
    REQUIRE(lines[0] == "start " + std::string(1023 - 6, 'x'));
    REQUIRE(lines[1] == "next");
}
