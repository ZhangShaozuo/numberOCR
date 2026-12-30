#pragma once
#include <atomic>
#include <string>
#include <utility>

struct Session {
    explicit Session(std::string directory) : root(std::move(directory)) {}
    const std::string root;
    std::atomic<bool> cancel{false};
    bool run();
};
