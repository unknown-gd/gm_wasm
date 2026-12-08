#pragma once
// Minimal test harness: TEST registers a case, CHECK throws on failure.
#include <fstream>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

struct TestCase {
    const char *name;
    void (*run)();
};

inline std::vector<TestCase> &test_cases() {
    static std::vector<TestCase> cases;
    return cases;
}

struct TestRegistrar {
    TestRegistrar(const char *name, void (*run)()) { test_cases().push_back({name, run}); }
};

#define TEST(name)                                                                                 \
    static void name();                                                                            \
    static TestRegistrar registrar_##name(#name, name);                                            \
    static void name()

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond))                                                                               \
            throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) +        \
                                     ": CHECK(" #cond ") failed");                                 \
    } while (0)

#define CHECK_MSG(cond, msg)                                                                       \
    do {                                                                                           \
        if (!(cond))                                                                               \
            throw std::runtime_error(std::string(__FILE__ ":") + std::to_string(__LINE__) +        \
                                     ": CHECK(" #cond ") failed: " + (msg));                       \
    } while (0)

inline std::string fixture(const std::string &name, const char *extension = ".wasm") {
    std::ifstream file(std::string(GM_WASM_FIXTURE_DIR) + "/" + name + extension, std::ios::binary);
    if (!file)
        throw std::runtime_error("missing fixture " + name);

    std::ostringstream data;
    data << file.rdbuf();
    return data.str();
}
