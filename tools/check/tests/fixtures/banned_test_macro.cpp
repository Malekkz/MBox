// The test framework registers each test with a `new` inside the body of its
// macro GTEST_TEST_, and a value-parameterised test with one inside TEST_P.
// Those expressions are not reported; every other `new` is, a `new` in the
// body of a TEST_P test included. The macros below stand in for the
// framework's, so that the fixture compiles on its own.

#define GTEST_TEST_(name)  \
    int* name() {          \
        return new int(1); \
    }
// Shaped like the framework's TEST_P: the macro registers the test with a
// `new` of its own, then opens the test function, whose body follows the
// call in our file. Only the registering `new` is exempt.
#define TEST_P(name)           \
    int* name##_registered() { \
        return new int(5);     \
    }                          \
    int* name()
#define OTHER_MACRO(name)  \
    int* name() {          \
        return new int(2); \
    }
#define PASS_THROUGH(expression) (expression)
#define EXPECT_LIKE(expression) static_cast<void>(PASS_THROUGH(expression))

namespace fixture {

GTEST_TEST_(registered_by_the_framework)
TEST_P(registered_by_the_framework_with_parameters) {
    EXPECT_LIKE(new int(6));  // expect: scada-banned
    return new int(7);        // expect: scada-banned
}
OTHER_MACRO(registered_by_something_else)  // expect: scada-banned

int* in_a_test_body() {
    return new int(3);  // expect: scada-banned
}

int* in_a_macro_argument() {
    return PASS_THROUGH(new int(4));  // expect: scada-banned
}

}  // namespace fixture
