#pragma once

#include <exception>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace bitcask::test {

struct TestCase {
    std::string name;
    void (*fn)();
};

inline std::vector<TestCase>& Registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(const char* name, void (*fn)()) {
        Registry().push_back(TestCase{name, fn});
    }
};

class AssertionFailure : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline int RunAll() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : Registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "[ PASS ] " << tc.name << '\n';
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[ FAIL ] " << tc.name << " -> " << ex.what() << '\n';
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed.\n";
    return failed == 0 ? 0 : 1;
}

} // namespace bitcask::test

#define TEST(name)                                                         \
    static void TestBody_##name();                                         \
    static ::bitcask::test::Registrar kReg_##name(#name, &TestBody_##name); \
    static void TestBody_##name()

#define ASSERT_TRUE(cond)                                                  \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::ostringstream oss;                                        \
            oss << __FILE__ << ':' << __LINE__ << " ASSERT_TRUE(" #cond ") failed"; \
            throw ::bitcask::test::AssertionFailure(oss.str());            \
        }                                                                  \
    } while (false)

#define ASSERT_EQ(lhs, rhs)                                                \
    do {                                                                   \
        const auto& _l = (lhs);                                            \
        const auto& _r = (rhs);                                            \
        if (!(_l == _r)) {                                                 \
            std::ostringstream oss;                                        \
            oss << __FILE__ << ':' << __LINE__ << " ASSERT_EQ(" #lhs ", " #rhs ") failed"; \
            throw ::bitcask::test::AssertionFailure(oss.str());            \
        }                                                                  \
    } while (false)
