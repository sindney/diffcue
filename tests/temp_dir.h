#pragma once

#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>

// Own only a directory that this test actually created.
class TestTempDir {
public:
    explicit TestTempDir(const std::string& prefix) {
        std::random_device random;
        for (int attempt = 0; attempt < 10; ++attempt) {
            auto candidate = std::filesystem::temp_directory_path() /
                std::filesystem::u8path(prefix + "-" + std::to_string(random()));
            if (std::filesystem::create_directory(candidate)) {
                path = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("could not create a unique test directory");
    }
    TestTempDir(const TestTempDir&) = delete;
    TestTempDir& operator=(const TestTempDir&) = delete;
    ~TestTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::filesystem::path path;
};
