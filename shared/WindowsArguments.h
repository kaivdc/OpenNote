#pragma once

#include "PlatformPaths.h"

#include <vector>

inline int runWithUtf8Arguments(int argc, wchar_t** wide, int (*run)(int, char**)) {
    std::vector<std::string> values;
    values.reserve(argc);
    for (int i = 0; i < argc; ++i) values.push_back(pathToUtf8(std::filesystem::path(wide[i])));
    std::vector<char*> argv;
    argv.reserve(values.size() + 1);
    for (auto& value : values) argv.push_back(value.data());
    argv.push_back(nullptr);
    return run(argc, argv.data());
}
