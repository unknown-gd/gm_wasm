#include "harness.hpp"
#include <cstdio>
#include <cstring>

int main(int argc, char **argv) {
    int failed = 0, ran = 0;
    for (const auto &test : test_cases()) {
        if (argc > 1 && std::strcmp(argv[1], test.name) != 0)
            continue;
        ++ran;
        try {
            test.run();
            std::printf("ok   %s\n", test.name);
        } catch (const std::exception &e) {
            ++failed;
            std::printf("FAIL %s\n     %s\n", test.name, e.what());
        }
    }

    std::printf("%d/%d passed\n", ran - failed, ran);
    return failed ? 1 : 0;
}
